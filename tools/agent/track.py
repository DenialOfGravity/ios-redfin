#!/usr/bin/env python3
"""track: task checkpoints and learnings, committed straight to main so every session sees them at once.

Both are small append-only edits to files on main in the main checkout (~/ios-redfin, always on main), one writer at
a time (flock), each its own commit touching only that file. Code changes stay on task branches.

  track.py tasks [--all]                         every task: state, owner, last activity, uncommitted files, STALE
  track.py newtask ID TITLE...                   a new tasks/ID.md from the template (state todo), committed to main
  track.py index                                 rewrite tasks/INDEX.md from the task files (done on every state change)
  track.py checkpoint ID TEXT... [--state S]     a dated line in tasks/ID.md's result log (+ State: todo|doing|
                                                 blocked|paused|done); run it at each milestone, not only at the end
  track.py resume ID                             what a session needs to pick ID up: last checkpoints, worktree status,
                                                 the task's journal lines (pa start ID --resume calls this)
  track.py learn TOPIC TEXT... --evidence E [--status observed|inferred|guess]
  track.py learn TOPIC --confirm N | --contradict N WHY...
  track.py learnings [TOPIC] [--grep RE]         topics with counts, or one topic newest first, flagged by age/kernel

Learnings are hints from working sessions, not verified documentation (docs/learnings/README.md).
"""
import argparse, fcntl, glob, json, os, re, subprocess, sys, time

REPO = os.path.expanduser(os.environ.get('REPO_MAIN', '~/ios-redfin'))
PF = os.environ.get('PF') or os.environ.get('P') or '/mnt/d/ClaudeProjects/iOS_Pixel5'
T = os.path.dirname(os.path.realpath(__file__))
WT = os.path.expanduser('~/wt')
LDIR = os.path.join(REPO, 'docs', 'learnings')
STALE_S = 2 * 3600
STATES = ('todo', 'doing', 'blocked', 'paused', 'done')


def git(*a, check=True):
    return subprocess.run(['git', '-C', REPO, *a], capture_output=True, text=True, check=check).stdout.strip()


def actor():
    return os.environ.get('PA_ACTOR') or os.environ.get('PA_ACTOR_DEFAULT') or 'local'


def stamp(t=None):
    return time.strftime('%Y-%m-%d %H:%M', time.localtime(t or time.time()))


def ago(t):
    s = int(time.time() - t)
    return f'{s // 60} min' if s < 7200 else f'{s // 3600} h' if s < 172800 else f'{s // 86400} d'


def running():
    sys.path.insert(0, T)
    import phonelog
    b = phonelog.seed()
    img, u = phonelog.running_image() or '?', (b.get('uuid') or '')[:8]
    return f'{img} ({u})' if u else img


def commit_to_main(path, message, write, also=()):
    """Run write() on PATH in the main checkout and commit only that file (+ ALSO), under a lock."""
    with open('/tmp/pa-main-commit.lock', 'a') as lk:
        fcntl.flock(lk, fcntl.LOCK_EX)
        br = git('branch', '--show-current')
        if br != 'main':
            sys.exit(f'track: {REPO} is on {br!r}, not main: put it back on main first (it must stay there)')
        write()
        rel = [os.path.relpath(x, REPO) for x in (path, *also)]
        git('add', '--', *rel)
        r = subprocess.run(['git', '-C', REPO, 'commit', '-q', '-m', message, '--', *rel], capture_output=True, text=True)
        if r.returncode != 0 and 'nothing to commit' not in r.stdout + r.stderr:
            sys.exit(f'track: commit failed: {(r.stderr or r.stdout).strip()[:300]}')


# ------------------------------------------------------------------------------------------- tasks
def task_file(tid):
    p = os.path.join(REPO, 'tasks', f'{tid}.md')
    if not os.path.isfile(p):
        sys.exit(f'track: no tasks/{tid}.md on main')
    return p


def header(text, key):
    m = re.search(rf'^\|\s*{re.escape(key)}\s*\|\s*(.*?)\s*\|\s*$', text, re.M)
    return m.group(1) if m else ''


