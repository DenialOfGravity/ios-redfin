#!/usr/bin/env python3
"""phonelog: what was done to the phone, by whom, and which kernel is really running.

Every agent, session and the owner share three files in the workspace (PF):
  logs/journal.jsonl       one JSON line per action that changes the phone, and per observed boot (append only)
  state/booted.json        the current boot: the image asked for, the kern.uuid/boottime seen, verified or not
  state/phone-holder.json  the task + agent using the phone right now (`pa start` / `pa end`)
  state/flashed-boot.json  the image flashed to the boot slot as the fallback (`pa flashed NAME`)

`pa` calls this; agents use the pa commands (pa log / note / start / end / flashed), not this file directly.

  phonelog.py add ACTION [--args S] [--rc N] [--detail S]   journal one action
  phonelog.py log [N] [--task T] [--json]                   the newest N entries (default 20)
  phonelog.py start TASK [--agent NAME] [--force] | end | holder | touch
                                                            the holder's lease ends after PA_HOLD_LEASE_MIN (20) min
                                                            without pa activity: then anyone may pa start (journaled)
  phonelog.py approve ACTION NAME                           the owner, in a terminal: allow ACTION (flash-boot) for NAME
                                                            once, within 30 min. use-approval ACTION NAME consumes it
  phonelog.py note TEXT...                                  a manual action (by the owner when typed in a terminal)
  phonelog.py flashed [NAME] [--name] [--manifest FILE]    show / set the image flashed to the boot slot; with --manifest
                                                            also writes the manifest's [flashed] section (HK-04; commit it)
                                                            (the baseline
                                                            new images build on); --name: just the name
  phonelog.py boot-request IMAGE --rc N [--where W]         pa boot: what was asked, fastboot's exit code and, on a
                                                            failure, where the phone was (fastboot|ios|none)
  phonelog.py observe [--wait S] [--source S] [--uuid U --boottime HEX]
                                                            settle booted.json from the phone's kern.uuid + boottime
                                                            (read over ssh unless given); journals each new boot
  phonelog.py slot-check [--when S]                         (phone in fastboot) slot-unbootable on the current slot
                                                            -> fastboot --set-active=<slot>; journaled
  phonelog.py image                                         the image really running (klog PA, crash dumps, ctx)
  phonelog.py status [--uuid U --boottime HEX]              one line for pa snap

Actor: PA_ACTOR (e.g. TEL-11/claude), else PA_ACTOR_DEFAULT (the MCP server sets "mcp"), else "local".
"""
import argparse, fcntl, getpass, glob, gzip, json, os, re, socket, struct, subprocess, sys, time, uuid

T = os.path.dirname(os.path.realpath(__file__))
sys.path.insert(0, T)
import palock

import os as _os, sys as _sys; _sys.path.insert(0, _os.path.dirname(_os.path.realpath(__file__)))
from pf_env import get_pf, get_wifi_host
PF = get_pf()
JOURNAL = os.path.join(PF, 'logs', 'journal.jsonl')
BOOTED = os.path.join(PF, 'state', 'booted.json')
HOLDER = os.path.join(PF, 'state', 'phone-holder.json')
SESSIONS = os.path.join(PF, 'state', 'sessions.json')
OVERLAYS_DIR = os.path.join(PF, 'state', 'overlays')
FLASHED = os.path.join(PF, 'state', 'flashed-boot.json')
UUIDS = os.path.join(PF, 'state', 'kernel-uuids.json')
LAST_BOOT = os.path.join(PF, 'agent', 'last-boot.txt')    # read once to seed booted.json; no longer written
LEASE_S = int(os.environ.get('PA_HOLD_LEASE_MIN') or 20) * 60
APPROVALS = os.path.join(PF, 'state', 'approvals')
APPROVAL_S = 1800


# ------------------------------------------------------------------------------------------------ small helpers
def now():
    return time.time()


def iso(t=None):
    return time.strftime('%Y-%m-%dT%H:%M:%S', time.localtime(now() if t is None else t))


def hm(t):
    return time.strftime('%m-%d %H:%M', time.localtime(t)) if t else '?'


def ago(t):
    s = int(now() - t)
    return f'{s} s' if s < 120 else f'{s // 60} min' if s < 7200 else f'{s // 3600} h'


def load(path, default=None):
    try:
        with open(path) as f:
            return json.load(f)
    except (OSError, ValueError):
        return {} if default is None else default


def save(path, obj):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    tmp = f'{path}.tmp{os.getpid()}'
    with open(tmp, 'w') as f:
        json.dump(obj, f, indent=1)
    os.replace(tmp, path)


def actor():
    return os.environ.get('PA_ACTOR') or os.environ.get('PA_ACTOR_DEFAULT') or 'local'


