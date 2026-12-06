#!/usr/bin/env python3
"""testrunner.py: Phase 3 declarative multi-agent build + overlay/train + partitioned test runner (`pa test`).

CLI:
  pa test submit --task TASK [--ref REF] [--camera-ref REF]
                 --layer userland|hmetal|hmetal-mesa|metal2|shim|xnu|none
                 [--manifest FILE] [--subsystems a,b]
                 [--class shared|daemon:NAME|screen|perf]
                 [--isolated] [--allow-dirty-perf] [--skip-build]
                 [--oslog proc1,proc2] [--klog-grep RE] [--shot-after]
                 [--timeout 120] [--wait] -- CMD...
  pa test status JOB_ID [--json]
  pa test wait JOB_ID [SECS]
  pa test result JOB_ID [--json]
  pa test list [--active] [--limit 20] [--json]
  pa test cancel JOB_ID
"""
from __future__ import annotations

import argparse
import errno
import fcntl
import json
import os
import re
import secrets
import shlex
import signal
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.realpath(__file__))
sys.path.insert(0, HERE)
import palock
import phonelog
import train as train_mod

PF = palock.pf_dir()
REPO = os.path.expanduser(os.environ.get('REPO', '~/ios-redfin'))
JOBS_DIR = os.path.join(PF, 'logs', 'jobs')
R_KLOG_TS = re.compile(r'^\[\s*(\d+(?:\.\d+)?)\]\s?(.*)$')


# --------------------------------------------------------------------------- Log Slicing & Trip Diffing (Pure Functions)
def slice_klog_window(
    klog_text: str,
    t0: float,
    t1: float,
    grep_re: str = '',
) -> tuple[list[str], list[str], list[str]]:
    """Slice raw `[  123.456] ...` klog lines to `[t0, t1]` (sorted by monotonic timestamp).
    Returns: (window_lines, crash_or_panic_lines, grep_matched_lines)."""
    rx = re.compile(grep_re) if grep_re else None
    parsed: list[tuple[float, str]] = []
    for raw in klog_text.splitlines():
        m = R_KLOG_TS.match(raw)
        if not m:
            continue
        ts = float(m.group(1))
        if t0 <= ts <= t1:
            parsed.append((ts, raw))
    parsed.sort(key=lambda x: x[0])
    win_lines = [x[1] for x in parsed]
    crashes = [l for l in win_lines if 'panic(' in l or 'CRASH ' in l]
    matched = [l for l in win_lines if rx.search(l)] if rx else win_lines
    return win_lines, crashes, matched


def diff_metal_trips(before: dict[str, str], after: dict[str, str]) -> list[dict]:
    """Return newly appeared or updated `/var/local/hmetal/trips/*.why` entries."""
    out = []
    for proc, why in sorted(after.items()):
        if proc not in before or before[proc] != why:
            out.append({'process': proc, 'reason': why.strip()[:200]})
    return out


def build_isolated_recheck_cmd(spec: dict) -> str:
    parts = ['pa', 'test', 'submit', '--task', spec['task'], '--ref', spec['ref'], '--layer', spec['layer'], '--isolated']
    if spec.get('camera_ref'):
        parts += ['--camera-ref', spec['camera_ref']]
    if spec.get('manifest'):
        parts += ['--manifest', spec['manifest']]
    if spec.get('class_spec') and spec['class_spec'] != 'shared':
        parts += ['--class', spec['class_spec']]
    if spec.get('oslog'):
        parts += ['--oslog', ','.join(spec['oslog'])]
    if spec.get('klog_grep'):
        parts += ['--klog-grep', spec['klog_grep']]
    if spec.get('shot_after'):
        parts.append('--shot-after')
    parts += ['--wait', '--', spec['check_cmd']]
    return ' '.join(shlex.quote(p) for p in parts)


# --------------------------------------------------------------------------- Job Storage Helpers
def job_dir(job_id: str) -> str:
    return os.path.join(JOBS_DIR, job_id)


def load_job_file(job_id: str, name: str) -> dict:
    return palock.atomic_load_json(os.path.join(job_dir(job_id), name), dict)


def save_job_file(job_id: str, name: str, data: dict) -> None:
    palock.atomic_save_json(os.path.join(job_dir(job_id), name), data)