def task_activity(tid, text):
    """-> (last activity epoch, what, uncommitted file count or None)"""
    acts = []
    log = re.findall(r'^- (\d{4}-\d\d-\d\d \d\d:\d\d) ', text, re.M)
    if log:
        acts.append((time.mktime(time.strptime(log[-1], '%Y-%m-%d %H:%M')), 'checkpoint'))
    br = f'task/{tid}'
    ct = subprocess.run(['git', '-C', REPO, 'log', '-1', '--format=%ct', br], capture_output=True, text=True).stdout.strip()
    if ct:
        acts.append((int(ct), f'commit on {br}'))
    try:
        for line in open(os.path.join(PF, 'logs', 'journal.jsonl')):
            if tid in line:
                e = json.loads(line)
                acts.append((time.mktime(time.strptime(e['ts'], '%Y-%m-%dT%H:%M:%S')), f"pa {e.get('action')}"))
    except (OSError, ValueError, KeyError):
        pass
    dirty, wt = None, os.path.join(WT, tid)
    if os.path.isdir(wt):
        st = subprocess.run(['git', '-C', wt, 'status', '--porcelain'], capture_output=True, text=True).stdout.splitlines()
        dirty = len(st)
        for line in st:
            try:
                acts.append((os.path.getmtime(os.path.join(wt, line[3:].strip())), 'uncommitted edit'))
            except OSError:
                pass
    return (max(acts) if acts else (0, '')), dirty


def cmd_tasks(a):
    rows = []
    for p in sorted(glob.glob(os.path.join(REPO, 'tasks', '*.md'))):
        tid = os.path.basename(p)[:-3]
        if tid in ('README', 'INDEX'):
            continue
        text = open(p, errors='replace').read()
        state, owner = header(text, 'State') or '?', header(text, 'Owner') or '?'
        if state == 'done' and not a.all:
            continue
        (t, what), dirty = task_activity(tid, text)
        stale = state == 'doing' and t and time.time() - t > STALE_S
        title = text.splitlines()[0].lstrip('# ').split(':', 1)[-1].strip()[:46]
        rows.append(f"{tid:<9} {('STALE ' if stale else '') + state:<13} {owner[:22]:<22} "
                    f"{(ago(t) + ' ago (' + what + ')') if t else 'no activity':<34} "
                    f"{'' if dirty is None else str(dirty) + ' uncommitted':<14} {title}")
    print(f"{'task':<9} {'state':<13} {'owner':<22} {'last activity':<34} {'worktree':<14} title")
    print('\n'.join(rows) or '(no open tasks)')
    if any(' STALE ' in f' {r} ' for r in rows):
        print('STALE = doing, but quiet for 2 h (its session probably died). Leave it alone unless the owner assigns it to '
              'you; then: pa start ID --resume')


def cmd_checkpoint(a):
    p = task_file(a.id)
    line = f"- {stamp()} {actor()} [{running()}]: {' '.join(a.text)}\n"

    def write():
        s = open(p).read()
        if a.state:
            s = re.sub(r'^(\|\s*State\s*\|\s*).*?(\s*\|\s*)$', rf'\g<1>{a.state}\g<2>', s, count=1, flags=re.M)
            if a.state == 'doing':
                s = re.sub(r'^(\|\s*Owner\s*\|\s*).*?(\s*\|\s*)$', rf'\g<1>{actor()}\g<2>', s, count=1, flags=re.M)
        if '## Result log' not in s:
            s = s.rstrip('\n') + '\n\n## Result log\n\n'
        open(p, 'w').write(s.rstrip('\n') + '\n' + line)
        if a.state:
            write_index()

    commit_to_main(p, f'{a.id}: checkpoint{" (" + a.state + ")" if a.state else ""}: {" ".join(a.text)[:60]}', write,
                   also=(INDEX,) if a.state else ())
    print(f'checkpoint in tasks/{a.id}.md (committed to main){"; state " + a.state if a.state else ""}')


INDEX = os.path.join(REPO, 'tasks', 'INDEX.md')
ORDER = {'doing': 0, 'blocked': 1, 'paused': 2, 'todo': 3, 'done': 4}


def write_index():
    """tasks/INDEX.md: one table row per task, grouped by state. No times in it, so it only changes when a task does."""
    rows = []
    for p in sorted(glob.glob(os.path.join(REPO, 'tasks', '*.md'))):
        tid = os.path.basename(p)[:-3]
        if tid in ('README', 'INDEX'):
            continue
        t = open(p, errors='replace').read()
        title = t.splitlines()[0].lstrip('# ').split(':', 1)[-1].strip()
        pr = header(t, 'Priority')
        rows.append((ORDER.get(header(t, 'State'), 9), pr.split(' of ')[0] if pr.startswith('tier') else 'tier ?', tid,
                     f"| [{tid}]({tid}.md) | {title} | {header(t, 'Owner')} | {pr.split(' (')[0] or '-'} | "
                     f"{header(t, 'Value / complexity') or '-'} | {header(t, 'Phone use') or '-'} | "
                     f"{header(t, 'Owner needed') or '-'} | {header(t, 'Depends on') or '-'} |", header(t, 'State')))
    out = ['# Task index', '',
           'Generated from the task files by `pa tasks` tooling (track.py index) on every state change: do not edit it.',
           'The task file is the truth. Live view with activity and STALE flags: `pa tasks` (`--all` for done ones).', '']
    for st in ORDER:
        rs = sorted(r for r in rows if r[4] == st)
        if not rs:
            continue
        out += [f'## {st} ({len(rs)})', '', '| Task | Title | Owner | Priority | Value / complexity | Phone | Owner needed | Depends on |',
                '|---|---|---|---|---|---|---|---|'] + [r[3] for r in rs] + ['']
    open(INDEX, 'w').write('\n'.join(out))