def holder_str(h=None):
    h = load(HOLDER) if h is None else h
    if not h.get('task'):
        return ''
    return f"{h['task']}/{h.get('agent') or '?'}"


def journal(action, **kw):
    e = {'ts': iso(), 'by': kw.pop('by', None) or actor(), 'holder': holder_str() or None, 'action': action}
    e.update({k: v for k, v in kw.items() if v not in (None, '')})
    os.makedirs(os.path.dirname(JOURNAL), exist_ok=True)
    jlock = os.path.join(palock.lock_dir(), 'journal.lock')
    lfd = os.open(jlock, os.O_CREAT | os.O_RDWR, 0o666)
    try:
        fcntl.flock(lfd, fcntl.LOCK_EX)
        with open(JOURNAL, 'a') as f:
            f.write(json.dumps(e, separators=(',', ':')) + '\n')
    finally:
        try:
            fcntl.flock(lfd, fcntl.LOCK_UN)
        finally:
            os.close(lfd)
    return e


def entries():
    try:
        with open(JOURNAL) as f:
            for line in f:
                try:
                    yield json.loads(line)
                except ValueError:
                    pass
    except OSError:
        return


def fmt(e):
    who = e.get('by', '?') + (f" [holder {e['holder']}]" if e.get('holder') and e.get('holder') != e.get('by') else '')
    bits = [e.get('args', ''), f"rc {e['rc']}" if e.get('rc') not in (None, 0) else '', e.get('detail', '')]
    return f"{e.get('ts', '?')[5:16].replace('T', ' ')}  {e.get('action', '?'):<14} {who:<26} " + ' | '.join(b for b in bits if b)


# ------------------------------------------------------------------------------------------- kernel UUIDs
def macho_uuid(path):
    """LC_UUID of a Mach-O kernel (plain or .gz); None when unreadable."""
    for p, op in ((path, open), (path + '.gz', gzip.open)):
        if not os.path.exists(p):
            continue
        try:
            with op(p, 'rb') as f:
                magic, _, _, _, ncmds, sizeofcmds, _, _ = struct.unpack('<IiiIIIII', f.read(32))
                if magic != 0xfeedfacf:
                    return None
                cmds = f.read(sizeofcmds)
            off = 0
            for _ in range(ncmds):
                cmd, size = struct.unpack_from('<II', cmds, off)
                if cmd == 0x1b:  # LC_UUID
                    return str(uuid.UUID(bytes=cmds[off + 8:off + 24])).upper()
                off += size
        except (OSError, struct.error, EOFError):
            return None
    return None


def image_kernel(name):
    """builds/xnu/... kernel path named in IMAGE/README.txt, or None."""
    try:
        m = re.search(r'^kernel\s+(builds/\S+)', open(os.path.join(PF, name, 'README.txt'), errors='replace').read(), re.M)
        return m.group(1) if m else None
    except OSError:
        return None


def image_uuid(name, cache=None):
    rd = os.path.join(PF, name, 'README.txt')
    try:
        mt = os.path.getmtime(rd)
    except OSError:
        return None
    c = load(UUIDS) if cache is None else cache
    hit = c.get(name)
    if hit and hit[0] == mt:
        return hit[1]
    k = image_kernel(name)
    u = macho_uuid(os.path.join(PF, k)) if k else None
    c[name] = [mt, u]
    if cache is None:
        save(UUIDS, c)
    return u


def images_with_uuid(u):
    """Image folders whose kernel has uuid U (cached in state/kernel-uuids.json)."""
    c = load(UUIDS)
    out = []
    for rd in glob.glob(os.path.join(PF, '*', 'README.txt')):
        name = os.path.basename(os.path.dirname(rd))
        if image_uuid(name, c) == u:
            out.append(name)
    save(UUIDS, c)
    return sorted(out, key=lambda n: os.path.getmtime(os.path.join(PF, n, 'README.txt')), reverse=True)


# ------------------------------------------------------------------------------------------- phone access
def _tcp22_ready(hosts, timeout=1.0):
    for h in hosts:
        if not h:
            continue
        try:
            with socket.create_connection((h, 22), timeout=timeout):
                return h
        except OSError:
            continue
    return None


