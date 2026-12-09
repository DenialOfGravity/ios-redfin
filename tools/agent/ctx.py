#!/usr/bin/env python3
"""ctx: read the ios-redfin code in small, exact pieces (the code-side twin of `pa digest`).

Works on git refs of ~/ios-redfin (no checkout needed), so it always reads the code that was really built:
  run   the commit of the kernel running on the phone (state/booted.json -> its README -> builds/xnu/REF-sha10):
        the whole repo at the running build (userland, tools, xnu/patches up to the newest patch)
  hm    the commit of the HakiosMetal bundle in the phone-state manifest (state/redfin.toml on main): phone/hmetal as installed
  xnu   origin/xnu-main: Apple's xnu tree with patches applied as commits (lags: newer patches only in xnu/patches)
  int   origin/redfin-int
  any other branch / sha, or --dir PATH for a plain folder (e.g. ~/redfin-build/author-xnu)
Default refs: run + hm + xnu (unresolvable ones fall back to int). --ref R (repeatable) overrides.
  ctx running                      which commit every installed component was built from (kernel, Metal, daemons)

  ctx map [PATH] [--depth N]       folders with file counts and their README's first line
  ctx outline FILE                 functions / types / methods / headings with line numbers (C, ObjC, Python, shell,
                                   .patch: files touched + functions added and hunk contexts, markdown)
  ctx find SYM                     where SYM is defined (functions, macros, structs, sysctls, methods, py/sh defs)
  ctx refs SYM [--path GLOB]       how often SYM is used, per file, plus the first hits
  ctx grep RE [--path GLOB]        hits per file plus the first hits (POSIX ERE, case-insensitive with -i)
  ctx show FILE[:A[-B]|:SYM]       a line range, or SYM's body (brace/indent matched); never more than 150 lines
  ctx sysctl [RE]                  kern.sweet_* registry: name, default, where, description (cached per commit)
  ctx patches [RE]                 kernel patch list (xnu/patches on the ref) matching RE
  ctx patch N|NAME                 one patch: header, description, files with +/- counts, functions touched
  ctx notes [TOPIC] [--file F]     headings of docs/boot.md, build-and-test.md and the old NOTES/HANDOFF, or the matching sections
  ctx fetch                        git fetch origin (refreshes int/xnu)
Output over CTX_MAX (200) lines is cut; the full text goes to logs/ctx-out/ (path printed). CTX_FULL=1: no cut.
"""
import os, re, subprocess, sys, hashlib, json, fnmatch, time

REPO = os.path.expanduser(os.environ.get('CTX_REPO', '~/ios-redfin'))
import os as _os, sys as _sys; _sys.path.insert(0, _os.path.dirname(_os.path.realpath(__file__)))
from pf_env import get_pf
PF = get_pf()
CACHE = os.path.expanduser('~/.cache/ctx')
MAXL = int(os.environ.get('CTX_MAX', '200'))
ALIASES = {'int': 'origin/redfin-int', 'xnu': 'origin/xnu-main'}
SRC_EXT = ('.c', '.h', '.m', '.mm', '.cpp', '.cc', '.hpp', '.s', '.S', '.py', '.sh', '.patch', '.swift', '.mk', '.md',
           '.txt', '.toml', '.plist', '.json', '.y', '.l', '.defs', '.iig', '.exports', '.cxx')


class Out:
    def __init__(self, cmd):
        self.lines, self.cmd = [], cmd

    def p(self, s=''):
        self.lines.extend(str(s).split('\n'))

    def flush(self):
        L = [l if len(l) <= 220 else l[:220] + ' …' for l in self.lines]
        if os.environ.get('CTX_FULL') == '1' or len(L) <= MAXL:
            print('\n'.join(L)); return
        d = os.path.join(PF, 'logs', 'ctx-out'); os.makedirs(d, exist_ok=True)
        f = os.path.join(d, f"{self.cmd}-{time.strftime('%m%d-%H%M%S')}.txt")
        open(f, 'w').write('\n'.join(self.lines) + '\n')
        h = MAXL - 12
        print('\n'.join(L[:h]))
        print(f'[ctx: {len(L) - h - 10} of {len(L)} lines cut; full: {f.replace(PF + "/", "")}; narrow with --path/--ref]')
        print('\n'.join(L[-10:]))