def cmd_index(a):
    commit_to_main(INDEX, 'tasks: regenerate INDEX.md', write_index)
    print('tasks/INDEX.md rewritten (committed to main if it changed)')


TEMPLATE = '''# {id}: {title}

| | |
|---|---|
| State | todo |
| Owner | unassigned |
| Branch | `task/{id}` (worktree `~/wt/{id}`) |
| Priority | - |
| Value / complexity | ?/5 / ?/5 |
| Phone use | none / light / heavy |
| Owner needed | no |
| Depends on | nothing |
| Related | - |
| Kernel changes | commits on `task/{id}` in `xnu/src` |

## Problem

(what is wrong or missing, with the evidence)

## Goal

## Steps

1. 

## Done when

## Stop and report if

## Result log

'''


def cmd_newtask(a):
    if not re.fullmatch(r'[A-Z]{2,4}-\d{2}[a-z]?', a.id):
        sys.exit('track: ID = area + number, e.g. TEL-12, PWR-07, SYS-07 (see tasks/INDEX.md for the next free one)')
    p = os.path.join(REPO, 'tasks', f'{a.id}.md')
    if os.path.exists(p):
        sys.exit(f'track: tasks/{a.id}.md exists')

    def write():
        open(p, 'w').write(TEMPLATE.format(id=a.id, title=' '.join(a.title)))
        write_index()

    commit_to_main(p, f'{a.id}: new task: {" ".join(a.title)[:60]}', write, also=(INDEX,))
    print(f'tasks/{a.id}.md created (committed to main): fill in the brief, then pa checkpoint {a.id} ... --state doing')


def cmd_resume(a):
    p = task_file(a.id)
    text = open(p, errors='replace').read()
    print(f"{text.splitlines()[0]}\nstate {header(text, 'State')}, owner {header(text, 'Owner')}, branch {header(text, 'Branch')}")
    log = re.findall(r'^- \d{4}-.*$', text, re.M)
    print('last checkpoints:' if log else 'no checkpoints yet: read the brief above the result log')
    for l in log[-6:]:
        print('  ' + l[2:][:200])
    wt = os.path.join(WT, a.id)
    if os.path.isdir(wt):
        print(f'worktree {wt}: ' + subprocess.run(['git', '-C', wt, 'log', '-1', '--format=%h %cr: %s'], capture_output=True, text=True).stdout.strip())
        st = subprocess.run(['git', '-C', wt, 'status', '--short'], capture_output=True, text=True).stdout.splitlines()
        print(f'  {len(st)} uncommitted: ' + ', '.join(s[3:] for s in st[:12]) if st else '  clean')
    else:
        print(f'no worktree yet: git -C {REPO} worktree add {wt} -b task/{a.id} main')
    try:
        js = [json.loads(l) for l in open(os.path.join(PF, 'logs', 'journal.jsonl')) if a.id in l]
        if js:
            print('phone actions for this task (pa log --task):')
            for e in js[-6:]:
                print(f"  {e['ts'][5:16]} {e.get('action')} {e.get('args', '')} {e.get('detail', '')}"[:200])
    except (OSError, ValueError):
        pass
    print('Check pa snap for temp overrides and the boot it left. Continue, then pa checkpoint as you go.')


# ------------------------------------------------------------------------------------------- learnings
LHEAD = ('# Learnings: {topic}\n\nHints from working sessions, not verified documentation: each entry says what was seen, on '
         'which image, how (evidence) and how sure. Check before relying on one; add `confirmed` or `CONTRADICTED` under it '
         '(`pa learn {topic} --confirm N` / `--contradict N WHY`) instead of editing it.\n')


def topic_file(topic):
    if not re.fullmatch(r'[a-z0-9][a-z0-9-]{1,40}', topic):
        sys.exit('track: topic = lowercase words joined by -, e.g. cellular, boot, toybox, metal, bluetooth')
    return os.path.join(LDIR, f'{topic}.md')


def entries(text):
    """[(n, header line, body lines)]"""
    out, cur = [], None
    for line in text.splitlines():
        m = re.match(r'^### L(\d+) ', line)
        if m:
            cur = [int(m.group(1)), line, []]
            out.append(cur)
        elif cur is not None:
            cur[2].append(line)
    return out