def phone_read(wait):
    """(kern.uuid, boottime epoch) over ssh, retrying for up to WAIT s; (None, None) when the phone doesn't answer.
    HK-05: fast 1s TCP-22 socket poll first so early pre-dropbear boots don't burn 30s SSH timeouts."""
    end = now() + wait
    cmd = '/var/local/bin/sctl kern.uuid; /var/local/bin/sctl kern.boottime'
    mock_cmd = os.environ.get('PA_PHONE_READ_CMD')
    link = os.environ.get('PA_LINK', 'auto')
    usb_host = os.environ.get('PHONE_HOST', '192.168.7.2')
    wifi_host = get_wifi_host()
    hosts = [usb_host] if link == 'usb' else [wifi_host] if link == 'wifi' else [usb_host, wifi_host]
    key = os.path.expanduser('~/.ssh/redfin-claude')
    while True:
        if mock_cmd:
            r = subprocess.run(['bash', '-c', mock_cmd], capture_output=True, text=True, timeout=10)
            u, bt = parse_sctl(r.stdout)
            if u and bt:
                return u, bt
        else:
            h = _tcp22_ready(hosts, timeout=1.0)
            if h:
                try:
                    r = subprocess.run(
                        ['ssh', '-i', key, '-o', 'StrictHostKeyChecking=no', '-o', 'UserKnownHostsFile=/dev/null',
                         '-o', 'ConnectTimeout=5', '-o', 'LogLevel=ERROR', '-o', 'BatchMode=yes', f'root@{h}', cmd],
                        capture_output=True, text=True, timeout=12,
                    )
                    u, bt = parse_sctl(r.stdout)
                    if u and bt:
                        return u, bt
                except subprocess.TimeoutExpired:
                    pass
        if now() >= end:
            return None, None
        time.sleep(1.0)


def parse_sctl(text):
    u = re.search(r'kern\.uuid:\s*([0-9A-Fa-f-]{36})', text or '')
    b = re.search(r'kern\.boottime:\s*([0-9a-fA-F]{16,})', text or '')
    return (u.group(1).upper() if u else None), (boottime(b.group(1)) if b else None)


def boottime(hexstr):
    """kern.boottime as sctl prints it (struct timeval, little endian hex) -> epoch seconds."""
    try:
        return struct.unpack('<q', bytes.fromhex(hexstr[:16]))[0]
    except (ValueError, struct.error):
        return None


def fastboot():
    fb = os.environ.get('FB')
    if fb:
        return fb
    for c in ('fastboot.exe', 'fastboot'):
        p = subprocess.run(['bash', '-c', f'command -v {c}'], capture_output=True, text=True).stdout.strip()
        if p:
            return p
    return None


def fb_var(fb, var):
    r = subprocess.run([fb, 'getvar', var], capture_output=True, text=True, timeout=15)
    m = re.search(re.escape(var) + r':\s*(\S+)', (r.stdout or '') + (r.stderr or ''))
    return m.group(1).strip().lower() if m else None


# ------------------------------------------------------------------------------------------- commands
def cmd_add(a):
    warn_not_holder()
    journal(a.action, args=a.args, rc=a.rc, detail=a.detail)
    touch_holder()


def cmd_log(a):
    es = list(entries())
    if a.task:
        es = [e for e in es if a.task in (e.get('holder') or '') or a.task in (e.get('by') or '')]
    es = es[-a.n:]
    if a.json:
        for e in es:
            print(json.dumps(e))
        return
    if not es:
        print(f'journal empty ({JOURNAL})')
    for e in es:
        print(fmt(e))


def idle_s(h):
    return now() - h.get('touched', h.get('since', 0))


def active_sessions():
    with palock.broker_lock():
        s = palock.atomic_load_json(SESSIONS, dict)
        clean = {k: v for k, v in s.items() if now() - v.get('touched', v.get('since', 0)) <= LEASE_S}
        if len(clean) != len(s):
            palock.atomic_save_json(SESSIONS, clean)
        return clean


def cmd_start(a):
    me = f'{a.task}/{a.agent}'
    leases = palock.active_leases()
    excl = [v for v in leases.values() if v.get('class') == 'exclusive' and v.get('task') != a.task]
    if excl and not a.force:
        b = excl[0]
        rem = int(max(1, b['expires_at'] - now()))
        print(f"phone exclusively leased by {b['task']} ({rem}s remaining). Wait, ask the owner, or --force with owner's OK.")
        sys.exit(1)
    if excl and a.force:
        with palock.broker_lock():
            cur = palock.atomic_load_json(palock.leases_path(), dict)
            for b in excl:
                cur.pop(b['task'], None)
            palock.atomic_save_json(palock.leases_path(), cur)

    with palock.broker_lock():
        sess = palock.atomic_load_json(SESSIONS, dict)
        prev_since = sess.get(a.task, {}).get('since', now())
        sess[a.task] = {'task': a.task, 'agent': a.agent, 'since': prev_since, 'touched': now(), 'exclusive': bool(a.exclusive)}
        palock.atomic_save_json(SESSIONS, sess)

    detail = None
    if a.exclusive:
        ttl = min(palock.MAX_TTL_S, max(30, int(a.ttl)))
        rc = palock.main(['lease', 'acquire', a.task, '--class', 'exclusive', '--ttl', str(ttl), '--wait', '5', '--agent', a.agent])
        if rc != 0:
            sys.exit(rc)
        save(HOLDER, {'task': a.task, 'agent': a.agent, 'since': prev_since, 'touched': now(), 'exclusive': True})
        detail = f'exclusive lease ({ttl}s)'
    else:
        # Non-blocking concurrent session registration (HK-05): clear any expired legacy holder
        h = load(HOLDER)
        if h.get('task') and idle_s(h) > LEASE_S:
            save(HOLDER, {})
        detail = 'concurrent session (resource-scoped locks active)'

    journal('start', by=me, detail=detail)
    others = [f"{v['task']}/{v.get('agent', '?')}" for k, v in active_sessions().items() if k != a.task]
    co = f" (co-active sessions: {', '.join(others)})" if others else ''
    print(f"session registered: {me} [{detail}]{co}. Set PA_ACTOR={me}; end with: pa end {a.task}")