def booted_image():
    """The image really running (state/booted.json via phonelog.py); the retired cycle-base.txt as a fallback."""
    sys.path.insert(0, os.path.dirname(os.path.realpath(__file__)))
    import phonelog
    img = phonelog.running_image()
    if not img:
        try:
            img = open(f'{PF}/agent/cycle-base.txt').read().strip()
        except OSError:
            img = ''
    return img

def git(*a, check=False):
    r = subprocess.run(['git', '-C', REPO, *a], capture_output=True, text=True, errors='replace')
    if check and r.returncode not in (0, 1):
        sys.exit(f'ctx: git {" ".join(a[:3])}: {r.stderr.strip()[:200]}')
    return r.stdout


def run_ref():
    try:
        img = booted_image()
        if img:
            tr = git('rev-parse', '--verify', '-q', f'refs/trains/{img}^{{commit}}').strip()
            if tr:
                return tr[:10]
        m = re.search(r'builds/xnu(?:-tree)?/[^\s/]*-([0-9a-f]{10})/', open(f'{PF}/{img}/README.txt').read())
        if m and git('rev-parse', '--verify', '-q', m.group(1) + '^{commit}').strip():
            return m.group(1)
    except OSError:
        pass
    return None


def _active_overlays():
    odir = os.path.join(PF, 'state', 'overlays')
    out = []
    try:
        for fn in sorted(os.listdir(odir)):
            if fn.endswith('.json') and not fn.startswith('_'):
                d = json.load(open(os.path.join(odir, fn)))
                if d.get('task') and not d.get('suspended'):
                    out.append(d)
    except Exception:
        pass
    return out


def manifest_files():
    """-> [(dest path, source)] from the phone-state manifest on main (+ active HK-05 overlays unless STATE_MANIFEST set)"""
    spec = os.environ.get('STATE_MANIFEST') or 'git:main:state/redfin.toml'
    if spec.startswith('git:'):
        _, ref, path = spec.split(':', 2); text = git('show', f'{ref}:{path}')
    else:
        text = open(spec).read()
    try:
        import tomllib
        d = tomllib.loads(text)
        base_map = {f.get('path', ''): f.get('source', '') for k in ('file', 'bundle') for f in d.get(k, [])}
    except Exception:
        base_map = dict(re.findall(r'path\s*=\s*"([^"]+)"[^\[]*?source\s*=\s*"([^"]+)"', text, re.S))
    if not os.environ.get('STATE_MANIFEST'):
        ovls = _active_overlays()
        for ov in ovls:
            for p, e in (ov.get('files') or {}).items():
                base_map[p] = e.get('source') or e.get('local', '')
            for p, e in (ov.get('bundles') or {}).items():
                base_map[p] = e.get('source', '')
        if ovls:
            spec = f"{spec} + overlays({','.join(o['task'] for o in ovls)})"
    return list(base_map.items()), spec


def hm_ref():
    files, _ = manifest_files()
    for dst, src in files:
        m = re.search(r'builds/hmetal[^/]*/[^/]*-([0-9a-f]{10})/.*HakiosMetal', src)
        if m and git('rev-parse', '--verify', '-q', m.group(1) + '^{commit}').strip():
            return m.group(1)
    return None


_labels = {}


def resolve(refs):
    out = []
    for r in refs:
        if r in ('run', 'hm'):
            s = run_ref() if r == 'run' else hm_ref()
            if not s:
                print(f'ctx: {r} commit not found locally (ctx fetch?); using int', file=sys.stderr)
                r = 'int'
            elif s in out:
                continue
            else:
                _labels[s] = r; out.append(s); continue
        full = ALIASES.get(r, r)
        if full in out: continue
        _labels[full] = r if r in ALIASES else r[:10]
        out.append(full)
    return out


def label(ref):
    return _labels.get(ref, ref[:10])


def parse_args(argv):
    opts = {'ref': [], 'path': [], 'dir': None, 'depth': 1, 'i': False, 'file': None}
    pos = []
    it = iter(argv)
    for a in it:
        if a == '--ref': opts['ref'].append(next(it))
        elif a == '--path': opts['path'].append(next(it))
        elif a == '--dir': opts['dir'] = os.path.expanduser(next(it))
        elif a == '--depth': opts['depth'] = int(next(it))
        elif a == '--file': opts['file'] = next(it)
        elif a == '-i': opts['i'] = True
        else: pos.append(a)
    if not opts['ref']:
        opts['ref'] = ['run', 'hm', 'xnu']
    return pos, opts


