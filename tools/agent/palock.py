#!/usr/bin/env python3
"""palock.py: deadlock-free resource-scoped POSIX locks, crash-safe barriers, and short TTL leases for WSL `pa`.

Lock order (strictly monotonic on WSL ext4 /tmp/pa-locks):
  0a. want-train.lock   EX held only while a Class 4 (reboot) caller waits; Classes 0-3 pass SH+unlock gate
  0b. want-perf.lock    EX held only while a Class 3 (perf) caller waits; Classes 0-2 pass SH+unlock gate
  1.  train.lock        SH for Classes 0-3; EX for Class 4 (reboot / cycle / train boot / fastboot)
  2.  perf.lock         SH for Classes 0-2; EX for Class 3 (fpsbench / trace / session / exp / pwr-drain)
  3.  screen.lock       EX for Classes 2-3 (wake / sleep / disp / shot / tap / swipe / key / UI sequence)
  4.  state.lock        EX for Class 1 state/overlay mutations
  5.  daemon-<n>.lock   EX for Class 1 daemon restarts / daemon-scoped checks (sorted alphabetically)
  6.  pmem-klog.lock    EX (<2 s) serializing /dev/pmem kernel ring reads

Inner metadata lock (never nests other locks):
  broker.lock           EX (<50 ms) for atomic JSON reads/writes under PF/state/

CLI:
  palock.py exec --class CLASS [--task TASK] [--wait SECS] [--pmem] [--state] -- CMD [ARGS...]
  palock.py lease acquire TASK --class screen|perf|exclusive [--ttl 180] [--wait 300] [--agent NAME]
  palock.py lease renew TASK [--ttl 180]
  palock.py lease release [TASK|--all]
  palock.py lease status [--json]
  palock.py is-locked NAME          exit 0 if lock NAME is currently held EX, else 1
  palock.py status [--json]
"""
from __future__ import annotations

import argparse
import contextlib
import errno
import fcntl
import json
import os
import re
import subprocess
import sys
import time

import os as _os, sys as _sys; _sys.path.insert(0, _os.path.dirname(_os.path.realpath(__file__)))
from pf_env import get_pf as _get_pf
DEFAULT_PF = _get_pf()
DEFAULT_LOCK_DIR = '/tmp/pa-locks'
MAX_TTL_S = 600
DEFAULT_TTL_S = 180
DEFAULT_WAIT_S = 300


def pf_dir() -> str:
    return os.environ.get('PF') or os.environ.get('P') or DEFAULT_PF


def lock_dir() -> str:
    d = os.environ.get('PA_LOCK_DIR') or DEFAULT_LOCK_DIR
    os.makedirs(d, exist_ok=True)
    return d


def leases_path() -> str:
    return os.path.join(pf_dir(), 'state', 'leases.json')


def infer_task(explicit: str | None = None) -> str:
    if explicit:
        return explicit.strip()
    if os.environ.get('PA_TASK'):
        return os.environ['PA_TASK'].strip()
    actor = os.environ.get('PA_ACTOR', '')
    if '/' in actor:
        t = actor.split('/', 1)[0].strip()
        if t and t not in ('local', 'mcp', 'owner', 'phone-agent'):
            return t
    cwd = os.getcwd()
    m = re.search(r'/wt/([A-Za-z0-9_-]+)(?:/|$)', cwd)
    if m:
        return m.group(1)
    return ''


def _flock_Deadline(fd: int, mode: int, deadline: float, name: str) -> None:
    sleep_s = 0.02
    while True:
        try:
            fcntl.flock(fd, mode | fcntl.LOCK_NB)
            return
        except OSError as e:
            if e.errno not in (errno.EACCES, errno.EAGAIN, errno.EWOULDBLOCK):
                raise
            now = time.monotonic()
            if now >= deadline:
                owner = read_owner(name)
                raise TimeoutError(f'lock timeout waiting for {name}' + (f' (held by {owner})' if owner else ''))
            time.sleep(min(sleep_s, max(0.005, deadline - now)))
            sleep_s = min(0.25, sleep_s * 1.5)


def owner_file(name: str) -> str:
    return os.path.join(lock_dir(), f'{name}.owner')