def cmd_learn(a):
    p = topic_file(a.topic)
    os.makedirs(LDIR, exist_ok=True)
    who, img = actor(), running()

    def write():
        s = open(p).read() if os.path.exists(p) else LHEAD.format(topic=a.topic)
        es = entries(s)
        if a.confirm or a.contradict:
            n = a.confirm or a.contradict
            if not any(e[0] == n for e in es):
                sys.exit(f'track: no L{n} in {a.topic}')
            note = (f'- confirmed {stamp()} by {who} on {img}' if a.confirm else
                    f'- CONTRADICTED {stamp()} by {who} on {img}: {" ".join(a.text)}')
            # insert the note at the end of entry n
            lines, out, inside = s.splitlines(), [], False
            for i, line in enumerate(lines):
                if re.match(r'^### L(\d+) ', line):
                    if inside:
                        while out and not out[-1].strip():
                            out.pop()
                        out += [note, '']
                    inside = line.startswith(f'### L{n} ')
                out.append(line)
            if inside:
                while out and not out[-1].strip():
                    out.pop()
                out.append(note)
            s = '\n'.join(out) + '\n'
        else:
            if not a.text or not a.evidence:
                sys.exit('track: pa learn TOPIC "what you found" --evidence "the command or log that shows it"')
            n = max([e[0] for e in es] or [0]) + 1
            s = (s.rstrip('\n') + f'\n\n### L{n} · {stamp()} · {who} · {img} · {a.status}\n{" ".join(a.text)}\n'
                 f'Evidence: {a.evidence}\n')
        open(p, 'w').write(s)

    what = 'confirm' if a.confirm else 'contradict' if a.contradict else 'add'
    commit_to_main(p, f'learnings/{a.topic}: {what}{": " + " ".join(a.text)[:60] if a.text else ""}', write)
    print(f'docs/learnings/{a.topic}.md updated (committed to main)')


def cmd_learnings(a):
    if not a.topic:
        fs = sorted(glob.glob(os.path.join(LDIR, '*.md')))
        fs = [f for f in fs if not f.endswith('README.md')]
        if a.grep:
            for f in fs:
                for n, h, body in entries(open(f).read()):
                    if re.search(a.grep, h + '\n' + '\n'.join(body), re.I):
                        print(f'{os.path.basename(f)[:-3]} L{n}: ' + (body[0] if body else '')[:150])
            return
        for f in fs:
            es = entries(open(f).read())
            print(f'{os.path.basename(f)[:-3]:<16} {len(es)} entries')
        print('(none yet)' if not fs else 'pa learnings TOPIC | --grep RE.  Hints, not facts: check before relying on one.')
        return
    p = topic_file(a.topic)
    if not os.path.exists(p):
        print(f'no learnings on {a.topic} yet')
        return
    img_now = running().split(' ')[0]
    print(f'{a.topic}: hints from earlier sessions, newest first. Not authoritative: check the evidence.')
    for n, h, body in reversed(entries(open(p).read())):
        flags = []
        if any(l.startswith('- CONTRADICTED') for l in body):
            flags.append('CONTRADICTED')
        c = sum(l.startswith('- confirmed') for l in body)
        if c:
            flags.append(f'confirmed x{c}')
        seen = h.split(' · ')[3] if h.count(' · ') >= 4 else ''
        if seen and not seen.startswith(img_now):
            flags.append(f'seen on {seen.split(" ")[0]}, now {img_now}')
        print(f"L{n} {h.split(' ', 2)[2]}{'  [' + '; '.join(flags) + ']' if flags else ''}")
        for l in body:
            if l.strip():
                print('   ' + l[:220])


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sp = ap.add_subparsers(dest='cmd', required=True)
    p = sp.add_parser('tasks'); p.add_argument('--all', action='store_true'); p.set_defaults(f=cmd_tasks)
    p = sp.add_parser('checkpoint'); p.add_argument('id'); p.add_argument('text', nargs='+')
    p.add_argument('--state', choices=STATES); p.set_defaults(f=cmd_checkpoint)
    p = sp.add_parser('resume'); p.add_argument('id'); p.set_defaults(f=cmd_resume)
    p = sp.add_parser('newtask'); p.add_argument('id'); p.add_argument('title', nargs='+'); p.set_defaults(f=cmd_newtask)
    p = sp.add_parser('index'); p.set_defaults(f=cmd_index)
    p = sp.add_parser('learn'); p.add_argument('topic'); p.add_argument('text', nargs='*')
    p.add_argument('--evidence'); p.add_argument('--status', choices=('observed', 'inferred', 'guess'), default='observed')
    p.add_argument('--confirm', type=int); p.add_argument('--contradict', type=int); p.set_defaults(f=cmd_learn)
    p = sp.add_parser('learnings'); p.add_argument('topic', nargs='?'); p.add_argument('--grep'); p.set_defaults(f=cmd_learnings)
    a = ap.parse_args()
    a.f(a)


if __name__ == '__main__':
    main()