def update_status(job_id: str, state: str, note: str = '', **extra) -> dict:
    st = load_job_file(job_id, 'status.json')
    st['state'] = state
    st['updated_at'] = time.time()
    if note:
        st['note'] = note
    st.update(extra)
    save_job_file(job_id, 'status.json', st)
    return st


def is_pid_alive(pid: int | None) -> bool:
    if not pid or pid <= 0:
        return False
    try:
        os.kill(pid, 0)
        return True
    except OSError:
        return False


# --------------------------------------------------------------------------- Phone Helpers (Mockable for Unit Tests)
def _phone_sh(cmd: str, timeout: int = 30) -> tuple[int, str]:
    mock_sh = os.environ.get('TESTRUNNER_MOCK_PHONE_SH')
    if mock_sh:
        r = subprocess.run(['bash', '-c', mock_sh], env={**os.environ, 'MOCK_REMOTE_CMD': cmd},
                           capture_output=True, text=True, timeout=timeout)
        return r.returncode, r.stdout + r.stderr
    r = subprocess.run([os.path.join(HERE, 'pa'), 'sh', cmd],
                       env={**os.environ, 'PA_FULL': '1', 'PA_CAP_SKIP': '1'},
                       capture_output=True, text=True, timeout=timeout)
    return r.returncode, r.stdout + r.stderr


def _read_phone_uptime_and_trips(boottime_epoch: int | None) -> tuple[float, dict[str, str]]:
    rc, out = _phone_sh(
        'date +%s; echo ===TRIPS===; '
        'for f in /var/local/hmetal/trips/*.why; do [ -f "$f" ] && printf "%s\\t%s\\n" "$(basename "$f" .why)" "$(head -1 "$f")"; done',
        timeout=20,
    )
    now_phone = time.time()
    trips: dict[str, str] = {}
    if rc == 0 and '===TRIPS===' in out:
        head, tail = out.split('===TRIPS===', 1)
        try:
            now_phone = float(head.strip().splitlines()[-1])
        except (ValueError, IndexError):
            pass
        for line in tail.splitlines():
            if '\t' in line:
                k, v = line.split('\t', 1)
                trips[k.strip()] = v.strip()
    bt = boottime_epoch or int(now_phone - 100)
    return max(0.0, now_phone - bt), trips


def _read_klog_text(job_id: str, booted: dict) -> str:
    mock_klog = os.environ.get('TESTRUNNER_MOCK_KLOG_FILE')
    if mock_klog and os.path.isfile(mock_klog):
        return open(mock_klog, errors='replace').read()
    bt = booted.get('boottime')
    if bt:
        mon_klog = os.path.join(PF, 'logs', 'mon', f'klog-{bt}.txt')
        if os.path.isfile(mon_klog) and (time.time() - os.path.getmtime(mon_klog)) < 15:
            return open(mon_klog, errors='replace').read()
    kpa = booted.get('klog_pa') or phonelog.image_klog_pa(booted.get('image'))
    if not kpa:
        return ''
    raw_out = os.path.join(job_dir(job_id), 'klog-raw.txt')
    subprocess.run([sys.executable, '-I', os.path.join(HERE, 'klog.py'), kpa, '--out', raw_out],
                   cwd=REPO, capture_output=True, timeout=120)
    return open(raw_out, errors='replace').read() if os.path.isfile(raw_out) else ''


def _check_sim_ready() -> tuple[bool, str]:
    rc, out = _phone_sh('cat /var/local/cell.status 2>/dev/null || true', timeout=15)
    if rc == 0 and re.search(r'(?i)sim[ _-]?pin.*(locked|required|wait)', out):
        return False, out.strip()[:200]
    return True, ''


# --------------------------------------------------------------------------- Worker Pipeline
def _is_commit_booted(task: str, sha: str, isolated: bool) -> tuple[bool, dict]:
    b = palock.atomic_load_json(os.path.join(PF, 'state', 'booted.json'), dict)
    if b.get('state') not in ('verified', 'verified-rebooted'):
        return False, b
    cons = b.get('constituents') or []
    hit = any(c.get('task') == task and c.get('sha', '')[:10] == sha[:10] for c in cons)
    if hit and (not isolated or len(cons) == 1):
        return True, b
    # Also match single-branch cycle images
    img = b.get('image')
    if img and not cons and not isolated:
        _, _, isha, _ = phonelog.image_kernel_info(img)
        if isha and isha[:10] == sha[:10]:
            return True, b
    return False, b


