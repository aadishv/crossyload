#!/usr/bin/env python3
"""Rewrite `mrs xN, TPIDR_EL0` in Android arm64 ELFs so they run on macOS.

On Darwin, TPIDR_EL0 holds the CPU number and is clobbered on every context
switch, so bionic's TLS stack-guard load (`ldr x, [tp, #0x28]`) faults. Every
read in these libraries is only used for that canary load, so we replace each
`mrs xN, tpidr_el0` with `adrp xN, <library base>`: the canary then becomes the
ELF header's e_shoff, which is constant and readable. One instruction in, one
out, no trampolines.
"""
import struct
import sys

MRS_TPIDR_MASK = 0xFFFFFFE0
MRS_TPIDR = 0xD53BD040


def adrp(rd: int, pc: int, target: int) -> int:
    delta = (target >> 12) - (pc >> 12)
    imm = delta & 0x1FFFFF
    immlo = imm & 3
    immhi = imm >> 2
    return 0x90000000 | (immlo << 29) | (immhi << 5) | rd


def patch(path_in: str, path_out: str) -> int:
    data = bytearray(open(path_in, "rb").read())
    assert data[:4] == b"\x7fELF" and data[4] == 2, "not ELF64"
    e_phoff, = struct.unpack_from("<Q", data, 0x20)
    e_phentsize, e_phnum = struct.unpack_from("<HH", data, 0x36)
    first_load_vaddr = None
    count = 0
    for i in range(e_phnum):
        off = e_phoff + i * e_phentsize
        p_type, p_flags, p_offset, p_vaddr, _, p_filesz = struct.unpack_from("<IIQQQQ", data, off)
        if p_type != 1:
            continue
        if first_load_vaddr is None:
            first_load_vaddr = p_vaddr
            assert p_vaddr == 0 and p_offset == 0, "first PT_LOAD must map the ELF header at vaddr 0"
        if not (p_flags & 1):  # PF_X
            continue
        for fo in range(p_offset, p_offset + p_filesz - 3, 4):
            w, = struct.unpack_from("<I", data, fo)
            if (w & MRS_TPIDR_MASK) == MRS_TPIDR:
                pc = p_vaddr + (fo - p_offset)
                struct.pack_into("<I", data, fo, adrp(w & 0x1F, pc, 0))
                count += 1
    open(path_out, "wb").write(data)
    return count


if __name__ == "__main__":
    for src, dst in zip(sys.argv[1::2], sys.argv[2::2]):
        print(f"{src}: patched {patch(src, dst)} tpidr_el0 reads")
