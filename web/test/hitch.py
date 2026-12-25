#!/usr/bin/env python3
"""Find long uninterrupted busy stretches of the main guest thread in /tmp/crw/profile.json and show what they did."""
import json,re,sys,os,collections
r=os.path.dirname(os.path.abspath(__file__)); g={'__file__':r+'/sym.py'}; exec(open(r+'/sym.py').read().split('for l in sys.stdin')[0],g); m=g['m']; lib=g['lib']
def nm(f):
    k=re.match(r'wasm-function\[(\d+)\]',f['functionName'])
    if k and int(k[1]) in m: a,n=m[int(k[1])]; return lib(a)+' '+n
    return f['functionName'] or '(anon)'
def busy(p):
    n={x['id']:nm(x['callFrame']) for x in p['nodes']}; return sum(d for s,d in zip(p['samples'],p['timeDeltas']) if n[s] not in('hcall','(program)','(idle)','(root)'))
P=max((p for t,p in json.load(open(os.environ.get('CR_TMP','/tmp')+'/crw/profile.json')) if t.startswith('guest')),key=busy)
N={n['id']:n for n in P['nodes']}; par={c:n['id'] for n in P['nodes'] for c in n.get('children',[])}
wait=lambda s: nm(N[s]['callFrame']) in('hcall','(program)','(idle)')
fr=[];cur=[];t=0
for s,d in zip(P['samples'],P['timeDeltas']):
    t+=d
    if wait(s):
        if cur: fr.append(cur); cur=[]
    else: cur.append((s,d,t))
fr.sort(key=lambda c:-sum(x[1] for x in c))
for c in fr[:int(os.environ.get('F','3'))]:
    T=sum(x[1] for x in c); print('=== %.0f ms busy, ending at %.2fs'%(T/1000,c[-1][2]/1e6)); tot=collections.Counter(); se=collections.Counter()
    for s,d,_ in c:
        se[nm(N[s]['callFrame'])]+=d; seen=set(); x=s
        while True:
            q=nm(N[x]['callFrame'])
            if q not in seen: seen.add(q); tot[q]+=d
            if x not in par: break
            x=par[x]
    print(' inclusive (managed):'); 
    for f,d in [x for x in tot.most_common(400) if ' ' in x[0].strip() and '::' in x[0]][:int(os.environ.get('N','22'))]: print('   %5.1f%% %s'%(d/T*100,f[:120]))
    print(' self:'); 
    for f,d in se.most_common(12): print('   %5.1f%% %s'%(d/T*100,f[:120]))
