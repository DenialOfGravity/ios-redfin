import re,sys,collections
KV=re.compile(r'(\w+)=([^\s]+)')
path=sys.argv[1]; q=float(sys.argv[2])
C={};P=collections.defaultdict(list);D=collections.defaultdict(list)
for l in open(path,errors='replace'):
    if l.startswith('C '): C[int(l.split()[1])]=dict(KV.findall(l))
    elif l.startswith('P '): p=l.split(); P[int(p[1])].append(l.strip())
    elif l.startswith('D '): p=l.split(); D[int(p[1])].append(l.strip())
fr=sorted([i for i,c in C.items() if c.get('fr')=='1'], key=lambda i: float(C[i]['gpu']))
i=fr[int(q*(len(fr)-1))]
c=C[i]; print(f"C {i} gpu {float(c['gpu'])/1000:.1f} ms passes {c['passes']} draws {c['draws']} copies {c.get('copies')} clears {c.get('clears')} disp {c.get('disp')}")
for p in P[i]: print(' ',p)
if len(sys.argv)>3:
    for d in D[i]:
        kv=dict(KV.findall(d)); print('   ', d.split()[2], 'pass',kv['pass'],'gmem',kv['gmem'],'gpu',kv['gpu'],'fsw',kv['fsw'], d.split()[-1][:60])