def cmd_end(a):
    task = getattr(a, 'task', None) or palock.infer_task()
    with palock.broker_lock():
        sess = palock.atomic_load_json(SESSIONS, dict)
        if not task and len(sess) == 1:
            task = next(iter(sess))
        removed = sess.pop(task, None) if task else None
        palock.atomic_save_json(SESSIONS, sess)
    h = load(HOLDER)
    if not task and h.get('task'):
        task = h['task']
    if h.get('task') == task:
        save(HOLDER, {})
    if task:
        palock.main(['lease', 'release', task])
    if not removed and not h.get('task'):
        print('no active session to end')
        return
    who = f"{task}/{(removed or h).get('agent', '?')}"
    journal('end', by=who, detail=f"held {ago((removed or h).get('since', now()))}")
    print(f'ended session ({who})')


def touch_holder(only_if_actor=False):
    act = os.environ.get('PA_ACTOR', '')
    t = act.split('/', 1)[0] if '/' in act else palock.infer_task()
    if t:
        with palock.broker_lock():
            sess = palock.atomic_load_json(SESSIONS, dict)
            if t in sess:
                sess[t]['touched'] = now()
                palock.atomic_save_json(SESSIONS, sess)
    h = load(HOLDER)
    if h.get('task') and (not only_if_actor or act == holder_str(h)):
        h['touched'] = now()
        save(HOLDER, h)


def cmd_touch(a):
    touch_holder(only_if_actor=True)


def warn_not_holder():
    leases = palock.active_leases()
    me_task = palock.infer_task()
    for v in leases.values():
        if v.get('class') == 'exclusive' and v.get('task') != me_task:
            print(f"phonelog: note: exclusive lease held by {v['task']}, you are {actor()}", file=sys.stderr)


def cmd_holder(a):
    sess = active_sessions()
    st = palock.status_dict()
    if not sess and not st['leases'] and not st['flocks_ex']:
        print('phone: idle (no active sessions or exclusive locks; concurrent `pa` ready)')
        return
    if sess:
        parts = [f"{v['task']}/{v.get('agent', '?')} ({ago(v.get('touched', v['since']))} idle)" for v in sess.values()]
        print('sessions: ' + ', '.join(parts))
    for k, v in st['leases'].items():
        rem = int(max(0, v['expires_at'] - now()))
        print(f"lease: {k} class={v['class']} ({rem}s remaining)")
    for k, v in st['flocks_ex'].items():
        print(f'active lock: {k} -> {v}')


def cmd_note(a):
    by = os.environ.get('PA_ACTOR') or ('owner' if sys.stdin.isatty() else actor())
    journal('note', by=by, detail=' '.join(a.text))
    print('noted')


REPO = os.environ.get('REPO') or os.path.expanduser('~/ios-redfin')


def manifest_flashed(ref='main'):
    """(HK-04) the [flashed] section of state/redfin.toml at REF in the local repo ({} when none or unreadable)."""
    try:
        import tomllib
        data = subprocess.run(['git', '-C', REPO, 'show', f'{ref}:state/redfin.toml'], capture_output=True, timeout=20).stdout
        return tomllib.loads(data.decode()).get('flashed', {})
    except Exception:
        return {}


def image_kernel_info(name):
    """kernel_dir, branch, sha10 and cmdline file of image NAME, from its README.txt ('' where not found)."""
    try:
        rd = open(os.path.join(PF, name, 'README.txt'), errors='replace').read()
    except OSError:
        return '', '', '', ''
    k = re.search(r'^kernel\s+(builds/\S+?)/kernel', rd, re.M)
    r = re.search(r'^\s+ref\s+(\S+)', rd, re.M)
    sh = re.search(r'^build\s+source\s+([0-9a-f]{10})', rd, re.M)
    c = re.search(r'^cmdline\s+(\S+)', rd, re.M)
    return (k.group(1) if k else '', r.group(1) if r else '', sh.group(1) if sh else '',
            f'{name}/{c.group(1)}' if c else '')


