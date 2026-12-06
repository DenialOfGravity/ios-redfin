#!/usr/bin/env python3
"""secret-scan.py: scan repo text, staged changes, or checkpoint/learning text for accidental PII and secrets.

  python3 tools/agent/secret-scan.py                 scan tasks/, docs/, phone/, state/ + check forbidden tracked files
  python3 tools/agent/secret-scan.py --staged        scan staged files and paths (suitable for a git pre-commit hook)
  python3 tools/agent/secret-scan.py FILE [FILE...]  scan specific files

Excludes xnu/patches/ (frozen upstream/author headers). Exits 0 when clean, 1 on any hit.
"""
import argparse
import os
import re
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

FORBIDDEN_PATH_RE = re.compile(r'(?:^|/)secrets/|\.(?:key|ipa|sinf)$', re.I)
EXCLUDE_PATH_RE = re.compile(r'^xnu/patches/')

TEXT_RULES = [
    ('personal-email', re.compile(
        r'\b[A-Za-z0-9._%+-]+@(?:gmail|icloud|me|mac|yahoo|hotmail|outlook|live|proton(?:mail)?)\.[A-Za-z]{2,}\b', re.I)),
    ('apple-altdsid', re.compile(
        r'\b\d{6}-\d{2}-[0-9a-fA-F]{8}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{12}\b')),
    ('apple-dsid', re.compile(
        r'(?:\b(?:dsid|userid)(?:\s*[:=]|\s+)\s*\d{8,}\b|\bdsid\w*\s*=[^;\n]{0,40}\b\d{9,}LL\b)', re.I)),
    ('private-key', re.compile(
        r'-----BEGIN (?:RSA |EC |OPENSSH |DSA |ENCRYPTED )?PRIVATE KEY-----')),
]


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
        if EXCLUDE_PATH_RE.match(norm):
            continue
        if FORBIDDEN_PATH_RE.search(norm):
            hits.append(f'{norm}: [forbidden-file] matches secret/IPA/key pattern')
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


def git_lines(*args):
    return subprocess.check_output(['git', '-C', ROOT, *args], text=True).splitlines()


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--staged', action='store_true', help='scan staged git files only')
    ap.add_argument('files', nargs='*', help='specific files to scan')
    a = ap.parse_args(argv)

    if a.files:
        hits = scan_paths(a.files, root=os.getcwd())
    elif a.staged:
        staged = git_lines('diff', '--cached', '--name-only', '--diff-filter=ACMR')
        hits = scan_paths(staged)
    else:
        all_tracked = git_lines('ls-files')
        hits = [f'{p}: [forbidden-file] tracked secret/IPA/key file'
                for p in all_tracked if FORBIDDEN_PATH_RE.search(p)]
        scoped = git_lines('ls-files', '--', 'tasks/', 'docs/', 'phone/', 'state/')
        hits.extend(scan_paths(scoped))

    for h in hits:
        print(h)
    if hits:
        print(f'secret-scan: {len(hits)} finding(s) — redact before committing', file=sys.stderr)
        return 1
    print('secret-scan: clean (0 findings)')
    return 0


if __name__ == '__main__':
    sys.exit(main())
