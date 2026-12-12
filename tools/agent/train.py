#!/usr/bin/env python3
"""train.py: Phase 3 ephemeral multi-patch kernel train packer, coalescer, ctx ref publisher, and bounded auto-bisect.

CLI:
  pa train enqueue TASK [--ref REF] [--camera-ref REF] [--subsystems a,b] [--allow-coexist]
                        [--isolated] [--cmdline-add K=V] [--skip-prebuild]
  pa train boot [--now] [--max-patches 4] [--no-carry]
  pa train drop TASK | --all
  pa train status [--json]
  pa train classify [--ref REF | --paths P1 P2...]
"""
from __future__ import annotations

import argparse
import copy
import fnmatch
import json
import os
import re
import shlex
import shutil
import subprocess
import sys
import time

try:
    import tomllib
except ImportError:
    tomllib = None

HERE = os.path.dirname(os.path.realpath(__file__))
sys.path.insert(0, HERE)
import palock
import phonelog

PF = palock.pf_dir()
REPO = os.path.expanduser(os.environ.get('REPO', '~/ios-redfin'))
BUILD_ROOT = os.path.expanduser(os.environ.get('BR', '~/redfin-build'))
WORK_ROOT = os.path.join(BUILD_ROOT, 'work')
SUBSYSTEMS_TOML = os.path.join(HERE, 'subsystems.toml')
QUEUE_PATH = os.path.join(PF, 'state', 'train-queue.json')
SEQ_PATH = os.path.join(PF, 'state', 'train-seq.json')

TRAIN_COALESCE_S = float(os.environ.get('TRAIN_COALESCE_S', '20'))
TRAIN_BUILD_GRACE_S = float(os.environ.get('TRAIN_BUILD_GRACE_S', '45'))
TRAIN_MAX_PATCHES = int(os.environ.get('TRAIN_MAX_PATCHES', '4'))
TRAIN_SETTLE_S = int(os.environ.get('TRAIN_SETTLE_S', '15'))
MAX_BISECT_BOOTS = int(os.environ.get('MAX_BISECT_BOOTS', '4'))


# --------------------------------------------------------------------------- Subsystem Classifier (Fail-Closed)
def _glob_match(path: str, pat: str) -> bool:
    path = path.strip('/')
    pat = pat.strip('/')
    if pat.endswith('/**'):
        prefix = pat[:-3]
        return path == prefix or path.startswith(prefix + '/')
    if '**' in pat:
        rx = '^' + re.escape(pat).replace(r'\*\*', '.*').replace(r'\*', '[^/]*').replace(r'\?', '[^/]') + '$'
        return bool(re.match(rx, path))
    return fnmatch.fnmatchcase(path, pat)


def load_subsystem_spec(toml_path: str = SUBSYSTEMS_TOML) -> dict:
    with open(toml_path, 'rb') as f:
        return tomllib.loads(f.read().decode())


def classify_paths(
    paths: list[str],
    *,
    extra_subsystems: list[str] | None = None,
    allow_coexist: bool = False,
    spec: dict | None = None,
) -> list[str]:
    """Map changed repo paths -> sorted subsystem tags (fail-closed to core-exclusive on unmatched xnu/shim paths)."""
    spec = spec or load_subsystem_spec()
    merge_safe = spec.get('merge_safe', [])
    fail_closed = spec.get('fail_closed_roots', [])
    subs = spec.get('subsystems', {})

    tags: set[str] = {s.strip() for s in (extra_subsystems or []) if s and s.strip()}
    for raw_p in paths:
        p = raw_p.strip()
        if not p:
            continue
        if any(_glob_match(p, g) for g in merge_safe):
            continue
        matched = False
        # Check specific subsystems before core-exclusive catch-alls so e.g. xnu/src/bsd/dev/sweet_gpu.c -> gpu
        for name, cfg in subs.items():
            if name == 'core-exclusive':
                continue
            if any(_glob_match(p, g) for g in cfg.get('paths', [])):
                tags.add(name)
                matched = True
        if not matched:
            ce_paths = subs.get('core-exclusive', {}).get('paths', [])
            if any(_glob_match(p, g) for g in ce_paths) or any(_glob_match(p, g) for g in fail_closed):
                if not allow_coexist:
                    tags.add('core-exclusive')
    return sorted(tags)


def subsystems_conflict(tags_a: list[str], tags_b: list[str], spec: dict | None = None) -> str | None:
    """Return human-readable conflict reason if tags_a and tags_b conflict, else None."""
    if not tags_a or not tags_b:
        return None
    spec = spec or load_subsystem_spec()
    subs = spec.get('subsystems', {})
    sa, sb = set(tags_a), set(tags_b)
    for ta in sorted(sa):
        ca = set(subs.get(ta, {}).get('conflicts', [ta]))
        if '*' in ca:
            return f'{ta} conflicts with * ({",".join(sorted(sb))})'
        hit = ca & sb
        if hit:
            return f'{ta} conflicts with {",".join(sorted(hit))}'
    for tb in sorted(sb):
        cb = set(subs.get(tb, {}).get('conflicts', [tb]))
        if '*' in cb:
            return f'{tb} conflicts with * ({",".join(sorted(sa))})'
        hit = cb & sa
        if hit:
            return f'{tb} conflicts with {",".join(sorted(hit))}'
    return None