def write_owner(name: str, task: str, label: str) -> None:
    try:
        info = {
            'pid': os.getpid(),
            'task': task or infer_task() or 'local',
            'actor': os.environ.get('PA_ACTOR') or 'local',
            'label': label[:120],
            'since': time.time(),
        }
        tmp = f'{owner_file(name)}.tmp.{os.getpid()}'
        with open(tmp, 'w') as f:
            json.dump(info, f)
        os.replace(tmp, owner_file(name))
    except OSError:
        pass


def clear_owner(name: str) -> None:
    try:
        os.unlink(owner_file(name))
    except OSError:
        pass


def read_owner(name: str) -> str:
    try:
        d = json.load(open(owner_file(name)))
        age = int(max(0.0, time.time() - d.get('since', time.time())))
        return f"{d.get('task', '?')} pid={d.get('pid', '?')} '{d.get('label', '')}' ({age}s)"
    except Exception:
        return ''


def is_locked_ex(name: str) -> bool:
    p = os.path.join(lock_dir(), f'{name}.lock')
    if not os.path.exists(p):
        return False
    fd = os.open(p, os.O_CREAT | os.O_RDWR, 0o666)
    try:
        fcntl.flock(fd, fcntl.LOCK_SH | fcntl.LOCK_NB)
        fcntl.flock(fd, fcntl.LOCK_UN)
        return False
    except OSError:
        return True
    finally:
        os.close(fd)


@contextlib.contextmanager
def broker_lock(timeout_s: float = 10.0):
    """Short innermost lock (<50 ms) around PF/state/*.json mutations. Never acquire other locks inside."""
    p = os.path.join(lock_dir(), 'broker.lock')
    fd = os.open(p, os.O_CREAT | os.O_RDWR, 0o666)
    try:
        _flock_Deadline(fd, fcntl.LOCK_EX, time.monotonic() + timeout_s, 'broker')
        yield
    finally:
        try:
            fcntl.flock(fd, fcntl.LOCK_UN)
        finally:
            os.close(fd)


def atomic_load_json(path: str, default):
    try:
        with open(path) as f:
            return json.load(f)
    except (OSError, ValueError):
        return default() if callable(default) else default


def atomic_save_json(path: str, obj) -> None:
    os.makedirs(os.path.dirname(path), exist_ok=True)
    tmp = f'{path}.tmp.{os.getpid()}'
    with open(tmp, 'w') as f:
        json.dump(obj, f, indent=2)
    os.replace(tmp, path)


# --------------------------------------------------------------------------- TTL Scoped Leases
def _prune_expired_leases(leases: dict, now: float | None = None) -> dict:
    now = time.time() if now is None else now
    return {k: v for k, v in leases.items() if v.get('expires_at', 0) > now}


def active_leases() -> dict:
    with broker_lock():
        raw = atomic_load_json(leases_path(), dict)
        clean = _prune_expired_leases(raw)
        if len(clean) != len(raw):
            atomic_save_json(leases_path(), clean)
        return clean


def _lease_conflicts(lease: dict, req_kind: str, req_task: str) -> bool:
    owner_task = lease.get('task', '')
    if req_task and owner_task == req_task:
        return False
    lcls = lease.get('class', '')
    if lcls in ('exclusive', 'perf'):
        return True
    if lcls == 'screen':
        return req_kind in ('screen', 'perf', 'reboot')
    return False


def wait_for_leases(req_kind: str, req_task: str, deadline: float) -> None:
    while True:
        leases = active_leases()
        blockers = [v for v in leases.values() if _lease_conflicts(v, req_kind, req_task)]
        if not blockers:
            return
        now_m = time.monotonic()
        if now_m >= deadline:
            b = blockers[0]
            rem = int(max(1, b['expires_at'] - time.time()))
            raise TimeoutError(
                f"blocked by {b['class']} lease held by {b['task']} ({rem}s remaining; "
                f"release with `pa lease release {b['task']}`)"
            )
        time.sleep(min(0.25, max(0.02, deadline - now_m)))


# --------------------------------------------------------------------------- Resource Class Parser & Lock Acquisition
VALID_KINDS = {'shared', 'state', 'daemon', 'screen', 'perf', 'reboot', 'pmem'}