def ggrep(pattern, opts, extra=(), word=False, count=False):
    """-> list of (ref, path, line, text) or (ref, path, count)"""
    args = ['grep', '-I', '-E', '--full-name']
    if opts['i']: args.append('-i')
    if word: args.append('-w')
    args.append('-c' if count else '-n')
    args += list(extra) + ['-e', pattern]
    specs = [f':(glob){p}' if any(c in p for c in '*?[') else p for p in opts['path']]
    res = []
    if opts['dir']:
        r = subprocess.run(['git', *args, '--no-index', '--', *(specs or ['.'])], cwd=opts['dir'],
                           capture_output=True, text=True, errors='replace').stdout
        for l in r.splitlines():
            parts = l.split(':', 2 if count else 2)
            if count:
                res.append(('dir', parts[0], int(parts[1])))
            else:
                p, n, t = l.split(':', 2)
                res.append(('dir', p, int(n), t))
        return res
    refs = resolve(opts['ref'])
    r = git(*args, *refs, '--', *specs)
    for l in r.splitlines():
        for ref in refs:
            if l.startswith(ref + ':'):
                rest = l[len(ref) + 1:]
                if count:
                    p, c = rest.rsplit(':', 1); res.append((ref, p, int(c)))
                else:
                    p, n, t = rest.split(':', 2); res.append((ref, p, int(n), t))
                break
    if not count and len(refs) > 1:     # the same file at both refs: keep the first ref's hits
        seen, out = {}, []
        for h in res:
            key = (h[1], h[2], h[3])
            if key in seen: continue
            seen[key] = 1; out.append(h)
        res = out
    return res


def cat(path, opts):
    """-> (ref label, lines) for the first ref that has PATH"""
    if opts['dir']:
        try: return 'dir', open(os.path.join(opts['dir'], path), errors='replace').read().split('\n')
        except OSError: return None, None
    refs = resolve(opts['ref'])
    if path.startswith('phone/hmetal/'):     # the installed Metal build owns these files
        refs.sort(key=lambda r: label(r) != 'hm')
    for ref in refs:
        r = subprocess.run(['git', '-C', REPO, 'show', f'{ref}:{path}'], capture_output=True, text=True, errors='replace')
        if r.returncode == 0:
            return label(ref), r.stdout.split('\n')
    return None, None


# ------------------------------------------------------------------ definitions
KW = r'(if|for|while|switch|return|else|do|sizeof|case|goto|defined)'


def def_regex(sym):
    s = re.escape(sym)
    return '|'.join([
        rf'^\+?[A-Za-z_][A-Za-z0-9_ \*,]*[ \*]{s}[ ]*\(',                 # C function (prototypes filtered later)
        rf'^\+?{s}[ ]*\(',                                                 # K&R / name on its own line
        rf'^\+?[ \t]*#[ \t]*define[ \t]+{s}\b',
        rf'^\+?[ \t]*(typedef[ \t]+)?(struct|enum|union|class)[ \t]+{s}\b',
        rf'^\+?[ \t]*typedef[ \t].*\b{s}[ \t]*;',
        rf'^\+?[ \t]*(def|class)[ \t]+{s}\b',
        rf'^\+?(function[ \t]+)?{s}[ \t]*\(\)',
        rf'^\+?[-+][ \t]*\([^)]*\)[ \t]*{s}\b',
        rf'^\+?@(interface|implementation|protocol)[ \t]+{s}\b',
        rf'SYSCTL_[A-Z0-9_]+\(.*\b{s}\b',
        rf'^\+?(static[ \t]+)?(const[ \t]+)?(unsigned[ \t]+)?(int|long|bool|boolean_t|uint[0-9]+_t|int[0-9]+_t|char|uint)[ \t\*]+{s}[ \t]*(=|;|\[)',
    ])


def is_proto(t, sym):
    t = t.rstrip()
    return (t.endswith(';') and re.search(rf'\b{re.escape(sym)}[ ]*\(', t) and not t.lstrip('+ \t').startswith(('typedef', '#'))
            and 'SYSCTL' not in t)


