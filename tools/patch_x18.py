#!/usr/bin/env python3
"""Statically rewrite every use of x18/w18 in an Android arm64 ELF so it runs on macOS.

Darwin treats x18 as a reserved platform register and zeroes it on every context
switch, but some of libunity's bundled third-party code (FMOD, PhysX, mbedTLS,
curl, ...) was compiled using x18 as an ordinary register. We give each thread a
"virtual x18" in Darwin TSD slot 6 (reserved for Wine, unused here) and replace
each instruction that touches x18 with a branch to a trampoline that:

    stur S, [sp, #-128]          ; borrow two scratch registers via the red zone
    stur T, [sp, #-120]          ; (Darwin guarantees a 128-byte red zone)
    mrs  T, tpidrro_el0          ; T = TSD base
    and  T, T, #~7
    ldr  S, [T, #48]             ; S = virtual x18
    <original insn with x18 -> S>
    str  S, [T, #48]
    ldur S, [sp, #-128]
    ldur T, [sp, #-120]
    b    next

Conditional branches on x18, adrp x18 and br x18 get special sequences. The
trampolines live in a new PT_LOAD segment that replaces PT_GNU_STACK.
"""
import re
import struct
import subprocess
import sys
from itertools import combinations

LLVM = "/opt/homebrew/opt/llvm/bin"
SLOT_OFF = 48       # TSD slot 6
BR_MAGIC = 0x5847   # marker for br-x18 SIGSEGV recovery (see loader/crash.cpp)
NOP = 0xD503201F

REG_RE = re.compile(r"\b[xw](\d+)\b")
X18_RE = re.compile(r"\b[xw]18\b")