def _coordinate_train_boot(task: str, sha: str, isolated: bool) -> tuple[bool, str, dict]:
    """Leader-follower lock so multiple concurrent `pa test` workers coalesce into a single `pa train boot`."""
    drv_lock = os.path.join(palock.lock_dir(), 'train-driver.lock')
    fd = os.open(drv_lock, os.O_CREAT | os.O_RDWR, 0o666)
    try:
        while True:
            ok, booted = _is_commit_booted(task, sha, isolated)
            if ok:
                return True, '', booted
            q = train_mod.load_queue()
            entry = (q.get('items') or {}).get(task)
            if entry and entry.get('status') == 'evicted-boot-panic':
                return False, f"evicted-boot-panic: {entry.get('note', '')}", booted

            try:
                fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
            except OSError as e:
                if e.errno in (errno.EACCES, errno.EAGAIN, errno.EWOULDBLOCK):
                    # Another worker is driving the train boot right now; wait for it to finish and re-check
                    fcntl.flock(fd, fcntl.LOCK_SH)
                    fcntl.flock(fd, fcntl.LOCK_UN)
                    continue
                raise
            try:
                ok, booted = _is_commit_booted(task, sha, isolated)
                if ok:
                    return True, '', booted
                rc = train_mod.main(['boot'])
                ok, booted = _is_commit_booted(task, sha, isolated)
                if ok:
                    return True, '', booted
                q = train_mod.load_queue()
                entry = (q.get('items') or {}).get(task)
                if entry and entry.get('status') == 'evicted-boot-panic':
                    return False, f"evicted-boot-panic: {entry.get('note', '')}", booted
                if entry and entry.get('status') == 'queued':
                    # Deferred behind a conflicting or isolated train; loop for the next train slot
                    continue
                return False, f'train boot failed (rc={rc})', booted
            finally:
                fcntl.flock(fd, fcntl.LOCK_UN)
    finally:
        os.close(fd)