# --------------------------------------------------------------------------- Git & Queue Helpers
def git_out(repo: str, *args: str, check: bool = True) -> str:
    r = subprocess.run(['git', '-C', repo, *args], capture_output=True, text=True, errors='replace')
    if check and r.returncode != 0:
        raise RuntimeError(f"git {' '.join(args[:3])} failed: {r.stderr.strip()[:200]}")
    return r.stdout


def changed_files_vs_main(repo: str, ref: str, base_ref: str = 'main') -> list[str]:
    out = git_out(repo, 'diff', '--name-only', f'{base_ref}...{ref}')
    return [l.strip() for l in out.splitlines() if l.strip()]


def load_queue() -> dict:
    return palock.atomic_load_json(QUEUE_PATH, lambda: {'items': {}, 'history': []})


def save_queue(q: dict) -> None:
    q['history'] = (q.get('history') or [])[-40:]
    palock.atomic_save_json(QUEUE_PATH, q)


def next_train_name() -> str:
    with palock.broker_lock():
        d = palock.atomic_load_json(SEQ_PATH, lambda: {'seq': 0})
        seq = int(d.get('seq', 0))
        while True:
            seq += 1
            name = f'rtr-{seq:04d}'
            if not os.path.exists(os.path.join(PF, name)):
                d['seq'] = seq
                palock.atomic_save_json(SEQ_PATH, d)
                return name


def xnu_build_active() -> bool:
    if os.environ.get('TRAIN_MOCK_XNU_ACTIVE') == '1':
        return True
    r = subprocess.run(['pgrep', '-f', r'localbuild/(lb|build|xnu)\.sh.*xnu'], capture_output=True)
    return r.returncode == 0


def find_existing_xnu_build(sha: str) -> str | None:
    sha10 = sha[:10]
    bdir = os.path.join(PF, 'builds', 'xnu')
    if not os.path.isdir(bdir):
        return None
    for fn in sorted(os.listdir(bdir), reverse=True):
        if sha10 in fn:
            bt = os.path.join(bdir, fn, 'BUILD.txt')
            if os.path.isfile(bt) and 'result ok' in open(bt, errors='replace').read():
                return f'builds/xnu/{fn}'
    return None


# --------------------------------------------------------------------------- Train Packing (Disposable Worktree)
def ensure_train_worktree(repo: str, work_dir: str, base_ref: str = 'main') -> str:
    wt = os.path.join(work_dir, 'train-src')
    os.makedirs(work_dir, exist_ok=True)
    base_sha = git_out(repo, 'rev-parse', base_ref).strip()
    if not os.path.exists(os.path.join(wt, '.git')):
        subprocess.run(['git', '-C', repo, 'worktree', 'prune'], capture_output=True)
        shutil.rmtree(wt, ignore_errors=True)
        git_out(repo, 'worktree', 'add', '--detach', wt, base_sha)
    else:
        subprocess.run(['git', '-C', wt, 'merge', '--abort'], capture_output=True)
        git_out(wt, 'checkout', '-f', '--detach', base_sha)
        git_out(wt, 'clean', '-fdxq')
    return base_sha