def cmd_find(pos, opts, o):
    if not pos: return o.p('ctx find SYM')
    sym = pos[0]
    hits = [h for h in ggrep(def_regex(sym), opts) if not is_proto(h[3], sym)
            and not re.match(rf'^\+?\s*{KW}\b', h[3].lstrip('+'))]
    if not hits:
        return o.p(f'find {sym}: no definition in {", ".join(label(r) for r in resolve(opts["ref"]))} '
                   f'(try ctx refs {sym}, another --ref, or -i)')
    def rank(h):     # real source files first, then patches newest first
        m = re.match(r'xnu/patches/(\d+)-', h[1])
        return (1, -int(m.group(1))) if m else (0, 0)
    hits.sort(key=rank)
    o.p(f'find {sym}: {len(hits)} definition line(s)')
    for ref, p, n, t in hits[:25]:
        o.p(f'  {label(ref)}:{p}:{n}: {t.strip()[:150]}')
    if len(hits) > 25: o.p(f'  ... {len(hits) - 25} more (narrow with --path)')
    o.p(f'body: ctx show {hits[0][1]}:{sym}' + (f' --ref {label(hits[0][0])}' if label(hits[0][0]) not in ('run',) else ''))


def per_file(counts, o, top=15):
    counts = sorted(counts, key=lambda c: -c[2])
    o.p(f'{sum(c[2] for c in counts)} hits in {len(counts)} files' + (f' (top {top}):' if len(counts) > top else ':'))
    seen = set()
    for ref, p, c in counts:
        if p in seen: continue
        seen.add(p)
        if len(seen) > top: break
        o.p(f'  {c:>5}  {label(ref)}:{p}')


def cmd_refs(pos, opts, o, word=True):
    if not pos: return o.p('ctx refs SYM [--path GLOB]' if word else 'ctx grep RE [--path GLOB] [-i]')
    pat = re.escape(pos[0]) if word else pos[0]
    counts = ggrep(pat, opts, word=word, count=True)
    if not counts: return o.p(f'no hits for {pos[0]}')
    per_file(counts, o)
    hits = ggrep(pat, opts, word=word)
    o.p('first hits:')
    for ref, p, n, t in hits[:12]:
        o.p(f'  {label(ref)}:{p}:{n}: {t.strip()[:140]}')


# ------------------------------------------------------------------ show / outline
def block_end(lines, i, py):
    if py:
        ind = len(lines[i]) - len(lines[i].lstrip())
        j = i + 1
        while j < len(lines) and (not lines[j].strip() or len(lines[j]) - len(lines[j].lstrip()) > ind):
            j += 1
        return j
    depth, opened = 0, False
    for j in range(i, min(len(lines), i + 2000)):
        t = re.sub(r'"(\\.|[^"\\])*"|\'(\\.|[^\'\\])*\'|//.*', '', lines[j].lstrip('+') if lines[j].startswith('+') else lines[j])
        depth += t.count('{') - t.count('}')
        if '{' in t: opened = True
        if opened and depth <= 0: return j + 1
        if not opened and t.rstrip().endswith(';') and j > i: return j + 1
    return min(len(lines), i + 150)


def cmd_show(pos, opts, o):
    if not pos: return o.p('ctx show FILE[:A[-B]|:SYM]')
    m = re.match(r'^(.*?)(?::([^:]+))?$', pos[0])
    path, sel = m.group(1), m.group(2)
    ref, lines = cat(path, opts)
    if lines is None: return o.p(f'show: {path} not in {", ".join(label(r) for r in resolve(opts["ref"]))}')
    a, b = 1, min(len(lines), 150)
    if sel and re.match(r'^\d+(-\d+)?$', sel):
        x = sel.split('-'); a = int(x[0]); b = int(x[1]) if len(x) > 1 else a + 60
    elif sel:
        rx = re.compile(def_regex(sel).replace('[ \\t]', r'[ \t]'))
        idx = [k for k, l in enumerate(lines) if rx.search(l) and not is_proto(l, sel)]
        if not idx: return o.p(f'show: no definition of {sel} in {path} (ctx find {sel})')
        k = idx[0]
        while k > 0 and lines[k - 1].strip().startswith(('/*', '*', '//', '#', '+/*', '+ *', '+//')) and k > idx[0] - 30:
            k -= 1
        a, b = k + 1, block_end(lines, idx[0], path.endswith('.py'))
        if len(idx) > 1: o.p(f'({len(idx)} definitions; showing the first, others at lines {", ".join(str(i + 1) for i in idx[1:6])})')
    b = min(b, len(lines), a + 149)
    o.p(f'{ref}:{path} lines {a}-{b} of {len(lines)}')
    for n in range(a, b + 1):
        o.p(f'{n:>6}  {lines[n - 1]}')
    if b - a >= 149: o.p('[cap 150 lines: ask for the next range]')


