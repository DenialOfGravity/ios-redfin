import re,sys,collections
KV=re.compile(r'(\w+)=([^\s]+)')
for f in sys.argv[1:]:
    C={};P=collections.defaultdict(list);G=collections.defaultdict(set)
    for l in open(f,errors='replace'):
        if l.startswith('C '): C[int(l.split()[1])]=dict(KV.findall(l))
        elif l.startswith('P '):
            p=l.split(); kv=dict(KV.findall(l)); P[int(p[1])].append((int(p[2]),p[4],int(kv['draws']),float(kv['gpu'])))
        elif l.startswith('D '):
            p=l.split(); kv=dict(KV.findall(l)); G[(int(p[1]),int(kv['pass']))].add(kv['gmem'])
    fr=[i for i,c in C.items() if c.get('fr')=='1']
    gpu=sorted(float(C[i]['gpu'])/1000 for i in fr)
    out=collections.defaultdict(list)
    for i in fr:
        for (pi,wh,nd,g) in P[i]:
            if wh not in ('1125x2436','1080x2340') or nd<8: continue
            out['gmem' if '1' in G[(i,pi)] else 'sys'].append((g/1000,nd))
    s=f"{f.split('/')[-2][-9:]}/{f.split('/')[-1]}: frames {len(fr)} GPU/frame p50 {gpu[len(gpu)//2]:.1f} p90 {gpu[int(.9*len(gpu))]:.1f}, >11.1 {100*sum(1 for g in gpu if g>11.1)/len(gpu):.0f}% |"
    for k,v in out.items():
        v.sort(); s+=f" big passes {k}: n {len(v)} p50 {v[len(v)//2][0]:.2f} ms p90 {v[int(.9*len(v))][0]:.2f} (draws p50 {sorted(x[1] for x in v)[len(v)//2]});"
    print(s)