def run_worker(job_id: str) -> int:
    jdir = job_dir(job_id)
    spec = load_job_file(job_id, 'spec.json')
    task = spec['task']
    ref = spec['ref']
    layer = spec['layer']
    isolated = bool(spec.get('isolated'))
    suspended_overlays = False

    update_status(job_id, 'building', pid=os.getpid())
    try:
        # 1) Host build & secret-scan pre-flight (no phone lock!)
        blog = os.path.join(jdir, 'build.log')
        with open(blog, 'w') as bf:
            wt_dir = os.path.expanduser(f'~/wt/{task}')
            if os.path.isdir(wt_dir):
                sr = subprocess.run([sys.executable, os.path.join(HERE, 'secret-scan.py'), '--staged'],
                                    cwd=wt_dir, stdout=bf, stderr=subprocess.STDOUT)
                if sr.returncode != 0:
                    update_status(job_id, 'failed', 'secret-scan failed')
                    return 1
            if layer != 'none' and not spec.get('skip_build'):
                lb = os.path.join(HERE, 'localbuild', 'build.sh')
                bref = f"cam:{spec['camera_ref']}@{ref}" if (layer == 'xnu' and spec.get('camera_ref')) else ref
                br = subprocess.run(['bash', lb, layer, bref], stdout=bf, stderr=subprocess.STDOUT, timeout=2400,
                                    env={**os.environ, 'P': PF, 'REPO_URL': REPO})
                if br.returncode != 0:
                    update_status(job_id, 'failed', f'host build ({layer}) failed; see {os.path.relpath(blog, PF)}')
                    return 1

        # 2) Deploy onto phone (overlay or kernel train)
        if isolated and layer != 'xnu':
            update_status(job_id, 'mounting', 'suspending other overlays for --isolated')
            subprocess.run([sys.executable, '-I', os.path.join(HERE, 'state.py'), 'overlay', 'suspend', '--except', task],
                           env={**os.environ, 'PF': PF, 'REPO': REPO, 'PHONE_AGENT_INSIDE': '1'}, capture_output=True)
            suspended_overlays = True

        if spec.get('manifest') or layer in ('userland', 'hmetal', 'hmetal-mesa', 'metal2'):
            mspec = spec.get('manifest') or os.path.expanduser(f'~/wt/{task}/state/redfin.toml')
            if os.path.isfile(mspec) or mspec.startswith('git:'):
                update_status(job_id, 'mounting', f'overlay add {task}')
                mr = subprocess.run(
                    [sys.executable, '-I', os.path.join(HERE, 'state.py'), 'overlay', 'add', task, '--manifest', mspec],
                    env={**os.environ, 'PF': PF, 'REPO': REPO, 'PHONE_AGENT_INSIDE': '1'},
                    capture_output=True, text=True,
                )
                if mr.returncode == 75:
                    update_status(job_id, 'conflict', (mr.stderr or mr.stdout).strip()[:240])
                    return 75
                if mr.returncode != 0:
                    update_status(job_id, 'failed', f"overlay add failed: {(mr.stderr or mr.stdout).strip()[-200:]}")
                    return 1

        if layer == 'xnu':
            update_status(job_id, 'train_queued', 'enqueuing into kernel train')
            enq_args = ['enqueue', task, '--ref', ref, '--skip-prebuild']
            if spec.get('camera_ref'):
                enq_args += ['--camera-ref', spec['camera_ref']]
            if spec.get('subsystems'):
                enq_args += ['--subsystems', ','.join(spec['subsystems'])]
            if isolated:
                enq_args.append('--isolated')
                suspended_overlays = True
            erc = train_mod.main(enq_args)
            if erc != 0:
                update_status(job_id, 'failed', 'train enqueue failed')
                return 1
            update_status(job_id, 'train_booting', 'waiting for coalesced kernel train boot')
            ok, err, booted = _coordinate_train_boot(task, spec['sha'], isolated)
            if not ok:
                st_name = 'evicted' if 'evicted' in err else 'failed'
                update_status(job_id, st_name, err)
                save_job_file(job_id, 'result.json', {
                    'job_id': job_id, 'task': task, 'ref': ref, 'sha': spec['sha'],
                    'status': st_name, 'reason': err, 'exit_code': 1,
                })
                return 1
        else:
            booted = palock.atomic_load_json(os.path.join(PF, 'state', 'booted.json'), dict)

        # 3) Pre-flight telephony SIM PIN check if applicable
        if 'telephony' in (spec.get('subsystems') or []):
            sim_ok, sim_msg = _check_sim_ready()
            if not sim_ok:
                update_status(job_id, 'blocked-sim-pin', sim_msg)
                save_job_file(job_id, 'result.json', {
                    'job_id': job_id, 'task': task, 'ref': ref, 'sha': spec['sha'],
                    'status': 'blocked-sim-pin', 'reason': sim_msg, 'exit_code': 75,
                })
                return 75

        # 4) Execute check under declared resource class lock & capture partitioned logs
        cls = spec.get('class_spec') or 'shared'
        update_status(job_id, 'running', f'class={cls}')
        check_out_path = os.path.join(jdir, 'check.out')
        oslog_procs = [p for p in (spec.get('oslog') or []) if p]
        oslog_subprocs: list[tuple[str, subprocess.Popen, str]] = []

        with palock.acquire(cls, task=task, label=f'test {job_id}') as cenv:
            scratch = f'/var/local/scratch/job-{job_id}'
            _phone_sh(f'/var/local/bin/toybox mkdir -p {shlex.quote(scratch)}', timeout=15)
            t0_up, trips_before = _read_phone_uptime_and_trips(booted.get('boottime'))
            t_wall0 = time.monotonic()

            # Start live-bounded oslog streams (avoids PC/phone wall-clock skew)
            if not os.environ.get('TESTRUNNER_MOCK_PHONE_SH'):
                for proc in oslog_procs:
                    raw_os = os.path.join(jdir, f'oslog-{proc}.raw.txt')
                    fh = open(raw_os, 'w')
                    sp = subprocess.Popen(
                        [os.path.join(HERE, 'pa'), 'sh', f'/var/local/bin/oslog -t {int(spec["timeout_s"]) + 10} {shlex.quote(proc)}'],
                        env={**cenv, 'PA_FULL': '1', 'PA_CAP_SKIP': '1'},
                        stdout=fh, stderr=subprocess.STDOUT,
                    )
                    oslog_subprocs.append((proc, sp, raw_os))

            run_env = {
                **cenv,
                'PATH': f"{HERE}:{cenv.get('PATH', '')}",
                'PA_JOB_ID': job_id,
                'PA_JOB_SCRATCH': scratch,
                'PA_TASK': task,
                'PA_FULL': '1',
                'PA_CAP_SKIP': '1',
            }
            try:
                with open(check_out_path, 'w') as cf:
                    cr = subprocess.run(['bash', '-c', spec['check_cmd']], cwd=PF, env=run_env,
                                        stdout=cf, stderr=subprocess.STDOUT, timeout=float(spec['timeout_s']))
                exit_code = cr.returncode
            except subprocess.TimeoutExpired:
                exit_code = 124
                with open(check_out_path, 'a') as cf:
                    cf.write(f"\n[pa test: command timed out after {spec['timeout_s']}s]\n")

            for proc, sp, _ in oslog_subprocs:
                sp.terminate()
                try:
                    sp.wait(timeout=3)
                except subprocess.TimeoutExpired:
                    sp.kill()

            shot_file = None
            if spec.get('shot_after') and not os.environ.get('TESTRUNNER_MOCK_PHONE_SH'):
                sr = subprocess.run([os.path.join(HERE, 'pa'), 'shot', f'job-{job_id}'], env=run_env, capture_output=True, text=True)
                m_sh = re.search(r'(logs/shots/\S+\.png)', sr.stdout)
                if m_sh:
                    shot_file = m_sh.group(1)

            t1_up, trips_after = _read_phone_uptime_and_trips(booted.get('boottime'))
            dur_s = round(time.monotonic() - t_wall0, 2)
            if t1_up <= t0_up:
                t1_up = t0_up + dur_s
            _phone_sh(f'/var/local/bin/toybox rm -rf {shlex.quote(scratch)}', timeout=15)

        # 5) Slice klog & digest oslog outside the phone lock
        klog_full = _read_klog_text(job_id, booted)
        win_lines, crashes, matched_klog = slice_klog_window(
            klog_full, max(0.0, t0_up - 1.0), t1_up + 1.0, spec.get('klog_grep', '')
        )
        klog_slice_path = os.path.join(jdir, 'klog-slice.txt')
        open(klog_slice_path, 'w').write('\n'.join(matched_klog) + ('\n' if matched_klog else ''))

        oslog_artifacts = []
        for proc, _, raw_os in oslog_subprocs:
            dig_path = os.path.join(jdir, f'oslog-{proc}.txt')
            if os.path.isfile(raw_os) and os.path.getsize(raw_os) > 0:
                dr = subprocess.run([sys.executable, os.path.join(HERE, 'logdigest.py'), raw_os, '--label', proc],
                                    capture_output=True, text=True)
                open(dig_path, 'w').write(dr.stdout)
                oslog_artifacts.append(os.path.relpath(dig_path, PF))

        new_trips = diff_metal_trips(trips_before, trips_after)

        # 6) Co-residency snapshot & result.json
        booted_now = palock.atomic_load_json(os.path.join(PF, 'state', 'booted.json'), dict)
        co_kernel = [
            f"{c['task']}@{c.get('sha', '')[:8]}"
            for c in (booted_now.get('constituents') or [])
            if c.get('task') != task
        ]
        co_ovls = []
        odir = os.path.join(PF, 'state', 'overlays')
        if os.path.isdir(odir):
            for fn in sorted(os.listdir(odir)):
                if fn.endswith('.json') and not fn.startswith('_'):
                    od = palock.atomic_load_json(os.path.join(odir, fn), dict)
                    if od.get('task') and od['task'] != task and not od.get('suspended'):
                        co_ovls.append(od['task'])

        has_panic = any('panic(' in l for l in crashes)
        passed = (exit_code == 0) and not has_panic
        final_state = 'passed' if passed else 'failed'
        has_co_resident = bool(co_kernel or co_ovls)
        recheck_cmd = build_isolated_recheck_cmd(spec) if (not passed and has_co_resident and not isolated) else None

        result = {
            'job_id': job_id,
            'task': task,
            'ref': ref,
            'sha': spec['sha'],
            'layer': layer,
            'isolated': isolated,
            'status': final_state,
            'exit_code': exit_code,
            'duration_s': dur_s,
            'boot': {
                'image': booted_now.get('image'),
                'uuid': booted_now.get('uuid'),
                'co_resident_kernel': co_kernel,
                'co_resident_overlays': co_ovls,
            },
            'window_uptime_s': [round(max(0.0, t0_up - 1.0), 2), round(t1_up + 1.0, 2)],
            'klog_lines_in_window': len(win_lines),
            'new_crashes_in_window': crashes[:20],
            'new_metal_fallbacks': new_trips,
            'artifacts': {
                'build_log': os.path.relpath(blog, PF),
                'check_out': os.path.relpath(check_out_path, PF),
                'klog_slice': os.path.relpath(klog_slice_path, PF),
                'oslog': oslog_artifacts,
                **({'shot': shot_file} if shot_file else {}),
            },
            'isolated_recheck_cmd': recheck_cmd,
        }
        save_job_file(job_id, 'result.json', result)
        update_status(job_id, final_state, f'exit={exit_code} dur={dur_s}s')
        return 0 if passed else 1
    finally:
        if suspended_overlays:
            subprocess.run([sys.executable, '-I', os.path.join(HERE, 'state.py'), 'overlay', 'resume'],
                           env={**os.environ, 'PF': PF, 'REPO': REPO, 'PHONE_AGENT_INSIDE': '1'}, capture_output=True)