C_DEF = re.compile(r'^\+?([A-Za-z_][A-Za-z0-9_ \*,]*?[ \*])?([A-Za-z_][A-Za-z0-9_]*)[ ]*\([^;]*$')
C_TYPE = re.compile(r'^\+?(typedef[ \t]+)?(struct|enum|union|class)[ \t]+([A-Za-z_]\w*)[^;]*\{?\s*$')


def outline(path, lines):
    res = []
    ext = os.path.splitext(path)[1]
    if ext == '.md':
        return [(i + 1, l) for i, l in enumerate(lines) if l.startswith('#')]
    if ext == '.py':
        return [(i + 1, l.rstrip()) for i, l in enumerate(lines) if re.match(r'^\s*(def|class|async def)\s', l)]
    if ext == '.sh' or (lines and lines[0].startswith('#!') and 'sh' in lines[0]):
        return [(i + 1, l.rstrip()) for i, l in enumerate(lines) if re.match(r'^(function\s+)?[A-Za-z_][\w-]*\s*\(\)', l)]
    patch = ext == '.patch'
    for i, l in enumerate(lines):
        if patch:
            if l.startswith('diff --git'):
                res.append((i + 1, '== ' + l.split(' b/', 1)[-1])); continue
            if l.startswith('@@'):
                ctxs = l.split('@@')[-1].strip()
                if ctxs and not (res and res[-1][1] == '   @@ ' + ctxs): res.append((i + 1, '   @@ ' + ctxs))
                continue
            if not l.startswith('+') or l.startswith('+++'): continue
        t = l[1:] if patch else l
        if not t or t[0] in ' \t#}{/*': 
            if t.startswith('#pragma mark') or t.startswith('@'): res.append((i + 1, t.rstrip()))
            continue
        if t.startswith(('@interface', '@implementation', '@protocol')) or re.match(r'^[-+]\s*\(', t):
            res.append((i + 1, t.rstrip(' {'))); continue
        m = C_TYPE.match(t)
        if m: res.append((i + 1, t.rstrip(' {'))); continue
        m = C_DEF.match(t)
        if m and not re.match(rf'^{KW}\b', t) and not t.rstrip().endswith((';', ',')) and m.group(2) not in ('if', 'while'):
            nxt = next((x for x in lines[i + 1:i + 6] if x.strip('+ \t')), '')
            if '{' in t or nxt.lstrip('+ \t').startswith(('{', ')')) or t.rstrip().endswith(')') or ',' in t:
                if '=' in t.split('(')[0]: continue
                res.append((i + 1, t.rstrip(' {')))
    return res


def cmd_outline(pos, opts, o):
    if not pos: return o.p('ctx outline FILE')
    ref, lines = cat(pos[0], opts)
    if lines is None: return o.p(f'outline: {pos[0]} not found (ctx map DIR)')
    res = outline(pos[0], lines)
    o.p(f'{ref}:{pos[0]}: {len(lines)} lines, {len(res)} entries  (body: ctx show {pos[0]}:NAME or :A-B)')
    for n, t in res:
        o.p(f'{n:>6}  {t[:150]}')


# ------------------------------------------------------------------ map
def readme_line(text):
    for l in text.split('\n'):
        s = l.strip().lstrip('#').strip()
        if s and not s.startswith(('[!', '![', '<', '---', '```', '|')):
            return s[:110]
    return ''


