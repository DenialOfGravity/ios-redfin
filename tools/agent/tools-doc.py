#!/usr/bin/env python3
"""Make docs/tools.md from the tools' own help text, so the list of tools is never out of date.

  python3 -I tools/agent/tools-doc.py [--check]

Sources: `pa help --brief`, `ctx help`, the MCP server's tool functions (tools/mcp/server.py), and the first line of
every script's docstring or header comment in tools/agent/ and tools/. Nothing is written by hand in docs/tools.md:
to change a line, change the tool's help or header. --check writes nothing and exits 1 when the committed page differs.
"""
import ast
import os
import re
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
OUT = os.path.join(ROOT, 'docs', 'tools.md')
SKIP_EXT = ('.txt', '.json', '.html', '.md', '.toml', '.tsv', '.plist', '.pyc')


def first_line(path):
    """The first sentence-like line of a script's docstring or header comment ('' if none)."""
    try:
        text = open(path, encoding='utf-8', errors='replace').read()
    except (IsADirectoryError, PermissionError):
        return ''
    if path.endswith('.py') or text.startswith('#!/usr/bin/env python'):
        try:
            doc = ast.get_docstring(ast.parse(text)) or ''
        except SyntaxError:
            doc = ''
        for line in doc.splitlines():
            if line.strip():
                return line.strip()
    for line in text.splitlines()[:12]:
        if line.startswith('#!') or not line.lstrip().startswith(('#', '//', '/*', '*')):
            continue
        s = line.strip().lstrip('#/*').strip()
        if s and not re.fullmatch(r'[-=#* ]*', s):
            return s
    return ''


def scripts(folder):
    rows = []
    for name in sorted(os.listdir(folder)):
        p = os.path.join(folder, name)
        if name.startswith(('.', '__', 'test_')) or name.endswith(SKIP_EXT) or '.pre-' in name or name.endswith('.bak'):
            continue
        if os.path.isdir(p):
            readme = next((os.path.join(p, r) for r in ('README.md', 'README.txt') if os.path.exists(os.path.join(p, r))), '')
            desc = ''
            if readme:
                desc = next((l.lstrip('# ').strip() for l in open(readme, errors='replace') if l.strip()), '')
            else:
                files = sorted(f for f in os.listdir(p) if not f.startswith(('.', '__')))
                desc = 'files: ' + ', '.join(files[:8]) + (', ...' if len(files) > 8 else '')
            rows.append((name + '/', desc))
            continue
        rows.append((name, first_line(p)))
    return rows


def run(cmd):
    env = dict(os.environ, PA_FULL='1', CTX_FULL='1')
    r = subprocess.run(cmd, capture_output=True, text=True, env=env, cwd=ROOT, timeout=60)
    return r.stdout.rstrip('\n')


def mcp_tools():
    tree = ast.parse(open(os.path.join(ROOT, 'tools', 'mcp', 'server.py')).read())
    rows = []
    for node in tree.body:
        if isinstance(node, (ast.FunctionDef, ast.AsyncFunctionDef)) and any(
                'tool' in ast.unparse(d) for d in node.decorator_list):
            doc = (ast.get_docstring(node) or '').split('\n\n')[0].replace('\n', ' ')
            rows.append((node.name, doc))
    return rows


def table(rows, head=('Tool', 'What')):
    out = [f'| {head[0]} | {head[1]} |', '|---|---|']
    out += [f'| `{n}` | {d.replace("|", "/")} |' for n, d in rows]
    return out


def make():
    out = ['# Tools', '',
           'Made by `tools/agent/tools-doc.py` from the tools\' own help and header lines: do not edit this page, change',
           'the tool and run `python3 -I tools/agent/tools-doc.py`. These are the only current tools; Pixel 4/4a scripts',
           'are in `tools/legacy/`.', '',
           '## pa: the phone', '',
           'Every phone action goes through `pa` (tools/agent/pa + phone-agent.sh). `pa help ACTION` shows one action.', '',
           '```', run([os.path.join(ROOT, 'tools/agent/pa'), 'help', '--brief']), '```', '',
           '## ctx: reading the code', '',
           '```', run([sys.executable, '-I', os.path.join(ROOT, 'tools/agent/ctx.py'), 'help']), '```', '',
           '## MCP server (tools/mcp): what Gemini web and other MCP clients get', '']
    out += table(mcp_tools()) + ['',
           '## tools/agent: the phone agent\'s helpers (most are called by pa)', '']
    out += table(scripts(os.path.join(ROOT, 'tools', 'agent'))) + ['',
           '## tools/: image, device tree, install and analysis scripts', '']
    out += table([r for r in scripts(os.path.join(ROOT, 'tools')) if r[0] not in ('agent/', 'mcp/', 'legacy/')])
    return '\n'.join(out) + '\n'


def main():
    text = make()
    if '--check' in sys.argv:
        old = open(OUT).read() if os.path.exists(OUT) else ''
        sys.exit(0 if old == text else 'tools-doc: docs/tools.md is out of date (run tools/agent/tools-doc.py)')
    tmp = OUT + '.new'
    open(tmp, 'w').write(text)
    os.replace(tmp, OUT)
    print('tools-doc: wrote docs/tools.md')


if __name__ == '__main__':
    main()