# --------------------------------------------------------------------------- CLI Rendering & Entrypoints
def format_result_summary(res: dict) -> str:
    lines = [
        f"job {res['job_id']} ({res['task']} {res.get('ref', '')}@{res.get('sha', '')[:8]}): "
        f"{res['status'].upper()} (exit {res.get('exit_code')}, {res.get('duration_s', '?')}s)"
    ]
    b = res.get('boot') or {}
    co = (b.get('co_resident_kernel') or []) + [f"ovl:{x}" for x in (b.get('co_resident_overlays') or [])]
    lines.append(f"  boot: {b.get('image') or '?'} ({(b.get('uuid') or '?')[:8]}) | co-resident: {', '.join(co) if co else 'none (isolated)'}")
    if res.get('new_crashes_in_window'):
        lines.append(f"  CRASH/panic in window ({len(res['new_crashes_in_window'])}): {res['new_crashes_in_window'][0][:140]}")
    if res.get('new_metal_fallbacks'):
        lines.append(f"  WARNING new Metal fallback trip(s): {res['new_metal_fallbacks']}")
    art = res.get('artifacts') or {}
    if art.get('check_out'):
        chk_full = os.path.join(PF, art['check_out'])
        if os.path.isfile(chk_full):
            tail = open(chk_full, errors='replace').read().strip().splitlines()[-8:]
            for tl in tail:
                lines.append('  | ' + tl[:180])
        lines.append(f"  outputs: check={art.get('check_out')} klog={art.get('klog_slice')}")
    if res.get('isolated_recheck_cmd'):
        lines.append(f"  NOTE: failed while co-resident patches were mounted. To re-verify isolated:\n    {res['isolated_recheck_cmd']}")
    return '\n'.join(lines)