def cmd_map(pos, opts, o):
    base = pos[0].strip('/') if pos else ''
    if opts['dir']:
        files = []
        root = os.path.join(opts['dir'], base)
        for dp, dn, fn in os.walk(root):
            dn[:] = [d for d in dn if not d.startswith('.')]
            files += [os.path.relpath(os.path.join(dp, f), opts['dir']) for f in fn]
        ref = None
    else:
        ref = resolve(opts['ref'][:1])[0]
        files = git('ls-tree', '-r', '--name-only', ref, '--', base or '.').split('\n')
    files = [f for f in files if f]
    pre = base + '/' if base else ''
    groups = {}
    for f in files:
        rel = f[len(pre):]
        parts = rel.split('/')
        key = '/'.join(parts[:opts['depth']]) if len(parts) > opts['depth'] else None
        groups.setdefault(key, []).append(f)
    o.p(f'{label(ref) if ref else "dir"}:{base or "/"}  {len(files)} files')
    for k in sorted(x for x in groups if x):
        fs = groups[k]
        rd = next((f for f in fs if re.search(r'/(README|readme)(\.md|\.txt)?$', f) and f.count('/') == (pre + k).count('/') + 1), None)
        desc = ''
        if rd:
            _, ls = cat(rd, {**opts, 'ref': [label(ref)] if ref and label(ref) != 'run' else opts['ref'][:1]})
            desc = readme_line('\n'.join(ls or []))
        if not desc:
            exts = {}
            for f in fs: exts[os.path.splitext(f)[1] or 'other'] = exts.get(os.path.splitext(f)[1] or 'other', 0) + 1
            desc = ', '.join(f'{v} {e}' for e, v in sorted(exts.items(), key=lambda x: -x[1])[:4])
        o.p(f'  {k + "/":<34} {len(fs):>5}  {desc}')
    loose = groups.get(None, [])
    if loose:
        o.p('  files: ' + ', '.join(f[len(pre):] for f in loose[:25]) + (f' ... +{len(loose) - 25}' if len(loose) > 25 else ''))


# ------------------------------------------------------------------ sysctl registry
SYSRX = r'SYSCTL_[A-Z0-9_]+\([ \t]*_kern[ \t]*,[ \t]*OID_AUTO[ \t]*,[ \t]*sweet_'


def cmd_sysctl(pos, opts, o):
    refs = resolve(opts['ref'])
    key = hashlib.sha1(' '.join(git('rev-parse', *refs).split()).encode()).hexdigest()[:12]
    os.makedirs(CACHE, exist_ok=True)
    cf = os.path.join(CACHE, f'sysctl-{key}.json')
    if os.path.exists(cf):
        reg = json.load(open(cf))
    else:
        reg = {}
        hits = ggrep(SYSRX, opts)
        vars_, files, docs = {}, {}, {}
        for ref, p, n, t in hits:
            if (ref, p) not in files:
                _, ls = cat(p, {**opts, 'ref': [label(ref)] if label(ref) != 'run' else ['run']})
                files[(ref, p)] = ls or []
                for l in files[(ref, p)]:     # doc comments: " *   kern.sweet_x   what it does"
                    m = re.match(r'^\+?\s*(\*|//|-)?\s*kern\.(sweet_\w+)\s+(.{8,})$', l)
                    if m and not m.group(3).lstrip().startswith(('=', '(')):
                        docs.setdefault('kern.' + m.group(2), m.group(3).strip())
            ls = files[(ref, p)]
            stmt = t
            for k in range(n, min(n + 5, len(ls))):
                if stmt.rstrip().endswith(');'): break
                stmt += ' ' + ls[k].lstrip('+ \t')
            m = re.search(r'OID_AUTO\s*,\s*(sweet_\w+)\s*,(.*)', stmt)
            if not m: continue
            name, rest = 'kern.' + m.group(1), m.group(2)
            strs = re.findall(r'"((?:\\.|[^"\\])*)"', rest)
            desc = strs[-1] if strs and len(strs[-1]) > 2 else ''
            vm = re.search(r'&\s*([A-Za-z_]\w*)', rest)
            typ = re.match(r'.*?SYSCTL_([A-Z0-9_]+)', t).group(1)
            if name in reg and p.startswith('xnu/patches') and not reg[name]['where'].startswith('xnu/patches'):
                continue
            reg[name] = {'type': typ, 'desc': desc, 'where': f'{p}:{n}', 'var': vm.group(1) if vm else '', 'default': '', 'ref': label(ref)}
            if vm: vars_[vm.group(1)] = name
        for k, v in reg.items():
            d = docs.get(k, '')
            if not v['desc'] or (d and len(v['desc']) < 25): v['desc'] = d or v['desc']
            if not v['default']:
                m = re.search(r'default\s+(0x[0-9a-fA-F]+|-?\d+)', v['desc'])
                if m: v['default'] = m.group(1)
        if vars_:
            names = list(vars_)
            for chunk in [names[i:i + 150] for i in range(0, len(names), 150)]:
                rx = r'^\+?[ \t]*(static[ \t]+)?(volatile[ \t]+)?[A-Za-z_][A-Za-z0-9_ ]*[ \t\*](' + '|'.join(map(re.escape, chunk)) + r')[ \t]*=[ \t]*([^;]+);'
                for ref, p, n, t in ggrep(rx, opts):
                    m = re.search(r'\b(' + '|'.join(map(re.escape, chunk)) + r')\s*=\s*([^;]+);', t)
                    if m and m.group(1) in vars_:
                        reg[vars_[m.group(1)]]['default'] = m.group(2).strip()[:24]
        json.dump(reg, open(cf, 'w'))
    rx = re.compile(pos[0], re.I) if pos else None
    rows = [(k, v) for k, v in sorted(reg.items()) if not rx or rx.search(k) or rx.search(v['desc'])]
    o.p(f'{len(rows)} of {len(reg)} kern.sweet_* sysctls ({", ".join(label(r) for r in refs)})'
        + ('' if pos else '; filter: ctx sysctl RE'))
    for k, v in rows:
        o.p(f'  {k:<30} {v["default"] or "-":>6}  {v["desc"][:90]}  ({v["where"].replace("xnu/patches/", "p/")})')


