#!/usr/bin/env python3
"""Pick representative instructions (and straight-line runs) from arm64 ELFs for differential testing."""
import subprocess, sys, random, re, collections
random.seed(int(sys.argv[1])); out=sys.argv[2]; libs=sys.argv[3:]
PER=int(__import__('os').environ.get('PER','60'))
BR=re.compile(r'^(b|bl|br|blr|ret|cbn?z|tbn?z|b\..*|svc|brk|hlt|udf|mrs|msr|adrp?|dc|ic|at|tlbi|sys|clrex|wfe|wfi|sevl?|yield|stl?xrb?|stl?xrh|stl?xp|stg|irg|ldg|autiasp|paciasp|xpaclri|auti.*|paci.*|\.inst|\.word|ldapr.*|hint|bti|eret|smc|hvc|isb|dsb|dmb|prfu?m|nop)$')
FLAGSET=re.compile(r'^(cmp|cmn|tst|subs|adds|ands|bics|negs|ccmp|ccmn|fcmpe?|fccmpe?|adcs|sbcs|ngcs)$')
FLAGUSE=re.compile(r'^(csel|csinc|csinv|csneg|cset|csetm|cinc|cinv|cneg|ccmp|ccmn|fcsel|fccmpe?|adc|adcs|sbc|sbcs|ngc|ngcs)$')
def csets(rs): return [0x1a9f07e0|((c^1)<<12)|r for c,r in zip(range(14),rs)]
by=collections.defaultdict(set); runs=[]
for l in libs:
    p=subprocess.Popen(['objdump','-d',l],stdout=subprocess.PIPE,text=True)
    run=[]
    for line in p.stdout:
        f=line.rstrip('\n').split('\t')
        if len(f)<3: run=[]; continue
        w=int(f[1].strip().split()[0],16); m=f[2].strip(); ops=f[3] if len(f)>3 else ''
        if BR.match(m) or 'literal' in ops or (m.startswith('ld') and '<' in ops): run=[]; continue
        mem = '[' in ops
        # x30/x29 are fine; writes to sp are avoided except via writeback on memory ops
        spw = re.match(r'^sp,',ops) and not mem
        if spw: run=[]; continue
        ar=re.sub(r'[xwqdshbv]\d+|[xw]zr|sp|wsp|#-?(0x)?[0-9a-f]+','R',ops) + (re.sub(r'[^.\d\w]','',ops) if False else '')
        # vector arrangement stays part of the key
        key=(m,ar)
        s=by[key]
        if len(s)<PER: s.add((w,m,mem))
        elif random.random()<0.02: s.pop(); s.add((w,m,mem))
        if mem: run=[]
        else:
            run.append((w,m))
            if len(run)>=random.randint(3,12) and random.random()<0.004: runs.append(list(run)); run=[]
            elif len(run)>12: run=[]
random.shuffle(runs); runs=runs[:6000]
n=0
with open(out,'w') as fo, open(out+'.names','w') as fn:
    def emit(ws,name):
        fo.write(' '.join('%08x'%w for w in ws)+'\n'); fn.write(name+'\n')
    for (m,ar),s in sorted(by.items()):
        for w,mm,mem in s:
            ws=[w]
            if mem:
                # index registers must be small: harness convention: x16..x17 hold small offsets, base any -> remap base
                rn=(w>>5)&31
                w=w&~(31<<5)|((rng:=random.choice([19,20,21,31]))<<5)
                if w&0x3b200c00==0x38200800: w=w&~(31<<16)|(random.choice([16,17])<<16)
                elif (w>>24)&0xbf in(0x0c,0x0d) and (w>>23)&1 and (w>>16)&31!=31: w=w&~(31<<16)|(16<<16)
                # loads must not clobber their own base with writeback (unpredictable)
                rt=w&31; rt2=(w>>10)&31
                if rt in(19,20,21) and not (w>>26)&1: w=w&~31|5
                if (w>>27)&7==5 and rt2 in(19,20,21) and not (w>>26)&1: w=w&~(31<<10)|(6<<10)
                if (w>>24)&0x3f==8: w=w&~(31<<16)|(7<<16) if (w>>16)&31 in(19,20,21) else w
                ws=[w]
            if FLAGUSE.match(mm): ws=[random.choice([0xeb02003f,0x6b02003f,0xea02003f,0x1e622020,0x1e222020,0xab02003f,0x2b02003f])]+ws
            if FLAGSET.match(mm): ws=ws+csets(range(4,18))
            emit(ws,mm+' '+ar); n+=1
            if re.match('fn?m(add|sub)$',mm) and not w>>22&1: emit([w|1<<22],mm+' double '+ar); n+=1 # rare in the libraries, but pow needs them
    for r in runs:
        ws=[w for w,_ in r]
        if FLAGUSE.match(r[0][1]) or any(FLAGUSE.match(m) for _,m in r): ws=[0xeb02003f]+ws
        emit(ws,'run '+' '.join(m for _,m in r)); n+=1
print(n,'tests')