def cmd_submit(a) -> int:
    cmd_parts = list(a.cmd)
    if cmd_parts and cmd_parts[0] == '--':
        cmd_parts = cmd_parts[1:]
    if not cmd_parts:
        print('pa test submit: missing check command after --', file=sys.stderr)
        return 2
    check_cmd = cmd_parts[0] if len(cmd_parts) == 1 else ' '.join(shlex.quote(x) for x in cmd_parts)

    task = a.task.strip()
    ref = a.ref or f'task/{task}'
    try:
        sha = train_mod.git_out(REPO, 'rev-parse', '--verify', f'{ref}^{{commit}}').strip()
    except RuntimeError:
        sha = train_mod.git_out(REPO, 'rev-parse', '--verify', 'HEAD').strip()

    isolated = bool(a.isolated)
    if a.cls == 'perf' and not a.allow_dirty_perf:
        isolated = True

    files = train_mod.changed_files_vs_main(REPO, sha) if sha else []
    extra_subs = [x.strip() for x in a.subsystems.split(',') if x.strip()] if a.subsystems else []
    subs = train_mod.classify_paths(files, extra_subsystems=extra_subs)

    job_id = f"{task}-{time.strftime('%H%M%S')}-{secrets.token_hex(2)}"
    jdir = job_dir(job_id)
    os.makedirs(jdir, exist_ok=True)
    spec = {
        'job_id': job_id,
        'task': task,
        'ref': ref,
        'sha': sha,
        'camera_ref': a.camera_ref or '',
        'layer': a.layer,
        'manifest': a.manifest or '',
        'subsystems': subs,
        'class_spec': a.cls,
        'isolated': isolated,
        'skip_build': bool(a.skip_build),
        'oslog': [x.strip() for x in a.oslog.split(',') if x.strip()] if a.oslog else [],
        'klog_grep': a.klog_grep or '',
        'shot_after': bool(a.shot_after),
        'timeout_s': a.timeout,
        'check_cmd': check_cmd,
        'submitted_at': time.time(),
    }
    save_job_file(job_id, 'spec.json', spec)
    save_job_file(job_id, 'status.json', {'job_id': job_id, 'task': task, 'state': 'queued', 'updated_at': time.time()})

    if a.wait:
        rc = run_worker(job_id)
        res = load_job_file(job_id, 'result.json')
        if res:
            print(format_result_summary(res))
        else:
            st = load_job_file(job_id, 'status.json')
            print(f"job {job_id}: {st.get('state')} ({st.get('note', '')})")
        return rc

    wlog = open(os.path.join(jdir, 'worker.log'), 'w')
    p = subprocess.Popen(
        [sys.executable, '-I', os.path.abspath(__file__), '_worker', job_id],
        stdout=wlog, stderr=subprocess.STDOUT, start_new_session=True, close_fds=True,
    )
    update_status(job_id, 'queued', pid=p.pid)
    print(f"submitted job_id={job_id} pid={p.pid} (wait with: pa test wait {job_id})")
    return 0