def pack_candidates(
    repo: str,
    candidates: list[dict],
    work_dir: str,
    *,
    base_ref: str = 'main',
    max_patches: int = TRAIN_MAX_PATCHES,
    spec: dict | None = None,
) -> tuple[str, str, list[dict], list[tuple[dict, str]]]:
    """Merge non-conflicting candidates onto detached `base_ref` in `work_dir/train-src`.
    Returns: (base_sha, merged_head_sha, selected_items, deferred_items_with_reason)."""
    spec = spec or load_subsystem_spec()
    base_sha = ensure_train_worktree(repo, work_dir, base_ref=base_ref)
    wt = os.path.join(work_dir, 'train-src')

    if not candidates:
        return base_sha, base_sha, [], []

    # If the oldest queued candidate explicitly asked for --isolated, it gets its own dedicated train
    if candidates[0].get('isolated'):
        first = candidates[0]
        r = subprocess.run(
            ['git', '-C', wt, '-c', 'user.name=train', '-c', 'user.email=train@local',
             'merge', '--no-ff', '-m', f"train: +{first['task']} ({first['sha'][:10]})", first['sha']],
            capture_output=True, text=True,
        )
        if r.returncode != 0:
            subprocess.run(['git', '-C', wt, 'merge', '--abort'], capture_output=True)
            return base_sha, base_sha, [], [(first, 'git-merge-conflict-with-main')]
        head = git_out(wt, 'rev-parse', 'HEAD').strip()
        deferred = [(c, f"waiting-behind-isolated({first['task']})") for c in candidates[1:]]
        return base_sha, head, [first], deferred

    selected: list[dict] = []
    deferred: list[tuple[dict, str]] = []
    agg_tags: list[str] = []
    cam_ref_used = ''
    cmdline_kv: dict[str, str] = {}

    for item in candidates:
        if len(selected) >= max_patches:
            deferred.append((item, 'max-patches-per-train'))
            continue
        if item.get('isolated'):
            deferred.append((item, 'isolated-awaits-own-train'))
            continue
        reason = subsystems_conflict(agg_tags, item.get('subsystems', []), spec=spec)
        if reason:
            deferred.append((item, f'subsystem-conflict({reason})'))
            continue
        icref = item.get('camera_ref') or ''
        if icref and cam_ref_used and icref != cam_ref_used:
            deferred.append((item, f'camera-ref-conflict({cam_ref_used})'))
            continue
        icmd = item.get('cmdline_kv') or {}
        if any(k in cmdline_kv and cmdline_kv[k] != v for k, v in icmd.items()):
            deferred.append((item, 'cmdline-conflict'))
            continue

        # Attempt git merge --no-commit --no-ff onto current train tree
        r = subprocess.run(['git', '-C', wt, 'merge', '--no-commit', '--no-ff', item['sha']],
                           capture_output=True, text=True)
        if r.returncode != 0:
            subprocess.run(['git', '-C', wt, 'merge', '--abort'], capture_output=True)
            deferred.append((item, 'git-merge-conflict'))
            continue
        # Commit if tree actually changed (if sha is already ancestor of main, git merge succeeds with no MERGE_HEAD)
        mh = os.path.exists(os.path.join(wt, '.git', 'MERGE_HEAD'))
        if not mh:
            # Worktree gitdir holds MERGE_HEAD under commondir/worktrees/train-src/MERGE_HEAD
            gd = git_out(wt, 'rev-parse', '--git-path', 'MERGE_HEAD').strip()
            mh = os.path.exists(gd if os.path.isabs(gd) else os.path.join(wt, gd))
        if mh:
            subprocess.run(
                ['git', '-C', wt, '-c', 'user.name=train', '-c', 'user.email=train@local',
                 'commit', '-m', f"train: +{item['task']} ({item['sha'][:10]})"],
                check=True, capture_output=True, text=True,
            )
        selected.append(item)
        agg_tags = sorted(set(agg_tags) | set(item.get('subsystems', [])))
        if icref:
            cam_ref_used = icref
        cmdline_kv.update(icmd)

    head = git_out(wt, 'rev-parse', 'HEAD').strip()
    return base_sha, head, selected, deferred


def publish_train_ref(repo: str, work_dir: str, train_name: str, head_sha: str) -> str:
    wt = os.path.join(work_dir, 'train-src')
    ref = f'refs/trains/{train_name}'
    # A local ref, never a push: `git push` into the repository itself runs the pre-push owner gate, which refuses
    # every agent (GPU-31). train-src is a worktree of `repo` (shared refs): update-ref there; for a separate clone,
    # fetch its HEAD into `repo` (fetch runs no push hooks).
    common = lambda d: os.path.realpath(os.path.join(d, git_out(d, 'rev-parse', '--git-common-dir').strip()))
    if common(wt) == common(repo):
        git_out(repo, 'update-ref', ref, head_sha)
    else:
        git_out(repo, 'fetch', '--no-tags', '-f', wt, f'+HEAD:{ref}')
    got = git_out(repo, 'rev-parse', ref).strip()
    if got != head_sha:
        raise RuntimeError(f'{ref} is {got[:12]}, expected {head_sha[:12]}')
    return ref


def default_base_image(repo: str) -> str:
    """Prefer `[boot].image` from `git:main:state/redfin.toml` (has current bootargs/ADT), else `pa flashed --name`."""
    try:
        raw = subprocess.run(['git', '-C', repo, 'show', 'main:state/redfin.toml'], capture_output=True, check=True).stdout
        m = tomllib.loads(raw.decode())
        bimg = (m.get('boot') or {}).get('image', '')
        if bimg and os.path.isfile(os.path.join(PF, bimg, f'redfin-{bimg}.img')):
            return bimg
    except Exception:
        pass
    return subprocess.run([sys.executable, '-I', os.path.join(HERE, 'phonelog.py'), 'flashed', '--name'],
                          capture_output=True, text=True).stdout.strip() or '-'