def write_flashed_section(path, sec):
    """Replace (or add after [boot]) the [flashed] section of the manifest file PATH, comments elsewhere kept."""
    text = open(path).read()
    q = lambda v: '"' + str(v).replace('\\', '\\\\').replace('"', '\\"') + '"'
    block = ('[flashed]\n# The boot slot (what a power press or a reset boots): set with `pa flashed NAME --manifest FILE` after the\n'
             '# owner flashes an image; [boot] above is the baseline that should be running. state diff reports them apart.\n'
             + ''.join(f'{k} = {q(v)}\n' for k, v in sec.items()) + '\n')
    def section_end(start):
        """end of the section whose body starts at START: before the next header and the comments that introduce it"""
        nxt = re.search(r'^\[', text[start:], re.M)
        lines = text[start:start + nxt.start() if nxt else len(text)].split('\n')
        while lines and (lines[-1].strip() == '' or lines[-1].lstrip().startswith('#')):
            lines.pop()
        return start + len('\n'.join(lines)) + (1 if lines else 0)
    f = re.search(r'^\[flashed\]\n', text, re.M)
    if f:
        text = text[:f.start()] + block.rstrip('\n') + '\n' + text[section_end(f.end()):]
    else:
        bm = re.search(r'^\[boot\]\n', text, re.M)
        if not bm:
            sys.exit(f'{path}: no [boot] section to put [flashed] after')
        end = section_end(bm.end())
        text = text[:end] + '\n' + block.rstrip('\n') + '\n' + text[end:]
    open(path, 'w').write(text)


def cmd_flashed(a):
    if a.just_name:
        print(load(FLASHED).get('image') or manifest_flashed().get('image') or '')
        return
    if not a.name:
        f, mf = load(FLASHED), manifest_flashed()
        print(f"boot slot fallback: {f.get('image') or 'not recorded'}"
              + (f" (kern.uuid {f.get('uuid')}, set {hm(f.get('set'))})" if f.get('image') else ' (pa flashed NAME)'))
        if mf.get('image') and (mf.get('image') != f.get('image') or mf.get('kernel_uuid') != f.get('uuid')):
            print(f"  main's manifest [flashed] says {mf.get('image')} ({mf.get('kernel_uuid')}): they differ; record the real "
                  f"one with pa flashed NAME --manifest ~/wt/ID/state/redfin.toml and merge")
        elif not mf.get('image'):
            print("  main's manifest has no [flashed] section yet")
        return
    u = image_uuid(a.name)
    if not u:
        sys.exit(f'{a.name}: no README.txt with a readable kernel in {PF}/{a.name}')
    save(FLASHED, {'image': a.name, 'uuid': u, 'set': now()})
    journal('flashed-set', detail=f'boot slot fallback recorded as {a.name} ({u})')
    print(f'recorded: the boot slot holds {a.name} (kern.uuid {u})')
    if a.manifest:
        kd, br, sha, cl = image_kernel_info(a.name)
        write_flashed_section(a.manifest, {'image': a.name, 'kernel_dir': kd, 'kernel_branch': br, 'kernel_sha': sha,
                                           'kernel_uuid': u, 'cmdline_file': cl, 'flashed': time.strftime('%Y-%m-%d')})
        print(f'  [flashed] written to {a.manifest}: commit it on your task branch and merge it')
    else:
        print('  also record it in git: pa flashed NAME --manifest ~/wt/ID/state/redfin.toml (the [flashed] section), then merge')


def seed():
    """booted.json, seeded once from the retired agent/last-boot.txt."""
    b = load(BOOTED)
    if not b:
        try:
            img = open(LAST_BOOT).read().strip()
        except OSError:
            img = ''
        if img:
            b = {'requested': img, 'requested_at': os.path.getmtime(LAST_BOOT), 'fb_rc': 0, 'state': 'requested',
                 'seeded_from': 'agent/last-boot.txt'}
    return b


def image_train_manifest(name):
    """Load TRAIN-MANIFEST.json from PF/<name>/ or its kernel build folder when present."""
    if not name:
        return None
    cand = [os.path.join(PF, name, 'TRAIN-MANIFEST.json')]
    k = image_kernel(name)
    if k:
        cand.append(os.path.join(PF, os.path.dirname(k), 'TRAIN-MANIFEST.json'))
    for p in cand:
        if os.path.isfile(p):
            try:
                return json.load(open(p))
            except (OSError, ValueError):
                pass
    return None