def cmd_status(a) -> int:
    st = load_job_file(a.job_id, 'status.json')
    if not st:
        print(f'unknown job {a.job_id}', file=sys.stderr)
        return 1
    if st.get('state') in ('queued', 'building', 'mounting', 'train_queued', 'train_booting', 'running'):
        if st.get('pid') and not is_pid_alive(st['pid']):
            st = update_status(a.job_id, 'failed', 'worker process exited unexpectedly')
    if a.json:
        print(json.dumps(st, indent=2))
    else:
        print(f"job {a.job_id} ({st.get('task', '?')}): state={st.get('state')} {st.get('note', '')}")
    return 0


def cmd_wait(a) -> int:
    deadline = time.monotonic() + float(a.secs)
    terminal = {'passed', 'failed', 'conflict', 'evicted', 'blocked-sim-pin', 'cancelled'}
    while time.monotonic() < deadline:
        st = load_job_file(a.job_id, 'status.json')
        if not st:
            print(f'unknown job {a.job_id}', file=sys.stderr)
            return 1
        if st.get('state') in terminal:
            res = load_job_file(a.job_id, 'result.json')
            if res:
                print(format_result_summary(res))
            else:
                print(f"job {a.job_id}: {st.get('state')} ({st.get('note', '')})")
            return 0 if st.get('state') == 'passed' else 1
        if st.get('pid') and not is_pid_alive(st['pid']):
            update_status(a.job_id, 'failed', 'worker died unexpectedly')
            print(f'job {a.job_id}: FAILED (worker died)', file=sys.stderr)
            return 1
        time.sleep(0.5)
    st = load_job_file(a.job_id, 'status.json')
    print(f"job {a.job_id}: still {st.get('state')} after {a.secs}s ({st.get('note', '')})")
    return 75