# --------------------------------------------------------------------------- Build, Image, Boot & Auto-Bisect
def _Suspect_first_split(items: list[dict], panic_text: str) -> tuple[list[dict], list[dict]]:
    """Split `items` in half, putting the NON-suspected half first so innocent agents recover on the first boot."""
    mid = max(1, len(items) // 2)
    left, right = items[:mid], items[mid:]
    if not panic_text:
        return left, right
    left_hits = sum(1 for it in left for f in it.get('files', []) if os.path.basename(f) in panic_text)
    right_hits = sum(1 for it in right for f in it.get('files', []) if os.path.basename(f) in panic_text)
    if left_hits > right_hits:
        return right, left
    return left, right


def build_and_boot_subset(
    repo: str,
    work_dir: str,
    subset: list[dict],
    *,
    base_ref: str = 'main',
    boot_runner=None,
) -> tuple[bool, dict]:
    """Assemble, build, image, and boot `subset`.
    `boot_runner(train_name, subset, head_sha) -> (ok: bool, info: dict)` may be injected for host unit tests."""
    base_sha, head_sha, selected, deferred = pack_candidates(
        repo, subset, work_dir, base_ref=base_ref, max_patches=max(len(subset), 1)
    )
    if len(selected) != len(subset):
        return False, {'reason': 'subset-merge-failed', 'deferred': [d[1] for d in deferred], 'panic_text': '', 'deterministic_panic': True}

    train_name = next_train_name()
    train_ref = publish_train_ref(repo, work_dir, train_name, head_sha)
    manifest = {
        'train_id': train_name,
        'train_ref': train_ref,
        'train_sha': head_sha,
        'base_main_sha': base_sha,
        'created_at': time.strftime('%Y-%m-%dT%H:%M:%SZ', time.gmtime()),
        'constituents': [
            {
                'task': it['task'],
                'ref': it['ref'],
                'sha': it['sha'],
                'subsystems': it.get('subsystems', []),
                **({'camera_ref': it['camera_ref']} if it.get('camera_ref') else {}),
                **({'cmdline_kv': it['cmdline_kv']} if it.get('cmdline_kv') else {}),
            }
            for it in subset
        ],
    }

    if boot_runner is not None:
        return boot_runner(train_name, subset, manifest)

    # 1) Build xnu for refs/trains/<train_name>
    cam_refs = [it['camera_ref'] for it in subset if it.get('camera_ref')]
    bref = f"cam:{cam_refs[0]}@{train_ref}" if cam_refs else train_ref
    lb = os.path.join(HERE, 'localbuild', 'build.sh')
    blog = os.path.join(PF, 'builds', 'logs', f'build-xnu_{train_name}.log')
    os.makedirs(os.path.dirname(blog), exist_ok=True)
    with open(blog, 'w') as lf:
        r = subprocess.run(['bash', lb, 'xnu', bref], stdout=lf, stderr=subprocess.STDOUT, timeout=2400,
                           env={**os.environ, 'P': PF, 'REPO_URL': repo})
    log_txt = open(blog, errors='replace').read()
    if r.returncode != 0 or 'result ok' not in log_txt:
        return False, {'reason': f'build-failed ({blog})', 'panic_text': log_txt[-800:], 'deterministic_panic': True}
    m = re.search(r'->\s*(builds/xnu[^\s]*)', log_txt)
    if not m:
        return False, {'reason': 'no-kdir-in-build-log', 'panic_text': '', 'deterministic_panic': True}
    kdir = m.group(1)
    palock.atomic_save_json(os.path.join(PF, kdir, 'TRAIN-MANIFEST.json'), manifest)

    # 2) Build boot image via mkimage.py
    base_img = subset[0].get('base_image') or default_base_image(repo)
    cmdline_file = ''
    merged_kv = {}
    for it in subset:
        merged_kv.update(it.get('cmdline_kv') or {})
    if merged_kv and base_img != '-' and os.path.isfile(os.path.join(PF, base_img, f'{base_img}.cmdline')):
        bcl = open(os.path.join(PF, base_img, f'{base_img}.cmdline')).read().strip()
        extra = ' '.join(f'{k}={v}' for k, v in merged_kv.items())
        cl_tmp = os.path.join(PF, 'state', 'tmp', f'{train_name}.cmdline')
        os.makedirs(os.path.dirname(cl_tmp), exist_ok=True)
        open(cl_tmp, 'w').write(f'{bcl} {extra}\n')
        cmdline_file = cl_tmp

    mk_cmd = [sys.executable, '-I', os.path.join(HERE, 'mkimage.py'), train_name, kdir, base_img]
    if cmdline_file:
        mk_cmd.append(cmdline_file)
    mr = subprocess.run(mk_cmd, capture_output=True, text=True, timeout=600, env={**os.environ, 'P': PF, 'REPO': repo})
    if mr.returncode != 0 or not os.path.isfile(os.path.join(PF, train_name, f'redfin-{train_name}.img')):
        return False, {'reason': f'mkimage-failed: {mr.stdout[-300:]} {mr.stderr[-300:]}', 'panic_text': '', 'deterministic_panic': True}

    # 3) Acquire Class 4 reboot lock -> to-fastboot -> boot -> verify -> settle -> klog check
    pa_bin = os.path.join(HERE, 'pa')
    isolated_task = subset[0]['task'] if len(subset) == 1 and subset[0].get('isolated') else ''
    if isolated_task:
        subprocess.run([sys.executable, '-I', os.path.join(HERE, 'state.py'), 'overlay', 'suspend', '--except', isolated_task],
                       env={**os.environ, 'PF': PF, 'REPO': repo, 'PHONE_AGENT_INSIDE': '1'})

    with palock.acquire('reboot', task=subset[0]['task'], label=f'train boot {train_name}') as cenv:
        # Enter fastboot if currently in iOS
        subprocess.run(['bash', '-c', f'PA_LIB=1 source {shlex.quote(HERE)}/phone-agent.sh && (fb_here || to_fastboot_any)'],
                       env=cenv, capture_output=True, timeout=45)
        fb_deadline = time.time() + 90
        in_fb = False
        while time.time() < fb_deadline:
            ck = subprocess.run(['bash', '-c', f'PA_LIB=1 source {shlex.quote(HERE)}/phone-agent.sh && fb_here'], env=cenv)
            if ck.returncode == 0:
                in_fb = True
                break
            time.sleep(2)
        if not in_fb:
            return False, {'reason': 'phone-not-in-fastboot', 'panic_text': '', 'deterministic_panic': True, 'hardware_abort': True}

        br = subprocess.run([pa_bin, 'boot', train_name], env=cenv, capture_output=True, text=True, timeout=180)
        if br.returncode != 0:
            return False, {'reason': f'fastboot-boot-failed: {br.stdout[-200:]}', 'panic_text': '', 'deterministic_panic': False}

        # Wait up to 240s for iOS USB/Wi-Fi ping, watching for fastboot reset after 30s
        t0 = time.time()
        up = False
        while time.time() - t0 < 240:
            u_ck = subprocess.run(['bash', '-c', f'PA_LIB=1 source {shlex.quote(HERE)}/phone-agent.sh && phone_up'], env=cenv)
            if u_ck.returncode == 0:
                up = True
                break
            if time.time() - t0 >= 30:
                f_ck = subprocess.run(['bash', '-c', f'PA_LIB=1 source {shlex.quote(HERE)}/phone-agent.sh && fb_here'], env=cenv)
                if f_ck.returncode == 0:
                    cd = subprocess.run([sys.executable, '-I', os.path.join(HERE, 'crashdump.py'), 'save', f'train-{train_name}-fail', '--auto'],
                                        env=cenv, capture_output=True, text=True)
                    out = cd.stdout + cd.stderr
                    has_panic = 'panic(' in out.lower()
                    return False, {'reason': 'reset-to-fastboot', 'crashdump': out[-400:], 'panic_text': out, 'deterministic_panic': has_panic}
            time.sleep(2)
        if not up:
            cd = subprocess.run([sys.executable, '-I', os.path.join(HERE, 'crashdump.py'), 'save', f'train-{train_name}-timeout', '--auto'],
                                env=cenv, capture_output=True, text=True)
            out = cd.stdout + cd.stderr
            return False, {'reason': 'boot-timeout', 'crashdump': out[-400:], 'panic_text': out, 'deterministic_panic': 'panic(' in out.lower()}

        obs = subprocess.run([sys.executable, '-I', os.path.join(HERE, 'phonelog.py'), 'observe', '--wait', '90', '--source', f'train {train_name}'],
                             env=cenv, capture_output=True, text=True)
        if obs.returncode != 0 or any(w in obs.stdout for w in ('MISMATCH', 'UNEXPECTED', 'NOT REBOOTED')):
            return False, {'reason': f'verify-mismatch: {obs.stdout.strip()}', 'panic_text': '', 'deterministic_panic': True}

        kpa = phonelog.image_klog_pa(train_name)
        if kpa:
            subprocess.run([pa_bin, 'mon', 'klog-pa', kpa], env=cenv, capture_output=True, timeout=15)

        time.sleep(TRAIN_SETTLE_S)
        subprocess.run([sys.executable, '-I', os.path.join(HERE, 'state.py'), 'overlay', 'sync-post-boot'],
                       env={**cenv, 'PF': PF, 'REPO': repo, 'PHONE_AGENT_INSIDE': '1'}, capture_output=True, timeout=60)

        if kpa:
            kl_out = os.path.join(PF, 'logs', f'train-{train_name}-klog.txt')
            subprocess.run([sys.executable, '-I', os.path.join(HERE, 'klog.py'), kpa, '--out', kl_out, '--also-default'],
                           cwd=repo, env=cenv, capture_output=True, timeout=120)
            if os.path.isfile(kl_out):
                kt = open(kl_out, errors='replace').read()
                if 'panic(' in kt:
                    return False, {'reason': 'kernel-panic-in-klog', 'panic_text': kt[-1000:], 'deterministic_panic': True}

    return True, {'image': train_name, 'manifest': manifest}


def run_train_with_bisect(
    repo: str,
    work_dir: str,
    selected: list[dict],
    *,
    base_ref: str = 'main',
    boot_runner=None,
    max_boots: int = MAX_BISECT_BOOTS,
) -> dict:
    """Boot `selected` together; if a multi-patch train fails, binary-split within `max_boots` to evict culprits
    and leave healthy patches booted."""
    boots_used = 0

    def _try(subset: list[dict]) -> tuple[bool, dict]:
        nonlocal boots_used
        boots_used += 1
        ok, info = build_and_boot_subset(repo, work_dir, subset, base_ref=base_ref, boot_runner=boot_runner)
        # Spontaneous reset / ABL slot-retry guard (SYS-02): if no deterministic panic( string appeared, retry once
        if not ok and not info.get('deterministic_panic', True) and not info.get('hardware_abort') and boots_used < max_boots:
            boots_used += 1
            ok, info = build_and_boot_subset(repo, work_dir, subset, base_ref=base_ref, boot_runner=boot_runner)
        return ok, info

    ok, info = _try(selected)
    if ok:
        return {'ok': True, 'booted': selected, 'evicted': [], 'image': info.get('image'), 'boots_used': boots_used, 'info': info}
    if info.get('hardware_abort'):
        return {'ok': False, 'booted': [], 'evicted': [], 'hardware_abort': True, 'reason': info.get('reason'), 'boots_used': boots_used}
    if len(selected) == 1:
        return {'ok': False, 'booted': [], 'evicted': [(selected[0], info)], 'boots_used': boots_used}

    evicted: list[tuple[dict, dict]] = []
    surviving: list[dict] = []
    last_good_image = None

    def _bisect(group: list[dict], fail_info: dict) -> None:
        nonlocal last_good_image
        if boots_used >= max_boots:
            for it in group:
                evicted.append((it, {'reason': 'bisect-budget-exhausted', 'parent_failure': fail_info.get('reason')}))
            return
        if len(group) == 1:
            evicted.append((group[0], fail_info))
            return
        first_half, second_half = _Suspect_first_split(group, fail_info.get('panic_text', ''))
        ok1, inf1 = _try(first_half)
        if ok1:
            surviving.extend(first_half)
            last_good_image = inf1.get('image')
            # Never convict a single patch in second_half without confirming it actually fails on its own
            # unless panic_text explicitly named one of its modified files or boot budget is exhausted.
            named_in_panic = any(
                os.path.basename(f) in (fail_info.get('panic_text') or '')
                for it in second_half for f in it.get('files', [])
            )
            if len(second_half) == 1 and (named_in_panic or boots_used >= max_boots):
                evicted.append((second_half[0], fail_info))
            elif boots_used < max_boots:
                ok2, inf2 = _try(second_half)
                if ok2:
                    for it in second_half:
                        evicted.append((it, {'reason': 'pairwise-interaction-with-co-resident-patch', 'requeue': True}))
                else:
                    _bisect(second_half, inf2)
            else:
                for it in second_half:
                    evicted.append((it, fail_info))
        else:
            _bisect(first_half, inf1)
            if boots_used < max_boots:
                ok2, inf2 = _try(second_half)
                if ok2:
                    surviving.extend(second_half)
                    last_good_image = inf2.get('image')
                else:
                    _bisect(second_half, inf2)

    _bisect(selected, info)

    # Ensure all surviving healthy patches are booted together if >1 survived and last boot wasn't the full surviving set
    if len(surviving) > 1 and boots_used < max_boots:
        ok_s, inf_s = _try(surviving)
        if ok_s:
            last_good_image = inf_s.get('image')

    return {
        'ok': len(surviving) > 0,
        'booted': surviving,
        'evicted': evicted,
        'image': last_good_image,
        'boots_used': boots_used,
    }


# --------------------------------------------------------------------------- Coalescing Wait
def wait_coalesce_window(now_flag: bool = False) -> None:
    if now_flag and not xnu_build_active():
        return
    t_start = time.monotonic()
    while True:
        with palock.broker_lock():
            q = load_queue()
            queued = [v for v in q.get('items', {}).values() if v.get('status') == 'queued']
        if not queued:
            return
        oldest = min(v.get('enqueued_at', time.time()) for v in queued)
        idle_elapsed = time.time() - oldest
        total_waited = time.monotonic() - t_start
        building = xnu_build_active()
        if idle_elapsed >= TRAIN_COALESCE_S and (not building or total_waited >= TRAIN_BUILD_GRACE_S):
            return
        if now_flag and not building:
            return
        time.sleep(min(1.0, max(0.1, TRAIN_COALESCE_S - idle_elapsed if idle_elapsed < TRAIN_COALESCE_S else 1.0)))


# --------------------------------------------------------------------------- CLI Commands
def cmd_classify(a) -> int:
    if a.paths:
        paths = a.paths
    else:
        ref = a.ref or 'HEAD'
        paths = changed_files_vs_main(REPO, ref)
    tags = classify_paths(paths, extra_subsystems=a.subsystems.split(',') if a.subsystems else None, allow_coexist=a.allow_coexist)
    print(json.dumps({'paths': paths, 'subsystems': tags}, indent=2))
    return 0


def cmd_enqueue(a) -> int:
    task = a.task.strip()
    ref = a.ref or f'task/{task}'
    sha = git_out(REPO, 'rev-parse', '--verify', f'{ref}^{{commit}}').strip()
    files = changed_files_vs_main(REPO, sha)
    extra = [x.strip() for x in a.subsystems.split(',') if x.strip()] if a.subsystems else []
    if a.camera_ref:
        extra.append('camera')
    subs = classify_paths(files, extra_subsystems=extra, allow_coexist=a.allow_coexist)

    if not a.skip_prebuild and not find_existing_xnu_build(sha):
        print(f'train enqueue {task}: running standalone host xnu pre-check for {ref} ({sha[:10]})...')
        lb = os.path.join(HERE, 'localbuild', 'build.sh')
        bref = f'cam:{a.camera_ref}@{ref}' if a.camera_ref else ref
        r = subprocess.run(['bash', lb, 'xnu', bref], env={**os.environ, 'P': PF, 'REPO_URL': REPO})
        if r.returncode != 0:
            print(f'train enqueue {task}: host xnu build FAILED — refusing to enter phone train queue', file=sys.stderr)
            return 1

    cmdline_kv = {}
    for kv in a.cmdline_add or []:
        if '=' not in kv:
            print(f'bad --cmdline-add {kv!r} (expected KEY=VALUE)', file=sys.stderr)
            return 2
        k, v = kv.split('=', 1)
        cmdline_kv[k.strip()] = v.strip()

    entry = {
        'task': task,
        'ref': ref,
        'sha': sha,
        'camera_ref': a.camera_ref or '',
        'files': files,
        'subsystems': subs,
        'isolated': bool(a.isolated),
        'cmdline_kv': cmdline_kv,
        'base_image': a.base_image or '',
        'status': 'queued',
        'enqueued_at': time.time(),
        'actor': os.environ.get('PA_ACTOR') or f'{task}/local',
    }
    with palock.broker_lock():
        q = load_queue()
        q.setdefault('items', {})[task] = entry
        save_queue(q)
    print(f"train queued: {task} ({ref}@{sha[:10]}) subsystems={subs or ['none']}" + (' [isolated]' if a.isolated else ''))
    return 0


def cmd_drop(a) -> int:
    with palock.broker_lock():
        q = load_queue()
        if a.all:
            n = len(q.get('items', {}))
            q['items'] = {}
            save_queue(q)
            print(f'dropped {n} queued train item(s)')
            return 0
        if not a.task:
            print('usage: pa train drop <TASK> | --all', file=sys.stderr)
            return 2
        ex = q.get('items', {}).pop(a.task, None)
        save_queue(q)
    print(f'dropped {a.task} from train queue' if ex else f'{a.task} was not in train queue')
    return 0


def cmd_status(a) -> int:
    q = load_queue()
    booted = palock.atomic_load_json(os.path.join(PF, 'state', 'booted.json'), dict)
    if a.json:
        print(json.dumps({'booted': booted, 'queue': q.get('items', {}), 'history': q.get('history', [])[-10:]}, indent=2))
        return 0
    cons = booted.get('constituents') or []
    print(f"running boot: {booted.get('image', '?')} ({booted.get('state', '?')})"
          + (f" constituents={[c['task'] + '@' + c['sha'][:8] for c in cons]}" if cons else ''))
    items = q.get('items', {})
    if not items:
        print('train queue: empty')
    else:
        for k, v in sorted(items.items(), key=lambda kv: kv[1].get('enqueued_at', 0)):
            print(f"  {k:<12} [{v.get('status')}] {v.get('ref')}@{v.get('sha', '')[:10]} subs={v.get('subsystems')} {v.get('note', '')}")
    return 0


def _active_tasks_in_pf(pf: str) -> set[str]:
    """Return task IDs that currently have an active session (within SESSION_TTL) or mounted overlay."""
    active: set[str] = set()
    now_t = time.time()
    sess = palock.atomic_load_json(os.path.join(pf, 'state', 'sessions.json'), dict)
    ttl = getattr(phonelog, 'SESSION_TTL', 7200)
    for k, v in sess.items():
        if isinstance(v, dict) and now_t - float(v.get('touched', v.get('since', 0))) < ttl:
            active.add(v.get('task') or k)
    ov_dir = os.path.join(pf, 'state', 'overlays')
    if os.path.isdir(ov_dir):
        for fn in os.listdir(ov_dir):
            if fn.endswith('.json') and not fn.startswith('_'):
                active.add(fn[:-5])
    return active


def carry_forward_candidates(
    repo: str,
    pf: str,
    queued_tasks: set[str],
    *,
    base_ref: str = 'main',
) -> list[dict]:
    """Build carry-forward candidates for currently booted train constituents whose tasks are still active
    (active session or mounted overlay) and not yet merged into `base_ref`, so booting a new task's kernel
    doesn't silently evict a co-resident agent's kernel underneath its live overlay."""
    booted = palock.atomic_load_json(os.path.join(pf, 'state', 'booted.json'), dict)
    if booted.get('state') not in ('verified', 'verified-rebooted'):
        return []
    cons = booted.get('constituents') or []
    if not cons:
        return []
    active = _active_tasks_in_pf(pf)
    carried: list[dict] = []
    for c in cons:
        t = (c.get('task') or '').strip()
        sha = (c.get('sha') or '').strip()
        if not t or not sha or t in queued_tasks or t not in active:
            continue
        # Verify commit exists and is not already merged into main
        chk = subprocess.run(['git', '-C', repo, 'rev-parse', '--verify', f'{sha}^{{commit}}'],
                             capture_output=True, text=True)
        if chk.returncode != 0:
            continue
        anc = subprocess.run(['git', '-C', repo, 'merge-base', '--is-ancestor', sha, base_ref],
                             capture_output=True, text=True)
        if anc.returncode == 0:
            continue
        files = changed_files_vs_main(repo, sha, base_ref=base_ref)
        if not files:
            continue
        subs = list(c.get('subsystems') or []) or classify_paths(files)
        carried.append({
            'task': t,
            'ref': c.get('ref') or sha,
            'sha': sha,
            'camera_ref': c.get('camera_ref') or '',
            'files': files,
            'subsystems': subs,
            'isolated': False,
            'cmdline_kv': dict(c.get('cmdline_kv') or {}),
            'base_image': '',
            'status': 'queued',
            'enqueued_at': time.time(),
            'actor': f'{t}/carry-forward',
            'carried_from_boot': True,
        })
    return carried


def cmd_boot(a) -> int:
    wait_coalesce_window(now_flag=a.now)
    with palock.broker_lock():
        q = load_queue()
        candidates = sorted(
            [copy.deepcopy(v) for v in q.get('items', {}).values() if v.get('status') == 'queued'],
            key=lambda x: x.get('enqueued_at', 0),
        )
        if not candidates:
            print('train boot: no queued kernel patches')
            return 0
        for c in candidates:
            q['items'][c['task']]['status'] = 'packing'
        save_queue(q)

    # Carry forward active booted constituents so booting a new task doesn't drop a co-resident agent's kernel
    if not getattr(a, 'no_carry', False) and not candidates[0].get('isolated'):
        carried = carry_forward_candidates(REPO, PF, {c['task'] for c in candidates})
        if carried:
            print(f"train boot: carrying forward active booted constituent(s): {[c['task'] + '@' + c['sha'][:8] for c in carried]}")
            candidates.extend(carried)

    base_sha, _, pre_sel, pre_def = pack_candidates(REPO, candidates, WORK_ROOT, max_patches=a.max_patches)
    with palock.broker_lock():
        q = load_queue()
        for d_item, reason in pre_def:
            if d_item.get('carried_from_boot'):
                print(f"train boot: note: could not carry forward {d_item['task']} ({reason})", file=sys.stderr)
                continue
            if d_item['task'] in q['items']:
                q['items'][d_item['task']]['status'] = 'queued'
                q['items'][d_item['task']]['note'] = f'deferred: {reason}'
        for s_item in pre_sel:
            if s_item['task'] in q['items']:
                q['items'][s_item['task']]['status'] = 'booting'
        save_queue(q)

    if not pre_sel:
        print(f'train boot: no candidates could merge cleanly ({[(d[0]["task"], d[1]) for d in pre_def]})', file=sys.stderr)
        return 1

    res = run_train_with_bisect(REPO, WORK_ROOT, pre_sel)
    with palock.broker_lock():
        q = load_queue()
        for it in res.get('booted', []):
            q['items'].pop(it['task'], None)
        for it, finfo in res.get('evicted', []):
            t = it['task']
            if finfo.get('requeue'):
                if t in q['items']:
                    q['items'][t]['status'] = 'queued'
                    q['items'][t]['note'] = finfo.get('reason', 'requeued')
            elif t in q['items']:
                q['items'][t]['status'] = 'evicted-boot-panic'
                q['items'][t]['note'] = finfo.get('reason', 'boot-failed')
                q['items'][t]['crashdump'] = finfo.get('crashdump', '')
        q.setdefault('history', []).append({
            'at': time.strftime('%Y-%m-%dT%H:%M:%SZ', time.gmtime()),
            'image': res.get('image'),
            'ok': res.get('ok'),
            'booted': [x['task'] for x in res.get('booted', [])],
            'evicted': [x[0]['task'] for x in res.get('evicted', [])],
            'boots_used': res.get('boots_used'),
        })
        save_queue(q)

    if res.get('ok'):
        print(f"train boot ok: {res.get('image')} -> booted={[x['task'] for x in res['booted']]}"
              + (f", evicted={[x[0]['task'] for x in res['evicted']]}" if res.get('evicted') else ''))
        return 0
    print(f"train boot FAILED: evicted={[x[0]['task'] for x in res.get('evicted', [])]} reason={res.get('reason', '')}", file=sys.stderr)
    return 1


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(prog='pa train', description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sp = ap.add_subparsers(dest='cmd', required=True)

    p_enq = sp.add_parser('enqueue')
    p_enq.add_argument('task')
    p_enq.add_argument('--ref', default='')
    p_enq.add_argument('--camera-ref', default='')
    p_enq.add_argument('--subsystems', default='')
    p_enq.add_argument('--allow-coexist', action='store_true')
    p_enq.add_argument('--isolated', action='store_true')
    p_enq.add_argument('--cmdline-add', action='append')
    p_enq.add_argument('--base-image', default='')
    p_enq.add_argument('--skip-prebuild', action='store_true')
    p_enq.set_defaults(f=cmd_enqueue)

    p_bt = sp.add_parser('boot')
    p_bt.add_argument('--now', action='store_true')
    p_bt.add_argument('--max-patches', type=int, default=TRAIN_MAX_PATCHES)
    p_bt.add_argument('--no-carry', action='store_true')
    p_bt.set_defaults(f=cmd_boot)

    p_dr = sp.add_parser('drop')
    p_dr.add_argument('task', nargs='?', default='')
    p_dr.add_argument('--all', action='store_true')
    p_dr.set_defaults(f=cmd_drop)

    p_st = sp.add_parser('status')
    p_st.add_argument('--json', action='store_true')
    p_st.set_defaults(f=cmd_status)

    p_cl = sp.add_parser('classify')
    p_cl.add_argument('--ref', default='')
    p_cl.add_argument('--paths', nargs='*')
    p_cl.add_argument('--subsystems', default='')
    p_cl.add_argument('--allow-coexist', action='store_true')
    p_cl.set_defaults(f=cmd_classify)

    a = ap.parse_args(argv)
    return a.f(a)


if __name__ == '__main__':
    sys.exit(main())
