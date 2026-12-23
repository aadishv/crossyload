#!/usr/bin/env python3
"""Read the Firebase project identifiers out of the APK's compiled resources (same output as tools/prepare_game.sh, without jadx)."""
import struct, sys, zipfile
d = zipfile.ZipFile(sys.argv[1]).read('resources.arsc')
u16 = lambda o: struct.unpack_from('<H', d, o)[0]; u32 = lambda o: struct.unpack_from('<I', d, o)[0]
def pool(o):
    n, flags, start = u32(o + 8), u32(o + 16), u32(o + 20); r = []
    for i in range(n):
        p = o + start + u32(o + 28 + i * 4)
        if flags & 256:
            p += 2 if d[p] & 128 else 1
            l = d[p]; p += 1
            if l & 128: l = (l & 127) << 8 | d[p]; p += 1
            r.append(d[p:p + l].decode('utf8', 'replace'))
        else:
            l = u16(p); p += 2
            if l & 0x8000: l = (l & 0x7fff) << 16 | u16(p); p += 2
            r.append(d[p:p + l * 2].decode('utf16', 'replace'))
    return r
want = ['google_api_key', 'google_app_id', 'project_id', 'gcm_defaultSenderId']; out = {}
o = u16(2); strings = None
while o < len(d):
    t, h, size = u16(o), u16(o + 2), u32(o + 4)
    if t == 1: strings = pool(o)
    elif t == 0x200: # package
        keys = pool(o + u32(o + 276)); p = o + h
        while p < o + size:
            ct, ch, cs = u16(p), u16(p + 2), u32(p + 4)
            if ct == 0x201 and not d[p + 9] & 1: # type table (dense)
                n, es = u32(p + 12), u32(p + 16)
                for i in range(n):
                    e = u32(p + ch + i * 4)
                    if e == 0xffffffff: continue
                    q = p + es + e
                    if u16(q + 2) & 1: continue
                    k = keys[u32(q + 4)] if u32(q + 4) < len(keys) else ''
                    if k in want and d[q + 11] == 3: out.setdefault(k, strings[u32(q + 12)])
            p += cs
    o += size
for k in want:
    if k in out: print(f'{k}={out[k]}')