def parse_class_spec(spec: str, need_state: bool = False, need_pmem: bool = False):
    """Parse '--class shared|state|daemon:a,b|screen|perf|reboot|pmem' -> (kind, daemons, need_state, need_pmem)."""
    spec = (spec or 'shared').strip()
    daemons: list[str] = []
    if spec.startswith('daemon:'):
        kind = 'daemon'
        raw = spec.split(':', 1)[1]
        for d in raw.split(','):
            d = d.strip()
            if not d or not re.fullmatch(r'[A-Za-z0-9._-]+', d):
                raise ValueError(f'invalid daemon name in class spec: {spec!r}')
            daemons.append(d)
        daemons = sorted(set(daemons))
    elif spec in VALID_KINDS:
        kind = spec
        if kind == 'state':
            need_state = True
        elif kind == 'pmem':
            need_pmem = True
    else:
        raise ValueError(f'unknown resource class {spec!r} (expected shared, state, daemon:<name>, screen, perf, reboot)')
    return kind, daemons, need_state, need_pmem


def _held_classes_from_env() -> set[str]:
    raw = os.environ.get('PA_LOCK_HELD', '')
    return {x for x in raw.split(',') if x}


@contextlib.contextmanager
def acquire(
    class_spec: str = 'shared',
    *,
    task: str | None = None,
    wait_s: float | None = None,
    need_state: bool = False,
    need_pmem: bool = False,
    label: str = '',
):
    """Acquire locks for `class_spec` in strict deadlock-free order and release on exit."""
    kind, daemons, need_state, need_pmem = parse_class_spec(class_spec, need_state=need_state, need_pmem=need_pmem)
    task = infer_task(task)
    wait = DEFAULT_WAIT_S if wait_s is None else float(wait_s)
    deadline = time.monotonic() + wait
    ldir = lock_dir()
    already = _held_classes_from_env()

    held_fds: list[tuple[int, str, bool]] = []  # (fd, name, wrote_owner)

    def _open_lock(name: str, mode: int, track_owner: bool = False) -> int:
        p = os.path.join(ldir, f'{name}.lock')
        fd = os.open(p, os.O_CREAT | os.O_RDWR, 0o666)
        try:
            _flock_Deadline(fd, mode, deadline, name)
        except BaseException:
            os.close(fd)
            raise
        if track_owner:
            write_owner(name, task, label or class_spec)
        held_fds.append((fd, name, track_owner))
        return fd

    def _pass_gate(name: str) -> None:
        p = os.path.join(ldir, f'{name}.lock')
        fd = os.open(p, os.O_CREAT | os.O_RDWR, 0o666)
        try:
            _flock_Deadline(fd, fcntl.LOCK_SH, deadline, name)
            fcntl.flock(fd, fcntl.LOCK_UN)
        finally:
            os.close(fd)

    want_fd: int | None = None
    want_name: str = ''
    try:
        # Step 0: Honor active TTL leases before contending on kernel flocks
        wait_for_leases(kind, task, deadline)

        # Step 1: Starvation barriers + train.lock & perf.lock
        if kind == 'reboot':
            if 'train:EX' not in already:
                if already & {'train:SH', 'perf:SH', 'perf:EX'}:
                    raise RuntimeError(f'cannot escalate held lock ({already}) to reboot (train:EX)')
                wp = os.path.join(ldir, 'want-train.lock')
                want_fd = os.open(wp, os.O_CREAT | os.O_RDWR, 0o666)
                want_name = 'want-train'
                _flock_Deadline(want_fd, fcntl.LOCK_EX, deadline, want_name)
                write_owner(want_name, task, label or 'reboot-pending')
                _open_lock('train', fcntl.LOCK_EX, track_owner=True)
                clear_owner(want_name)
                fcntl.flock(want_fd, fcntl.LOCK_UN)
                os.close(want_fd)
                want_fd = None
                if ldir == DEFAULT_LOCK_DIR and os.environ.get('PA_BRIDGE_LEGACY_LOCKS', '1') != '0':
                    lfd = os.open('/tmp/pa-phone.lock', os.O_CREAT | os.O_RDWR, 0o666)
                    _flock_Deadline(lfd, fcntl.LOCK_EX, deadline, 'legacy-pa-phone')
                    held_fds.append((lfd, 'legacy-pa-phone', False))
        elif kind == 'perf':
            if 'train:SH' not in already and 'train:EX' not in already:
                _pass_gate('want-train')
            if 'perf:EX' not in already:
                if 'perf:SH' in already:
                    raise RuntimeError('cannot escalate perf:SH to perf:EX')
                wp = os.path.join(ldir, 'want-perf.lock')
                want_fd = os.open(wp, os.O_CREAT | os.O_RDWR, 0o666)
                want_name = 'want-perf'
                _flock_Deadline(want_fd, fcntl.LOCK_EX, deadline, want_name)
                write_owner(want_name, task, label or 'perf-pending')
            if 'train:SH' not in already and 'train:EX' not in already:
                _open_lock('train', fcntl.LOCK_SH)
            if 'perf:EX' not in already:
                _open_lock('perf', fcntl.LOCK_EX, track_owner=True)
                if want_fd is not None:
                    clear_owner(want_name)
                    fcntl.flock(want_fd, fcntl.LOCK_UN)
                    os.close(want_fd)
                    want_fd = None
        else:
            # Classes 0, 1, 2 (shared, state, daemon, screen, pmem)
            if not (already & {'train:SH', 'train:EX'}):
                _pass_gate('want-train')
            if not (already & {'perf:SH', 'perf:EX', 'train:EX'}):
                _pass_gate('want-perf')
            if not (already & {'train:SH', 'train:EX'}):
                _open_lock('train', fcntl.LOCK_SH)
            if not (already & {'perf:SH', 'perf:EX', 'train:EX'}):
                _open_lock('perf', fcntl.LOCK_SH)

        # Re-check TTL leases after passing gates
        wait_for_leases(kind, task, deadline)

        # Step 3: screen.lock (Classes 2 & 3)
        if kind in ('screen', 'perf') and 'screen:EX' not in already and os.environ.get('PA_HAVE_SCREEN_LOCK') != '1':
            _open_lock('screen', fcntl.LOCK_EX, track_owner=True)
            if ldir == DEFAULT_LOCK_DIR and os.environ.get('PA_BRIDGE_LEGACY_LOCKS', '1') != '0' and 'legacy-phone' not in already:
                lfd = os.open('/tmp/pa-phone.lock', os.O_CREAT | os.O_RDWR, 0o666)
                _flock_Deadline(lfd, fcntl.LOCK_EX, deadline, 'legacy-pa-phone')
                held_fds.append((lfd, 'legacy-pa-phone', False))

        # Step 4: state.lock
        if need_state and 'state:EX' not in already and os.environ.get('PA_HAVE_SLOCK') != '1':
            _open_lock('state', fcntl.LOCK_EX, track_owner=True)
            if ldir == DEFAULT_LOCK_DIR and os.environ.get('PA_BRIDGE_LEGACY_LOCKS', '1') != '0':
                sfd = os.open('/tmp/pa-state.lock', os.O_CREAT | os.O_RDWR, 0o666)
                _flock_Deadline(sfd, fcntl.LOCK_EX, deadline, 'legacy-pa-state')
                held_fds.append((sfd, 'legacy-pa-state', False))

        # Step 5: daemon-<name>.lock (alphabetical)
        for d in daemons:
            tag = f'daemon-{d}'
            if f'{tag}:EX' not in already:
                _open_lock(tag, fcntl.LOCK_EX, track_owner=True)

        # Step 6: pmem-klog.lock
        if need_pmem and 'pmem:EX' not in already:
            _open_lock('pmem-klog', fcntl.LOCK_EX, track_owner=True)

        # Build child env tags so nested `pa` invocations don't re-enter or deadlock
        new_tags = set(already)
        if kind == 'reboot':
            new_tags.add('train:EX')
        elif kind == 'perf':
            new_tags.update({'train:SH', 'perf:EX', 'screen:EX', 'legacy-phone'})
        else:
            new_tags.update({'train:SH', 'perf:SH'})
            if kind == 'screen':
                new_tags.update({'screen:EX', 'legacy-phone'})
        if need_state:
            new_tags.add('state:EX')
        for d in daemons:
            new_tags.add(f'daemon-{d}:EX')
        if need_pmem:
            new_tags.add('pmem:EX')

        child_env = dict(os.environ)
        child_env['PA_LOCK_HELD'] = ','.join(sorted(new_tags))
        if 'screen:EX' in new_tags or kind == 'reboot':
            child_env['PA_HAVE_SCREEN_LOCK'] = '1'
            child_env['PA_HAVE_LOCK'] = '1'
        if 'state:EX' in new_tags:
            child_env['PA_HAVE_SLOCK'] = '1'
        if task:
            child_env['PA_TASK'] = task
        yield child_env
    finally:
        if want_fd is not None:
            clear_owner(want_name)
            try:
                fcntl.flock(want_fd, fcntl.LOCK_UN)
            except OSError:
                pass
            os.close(want_fd)
        for fd, name, wrote in reversed(held_fds):
            if wrote:
                clear_owner(name)
            try:
                fcntl.flock(fd, fcntl.LOCK_UN)
            except OSError:
                pass
            os.close(fd)