def cmd_result(a) -> int:
    res = load_job_file(a.job_id, 'result.json')
    if not res:
        return cmd_status(a)
    if a.json:
        print(json.dumps(res, indent=2))
    else:
        print(format_result_summary(res))
    return 0 if res.get('status') == 'passed' else 1


def cmd_list(a) -> int:
    if not os.path.isdir(JOBS_DIR):
        print('jobs: none')
        return 0
    terminal = {'passed', 'failed', 'conflict', 'evicted', 'blocked-sim-pin', 'cancelled'}
    entries = []
    for fn in sorted(os.listdir(JOBS_DIR), key=lambda n: os.path.getmtime(os.path.join(JOBS_DIR, n)), reverse=True):
        st = load_job_file(fn, 'status.json')
        if not st:
            continue
        if a.active and st.get('state') in terminal:
            continue
        entries.append(st)
        if len(entries) >= a.limit:
            break
    if a.json:
        print(json.dumps(entries, indent=2))
        return 0
    if not entries:
        print('jobs: none' + (' active' if a.active else ''))
        return 0
    for e in entries:
        print(f"  {e['job_id']:<24} {e.get('task', '?'):<10} [{e.get('state')}] {e.get('note', '')}")
    return 0


def cmd_cancel(a) -> int:
    st = load_job_file(a.job_id, 'status.json')
    if not st:
        print(f'unknown job {a.job_id}', file=sys.stderr)
        return 1
    pid = st.get('pid')
    if pid and is_pid_alive(pid):
        try:
            os.killpg(pid, signal.SIGTERM)
        except OSError:
            try:
                os.kill(pid, signal.SIGTERM)
            except OSError:
                pass
    if st.get('task'):
        train_mod.main(['drop', st['task']])
    update_status(a.job_id, 'cancelled', 'cancelled by caller')
    print(f"cancelled {a.job_id}")
    return 0


def main(argv: list[str] | None = None) -> int:
    argv = sys.argv[1:] if argv is None else argv
    if len(argv) == 2 and argv[0] == '_worker':
        return run_worker(argv[1])

    ap = argparse.ArgumentParser(prog='pa test', description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sp = ap.add_subparsers(dest='sub', required=True)

    ps = sp.add_parser('submit')
    ps.add_argument('--task', required=True)
    ps.add_argument('--ref', default='')
    ps.add_argument('--camera-ref', default='')
    ps.add_argument('--layer', choices=['userland', 'hmetal', 'hmetal-mesa', 'metal2', 'shim', 'xnu', 'none'], default='none')
    ps.add_argument('--manifest', default='')
    ps.add_argument('--subsystems', default='')
    ps.add_argument('--class', dest='cls', default='shared')
    ps.add_argument('--isolated', action='store_true')
    ps.add_argument('--allow-dirty-perf', action='store_true')
    ps.add_argument('--skip-build', action='store_true')
    ps.add_argument('--oslog', default='')
    ps.add_argument('--klog-grep', default='')
    ps.add_argument('--shot-after', action='store_true')
    ps.add_argument('--timeout', type=int, default=120)
    ps.add_argument('--wait', action='store_true')
    ps.add_argument('cmd', nargs=argparse.REMAINDER)
    ps.set_defaults(f=cmd_submit)

    pst = sp.add_parser('status')
    pst.add_argument('job_id')
    pst.add_argument('--json', action='store_true')
    pst.set_defaults(f=cmd_status)

    pw = sp.add_parser('wait')
    pw.add_argument('job_id')
    pw.add_argument('secs', nargs='?', type=int, default=300)
    pw.set_defaults(f=cmd_wait)

    pr = sp.add_parser('result')
    pr.add_argument('job_id')
    pr.add_argument('--json', action='store_true')
    pr.set_defaults(f=cmd_result)

    pl = sp.add_parser('list')
    pl.add_argument('--active', action='store_true')
    pl.add_argument('--limit', type=int, default=20)
    pl.add_argument('--json', action='store_true')
    pl.set_defaults(f=cmd_list)

    pc = sp.add_parser('cancel')
    pc.add_argument('job_id')
    pc.set_defaults(f=cmd_cancel)

    a = ap.parse_args(argv)
    return a.f(a)


if __name__ == '__main__':
    sys.exit(main())