# ------------------------------------------------------------------ patches / notes
def patch_list(opts):
    ref = resolve(opts['ref'][:1])[0]
    return ref, [f for f in git('ls-tree', '-r', '--name-only', ref, '--', 'xnu/patches').split('\n') if f.endswith('.patch')]


def cmd_patches(pos, opts, o):
    ref, ps = patch_list(opts)
    rx = re.compile(pos[0], re.I) if pos else None
    rows = [p.split('/')[-1] for p in ps if not rx or rx.search(p.split('/')[-1])]
    o.p(f'{len(rows)} of {len(ps)} patches at {label(ref)}' + ('' if pos else ' (filter: ctx patches RE)'))
    for r in rows: o.p('  ' + r)


def cmd_patch(pos, opts, o):
    if not pos: return o.p('ctx patch N|NAME')
    ref, ps = patch_list(opts)
    q = pos[0]
    c = [p for p in ps if p.split('/')[-1].startswith(q.zfill(4) + '-')] if q.isdigit() else [p for p in ps if q in p]
    if not c: return o.p(f'patch {q}: none at {label(ref)}')
    if len(c) > 1: o.p('several: ' + ', '.join(x.split('/')[-1] for x in c[:8])); 
    p = c[0]
    _, lines = cat(p, {**opts, 'ref': [label(ref)] if label(ref) != 'run' else ['run']})
    o.p(f'{label(ref)}:{p}  ({len(lines)} lines)')
    first = next((i for i, l in enumerate(lines) if l.startswith('diff --git')), len(lines))
    hdr = [l for l in lines[:first] if l.strip() and not l.startswith(('From ', 'Date:', 'From:'))]
    for l in hdr[:25]: o.p('  ' + l)
    if len(hdr) > 25: o.p(f'  ... header {len(hdr)} lines (ctx show {p}:1-{first})')
    o.p('files:')
    cur, add, rem, funcs = None, 0, 0, set()
    def emit():
        if cur: o.p(f'  +{add:<5} -{rem:<5} {cur}' + (f'   [{", ".join(sorted(funcs))[:90]}]' if funcs else ''))
    for l in lines[first:]:
        if l.startswith('diff --git'):
            emit(); cur, add, rem, funcs = l.split(' b/', 1)[-1], 0, 0, set()
        elif l.startswith('@@'):
            m = re.search(r'(\w+)\s*\(', l.split('@@')[-1])
            if m: funcs.add(m.group(1))
        elif l.startswith('+') and not l.startswith('+++'): add += 1
        elif l.startswith('-') and not l.startswith('---'): rem += 1
    emit()
    o.p(f'functions added/changed: ctx outline {p}')