# --------------------------------------------------------------------------- CLI Commands
def cmd_exec(a) -> int:
    cmd = list(a.cmd)
    if cmd and cmd[0] == '--':
        cmd = cmd[1:]
    if not cmd:
        print('palock exec: missing command after --', file=sys.stderr)
        return 2
    try:
        with acquire(
            a.cls,
            task=a.task,
            wait_s=a.wait,
            need_state=a.state,
            need_pmem=a.pmem,
            label=' '.join(cmd)[:80],
        ) as child_env:
            r = subprocess.run(cmd, env=child_env, close_fds=True)
            return r.returncode
    except TimeoutError as e:
        print(f'pa lock: {e}', file=sys.stderr)
        return 75
    except (ValueError, RuntimeError) as e:
        print(f'pa lock: {e}', file=sys.stderr)
        return 2


def cmd_lease(a) -> int:
    sub = a.sub
    if sub == 'status':
        leases = active_leases()
        if a.json:
            print(json.dumps(leases, indent=2))
            return 0
        if not leases:
            print('leases: none active')
            return 0
        now = time.time()
        for k, v in sorted(leases.items()):
            rem = int(max(0, v['expires_at'] - now))
            print(f"lease {k}: class={v['class']} by={v.get('actor', '?')} expires_in={rem}s")
        return 0

    if sub == 'acquire':
        ttl = min(MAX_TTL_S, max(10, int(a.ttl)))
        deadline = time.monotonic() + float(a.wait)
        task = a.task.strip()
        if not re.fullmatch(r'[A-Za-z0-9._-]+', task):
            print(f'invalid task id: {task!r}', file=sys.stderr)
            return 2
        while True:
            with broker_lock():
                leases = _prune_expired_leases(atomic_load_json(leases_path(), dict))
                blockers = [v for v in leases.values() if _lease_conflicts(v, a.cls, task) or
                            (v['task'] != task and _lease_conflicts({'task': task, 'class': a.cls}, v['class'], v['task']))]
                if not blockers:
                    now = time.time()
                    leases[task] = {
                        'task': task,
                        'class': a.cls,
                        'actor': os.environ.get('PA_ACTOR') or f'{task}/{a.agent or "agent"}',
                        'acquired_at': leases.get(task, {}).get('acquired_at', now),
                        'expires_at': now + ttl,
                        'ttl': ttl,
                    }
                    atomic_save_json(leases_path(), leases)
                    print(f"lease acquired: {task} class={a.cls} ttl={ttl}s (release with: pa lease release {task})")
                    return 0
            if time.monotonic() >= deadline:
                b = blockers[0]
                print(f"lease refused: conflicts with {b['task']} (class={b['class']})", file=sys.stderr)
                return 75
            time.sleep(0.25)

    if sub == 'renew':
        ttl = min(MAX_TTL_S, max(10, int(a.ttl)))
        with broker_lock():
            leases = _prune_expired_leases(atomic_load_json(leases_path(), dict))
            if a.task not in leases:
                print(f'no active lease for {a.task}', file=sys.stderr)
                return 1
            leases[a.task]['expires_at'] = time.time() + ttl
            leases[a.task]['ttl'] = ttl
            atomic_save_json(leases_path(), leases)
        print(f"lease renewed: {a.task} ttl={ttl}s")
        return 0

    if sub == 'release':
        with broker_lock():
            leases = _prune_expired_leases(atomic_load_json(leases_path(), dict))
            if a.all:
                n = len(leases)
                atomic_save_json(leases_path(), {})
                print(f'released {n} lease(s)')
                return 0
            t = a.task or infer_task()
            if not t:
                print('usage: pa lease release <TASK> | --all', file=sys.stderr)
                return 2
            existed = leases.pop(t, None)
            atomic_save_json(leases_path(), leases)
        print(f'released lease: {t}' if existed else f'no active lease for {t}')
        return 0

    return 2


