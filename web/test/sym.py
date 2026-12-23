#!/usr/bin/env python3
"""Symbolise wasm stack traces: replaces wasm-function[N] with guest address + name."""
import re,sys,os
r=os.path.dirname(os.path.abspath(__file__))+'/../../work/out/symbols.txt'; m={}
for l in open(r):
    f=l.rstrip('\n').split(' ',2); m[int(f[0])]=(int(f[1],16),f[2] if len(f)>2 else '')
mm=r.replace('out/symbols.txt','methods.txt')
if os.path.exists(mm):
    M={}
    for l in open(mm):
        a,n=l.rstrip('\n').split(' ',1); M.setdefault(int(a,16),n)
    for i,(a,n) in list(m.items()):
        if not n and a in M: m[i]=(a,M[a])
def lib(a): return 'il2cpp+%x'%(a-0x4000000) if a>=0x4000000 else 'unity+%x'%(a-0x2000000) if a>=0x2000000 else '%x'%a
for l in sys.stdin: print(re.sub(r'wasm-function\[(\d+)\]',lambda k:'%s[%s %s]'%(k.group(1),lib(m[int(k.group(1))][0]),m[int(k.group(1))][1]) if int(k.group(1)) in m else k.group(0),l),end='')
