#!/usr/bin/env python3
"""secret-scan.py: scan repo text, staged changes, or a commit range for accidental PII, secrets, and private files.

  python3 tools/agent/secret-scan.py                  scan tracked repo files (excl. frozen xnu/patches & upstream xnu/src)
  python3 tools/agent/secret-scan.py --staged         scan staged files and paths (suitable for a git pre-commit hook)
  python3 tools/agent/secret-scan.py --range A..B     scan all added lines & touched paths in git commit range A..B
  python3 tools/agent/secret-scan.py FILE [FILE...]   scan specific files

Excludes xnu/patches/ (frozen upstream/author headers) and upstream xnu/src/ (non-sweet/redfin) & phone/hmetal/mesa/.
Exits 0 when clean, 1 on any hit.
"""
import argparse
import os
import re
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

FORBIDDEN_PATH_RE = re.compile(
    r'(?:^|/)secrets/'
    r'|\.(?:key|ipa|sinf|supf|p12|pem|mobileprovision)$'
    r'|^xnu/patches/1257-'
    r'|NOTES\.private'
    r'|(?:^|/)private/(?:camera|store)/'
    r'|(?:^|/)[^/]*launchd\.plist'
    r'|^state/files/'
    r'|(?:^|/)sweet_(?:cam_ife|icp_ipe)\.h$'
    r'|(?:^|/)SweetFairPlay'
    r'|(?:^|/)redfin-extract-fairplay\.py$'
    r'|^phone/(?:appleid|sweetstore|installd)/'
    r'|(?:^|/)(?:sweetfpdecrypt\.c|sweetadhocsign\.m|sweetipa\.m|ipainstall\.m|ipainstall-ents\.plist|org\.iosonpixel\.sweetipad\.plist)$'
    r'|^tasks/STR-\d+\.md$'
    r'|^docs/learnings/(?:accounts|apsd|codesign|fairplay|ipatool|store)\.md$',
    re.I,
)

EXCLUDE_PATH_RE = re.compile(r'^(?:xnu/patches/|phone/hmetal/mesa/|tools/agent/vendor/)')

TEXT_RULES = [
    ('personal-email', re.compile(
        r'\b[A-Za-z0-9._%+-]+@(?:gmail|icloud|me|mac|yahoo|hotmail|outlook|live|proton(?:mail)?)\.[A-Za-z]{2,}\b', re.I)),
    ('apple-altdsid', re.compile(
        r'\b\d{6}-\d{2}-[0-9a-fA-F]{8}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{12}\b')),
    ('apple-dsid', re.compile(
        r'(?:\b(?:dsid|userid)(?:\s*[:=]|\s+)\s*\d{8,}\b|\bdsid\w*\s*=[^;\n]{0,40}\b\d{9,}LL\b)', re.I)),
    ('private-key', re.compile(
        r'-----BEGIN (?:RSA |EC |OPENSSH |DSA |ENCRYPTED )?PRIVATE KEY-----')),
    ('cloud-token', re.compile(
        r'\b(?:(?:ghp|gho|ghu|ghs|ghr)_[A-Za-z0-9]{30,}|github_pat_[A-Za-z0-9_]{20,}|(?:AKIA|ASIA)[0-9A-Z]{16}|AIza[0-9A-Za-z\-_]{35}|sk-(?:ant-|proj-)?[A-Za-z0-9\-_]{24,})\b')),
    ('sim-iccid', re.compile(
        r'\b89\d{17,18}[0-9F]?\b')),
]

SELF_PATH = 'tools/agent/secret-scan.py'


def _skip_content(norm):
    if norm == SELF_PATH or EXCLUDE_PATH_RE.match(norm):
        return True
    if norm.startswith('xnu/src/') and 'sweet' not in norm.lower() and 'redfin' not in norm.lower():
        return True
    return False


def scan_text(text, label='<text>'):
    """Return a list of human-readable finding strings for any secret/PII hit in text."""
    hits = []
    for lineno, line in enumerate(text.splitlines(), 1):
        for name, rx in TEXT_RULES:
            m = rx.search(line)
            if m:
                val = m.group(0)
                if len(val) > 48:
                    val = val[:45] + '...'
                hits.append(f'{label}:{lineno}: [{name}] {val}')
    return hits


def scan_paths(paths, root=ROOT):
    hits = []
    for rel in paths:
        norm = rel.replace('\\', '/').lstrip('./')
        if FORBIDDEN_PATH_RE.search(norm):
            hits.append(f'{norm}: [forbidden-file] matches secret/private/store path pattern')
        if _skip_content(norm):
            continue
        full = rel if os.path.isabs(rel) else os.path.join(root, rel)
        if not os.path.isfile(full):
            continue
        try:
            raw = open(full, 'rb').read(2_000_000)
        except OSError:
            continue
        if b'\x00' in raw[:8192]:
            continue
        hits.extend(scan_text(raw.decode('utf-8', errors='replace'), label=norm))
    return hits


def scan_range(rev_range):
    hits = []
    # 1. Check every path touched in the range
    touched = git_lines('log', '--format=', '--name-only', rev_range)
    for rel in sorted(set(p for p in touched if p.strip())):
        norm = rel.replace('\\', '/').lstrip('./')
        if FORBIDDEN_PATH_RE.search(norm):
            hits.append(f'{norm}: [forbidden-file] touched in {rev_range}')

    # 2. Scan all added lines across commits in the range
    cmd = ['git', '-C', ROOT, 'log', '-p', '--no-color', '--format=<<<C %h>>>', rev_range]
    proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, errors='replace')
    cur_c = ''
    cur_f = ''
    skip_f = False
    for line in proc.stdout:
        if line.startswith('<<<C '):
            cur_c = line[5:].rstrip('>\n')
            continue
        if line.startswith('+++ b/'):
            cur_f = line[6:].strip()
            skip_f = _skip_content(cur_f)
            continue
        if skip_f or not line.startswith('+') or line.startswith('+++'):
            continue
        content = line[1:].rstrip('\n')
        for name, rx in TEXT_RULES:
            m = rx.search(content)
            if m:
                val = m.group(0)
                if len(val) > 48:
                    val = val[:45] + '...'
                hits.append(f'{cur_c}:{cur_f}: [{name}] {val}')
    proc.wait()
    return hits


def git_lines(*args):
    return subprocess.check_output(['git', '-C', ROOT, *args], text=True).splitlines()


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--staged', action='store_true', help='scan staged git files only')
    ap.add_argument('--range', dest='rev_range', help='scan commits in git revision range (e.g. origin/main..main)')
    ap.add_argument('files', nargs='*', help='specific files to scan')
    a = ap.parse_args(argv)

    if a.rev_range:
        hits = scan_range(a.rev_range)
    elif a.files:
        hits = scan_paths(a.files, root=os.getcwd())
    elif a.staged:
        staged = git_lines('diff', '--cached', '--name-only', '--diff-filter=ACMR')
        hits = scan_paths(staged)
    else:
        all_tracked = git_lines('ls-files')
        hits = scan_paths(all_tracked)

    for h in hits:
        print(h)
    if hits:
        print(f'secret-scan: {len(hits)} finding(s) — redact before committing/pushing', file=sys.stderr)
        return 1
    print('secret-scan: clean (0 findings)')
    return 0


if __name__ == '__main__':
    sys.exit(main())