def cmd_notes(pos, opts, o):
    files = [opts['file']] if opts['file'] else ['docs/boot.md', 'docs/build-and-test.md', 'docs/history/NOTES.md',
                                                  'docs/history/HANDOFF.md']
    rx = re.compile(pos[0], re.I) if pos else None
    for f in files:
        o2 = {**opts, 'ref': opts['ref'][:1] if opts['ref'] != ['run', 'hm', 'xnu'] else ['run']}
        ref, lines = cat(f, o2)
        if lines is None and f.startswith('docs/history/'):  # a commit from before 2026-12-01 has them at the top
            f = f[len('docs/history/'):]
            ref, lines = cat(f, o2)
        if lines is None: o.p(f'{f}: not found'); continue
        heads = [(i, len(l) - len(l.lstrip('#')), l) for i, l in enumerate(lines) if re.match(r'^#{1,6} ', l)]
        if not rx:
            o.p(f'{ref}:{f}: {len(lines)} lines, {len(heads)} headings (ctx notes TOPIC for a section)')
            for i, lv, l in heads:
                if lv <= 2: o.p(f'  {i + 1:>6}  {l[:120]}')
            continue
        sel = [(i, lv, l) for i, lv, l in heads if rx.search(l)]
        o.p(f'{ref}:{f}: {len(sel)} section(s) match /{pos[0]}/')
        for k, (i, lv, l) in enumerate(sel):
            end = next((j for j, lv2, _ in heads if j > i and lv2 <= lv), len(lines))
            if k >= 1 and len(sel) > 2:
                o.p(f'  {i + 1:>6}  {l[:110]}  ({end - i} lines: ctx show {f}:{i + 1}-{end})'); continue
            o.p(f'--- {f}:{i + 1}-{end}')
            body = lines[i:end]
            for n, t in enumerate(body[:120]): o.p(f'{i + 1 + n:>6}  {t}')
            if len(body) > 120: o.p(f'[{len(body) - 120} more lines: ctx show {f}:{i + 121}-{end}]')


def cmd_running(pos, opts, o):
    files, spec = manifest_files()
    by = {}
    for dst, src in files:
        m = re.match(r'builds/([^/]+)/([^/]*?)-?([0-9a-f]{10})(-[^/]*)?/', src or '')
        key = (m.group(1), m.group(2) or '', m.group(3)) if m else ('other', '', '')
        by.setdefault(key, []).append(dst.split('/')[-1] or dst)
    k = run_ref()
    o.p(f'kernel: {k} (image {booted_image()}, the one running: pa snap)   manifest: {spec}')
    try:
        bd = json.load(open(os.path.join(PF, 'state', 'booted.json')))
        if bd.get('constituents'):
            cs = ', '.join(f"{c['task']}:{c.get('ref', '')}@{c.get('sha', '')[:10]}" for c in bd['constituents'])
            o.p(f'  train constituents: {cs}')
    except Exception:
        pass
    rx = re.compile(pos[0], re.I) if pos else None
    for (tgt, name, sha), dsts in sorted(by.items(), key=lambda x: (x[0][0], -len(x[1]))):
        if tgt == 'other': continue
        line = f'  {tgt:<12} {sha} {name[:34]:<34} {len(dsts):>3}: {", ".join(sorted(set(dsts))[:5])}' + (' ...' if len(set(dsts)) > 5 else '')
        if not rx or rx.search(line): o.p(line)
    o.p(f'  ({len(by.get(("other", "", ""), []))} files from outside builds/; use any sha above as --ref SHA)')


def cmd_fetch(pos, opts, o):
    r = subprocess.run(['git', '-C', REPO, 'fetch', '-q', 'origin'], capture_output=True, text=True, timeout=60)
    o.p(('fetched; ' if r.returncode == 0 else f'fetch failed: {r.stderr.strip()[:200]}; ')
        + ' '.join(f'{k}={git("rev-parse", "--short", v).strip()}' for k, v in ALIASES.items()) + f' run={run_ref()}')


CMDS = {'map': cmd_map, 'outline': cmd_outline, 'find': cmd_find, 'refs': cmd_refs,
        'grep': lambda p, op, o: cmd_refs(p, op, o, word=False), 'show': cmd_show, 'sysctl': cmd_sysctl,
        'patches': cmd_patches, 'patch': cmd_patch, 'notes': cmd_notes, 'fetch': cmd_fetch, 'running': cmd_running}


def main():
    if len(sys.argv) < 2 or sys.argv[1] in ('help', '-h', '--help') or sys.argv[1] not in CMDS:
        print(__doc__); return 0 if len(sys.argv) < 2 or sys.argv[1] in ('help', '-h', '--help') else 2
    pos, opts = parse_args(sys.argv[2:])
    o = Out(sys.argv[1])
    CMDS[sys.argv[1]](pos, opts, o)
    o.flush()
    return 0


if __name__ == '__main__':
    sys.exit(main())