def image_klog_pa(name):
    k = image_kernel(name) if name else None
    if not k:
        return None
    p = os.path.join(PF, os.path.dirname(k), 'KLOG_PA.txt')
    try:
        m = re.search(r'0x[0-9a-fA-F]+', open(p).read())
        return m.group(0) if m else None
    except OSError:
        return None


def _apply_train_fields(b, img):
    tm = image_train_manifest(img)
    kpa = image_klog_pa(img)
    if kpa:
        b['klog_pa'] = kpa
    if tm:
        b['train_id'] = tm.get('train_id') or img
        b['base_main_sha'] = tm.get('base_main_sha', '')
        b['constituents'] = tm.get('constituents', [])
    else:
        b.pop('train_id', None)
        b.pop('constituents', None)


BOOT_FAIL_WHERE = {
    'fastboot': 'fastboot boot FAILED: phone still in fastboot (a power press now boots the flashed fallback, not this image)',
    'ios': 'fastboot boot FAILED: the phone was running iOS, not in fastboot (pa to-fastboot first); its boot is unchanged',
    'none': 'fastboot boot FAILED: no answer from fastboot or iOS (unplugged, off or still resetting)',
}


def cmd_boot_request(a):
    if a.rc != 0 and a.where == 'ios':
        # HK-08: nothing was booted and the running boot is as it was: journal the attempt, keep booted.json.
        journal('boot', args=a.image, rc=a.rc, detail=BOOT_FAIL_WHERE['ios'])
        touch_holder()
        return
    b = seed()
    b.update({'requested': a.image, 'requested_at': now(), 'fb_rc': a.rc, 'requested_by': actor(),
              'expected_uuid': image_uuid(a.image), 'state': 'requested' if a.rc == 0 else 'fastboot-failed'})
    _apply_train_fields(b, a.image)
    save(BOOTED, b)
    journal('boot', args=a.image, rc=a.rc,
            detail=f'{a.via} sent; verifying' if a.rc == 0 else BOOT_FAIL_WHERE.get(a.where, BOOT_FAIL_WHERE['fastboot']))
    touch_holder()


def settle(u, bt, source):
    """Compare what the phone runs with what was asked; update booted.json; journal a new boot. -> booted dict."""
    b = seed()
    new_boot = bt and abs((b.get('boottime') or 0) - bt) > 5
    if not new_boot and b.get('uuid') == u:
        return b, False
    req, rq_at = b.get('requested'), b.get('requested_at') or 0
    exp = image_uuid(req) if req else None
    # the request belongs to this boot when it came before it (fastboot boot + kernel start: < 10 min)
    asked = bool(req and b.get('fb_rc') == 0 and bt and rq_at - 30 <= bt <= rq_at + 600)
    flashed = load(FLASHED)
    if asked and exp == u:
        state, image, msg = 'verified', req, f'{req} verified (kern.uuid {u[:8]})'
    else:
        names = images_with_uuid(u)
        image = names[0] if names else None
        if flashed.get('uuid') == u:
            image = flashed.get('image')
        what = (f"the flashed fallback {image}" if flashed.get('uuid') == u else
                f"{image}'s kernel" if image else f'an unknown kernel (uuid {u[:8]})')
        if b.get('state') == 'requested' and b.get('fb_rc') == 0 and bt and bt < rq_at - 30:
            state, msg = 'mismatch', (f'NOT REBOOTED: {req} was sent {ago(rq_at)} ago, but the phone still runs '
                                      f'its boot from {hm(bt)} ({what})')
        elif asked:
            state, msg = 'mismatch', f'MISMATCH: asked for {req}, the phone runs {what}'
        elif req and b.get('fb_rc') not in (0, None) and bt and bt >= rq_at:
            state, msg = 'mismatch', f'MISMATCH: fastboot boot of {req} failed, then the phone booted {what}'
        else:
            state, msg = 'unexpected', f'UNEXPECTED BOOT (no pa boot before it): the phone runs {what}'
        if image == req and exp == u:   # same image, booted again without pa (reset, manual): still that kernel
            state, msg = 'verified-rebooted', f'{req} again, but it rebooted without pa boot (reset or manual boot)'
    b.update({'uuid': u, 'boottime': bt, 'image': image, 'state': state, 'observed_at': now(), 'observed_by': source})
    _apply_train_fields(b, image)
    if state == 'mismatch':
        b['slot_check'] = 'pending'
    save(BOOTED, b)
    if new_boot:
        journal('boot-seen', args=image or '?', detail=f'{msg}; up since {hm(bt)}', by=f'{actor()} ({source})')
    return b, new_boot


