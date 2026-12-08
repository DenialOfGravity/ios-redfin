#!/usr/bin/env python3
"""pa-cap.py FILE MAX: pa's output cap. Everything goes to FILE; stdout gets at most MAX lines (head + tail, lines
cut to 300 chars) and the path when anything was cut. The head streams live. FILE is removed when nothing was cut."""
import collections, os, sys

path, mx = sys.argv[1], int(sys.argv[2])
import os as _os, sys as _sys; _sys.path.insert(0, _os.path.dirname(_os.path.realpath(__file__)))
from pf_env import get_pf as _get_pf
shown = path.replace(_get_pf().rstrip('/') + '/', '')
head_n = mx // 2
tail = collections.deque(maxlen=mx - head_n)
n = 0
cut_width = False
os.makedirs(os.path.dirname(path), exist_ok=True)
with open(path, 'w') as f:
    for line in sys.stdin:
        f.write(line); n += 1
        s = line.rstrip('\n')
        if len(s) > 300:
            s = s[:300] + ' …'; cut_width = True
        if n <= head_n:
            print(s, flush=True)
        else:
            tail.append(s)
if n <= mx:
    for s in tail:
        print(s)
    if not cut_width:
        os.unlink(path)
    else:
        print(f'[pa: long lines cut to 300 chars; full output: {shown}]')
else:
    print(f'[pa: {n - head_n - len(tail)} of {n} lines cut; full output: {shown} '
          f'(read it with: pa digest {shown}  or  PA_FULL=1 pa ...)]')
    for s in tail:
        print(s)
