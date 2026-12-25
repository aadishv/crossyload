#!/usr/bin/env python3
"""Merge functions V8 compiled during a session (stdout of --trace-wasm-compilation-times) into web/warm.txt.
usage: warmlist.py [stdout.log]   (must come from the same build as work/out/symbols.txt)"""
import re, sys, os
r = os.path.dirname(os.path.abspath(__file__)); addr = {}
for l in open(r + '/../work/out/symbols.txt'):
    f = l.split(' ', 2); addr[int(f[0])] = int(f[1], 16)
p = r + '/warm.txt'; old = [int(x, 16) for x in open(p)] if os.path.exists(p) else []; seen = set(old); new = []
for l in open(sys.argv[1] if len(sys.argv) > 1 else os.environ.get('CR_TMP','/tmp')+'/crw/stdout.log', errors='replace'):
    m = re.search(r'#(\d+) using Liftoff', l)
    # runtime addresses change with every build, the game's libraries do not
    if m and (a := addr.get(int(m[1]), 0)) >= 0x1400000 and a not in seen: seen.add(a); new.append(a)
open(p, 'w').write(''.join('%x\n' % a for a in old + new)); print(len(old), '+', len(new), 'functions')