def enc_stur(rt, off): return 0xF8000000 | ((off & 0x1FF) << 12) | (31 << 5) | rt
def enc_ldur(rt, off): return 0xF8400000 | ((off & 0x1FF) << 12) | (31 << 5) | rt
def enc_mrs_tpidrro(rt): return 0xD53BD060 | rt
def enc_and_not7(rd, rn): return 0x927DF000 | (rn << 5) | rd
def enc_ldr_slot(rt, rn): return 0xF9400000 | ((SLOT_OFF // 8) << 10) | (rn << 5) | rt
def enc_str_slot(rt, rn): return 0xF9000000 | ((SLOT_OFF // 8) << 10) | (rn << 5) | rt
def enc_movz(rd, imm16): return 0xD2800000 | (imm16 << 5) | rd
def enc_mov_x18(rs): return 0xAA0003E0 | (rs << 16) | 18  # orr x18, xzr, xS
def enc_br(rn): return 0xD61F0000 | (rn << 5)


def enc_b(pc, target):
    d = (target - pc) >> 2
    assert -(1 << 25) <= d < (1 << 25), "branch out of range"
    return 0x14000000 | (d & 0x3FFFFFF)


def enc_adrp(rd, pc, target):
    delta = (target >> 12) - (pc >> 12)
    imm = delta & 0x1FFFFF
    return 0x90000000 | ((imm & 3) << 29) | ((imm >> 2) << 5) | rd


def sext(v, bits):
    return v - (1 << bits) if v & (1 << (bits - 1)) else v


def mc_disasm(words):
    """Disassemble a list of words with llvm-mc; returns list of text (None if invalid)."""
    out = []
    # separate with NOPs so invalid encodings don't shift the alignment
    lines = []
    for w in words:
        b = struct.pack("<I", w)
        lines.append(" ".join(f"0x{x:02x}" for x in b))
        lines.append("0x1f 0x20 0x03 0xd5")
    p = subprocess.run([f"{LLVM}/llvm-mc", "--disassemble", "-triple=aarch64", "--print-imm-hex", "-mattr=+v8.4a,+fp-armv8,+neon,+crc,+crypto,+lse,+rcpc,+dotprod,+fullfp16"],
                       input="\n".join(lines), capture_output=True, text=True)
    insns = [l.strip() for l in p.stdout.splitlines() if l.startswith("\t") and not l.strip().startswith(".")]
    i = 0
    for _ in words:
        if i < len(insns) and insns[i] != "nop":
            out.append(re.sub(r"\s+", " ", insns[i]))
            i += 1
            assert insns[i] == "nop"
            i += 1
        else:
            out.append(None)
            i += 1
    return out


def norm(t):
    t = re.sub(r"\s+", " ", t.strip())
    t = re.sub(r"\s*//.*$", "", t)
    return t


def main(src, dst):
    data = bytearray(open(src, "rb").read())
    e_phoff, = struct.unpack_from("<Q", data, 0x20)
    e_phentsize, e_phnum = struct.unpack_from("<HH", data, 0x36)
    phdrs = []
    for i in range(e_phnum):
        off = e_phoff + i * e_phentsize
        phdrs.append(list(struct.unpack_from("<IIQQQQQQ", data, off)) + [off])
    loads = [p for p in phdrs if p[0] == 1]
    exec_loads = [p for p in loads if p[1] & 1]

    def vaddr_to_off(v):
        for p in loads:
            if p[3] <= v < p[3] + p[5]:
                return p[2] + (v - p[3])
        raise ValueError(hex(v))

    # --- find sites
    dis = subprocess.run([f"{LLVM}/llvm-objdump", "-d", "--no-show-raw-insn", src], capture_output=True, text=True).stdout
    sites = []
    for line in dis.splitlines():
        m = re.match(r"\s*([0-9a-f]+):\s+(\S+)\s*(.*)", line)
        if not m:
            continue
        mn, ops = m.group(2), m.group(3)
        ops = re.sub(r"\s*<.*>$", "", ops)
        if X18_RE.search(ops):
            sites.append((int(m.group(1), 16), mn, norm(ops)))
    print(f"{src}: {len(sites)} x18 sites")
    if not sites:
        open(dst, "wb").write(data)
        return

    # --- choose scratch regs and build substitution candidates for generic sites
    pref = [9, 10, 11, 12, 13, 14, 15, 16, 17, 0, 1, 2, 3, 4, 5, 6, 7, 8, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28]
    plans = []
    cand_words = []
    for addr, mn, ops in sites:
        word, = struct.unpack_from("<I", data, vaddr_to_off(addr))
        used = {int(r) for r in REG_RE.findall(ops)}
        free = [r for r in pref if r not in used]
        S, T = free[0], free[1]
        kind = "generic"
        first = ops.split(",")[0].strip()
        if mn in ("cbz", "cbnz") and first in ("x18", "w18"):
            kind = "cb"
        elif mn in ("tbz", "tbnz") and first in ("x18", "w18"):
            kind = "tb"
        elif mn == "br" and first == "x18":
            kind = "br"
        elif mn == "adrp" and first == "x18":
            kind = "adrp"
        elif mn in ("blr", "ret", "adr") or (mn.startswith("ldr") and re.match(r"[xw]18, 0x", ops)):
            raise SystemExit(f"unsupported x18 use at {addr:x}: {mn} {ops}")
        if kind == "generic" and "sp" in re.findall(r"\b(sp)\b", ops) and ("!" in ops or re.search(r"\], #", ops)):
            raise SystemExit(f"x18 with sp writeback at {addr:x}: {mn} {ops}")
        if kind == "generic" and re.match(r"(ldx|ldax|stx|stlx)", mn):
            raise SystemExit(f"exclusive access with x18 at {addr:x}")
        plan = dict(addr=addr, mn=mn, ops=ops, word=word, S=S, T=T, kind=kind)
        if kind == "generic":
            fields = [f for f in (0, 5, 10, 16) if (word >> f) & 31 == 18]
            cands = []
            for k in range(1, len(fields) + 1):
                for sub in combinations(fields, k):
                    w = word
                    for f in sub:
                        w = (w & ~(31 << f)) | (S << f)
                    cands.append(w)
            plan["cands"] = cands
            plan["cand_index"] = len(cand_words)
            cand_words.extend(cands)
        plans.append(plan)

    print(f"verifying {len(cand_words)} candidate encodings with llvm-mc")
    texts = mc_disasm(cand_words)
    for p in plans:
        if p["kind"] != "generic":
            continue
        S = p["S"]
        expected = norm(f'{p["mn"]} {re.sub(r"(?<![a-z0-9])([xw])18(?![0-9])", lambda m: m.group(1) + str(S), p["ops"])}')
        chosen = None
        for i, w in enumerate(p["cands"]):
            t = texts[p["cand_index"] + i]
            if t is None:
                continue
            t = norm(t)
            # llvm-objdump prints branch/adrp targets as absolute; irrelevant here
            if t == expected:
                chosen = w
                break
        if chosen is None:
            raise SystemExit(f"could not re-encode {p['addr']:x}: {p['mn']} {p['ops']} (expected '{expected}', got {[texts[p['cand_index'] + i] for i in range(len(p['cands']))]})")
        p["new"] = chosen

    # --- lay out trampolines in a new segment
    end_vaddr = max(p[3] + p[6] for p in loads)  # vaddr + memsz (include .bss)
    # leave a gap: the macOS linker remaps RW segments rounded up by an extra 16K
    seg_vaddr = ((end_vaddr + 0x3FFF) & ~0x3FFF) + 0x8000
    file_end = len(data)
    seg_off = (file_end + 0x3FFF) & ~0x3FFF
    seg_off += (seg_vaddr - seg_off) % 0x4000
    code = []

    def here():
        return seg_vaddr + 4 * len(code)

    for p in plans:
        addr, S, T, word = p["addr"], p["S"], p["T"], p["word"]
        start = here()
        prologue = [enc_stur(S, -128), enc_stur(T, -120), enc_mrs_tpidrro(T), enc_and_not7(T, T)]
        restore = [enc_ldur(S, -128), enc_ldur(T, -120)]
        k = p["kind"]
        if k == "generic":
            code.extend(prologue + [enc_ldr_slot(S, T), p["new"], enc_str_slot(S, T)] + restore)
            code.append(enc_b(here(), addr + 4))
        elif k == "adrp":
            immlo, immhi = (word >> 29) & 3, (word >> 5) & 0x7FFFF
            target = (addr & ~0xFFF) + (sext((immhi << 2) | immlo, 21) << 12)
            code.extend(prologue)
            code.append(enc_adrp(S, here(), target))
            code.extend([enc_str_slot(S, T)] + restore)
            code.append(enc_b(here(), addr + 4))
        elif k in ("cb", "tb"):
            if k == "cb":
                target = addr + (sext((word >> 5) & 0x7FFFF, 19) << 2)
            else:
                target = addr + (sext((word >> 5) & 0x3FFF, 14) << 2)
            code.extend(prologue + [enc_ldr_slot(S, T)])
            # same branch, register replaced, jumping +16 (over restore+b)
            if k == "cb":
                nb = (word & 0xFF00001F & ~31) | S | (4 << 5)
            else:
                nb = (word & 0xFFF8001F & ~31) | S | (4 << 5)
            code.append(nb)
            code.extend(restore)
            code.append(enc_b(here(), addr + 4))
            code.extend(restore)
            code.append(enc_b(here(), target))
        elif k == "br":
            code.extend(prologue + [enc_ldr_slot(S, T), enc_stur(S, -112), enc_movz(T, BR_MAGIC), enc_stur(T, -104), enc_mov_x18(S)])
            code.extend(restore)
            code.append(enc_br(18))
        struct.pack_into("<I", data, vaddr_to_off(addr), enc_b(addr, start))

    blob = b"".join(struct.pack("<I", w) for w in code)
    data.extend(b"\0" * (seg_off - len(data)))
    data.extend(blob)

    # repurpose PT_GNU_STACK as the trampoline PT_LOAD
    gs = [p for p in phdrs if p[0] == 0x6474E551]
    if not gs:
        raise SystemExit("no PT_GNU_STACK to repurpose")
    ph_off = gs[0][8]
    last_load_index = max(i for i, p in enumerate(phdrs) if p[0] == 1)
    if phdrs.index(gs[0]) < last_load_index:
        raise SystemExit("PT_GNU_STACK precedes a PT_LOAD; would break load order")
    struct.pack_into("<IIQQQQQQ", data, ph_off, 1, 5, seg_off, seg_vaddr, seg_vaddr, len(blob), len(blob), 0x4000)
    open(dst, "wb").write(data)
    kinds = {}
    for p in plans:
        kinds[p["kind"]] = kinds.get(p["kind"], 0) + 1
    print(f"wrote {dst}: {len(plans)} sites {kinds}, trampolines {len(blob)} bytes at vaddr {seg_vaddr:#x}")


if __name__ == "__main__":
    main(sys.argv[1], sys.argv[2])