def status_dict() -> dict:
    ldir = lock_dir()
    active_flocks = {}
    for name in ('want-train', 'want-perf', 'train', 'perf', 'screen', 'state', 'pmem-klog'):
        if is_locked_ex(name):
            active_flocks[name] = read_owner(name) or 'held EX'
    for fn in sorted(os.listdir(ldir)):
        if fn.startswith('daemon-') and fn.endswith('.lock'):
            nm = fn[:-5]
            if is_locked_ex(nm):
                active_flocks[nm] = read_owner(nm) or 'held EX'
    return {'flocks_ex': active_flocks, 'leases': active_leases()}


def cmd_status(a) -> int:
    st = status_dict()
    if a.json:
        print(json.dumps(st, indent=2))
        return 0
    if not st['flocks_ex'] and not st['leases']:
        print('phone locks: idle (shared Class 0/1/2 ready)')
        return 0
    for k, v in st['flocks_ex'].items():
        print(f'  flock {k:<14} {v}')
    now = time.time()
    for k, v in st['leases'].items():
        rem = int(max(0, v['expires_at'] - now))
        print(f"  lease {k:<14} class={v['class']} ({rem}s left, by {v.get('actor', '?')})")
    return 0


def cmd_is_locked(a) -> int:
    return 0 if is_locked_ex(a.name) else 1


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sp = ap.add_subparsers(dest='cmd', required=True)

    p = sp.add_parser('exec')
    p.add_argument('--class', dest='cls', default='shared')
    p.add_argument('--task', default='')
    p.add_argument('--wait', type=float, default=float(os.environ.get('PA_LOCK_WAIT', DEFAULT_WAIT_S)))
    p.add_argument('--state', action='store_true')
    p.add_argument('--pmem', action='store_true')
    p.add_argument('cmd', nargs=argparse.REMAINDER)
    p.set_defaults(f=cmd_exec)

    p = sp.add_parser('lease')
    lsp = p.add_subparsers(dest='sub', required=True)
    la = lsp.add_parser('acquire')
    la.add_argument('task')
    la.add_argument('--class', dest='cls', choices=['screen', 'perf', 'exclusive'], default='screen')
    la.add_argument('--ttl', type=int, default=DEFAULT_TTL_S)
    la.add_argument('--wait', type=float, default=DEFAULT_WAIT_S)
    la.add_argument('--agent', default='')
    lr = lsp.add_parser('renew')
    lr.add_argument('task')
    lr.add_argument('--ttl', type=int, default=DEFAULT_TTL_S)
    ld = lsp.add_parser('release')
    ld.add_argument('task', nargs='?', default='')
    ld.add_argument('--all', action='store_true')
    ls = lsp.add_parser('status')
    ls.add_argument('--json', action='store_true')
    p.set_defaults(f=cmd_lease)

    p = sp.add_parser('status')
    p.add_argument('--json', action='store_true')
    p.set_defaults(f=cmd_status)

    p = sp.add_parser('is-locked')
    p.add_argument('name')
    p.set_defaults(f=cmd_is_locked)

    a = ap.parse_args(argv)
    return a.f(a)


if __name__ == '__main__':
    sys.exit(main())
