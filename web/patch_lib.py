#!/usr/bin/env python3
"""Patch the game's libraries before translation (input is your own copy; output goes to work/).
libunity: the dynamic heap reserves 256 MB aligned regions per allocator, which exhausts wasm's 4 GB
address space. Region size is encoded as address >> 28 in one class; switch it to 64 MB (>> 26)."""
import struct, sys
src, dst = sys.argv[1:3]
d = bytearray(open(src, 'rb').read())
ph, = struct.unpack_from('<Q', d, 0x20); n, = struct.unpack_from('<H', d, 0x38)
segs = [struct.unpack_from('<IIQQQQ', d, ph + i * 56) for i in range(n)]
def off(a):
    for t, _, o, v, _, f in segs:
        if t == 1 and v <= a < v + f: return a - v + o
    raise KeyError(hex(a))
def ubfm(rd, rn, immr, imms): return 0xD3400000 | immr << 16 | imms << 10 | rn << 5 | rd
def ubfx(rd, rn, l, w): return ubfm(rd, rn, l, l + w - 1)
def lsr(rd, rn, s): return ubfm(rd, rn, s, 63)
def andmask(rd, rn, lo, hi): # bits lo..hi set
    return 0x92400000 | ((64 - lo) & 63) << 16 | (hi - lo) << 10 | rn << 5 | rd
def movz_w(rd, imm, hw): return 0x52800000 | hw << 21 | imm << 5 | rd
def movn_w(rd, imm, hw): return 0x12800000 | hw << 21 | imm << 5 | rd
def orrmask(rd, lo, hi): return 0xB24003E0 | ((64 - lo) & 63) << 16 | (hi - lo) << 10 | rd
edits = [
    (0xd03dfc, movn_w(9, 0xf000, 1), movn_w(9, 0xfc00, 1)), (0xd03e0c, andmask(21, 9, 28, 63), andmask(21, 9, 26, 63)),
    (0xd04918, movz_w(8, 0x1000, 1), movz_w(8, 0x400, 1)), (0xd05a90, movz_w(9, 0x1000, 1), movz_w(9, 0x400, 1)), (0xd07bc8, movz_w(9, 0x1000, 1), movz_w(9, 0x400, 1)),
    (0xd08094, movn_w(12, 0xf000, 1), movn_w(12, 0xfc00, 1)), (0xd080cc, andmask(23, 8, 28, 63), andmask(23, 8, 26, 63)),
    (0xd09900, ubfx(19, 1, 28, 28), ubfx(19, 1, 26, 30)), (0xd09908, lsr(21, 8, 28), lsr(21, 8, 26)), (0xd099ac, movz_w(8, 0x1000, 1), movz_w(8, 0x400, 1)),
    (0xd09bdc, lsr(8, 1, 28), lsr(8, 1, 26)), (0xd09bec, andmask(8, 1, 28, 55), andmask(8, 1, 26, 55)), (0xd09bf4, ubfx(10, 1, 28, 12), ubfx(10, 1, 26, 12)),
    (0xd09c08, ubfx(9, 1, 28, 28), ubfx(9, 1, 26, 30)), (0xd09c0c, orrmask(11, 36, 63), orrmask(11, 34, 63)), (0xd09c10, 0xF2A2000B, 0xF2A0800B),
    (0xd09c54, 0xCB0A7108, 0xCB0A6908), (0xd09c68, lsr(8, 1, 40), lsr(8, 1, 38)), (0xd09c78, ubfx(9, 1, 28, 12), ubfx(9, 1, 26, 12)),
    (0xd0b638, lsr(8, 1, 40), lsr(8, 1, 38)), (0xd0b650, ubfx(9, 20, 28, 12), ubfx(9, 20, 26, 12)),
]
for a, old, new in edits:
    w, = struct.unpack_from('<I', d, off(a))
    if w != old: sys.exit(f'{a:x}: expected {old:08x}, found {w:08x}: different libunity build, patch not applied')
    struct.pack_into('<I', d, off(a), new)
open(dst, 'wb').write(d); print('patched', len(edits), 'instructions')
