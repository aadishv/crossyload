#!/usr/bin/env python3
"""Summarise /tmp/crw/profile.json: self time per function for the busiest workers."""
import json,re,sys,os,collections
sys.argv=['x']; r=os.path.dirname(os.path.abspath(__file__)); src=open(r+'/sym.py').read().split('for l in sys.stdin')[0]; exec(compile(src.replace('__file__','_f'),'sym','exec'),{'_f':r+'/sym.py','__name__':'s'},globals()) if False else None
_f=r+'/sym.py'; g={'__file__':_f}; exec(src,g); m=g['m']; lib=g['lib']
def nm(f):
    k=re.match(r'wasm-function\[(\d+)\]',f['functionName'])
    if k and int(k[1]) in m: a,n=m[int(k[1])]; return lib(a)+' '+n
    return f['functionName'] or '(anon)'
res=[]
for title,p in json.load(open(os.environ.get('CR_TMP','/tmp')+'/crw/profile.json')):
    N={n['id']:n for n in p['nodes']}; par={}
    for n in p['nodes']:
        for c in n.get('children',[]): par[c]=n['id']
    self_=collections.Counter(); tot=collections.Counter(); T=0
    for s,d in zip(p['samples'],p['timeDeltas']):
        T+=d; f=nm(N[s]['callFrame']); self_[f]+=d; seen=set(); x=s
        while x in par or x==s:
            q=nm(N[x]['callFrame'])
            if q not in seen: seen.add(q); tot[q]+=d
            if x not in par: break
            x=par[x]
    idle=sum(self_[k] for k in ('(program)','(idle)','hcall','(root)','(garbage collector)') if k in self_); busy=T-idle
    if busy<T*0.02: continue
    res.append((busy/T,title,T,self_,tot))
for b,title,T,self_,tot in sorted(res,key=lambda x:-x[0])[:int(os.environ.get('W','3'))]:
    print(f'=== {title}: busy {b*100:.1f}% of {T/1e6:.1f}s   hcall {self_["hcall"]/T*100:.1f}% program {self_["(program)"]/T*100:.1f}%')
    for f,d in self_.most_common(int(os.environ.get('N','28'))): print('  %5.2f%% self %5.1f%% total  %s'%(d/T*100,tot[f]/T*100,f[:110]))
