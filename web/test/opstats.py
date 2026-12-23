#!/usr/bin/env python3
"""Opcode statistics of the generated module, restricted to functions in web/warm.txt (the ones that really run)."""
import collections, os, random, sys
r = os.path.dirname(os.path.abspath(__file__)) + '/../..'; random.seed(1)
hot = {int(l, 16) for l in open(r + '/web/warm.txt')}; idx = {int(f[0]) for f in (l.split(' ') for l in open(r + '/work/out/symbols.txt')) if int(f[1], 16) in hot}
d = open(r + '/work/out/game.wasm', 'rb').read(); p = 8
def u(p):
    a = s = 0
    while 1:
        b = d[p]; p += 1; a |= (b & 127) << s; s += 7
        if b < 128: return a, p
while 1:
    i = d[p]; n, p = u(p + 1)
    if i == 10: break
    p += n
c, p = u(p); C = collections.Counter(); B = collections.Counter(); prev = collections.Counter(); nf = 0
for k in range(c):
    n, p = u(p); e = p + n
    if k + 2 in idx and random.random() < .25:
        nf += 1; q = p; L, q = u(q)
        for _ in range(L): _, q = u(q); q += 1
        last = ''
        while q < e:
            s0 = q; o = d[q]; q += 1; key = '%02x' % o
            if o in (2, 3, 4): q = q + 1 if d[q] >= 0x40 else u(q)[1]
            elif o in (0x0c, 0x0d, 0x10, 0x12, 0x20, 0x21, 0x22, 0x23, 0x24, 8, 0x41, 0x42):
                v, q = u(q)
                if o in (0x23, 0x24): key = ('gget ' if o == 0x23 else 'gset ') + ('x4-8' if 4 <= v <= 8 else 'x%d' % v if v < 32 else 'v0-3' if v < 36 else 'v4+' if v < 64 else 'sp')
                if o == 0x42 and v == 0: key = 'i64.const 0'
            elif o == 0x0e:
                m, q = u(q)
                for _ in range(m + 1): _, q = u(q)
            elif o in (0x11, 0x13): _, q = u(q); _, q = u(q)
            elif o == 0x43: q += 4
            elif o == 0x44: q += 8
            elif 0x28 <= o <= 0x3e: q += 1; _, q = u(q)
            elif o == 0xfc:
                x, q = u(q); q += 2 if x == 10 else 1 if x == 11 else 0
            elif o == 0xfd:
                x, q = u(q)
                if x <= 11 or x in (92, 93): q += 1; _, q = u(q)
                elif x in (12, 13): q += 16
                elif 21 <= x <= 34: q += 1
                elif 84 <= x <= 91: q += 1; _, q = u(q); q += 1
            elif o == 0xfe:
                x, q = u(q); q += 1
                if x != 3: _, q = u(q)
            elif o == 0x1f:
                q += 1; m, q = u(q)
                for _ in range(m): q += 1; _, q = u(q); _, q = u(q)
            C[key] += 1; B[key] += q - s0; prev[last + ' > ' + key] += 1; last = key
    p = e
N = {'20': 'local.get', '21': 'local.set', '22': 'local.tee', '41': 'i32.const', '42': 'i64.const', 'a7': 'wrap', 'ad': 'extend_u', 'ac': 'extend_s', '7c': 'i64.add', '6a': 'i32.add', '10': 'call', '11': 'call_indirect', '12': 'return_call', '13': 'return_call_ind', '29': 'i64.load', '37': 'i64.store', '28': 'i32.load', '36': 'i32.store', '0d': 'br_if', '0c': 'br', '02': 'block', '0b': 'end', '1a': 'drop', '0f': 'return', '50': 'i64.eqz', '45': 'i32.eqz', 'fd': 'simd', '04': 'if', '00': 'unreachable', '2a': 'f32.load', '38': 'f32.store'}
T = sum(C.values()); print(nf, 'functions,', T // nf, 'ops each')
for k, v in C.most_common(34): print('%-14s %6.2f%% ops %6.2f%% bytes  %.2f per call' % (N.get(k, k), v * 100 / T, B[k] * 100 / sum(B.values()), v / max(1, C['10'] + C['11'] + C['12'] + C['13'])))