def cmd_observe(a):
    if a.uuid:
        u, bt = a.uuid.upper(), boottime(a.boottime) if a.boottime else None
    else:
        u, bt = phone_read(a.wait)
    if not u:
        print('phonelog: the phone did not answer; nothing settled')
        sys.exit(2)
    b, new = settle(u, bt, a.source)
    if not a.quiet or new or b['state'] not in ('verified',):
        print(status_line(b, live_uuid=u))


def cmd_slot_check(a):
    fb = fastboot()
    if not fb:
        print('slot-check: no fastboot binary')
        return
    try:
        slot = fb_var(fb, 'current-slot') or 'a'
        unb = fb_var(fb, f'slot-unbootable:{slot}')
        retry = fb_var(fb, f'slot-retry-count:{slot}')
    except subprocess.TimeoutExpired:
        print('slot-check: fastboot did not answer (phone not in fastboot?)')
        return
    b = load(BOOTED)
    # HK-05 hardware fix: ABL decrements slot-retry-count during `fastboot boot` too; when retry==1 before boot,
    # ABL hits 0 and drops right back to fastboot! Proactively reset `--set-active` when retry <= 2 or unbootable.
    low_retry = retry is not None and retry.isdigit() and int(retry) <= 2
    if unb == 'yes' or low_retry:
        r = subprocess.run([fb, f'--set-active={slot}'], capture_output=True, text=True, timeout=30)
        ok = r.returncode == 0
        why = f'marked unbootable (retry {retry})' if unb == 'yes' else f'low retry count ({retry} <= 2)'
        journal('slot-reset', args=slot, rc=r.returncode,
                detail=f'{a.when}: slot {slot} had {why}; fastboot --set-active={slot} '
                       + ('done' if ok else 'FAILED: ' + (r.stderr or r.stdout).strip()[:160]))
        print(f'slot {slot} had {why} -> --set-active={slot}: {"ok" if ok else "FAILED"}')
    elif unb is None:
        print(f'slot-check: no slot-unbootable answer for slot {slot} (fastboot not reachable?)')
        return
    elif a.verbose:
        print(f'slot {slot} bootable (retry count {retry})')
    if b.get('slot_check') == 'pending':
        b['slot_check'] = f'done {iso()} ({unb})'
        save(BOOTED, b)


def cmd_approve(a):
    if not sys.stdin.isatty():
        sys.exit('pa approve: only the owner, typing in a terminal, can approve (no terminal here)')
    ans = input(f'Allow {a.action} {a.name} once within the next {APPROVAL_S // 60} min? Type the name to confirm: ').strip()
    if ans != a.name:
        sys.exit('not approved')
    save(os.path.join(APPROVALS, f'{a.action}-{a.name}.json'), {'action': a.action, 'name': a.name, 'at': now()})
    journal('approve', by='owner', args=f'{a.action} {a.name}', detail=f'valid {APPROVAL_S // 60} min, once')
    print(f'approved: {a.action} {a.name} (once, {APPROVAL_S // 60} min)')


def cmd_use_approval(a):
    f = os.path.join(APPROVALS, f'{a.action}-{a.name}.json')
    ap_ = load(f)
    if not ap_ or ap_.get('used') or now() - ap_.get('at', 0) > APPROVAL_S:
        print(f'{a.action} {a.name} needs the owner\'s approval: the owner runs  pa approve {a.action} {a.name}  in a terminal '
              f'(valid {APPROVAL_S // 60} min, once). Ask them; never work around it.')
        sys.exit(1)
    ap_['used'] = now()
    ap_['used_by'] = actor()
    save(f, ap_)


def running_image():
    b = seed()
    if b.get('state') in ('verified', 'verified-rebooted', 'mismatch', 'unexpected'):
        return b.get('image')           # what was seen running (None when the kernel is unknown)
    return b.get('requested')           # asked for, not seen yet


def cmd_image(a):
    print(running_image() or '')


def _active_overlay_names():
    try:
        out = []
        for fn in sorted(os.listdir(OVERLAYS_DIR)):
            if fn.endswith('.json') and not fn.startswith('_'):
                d = load(os.path.join(OVERLAYS_DIR, fn))
                if d.get('task') and not d.get('suspended'):
                    out.append(d['task'])
        return out
    except OSError:
        return []


def status_line(b=None, live_uuid=None):
    b = seed() if b is None else b
    st = b.get('state', 'unknown')
    img = b.get('image') or b.get('requested') or '?'
    cons = b.get('constituents') or []
    train_s = (' [' + '+'.join(f"{c['task']}@{c.get('sha', '')[:8]}" for c in cons) + ']') if cons else ''
    if live_uuid and b.get('uuid') and live_uuid != b.get('uuid'):
        boot = f'booted: kernel changed since the last check (uuid {live_uuid[:8]}): run pa snap again'
    elif st == 'verified':
        boot = f"booted: {img}{train_s} (verified, up since {hm(b.get('boottime'))})"
    elif st == 'verified-rebooted':
        boot = f"booted: {img}{train_s} (verified; rebooted without pa at {hm(b.get('boottime'))})"
    elif st == 'requested':
        boot = f"booted: {img}{train_s} asked {ago(b.get('requested_at', now()))} ago, NOT VERIFIED yet"
    elif st == 'fastboot-failed':
        boot = f"booted: fastboot boot of {b.get('requested')} FAILED {ago(b.get('requested_at', now()))} ago"
    elif st in ('mismatch', 'unexpected'):
        boot = (f"booted: {st.upper()}: running {b.get('image') or 'unknown kernel ' + (b.get('uuid') or '?')[:8]}"
                f" (asked: {b.get('requested') or '-'})")
    else:
        boot = 'booted: unknown (no boot recorded)'
    ovls = _active_overlay_names()
    ovl_s = f" | overlays: {','.join(ovls)}" if ovls else ''
    sess = active_sessions()
    leases = palock.active_leases()
    if leases:
        ls = ', '.join(f"{k}:{v['class']}" for k, v in leases.items())
        hold = f'leases: {ls}'
    elif sess:
        hold = 'sessions: ' + ', '.join(f"{v['task']}/{v.get('agent', '?')}" for v in sess.values())
    else:
        hold = 'sessions: none'
    return f'{boot}{ovl_s} | {hold}'


def cmd_status(a):
    if a.uuid:
        b, _ = settle(a.uuid.upper(), boottime(a.boottime) if a.boottime else None, 'snap')
        print(status_line(b, live_uuid=a.uuid.upper()))
    else:
        print(status_line())


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sp = ap.add_subparsers(dest='cmd', required=True)
    p = sp.add_parser('add'); p.add_argument('action'); p.add_argument('--args', default=''); p.add_argument('--rc', type=int)
    p.add_argument('--detail', default=''); p.set_defaults(f=cmd_add)
    p = sp.add_parser('log'); p.add_argument('n', nargs='?', type=int, default=20); p.add_argument('--task')
    p.add_argument('--json', action='store_true'); p.set_defaults(f=cmd_log)
    p = sp.add_parser('start'); p.add_argument('task'); p.add_argument('--agent', default=os.environ.get('PA_AGENT') or getpass.getuser())
    p.add_argument('--exclusive', action='store_true'); p.add_argument('--ttl', type=int, default=600)
    p.add_argument('--force', action='store_true'); p.set_defaults(f=cmd_start)
    p = sp.add_parser('end'); p.add_argument('task', nargs='?', default=''); p.set_defaults(f=cmd_end)
    p = sp.add_parser('holder'); p.set_defaults(f=cmd_holder)
    p = sp.add_parser('touch'); p.set_defaults(f=cmd_touch)
    p = sp.add_parser('approve'); p.add_argument('action', choices=['flash-boot']); p.add_argument('name')
    p.set_defaults(f=cmd_approve)
    p = sp.add_parser('use-approval'); p.add_argument('action'); p.add_argument('name'); p.set_defaults(f=cmd_use_approval)
    p = sp.add_parser('note'); p.add_argument('text', nargs='+'); p.set_defaults(f=cmd_note)
    p = sp.add_parser('flashed'); p.add_argument('name', nargs='?'); p.add_argument('--name', dest='just_name', action='store_true')
    p.add_argument('--manifest', help='(HK-04) also write the [flashed] section of this manifest file')
    p.set_defaults(f=cmd_flashed)
    p = sp.add_parser('boot-request'); p.add_argument('image'); p.add_argument('--rc', type=int, required=True)
    p.add_argument('--via', default='fastboot boot')
    p.add_argument('--where', choices=('sent', 'fastboot', 'ios', 'none'), default='fastboot',
                   help='on a failure: where the phone was (pa boot checks fastboot, then iOS)')
    p.set_defaults(f=cmd_boot_request)
    p = sp.add_parser('observe'); p.add_argument('--wait', type=int, default=0); p.add_argument('--source', default='check')
    p.add_argument('--uuid'); p.add_argument('--boottime'); p.add_argument('--quiet', action='store_true')
    p.set_defaults(f=cmd_observe)
    p = sp.add_parser('slot-check'); p.add_argument('--when', default='check'); p.add_argument('--verbose', action='store_true')
    p.set_defaults(f=cmd_slot_check)
    p = sp.add_parser('image'); p.set_defaults(f=cmd_image)
    p = sp.add_parser('status'); p.add_argument('--uuid'); p.add_argument('--boottime'); p.set_defaults(f=cmd_status)
    a = ap.parse_args()
    a.f(a)


if __name__ == '__main__':
    main()
