//! A64 instruction semantics, integer + memory part. SIMD/FP lives in simd.rs.
use crate::build::*;
use crate::func::POP_LOCKS;
use crate::wasm::{op::*, *};

#[inline] pub fn bits(w: u32, hi: u32, lo: u32) -> u32 { (w >> lo) & (((1u64 << (hi - lo + 1)) - 1) as u32) }
#[inline] pub fn bit(w: u32, n: u32) -> bool { (w >> n) & 1 != 0 }
#[inline] pub fn sext(v: u32, n: u32) -> i64 { ((v as i64) << (64 - n)) >> (64 - n) }

#[derive(Clone, Copy, Debug, PartialEq)]
pub enum Flow { Next, B(u64), Cond(u64), Bl(u64), Blr(u32), Ret, Br(u32), Svc(u32), Trap }

pub fn flow(w: u32, pc: u64) -> Flow {
    let t = |off: i64| (pc as i64 + off) as u64;
    match w >> 26 {
        0b000101 => return Flow::B(t(sext(bits(w, 25, 0), 26) * 4)),
        0b100101 => return Flow::Bl(t(sext(bits(w, 25, 0), 26) * 4)),
        _ => {}
    }
    match w >> 24 {
        0x54 => { let d = t(sext(bits(w, 23, 5), 19) * 4); return if bits(w, 3, 0) >= 14 { Flow::B(d) } else { Flow::Cond(d) } }
        0x34 | 0x35 | 0xb4 | 0xb5 => return Flow::Cond(t(sext(bits(w, 23, 5), 19) * 4)),
        0x36 | 0x37 | 0xb6 | 0xb7 => return Flow::Cond(t(sext(bits(w, 18, 5), 14) * 4)),
        0xd4 => { if w & 0x1f == 1 { return Flow::Svc(bits(w, 20, 5)) } return Flow::Trap }
        0xd6 | 0xd7 => { let n = bits(w, 9, 5); return match bits(w, 23, 21) { 0 => Flow::Br(n), 1 => Flow::Blr(n), 2 => Flow::Ret, _ => Flow::Trap } }
        _ => {}
    }
    if w >> 16 == 0 { return Flow::Trap }
    Flow::Next
}

pub fn decode_bitmask(n: u32, immr: u32, imms: u32, is64: bool) -> Option<(u64, u64)> {
    let v = (n << 6) | (!imms & 0x3f);
    if v == 0 { return None }
    let len = 31 - v.leading_zeros();
    if len < 1 { return None }
    let size = 1u32 << len;
    let levels = size - 1;
    let s = imms & levels;
    let r = immr & levels;
    let mk = |n: u32| if n >= 64 { !0u64 } else { (1u64 << n) - 1 };
    let ror = |v: u64, r: u32, sz: u32| if r == 0 { v } else { ((v >> r) | (v << (sz - r))) & mk(sz) };
    let rep = |mut v: u64| { let mut sz = size; while sz < 64 { v |= v << sz; sz *= 2 } v };
    let w = rep(ror(mk(s + 1), r, size));
    let d = s.wrapping_sub(r) & levels;
    let t = rep(mk(d + 1));
    let m = if is64 { !0 } else { 0xffff_ffff };
    Some((w & m, t & m))
}

impl B {
    pub fn unimplemented(&mut self, _w: u32) { self.unimpl = true; self.side = true; }

    /// pushes an i32 address for base+off, returns the memarg offset
    pub fn addr(&mut self, rn: u32, off: i64) -> u32 {
        if rn != 31 { if let Some(k) = self.kx[rn as usize] { self.ic(k.wrapping_add(off as u64) as i32); return 0; } self.gw(rn) } else { self.gsp() }
        if off >= 0 { off as u32 } else { self.ic(off as i32); self.o(I32_ADD); 0 }
    }
    fn writeback(&mut self, rn: u32, off: i64) {
        if rn == 31 { self.gsp(); self.ic(off as i32); self.o(I32_ADD); self.lset(0); self.side = true; }
        else { self.gx(rn); self.lc(off); self.o(I64_ADD); self.sx(rn) }
    }
    /// apply register extension used by add/sub ext and register-offset addressing; leaves i64 (sf) or i32
    fn ext(&mut self, sf: bool, rm: u32, opt: u32, sh: u32) {
        if sf {
            match opt {
                0 => { self.gw(rm); self.ic(0xff); self.o(I32_AND); self.o(I64_EXT_U) }
                1 => { self.gw(rm); self.ic(0xffff); self.o(I32_AND); self.o(I64_EXT_U) }
                2 => { self.gw(rm); self.o(I64_EXT_U) }
                3 | 7 => self.gx(rm),
                4 => { self.gw(rm); self.o(I32_EXT8_S); self.o(I64_EXT_S) }
                5 => { self.gw(rm); self.o(I32_EXT16_S); self.o(I64_EXT_S) }
                _ => { self.gw(rm); self.o(I64_EXT_S) }
            }
            if sh > 0 { self.lc(sh as i64); self.o(I64_SHL) }
        } else {
            self.gw(rm);
            match opt { 0 => { self.ic(0xff); self.o(I32_AND) } 1 => { self.ic(0xffff); self.o(I32_AND) } 4 => self.o(I32_EXT8_S), 5 => self.o(I32_EXT16_S), _ => {} }
            if sh > 0 { self.ic(sh as i32); self.o(I32_SHL) }
        }
    }
    fn shifted(&mut self, sf: bool, rm: u32, ty: u32, amt: u32) {
        if rm != 31 { if let Some(k) = self.kx[rm as usize] { // constant operand
            let v = if sf { match ty { 0 => k << amt, 1 => k >> amt, 2 => ((k as i64) >> amt) as u64, _ => k.rotate_right(amt) } }
                else { let k = k as u32; (match ty { 0 => k << amt, 1 => k >> amt, 2 => ((k as i32) >> amt) as u32, _ => k.rotate_right(amt) }) as u64 };
            if sf { self.lc(v as i64) } else { self.ic(v as i32) }
            return;
        } }
        self.g(sf, rm);
        if amt == 0 { return }
        if sf { self.lc(amt as i64); self.o([I64_SHL, I64_SHR_U, I64_SHR_S, I64_ROTR][ty as usize]) }
        else { self.ic(amt as i32); self.o([I32_SHL, I32_SHR_U, I32_SHR_S, I32_ROTR][ty as usize]) }
    }
    pub fn c(&mut self, sf: bool, v: i64) { if sf { self.lc(v) } else { self.ic(v as i32) } }
    pub fn ob(&mut self, sf: bool, o32: u8, o64: u8) { self.o(if sf { o64 } else { o32 }) }

    /// Lift one non-control-flow instruction (control flow is handled in func.rs, except
    /// that condition evaluation helpers live here).
    pub fn lift(&mut self, w: u32, pc: u64) {
        self.begin_insn();
        match bits(w, 28, 25) {
            8 | 9 => self.dp_imm(w, pc),
            10 | 11 => self.system(w),
            4 | 6 | 12 | 14 => self.ldst(w, pc),
            5 | 13 => self.dp_reg(w),
            7 | 15 => self.fp_simd(w),
            _ => self.unimplemented(w),
        }
    }
    pub fn branch_cond(&mut self, w: u32) {
        self.begin_insn();
        self.side = true;
        let rt = bits(w, 4, 0);
        match w >> 24 {
            0x54 => self.cond(bits(w, 3, 0)),
            0x34 | 0x35 => { self.gw(rt); if !bit(w, 24) { self.o(I32_EQZ) } }
            0xb4 | 0xb5 => { self.gx(rt); self.o(I64_EQZ); if bit(w, 24) { self.o(I32_EQZ) } }
            _ => {
                let b = (bits(w, 31, 31) << 5) | bits(w, 23, 19);
                if b < 32 { self.gw(rt); if b == 31 { self.ic(0); self.o(if bit(w, 24) { I32_LT_S } else { I32_GE_S }); return; } self.ic((1u32 << b) as i32); self.o(I32_AND); if !bit(w, 24) { self.o(I32_EQZ) } }
                else { self.gx(rt); if b == 63 { self.lc(0); self.o(if bit(w, 24) { I64_LT_S } else { I64_GE_S }); return; } self.lc((1u64 << b) as i64); self.o(I64_AND); self.o(I64_EQZ); if bit(w, 24) { self.o(I32_EQZ) } }
            }
        }
    }

    fn system(&mut self, w: u32) {
        if w >> 22 != 0x354 { self.unimplemented(w); return; }
        let rt = bits(w, 4, 0);
        if w & 0xfffff01f == 0xd503201f { return } // hints (nop, bti, pac*)
        if w & 0xfffff000 == 0xd5033000 { self.side = true; if bits(w, 7, 5) >= 4 && bits(w, 7, 5) != 6 { self.fence() } return }
        match w & 0xffffffe0 {
            0xd53bd040 => { self.gget(G_TP); self.sx(rt) }
            0xd51bd040 => { self.side = true; self.gx(rt); self.gset(G_TP) }
            0xd53b4400 | 0xd53b4420 => { self.lc(0); self.sx(rt) }
            0xd51b4400 | 0xd51b4420 => {}
            0xd53b00e0 => { self.setk(true, rt, 16) } // DCZID: DC ZVA prohibited
            0xd53b0020 => { self.setk(true, rt, 0x8444c004) } // CTR_EL0
            0xd53be000 => { self.setk(true, rt, 1_000_000_000) } // CNTFRQ
            0xd50b7520 | 0xd50b7b20 | 0xd50b7a20 | 0xd50b7e20 => {} // cache maintenance
            _ => self.unimplemented(w),
        }
    }

    fn dp_imm(&mut self, w: u32, pc: u64) {
        let sf = bit(w, 31);
        let (rd, rn) = (bits(w, 4, 0), bits(w, 9, 5));
        match bits(w, 28, 23) {
            0b100000 | 0b100001 => {
                let imm = sext((bits(w, 23, 5) << 2) | bits(w, 30, 29), 21);
                let v = if sf { (pc & !0xfff).wrapping_add((imm << 12) as u64) } else { pc.wrapping_add(imm as u64) };
                self.setk(true, rd, v);
            }
            0b100010 => {
                let mut imm = bits(w, 21, 10) as i64;
                if bit(w, 22) { imm <<= 12 }
                let sub = bit(w, 30);
                if bit(w, 29) {
                    // adds x, #imm == subs x, #-imm except for imm == 0
                    if !sub && imm == 0 { // C=0 V=0
                        self.gs_(sf, rn); let t = self.tmp(if sf { I64 } else { I32 }); self.ltee(t); self.s(sf, rd); self.lget(t);
                        self.setflags(if sf { FK::Log64 } else { FK::Log32 }, Some(0), None); return;
                    }
                    let k = if sub { imm } else { -imm };
                    let fk = if sf { FK::Sub64 } else { FK::Sub32 };
                    if rd == 31 { self.gs_(sf, rn); self.setflags(fk, Some(k), None); return }
                    let t = self.tmp(if sf { I64 } else { I32 });
                    self.gs_(sf, rn); self.ltee(t); self.c(sf, k); self.ob(sf, I32_SUB, I64_SUB); self.s(sf, rd);
                    self.lget(t); self.setflags(fk, Some(k), None);
                    return;
                }
                let k = if sub { -imm } else { imm };
                if rn != 31 && rd != 31 { if let Some(c) = self.kx[rn as usize] { self.setk(sf, rd, c.wrapping_add(k as u64)); return } }
                if rn == 31 && rd == 31 { self.gsp(); if k != 0 { self.ic(k as i32); self.o(I32_ADD) } self.lset(0); self.side = true; return }
                if rn == 31 { self.gsp(); if k != 0 { self.ic(k as i32); self.o(I32_ADD) } if sf { self.o(I64_EXT_U) } self.s(sf, rd); return }
                if rd == 31 { self.gw(rn); if k != 0 { self.ic(k as i32); self.o(I32_ADD) } self.lset(0); self.side = true; return }
                self.gs_(sf, rn);
                if k != 0 { self.c(sf, k); self.ob(sf, I32_ADD, I64_ADD) }
                self.ss_(sf, rd);
            }
            0b100100 => {
                let opc = bits(w, 30, 29);
                let Some((m, _)) = decode_bitmask(bits(w, 22, 22), bits(w, 21, 16), bits(w, 15, 10), sf) else { self.unimplemented(w); return };
                if opc == 1 && rn == 31 { if rd != 31 { self.setk(sf, rd, m); return } }
                self.g(sf, rn); self.c(sf, m as i64);
                self.ob(sf, [I32_AND, I32_OR, I32_XOR, I32_AND][opc as usize], [I64_AND, I64_OR, I64_XOR, I64_AND][opc as usize]);
                if opc == 3 { self.logflags(sf, rd) } else { self.ss_(sf, rd) }
            }
            0b100101 => {
                let hw = bits(w, 22, 21) * 16;
                let imm = (bits(w, 20, 5) as u64) << hw;
                match bits(w, 30, 29) {
                    0 => self.setk(sf, rd, if sf { !imm } else { !imm & 0xffff_ffff }),
                    2 => self.setk(sf, rd, imm),
                    3 => {
                        let m = !(0xffffu64 << hw);
                        if rd == 31 { return }
                        if let Some(k) = self.kx[rd as usize] { self.setk(sf, rd, (k & m) | imm); return }
                        self.g(sf, rd); self.c(sf, m as i64); self.ob(sf, I32_AND, I64_AND); self.c(sf, imm as i64); self.ob(sf, I32_OR, I64_OR); self.s(sf, rd);
                    }
                    _ => self.unimplemented(w),
                }
            }
            0b100110 => self.bitfield(w, sf, rd, rn),
            0b100111 => {
                let (rm, lsb) = (bits(w, 20, 16), bits(w, 15, 10));
                let n = if sf { 64 } else { 32 };
                if rm == rn { self.g(sf, rn); self.c(sf, lsb as i64); self.ob(sf, I32_ROTR, I64_ROTR) }
                else if lsb == 0 { self.g(sf, rm) }
                else {
                    self.g(sf, rm); self.c(sf, lsb as i64); self.ob(sf, I32_SHR_U, I64_SHR_U);
                    self.g(sf, rn); self.c(sf, (n - lsb) as i64); self.ob(sf, I32_SHL, I64_SHL); self.ob(sf, I32_OR, I64_OR);
                }
                self.s(sf, rd);
            }
            _ => self.unimplemented(w),
        }
    }
    fn logflags(&mut self, sf: bool, rd: u32) {
        let fk = if sf { FK::Log64 } else { FK::Log32 };
        if rd != 31 { let t = self.tmp(if sf { I64 } else { I32 }); self.ltee(t); self.s(sf, rd); self.lget(t) }
        self.setflags(fk, Some(0), None);
    }
    fn bitfield(&mut self, w: u32, sf: bool, rd: u32, rn: u32) {
        let (opc, r, s) = (bits(w, 30, 29), bits(w, 21, 16), bits(w, 15, 10));
        let n = if sf { 64 } else { 32 };
        let width = s + 1;
        match opc {
            2 => {
                if s >= r {
                    self.g(sf, rn);
                    if s == n - 1 { self.c(sf, r as i64); self.ob(sf, I32_SHR_U, I64_SHR_U) }
                    else {
                        if r > 0 { self.c(sf, r as i64); self.ob(sf, I32_SHR_U, I64_SHR_U) }
                        self.c(sf, ((1u64 << (width - r)) - 1) as i64); self.ob(sf, I32_AND, I64_AND);
                    }
                } else { // ubfiz / lsl
                    let lsb = n - r;
                    self.g(sf, rn);
                    if s + lsb < n - 1 { self.c(sf, ((1u64 << width) - 1) as i64); self.ob(sf, I32_AND, I64_AND) }
                    self.c(sf, lsb as i64); self.ob(sf, I32_SHL, I64_SHL);
                }
                self.s(sf, rd);
            }
            0 => {
                if r == 0 && s == 31 && sf { self.gw(rn); self.o(I64_EXT_S) }
                else if r == 0 && s == 7 { if sf { self.gx(rn); self.o(I64_EXT8_S) } else { self.gw(rn); self.o(I32_EXT8_S) } }
                else if r == 0 && s == 15 { if sf { self.gx(rn); self.o(I64_EXT16_S) } else { self.gw(rn); self.o(I32_EXT16_S) } }
                else if sf && s < 32 && r > s && 64 - r + width <= 64 && s == 31 { // sxtw + shift
                    self.gw(rn); self.o(I64_EXT_S); self.lc((64 - r) as i64); self.o(I64_SHL);
                }
                else {
                    self.g(sf, rn);
                    if s != n - 1 || s < r { self.c(sf, (n - 1 - s) as i64); self.ob(sf, I32_SHL, I64_SHL) }
                    // now field top at bit n-1; for s>=r shift right by n-1-s+r ; else by n-1-s-(n-r)
                    let sh = if s >= r { n - 1 - s + r } else { (n - 1 - s) - (n - r) };
                    self.c(sf, sh as i64); self.ob(sf, I32_SHR_S, I64_SHR_S);
                }
                self.s(sf, rd);
            }
            _ => { // bfm
                if rd == 31 { return }
                let (mask, l, rr);
                if s >= r { mask = if width - r >= 64 { !0u64 } else { (1u64 << (width - r)) - 1 }; l = 0; rr = r } // bfxil
                else { let lsb = n - r; mask = ((1u64 << width) - 1) << lsb; l = lsb; rr = 0 }
                self.g(sf, rd); self.c(sf, !mask as i64); self.ob(sf, I32_AND, I64_AND);
                self.g(sf, rn);
                if l > 0 { self.c(sf, l as i64); self.ob(sf, I32_SHL, I64_SHL) }
                if rr > 0 { self.c(sf, rr as i64); self.ob(sf, I32_SHR_U, I64_SHR_U) }
                self.c(sf, mask as i64); self.ob(sf, I32_AND, I64_AND); self.ob(sf, I32_OR, I64_OR);
                self.s(sf, rd);
            }
        }
    }

    fn dp_reg(&mut self, w: u32) {
        let sf = bit(w, 31);
        let t = if sf { I64 } else { I32 };
        let (rd, rn, rm) = (bits(w, 4, 0), bits(w, 9, 5), bits(w, 20, 16));
        match bits(w, 28, 24) {
            0b01010 => {
                let (opc, n) = (bits(w, 30, 29), bit(w, 21));
                let (ty, amt) = (bits(w, 23, 22), bits(w, 15, 10));
                if opc == 1 && rn == 31 && !n { // mov / shift
                    if amt == 0 { if rm == 31 { self.setk(sf, rd, 0); return } if let Some(k) = self.kx[rm as usize] { self.setk(sf, rd, k); return } }
                    self.shifted(sf, rm, ty, amt); self.s(sf, rd); return;
                }
                if opc == 1 && rn == 31 { self.shifted(sf, rm, ty, amt); self.c(sf, -1); self.ob(sf, I32_XOR, I64_XOR); self.s(sf, rd); return }
                if opc == 3 && rn == rm && !n && amt == 0 { self.g(sf, rn); self.logflags(sf, rd); return }
                self.g(sf, rn); self.shifted(sf, rm, ty, amt);
                if n { self.c(sf, -1); self.ob(sf, I32_XOR, I64_XOR) }
                self.ob(sf, [I32_AND, I32_OR, I32_XOR, I32_AND][opc as usize], [I64_AND, I64_OR, I64_XOR, I64_AND][opc as usize]);
                if opc == 3 { self.logflags(sf, rd) } else { self.s(sf, rd) }
            }
            0b01011 => {
                let (sub, fl) = (bit(w, 30), bit(w, 29));
                let extd = bit(w, 21);
                if !fl {
                    if extd { self.gs_(sf, rn) } else if rn == 31 && sub { self.c(sf, 0) } else { self.g(sf, rn) }
                    if extd { self.ext(sf, rm, bits(w, 15, 13), bits(w, 12, 10)) } else { self.shifted(sf, rm, bits(w, 23, 22), bits(w, 15, 10)) }
                    self.ob(sf, if sub { I32_SUB } else { I32_ADD }, if sub { I64_SUB } else { I64_ADD });
                    if extd { self.ss_(sf, rd) } else { self.s(sf, rd) }
                    return;
                }
                if extd { self.gs_(sf, rn) } else { self.g(sf, rn) }
                let fk = match (sub, sf) { (true, true) => FK::Sub64, (true, false) => FK::Sub32, (false, true) => FK::Add64, _ => FK::Add32 };
                let bc = if !extd && rm != 31 && bits(w, 15, 10) == 0 { self.kx[rm as usize] } else if !extd && rm == 31 { Some(0) } else { None };
                if rd == 31 {
                    if let Some(k) = bc { self.setflags(fk, Some(if sf { k as i64 } else { k as i32 as i64 }), None); return }
                    if extd { self.ext(sf, rm, bits(w, 15, 13), bits(w, 12, 10)) } else { self.shifted(sf, rm, bits(w, 23, 22), bits(w, 15, 10)) }
                    self.setflags(fk, None, None);
                    return;
                }
                let (a, b) = (self.tmp(t), self.tmp(t));
                self.lset(a);
                if extd { self.ext(sf, rm, bits(w, 15, 13), bits(w, 12, 10)) } else { self.shifted(sf, rm, bits(w, 23, 22), bits(w, 15, 10)) }
                self.lset(b);
                self.lget(a); self.lget(b); self.ob(sf, if sub { I32_SUB } else { I32_ADD }, if sub { I64_SUB } else { I64_ADD }); self.s(sf, rd);
                self.lget(a); self.lget(b); self.setflags(fk, None, None);
            }
            0b11010 => match bits(w, 23, 21) {
                0 if bits(w, 15, 10) == 0 => { // adc/sbc
                    let (sub, fl) = (bit(w, 30), bit(w, 29));
                    let ct = self.tmp(I32);
                    self.cond(2); self.lset(ct);
                    let (a, b, r) = (self.tmp(t), self.tmp(t), self.tmp(t));
                    self.g(sf, rn); self.lset(a);
                    self.g(sf, rm); if sub { self.c(sf, -1); self.ob(sf, I32_XOR, I64_XOR) } self.lset(b);
                    self.lget(a); self.lget(b); self.ob(sf, I32_ADD, I64_ADD); self.lget(ct); if sf { self.o(I64_EXT_U) } self.ob(sf, I32_ADD, I64_ADD);
                    self.ltee(r); self.s(sf, rd);
                    if fl { self.adcflags(sf, a, b, r, ct) }
                }
                2 => { // ccmp
                    let (sub, imm, c, nzcv) = (bit(w, 30), bit(w, 11), bits(w, 15, 12), bits(w, 3, 0) as u8);
                    let ct = self.tmp(I32);
                    self.cond(c); self.lset(ct);
                    let fk = match (sub, sf) { (true, true) => FK::Sub64, (true, false) => FK::Sub32, (false, true) => FK::Add64, _ => FK::Add32 };
                    self.g(sf, rn);
                    if imm {
                        let k = rm as i64;
                        let (fk, k) = if !sub && k != 0 { (if sf { FK::Sub64 } else { FK::Sub32 }, -k) } else { (fk, k) };
                        self.setflags(fk, Some(k), Some((ct, nzcv)))
                    } else { self.g(sf, rm); self.setflags(fk, None, Some((ct, nzcv))) }
                }
                4 => { // csel
                    let (op, o2, c) = (bit(w, 30), bit(w, 10), bits(w, 15, 12));
                    if rn == 31 && rm == 31 && (op ^ o2) { // cset / csetm
                        self.cond(c ^ 1); // value is (else) when !cond
                        if op && !o2 { if sf { self.o(I64_EXT_U); let x = self.tmp(I64); self.lset(x); self.lc(0); self.lget(x); self.o(I64_SUB); self.sx(rd) } else { let x = self.tmp(I32); self.lset(x); self.ic(0); self.lget(x); self.o(I32_SUB); self.sw(rd) } }
                        else { self.sw(rd) }
                        return;
                    }
                    self.g(sf, rn);
                    match (op, o2) {
                        (false, false) => self.g(sf, rm),
                        (false, true) => { self.g(sf, rm); self.c(sf, 1); self.ob(sf, I32_ADD, I64_ADD) }
                        (true, false) => { self.g(sf, rm); self.c(sf, -1); self.ob(sf, I32_XOR, I64_XOR) }
                        (true, true) => { self.c(sf, 0); self.g(sf, rm); self.ob(sf, I32_SUB, I64_SUB) }
                    }
                    self.cond(c); self.o(SELECT); self.s(sf, rd);
                }
                6 if !bit(w, 30) => match bits(w, 15, 10) {
                    2 | 3 => {
                        let (a, b) = (self.tmp(t), self.tmp(t));
                        let signed = bits(w, 15, 10) == 3;
                        self.g(sf, rn); self.lset(a); self.g(sf, rm); self.ltee(b); self.ob(sf, I32_EQZ, I64_EQZ);
                        self.oo(&[IF, t]); self.c(sf, 0); self.o(ELSE);
                        if signed {
                            self.lget(b); self.c(sf, -1); self.ob(sf, I32_EQ, I64_EQ); self.oo(&[IF, t]); self.c(sf, 0); self.lget(a); self.ob(sf, I32_SUB, I64_SUB); self.o(ELSE);
                            self.lget(a); self.lget(b); self.ob(sf, I32_DIV_S, I64_DIV_S); self.o(END);
                        } else { self.lget(a); self.lget(b); self.ob(sf, I32_DIV_U, I64_DIV_U) }
                        self.o(END); self.s(sf, rd);
                    }
                    8..=11 => {
                        let k = (bits(w, 15, 10) - 8) as usize;
                        self.g(sf, rn); self.g(sf, rm); self.ob(sf, [I32_SHL, I32_SHR_U, I32_SHR_S, I32_ROTR][k], [I64_SHL, I64_SHR_U, I64_SHR_S, I64_ROTR][k]); self.s(sf, rd);
                    }
                    _ => self.unimplemented(w),
                },
                6 => match bits(w, 15, 10) {
                    _ if bits(w, 20, 16) != 0 => { if bits(w, 20, 16) != 1 { self.unimplemented(w) } } // pac: leave value
                    0 => { if sf { self.gx(rn); self.helper(H_RBIT64); self.sx(rd) } else { self.gw(rn); self.o(I64_EXT_U); self.helper(H_RBIT64); self.lc(32); self.o(I64_SHR_U); self.o(I32_WRAP); self.sw(rd) } }
                    1 => { // rev16
                        let a = self.tmp(t);
                        self.g(sf, rn); self.ltee(a); self.c(sf, 8); self.ob(sf, I32_SHR_U, I64_SHR_U); self.c(sf, 0x00ff00ff_00ff00ff); self.ob(sf, I32_AND, I64_AND);
                        self.lget(a); self.c(sf, 8); self.ob(sf, I32_SHL, I64_SHL); self.c(sf, 0xff00ff00_ff00ff00u64 as i64); self.ob(sf, I32_AND, I64_AND); self.ob(sf, I32_OR, I64_OR); self.s(sf, rd);
                    }
                    2 if !sf => { self.gw(rn); self.rev32(); self.sw(rd) }
                    2 => { self.gx(rn); self.simd(0x12); self.vc(0); self.shuf([3, 2, 1, 0, 7, 6, 5, 4, 0, 0, 0, 0, 0, 0, 0, 0]); self.simdl(0x1d, 0); self.sx(rd) }
                    3 => { self.gx(rn); self.simd(0x12); self.vc(0); self.shuf([7, 6, 5, 4, 3, 2, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0]); self.simdl(0x1d, 0); self.sx(rd) }
                    4 => { self.g(sf, rn); self.ob(sf, I32_CLZ, I64_CLZ); self.s(sf, rd) }
                    5 => { // cls = clz(x ^ (x>>s 1)) - 1
                        let a = self.tmp(t);
                        self.g(sf, rn); self.ltee(a); self.lget(a); self.c(sf, 1); self.ob(sf, I32_SHR_S, I64_SHR_S); self.ob(sf, I32_XOR, I64_XOR); self.ob(sf, I32_CLZ, I64_CLZ); self.c(sf, 1); self.ob(sf, I32_SUB, I64_SUB); self.s(sf, rd);
                    }
                    _ => self.unimplemented(w),
                },
                _ => self.unimplemented(w),
            },
            0b11011 => {
                let ra = bits(w, 14, 10);
                let o0 = bit(w, 15);
                match bits(w, 23, 21) {
                    0 => {
                        if ra != 31 { self.g(sf, ra) } else if o0 { self.c(sf, 0) }
                        self.g(sf, rn); self.g(sf, rm); self.ob(sf, I32_MUL, I64_MUL);
                        if o0 { self.ob(sf, I32_SUB, I64_SUB) } else if ra != 31 { self.ob(sf, I32_ADD, I64_ADD) }
                        self.s(sf, rd);
                    }
                    1 | 5 => {
                        let e = if bits(w, 23, 21) == 1 { I64_EXT_S } else { I64_EXT_U };
                        if ra != 31 { self.gx(ra) } else if o0 { self.lc(0) }
                        self.gw(rn); self.o(e); self.gw(rm); self.o(e); self.o(I64_MUL);
                        if o0 { self.o(I64_SUB) } else if ra != 31 { self.o(I64_ADD) }
                        self.sx(rd);
                    }
                    2 => { self.gx(rn); self.gx(rm); self.helper(H_SMULH); self.sx(rd) }
                    6 => { self.gx(rn); self.gx(rm); self.helper(H_UMULH); self.sx(rd) }
                    _ => self.unimplemented(w),
                }
            }
            _ => self.unimplemented(w),
        }
    }
    fn adcflags(&mut self, sf: bool, a: u32, b: u32, r: u32, _c: u32) {
        // Express result flags as an nzcv constant-free materialisation: carry = maj(a,b,~r) top bit, overflow = (a^r)&(b^r)
        // Reuse ccmp-free Mat path: compute nzcv into the shared local through a synthetic web entry.
        self.raw_nzcv(sf, a, b, r);
    }
    fn raw_nzcv(&mut self, sf: bool, a: u32, b: u32, r: u32) {
        let top = |s: &mut B| { if sf { s.lc(63); s.o(I64_SHR_U); s.o(I32_WRAP) } else { s.ic(31); s.o(I32_SHR_U) } };
        self.lget(r); top(self); self.ic(3); self.o(I32_SHL);
        self.lget(r); self.ob(sf, I32_EQZ, I64_EQZ); self.ic(2); self.o(I32_SHL); self.o(I32_OR);
        self.lget(a); self.lget(b); self.ob(sf, I32_AND, I64_AND);
        self.lget(a); self.lget(b); self.ob(sf, I32_OR, I64_OR); self.lget(r); self.c(sf, -1); self.ob(sf, I32_XOR, I64_XOR); self.ob(sf, I32_AND, I64_AND);
        self.ob(sf, I32_OR, I64_OR); top(self); self.ic(1); self.o(I32_SHL); self.o(I32_OR);
        self.lget(a); self.lget(r); self.ob(sf, I32_XOR, I64_XOR); self.lget(b); self.lget(r); self.ob(sf, I32_XOR, I64_XOR); self.ob(sf, I32_AND, I64_AND); top(self); self.o(I32_OR);
        self.setflags_mat();
    }
    fn rev32(&mut self) {
        let a = self.tmp(I32);
        self.ltee(a); self.ic(8); self.o(I32_ROTR); self.ic(0xff00ff00u32 as i32); self.o(I32_AND);
        self.lget(a); self.ic(24); self.o(I32_ROTR); self.ic(0x00ff00ff); self.o(I32_AND); self.o(I32_OR);
    }

    // ------------------------------------------------------------------ memory
    fn ldst(&mut self, w: u32, pc: u64) {
        let size = bits(w, 31, 30);
        let v = bit(w, 26);
        match bits(w, 29, 28) {
            0 if !v => { if bits(w, 27, 24) == 8 { self.exclusive(w) } else { self.unimplemented(w) } }
            0 => self.simd_struct(w),
            1 => {
                if bit(w, 24) { if !bit(w, 21) && !v && bits(w, 11, 10) == 0 { self.ldapur(w) } else { self.unimplemented(w) } return }
                // literal
                let a = pc.wrapping_add((sext(bits(w, 23, 5), 19) * 4) as u64);
                let rt = bits(w, 4, 0);
                self.ic(a as i32);
                match (size, v) {
                    (0, false) => { self.mem(I32_LOAD, 0); self.sw(rt) }
                    (1, false) => { self.mem(I64_LOAD, 0); self.sx(rt) }
                    (2, false) => { self.mem(I64_LOAD32_S, 0); self.sx(rt) }
                    (0, true) => self.load_s(rt, 0),
                    (1, true) => self.load_d(rt, 0),
                    (2, true) => { self.vmem(0, 0); self.sq(rt) }
                    _ => self.o(DROP),
                }
            }
            2 => self.pair(w),
            _ => {
                let rn = bits(w, 9, 5);
                if bit(w, 24) {
                    let sz = if v && bit(w, 23) { 4 } else { size };
                    let off = (bits(w, 21, 10) as i64) << sz;
                    self.single(w, rn, off, None);
                } else if !bit(w, 21) {
                    let imm = sext(bits(w, 20, 12), 9);
                    match bits(w, 11, 10) {
                        0 | 2 => self.single(w, rn, imm, None),
                        1 => self.single(w, rn, 0, Some(imm)),
                        _ => { // pre-index: writeback value equals the access address
                            if self.is_prfm(w) { return }
                            self.preindex(w, rn, imm);
                        }
                    }
                } else if bits(w, 11, 10) == 2 { self.regoff(w, rn) }
                else if bits(w, 11, 10) == 0 { self.atomic(w) }
                else { self.unimplemented(w) }
            }
        }
    }
    fn is_prfm(&self, w: u32) -> bool { !bit(w, 26) && bits(w, 31, 30) == 3 && bits(w, 23, 22) >= 2 }
    /// access with address computed onto the stack by `push`
    fn access(&mut self, w: u32, off: u32) {
        let (size, v, opc, rt) = (bits(w, 31, 30), bit(w, 26), bits(w, 23, 22), bits(w, 4, 0));
        if v {
            let sz = if opc & 2 != 0 { 4 } else { size };
            if opc & 1 == 1 {
                match sz {
                    0 => { self.mem(I32_LOAD8_U, off); let t = self.tmp(I32); self.lset(t); self.vc(0); self.lget(t); self.simdl(0x17, 0); self.sq(rt) }
                    1 => { self.mem(I32_LOAD16_U, off); let t = self.tmp(I32); self.lset(t); self.vc(0); self.lget(t); self.simdl(0x1a, 0); self.sq(rt) }
                    2 => self.load_s(rt, off),
                    3 => self.load_d(rt, off),
                    _ => { self.vmem(0, off); self.sq(rt) }
                }
            } else {
                self.side = true;
                match sz {
                    0 => { self.gv64(rt); self.vmeml(0x58, off, 0) }
                    1 => { self.gv64(rt); self.vmeml(0x59, off, 0) }
                    2 => { self.gs(rt); self.mem(F32_STORE, off) }
                    3 => { self.gd(rt); self.mem(F64_STORE, off) }
                    _ => { self.gq(rt); self.vmem(11, off) }
                }
            }
            return;
        }
        match opc {
            0 => { self.side = true; match size { 0 => { self.gw(rt); self.mem(I32_STORE8, off) } 1 => { self.gw(rt); self.mem(I32_STORE16, off) } 2 => { self.gw(rt); self.mem(I32_STORE, off) } _ => { self.gx(rt); self.mem(I64_STORE, off) } } }
            1 => match size { 0 => { self.mem(I32_LOAD8_U, off); self.sw(rt) } 1 => { self.mem(I32_LOAD16_U, off); self.sw(rt) } 2 => { self.mem(I32_LOAD, off); self.sw(rt) } _ => { self.mem(I64_LOAD, off); self.sx(rt) } },
            2 => { self.mem([I64_LOAD8_S, I64_LOAD16_S, I64_LOAD32_S, 0][size as usize], off); self.sx(rt) }
            _ => { self.mem([I32_LOAD8_S, I32_LOAD16_S, 0, 0][size as usize], off); self.sw(rt) }
        }
    }
    fn single(&mut self, w: u32, rn: u32, off: i64, post: Option<i64>) {
        if self.is_prfm(w) { return }
        if self.skipst & 1 != 0 { if let Some(imm) = post { self.writeback(rn, imm) } self.side = true; return }
        let is_load = bits(w, 23, 22) & 1 == 1 || (!bit(w, 26) && bits(w, 23, 22) != 0);
        if let Some(imm) = post {
            // base must be updated after the address was captured, load target may not alias base
            if is_load && rn != 31 { let t = self.tmp(I32); let o = self.addr(rn, 0); self.ltee(t); self.o(DROP); self.writeback(rn, imm); self.lget(t); self.access(w, o); return }
            let c0 = self.code.len(); let o = self.addr(rn, 0); self.access(w, o); if is_load && self.last_dead() { self.code.truncate(c0) } let s = self.side; self.writeback(rn, imm); self.side |= s; return;
        }
        let o = self.addr(rn, off);
        self.access(w, o);
    }
    fn preindex(&mut self, w: u32, rn: u32, imm: i64) {
        if self.skipst & 1 != 0 { self.writeback(rn, imm); self.side = true; return }
        let is_load = bits(w, 23, 22) & 1 == 1 || (!bit(w, 26) && bits(w, 23, 22) != 0);
        if is_load || rn == 31 { self.writeback(rn, imm); let s = self.side; let o = self.addr(rn, 0); self.access(w, o); self.side |= s; }
        else { let o = self.addr(rn, imm); self.access(w, o); self.writeback(rn, imm); self.side = true; }
    }
    fn regoff(&mut self, w: u32, rn: u32) {
        if self.is_prfm(w) { return }
        let (rm, opt, s) = (bits(w, 20, 16), bits(w, 15, 13), bit(w, 12));
        let sz = if bit(w, 26) && bit(w, 23) { 4 } else { bits(w, 31, 30) };
        let sh = if s { sz } else { 0 };
        // 32-bit address arithmetic: extension kind is irrelevant modulo 2^32
        let _ = opt;
        let mut off = 0;
        if rn != 31 && self.kx[rn as usize].map_or(false, |k| k < 0x7fff_ffff) && opt != 6 && opt != 2 && false { off = self.kx[rn as usize].unwrap() as u32 }
        else if rn == 31 { self.gsp() } else { self.gw(rn) }
        self.gw(rm);
        if sh > 0 { self.ic(sh as i32); self.o(I32_SHL) }
        self.o(I32_ADD);
        self.access(w, { let o = off; off = 0; let _ = off; o });
    }
    fn pair(&mut self, w: u32) {
        let (opc, v, ty, l) = (bits(w, 31, 30), bit(w, 26), bits(w, 24, 23), bit(w, 22));
        let (rt, rn, rt2) = (bits(w, 4, 0), bits(w, 9, 5), bits(w, 14, 10));
        let sz = if v { 2 + opc } else { 2 + (opc >> 1) };
        let imm = sext(bits(w, 21, 15), 7) << sz;
        let step = 1i64 << sz;
        let (wb, off) = match ty { 1 => (true, 0), 3 => (true, imm), _ => (false, imm) };
        if !l { self.side = true }
        let pre_wb = wb && rn == 31 && ty == 3;
        let mut off = off;
        if pre_wb { self.writeback(31, imm); off = 0 }
        if l {
            if v {
                // vector loads never alias the base
                for (i, r) in [(0, rt), (1, rt2)] {
                    let c0 = self.code.len(); let o = self.addr(rn, off + i * step);
                    match opc { 0 => self.load_s(r, o), 1 => self.load_d(r, o), _ => { self.vmem(0, o); self.sq(r) } }
                    if self.last_dead() { self.code.truncate(c0) }
                }
            } else {
                let sx = opc != 0;
                let lop = match opc { 0 => I32_LOAD, 1 => I64_LOAD32_S, _ => I64_LOAD };
                if rt == rn && !wb { // capture first into temp
                    let t = self.tmp(if sx { I64 } else { I32 });
                    let o = self.addr(rn, off); self.mem(lop, o); self.lset(t);
                    let o = self.addr(rn, off + step); self.mem(lop, o); self.s(sx, rt2);
                    self.lget(t); self.s(sx, rt);
                } else {
                    let c0 = self.code.len(); let o = self.addr(rn, off); self.mem(lop, o); self.s(sx, rt); if rt != 31 && self.last_dead() { self.code.truncate(c0) }
                    let c0 = self.code.len(); let o = self.addr(rn, off + step); self.mem(lop, o); self.s(sx, rt2); if rt2 != 31 && self.last_dead() { self.code.truncate(c0) }
                }
            }
        } else {
            for (i, r) in [(0, rt), (1, rt2)] {
                if self.skipst >> i & 1 != 0 { continue }
                let o = self.addr(rn, off + i * step);
                match (v, opc) {
                    (false, 0) => { self.gw(r); self.mem(I32_STORE, o) }
                    (false, _) => { self.gx(r); self.mem(I64_STORE, o) }
                    (true, 0) => { self.gs(r); self.mem(F32_STORE, o) }
                    (true, 1) => { self.gd(r); self.mem(F64_STORE, o) }
                    _ => { self.gq(r); self.vmem(11, o) }
                }
            }
        }
        if wb && !pre_wb { self.writeback(rn, imm) }
        if !l { self.side = true }
    }
    fn ldapur(&mut self, w: u32) {
        let rn = bits(w, 9, 5);
        let imm = sext(bits(w, 20, 12), 9);
        self.side = true;
        if bits(w, 23, 22) == 0 { self.fence() }
        let o = self.addr(rn, imm); self.access(w, o); self.side = true;
        if bits(w, 23, 22) != 0 { self.fence() }
    }
    fn aload(&mut self, size: u32, off: u32) { self.atom([0x12, 0x13, 0x10, 0x11][size as usize], size as u8, off) }
    fn arg(&mut self, size: u32, r: u32) { if size == 3 { self.gx(r) } else { self.gw(r) } }
    fn mask(&mut self, size: u32) { if size == 0 { self.ic(0xff); self.o(I32_AND) } else if size == 1 { self.ic(0xffff); self.o(I32_AND) } }
    fn exclusive(&mut self, w: u32) {
        self.side = true;
        let size = bits(w, 31, 30);
        let (rs, rt2, rn, rt) = (bits(w, 20, 16), bits(w, 14, 10), bits(w, 9, 5), bits(w, 4, 0));
        let (o2, l, o1) = (bit(w, 23), bit(w, 22), bit(w, 21));
        let _ = rt2;
        match (o2, o1) {
            (true, false) => { // ldar / stlr
                let o = self.addr(rn, 0);
                if l { self.aload(size, o); self.s(size == 3, rt) } else { self.arg(size, rt); self.atom([0x19, 0x1a, 0x17, 0x18][size as usize], size as u8, o) }
            }
            (true, true) => { // cas
                let o = self.addr(rn, 0); self.arg(size, rs); self.mask(size); self.arg(size, rt); self.mask(size);
                self.atom([0x4a, 0x4b, 0x48, 0x49][size as usize], size as u8, o); self.s(size == 3, rs);
            }
            (false, false) => {
                if self.emit && self.mon == u32::MAX { self.mon = self.new_local(I64) }
                let m = self.mon;
                if !l && self.pop != Pop::No { self.pop_store(rs, rn, rt) }
                else if l { let o = self.addr(rn, 0); self.aload(size, o); if size != 3 { self.o(I64_EXT_U) } self.ltee(m); self.sx(rt) }
                else {
                    let o = self.addr(rn, 0); self.lget(m); if size != 3 { self.o(I32_WRAP) } self.arg(size, rt); self.mask(size);
                    self.atom([0x4a, 0x4b, 0x48, 0x49][size as usize], size as u8, o);
                    self.lget(m); if size != 3 { self.o(I32_WRAP) } self.ob(size == 3, I32_NE, I64_NE); self.sw(rs);
                }
            }
            _ => self.unimplemented(w),
        }
    }
    /// The stlxr that takes a node off a lock-free list. A cmpxchg alone would succeed when the head was popped and pushed back since the
    /// ldaxr, with a next pointer that is out of date. So removals take turns, and next is read again once the node is known to be the head.
    fn pop_store(&mut self, rs: u32, rn: u32, rt: u32) {
        let (a, n, st, m) = (self.tmp(I32), self.tmp(I64), self.tmp(I32), self.mon);
        let o = self.addr(rn, 0); if o != 0 { self.ic(o as i32); self.o(I32_ADD) } self.lset(a);
        self.gx(rt); self.lset(n); self.ic(1); self.lset(st);
        self.oo(&[LOOP, 0x40]); self.lget(a); self.ic(0xfc0); self.o(I32_AND); self.ic(1); self.atom(0x41, 2, POP_LOCKS); self.o(BR_IF); self.u(0); self.o(END);
        if self.pop == Pop::Node {
            self.lget(a); self.aload(3, 0); self.lget(m); self.o(I64_EQ); self.oo(&[IF, 0x40]);
            self.lget(m); self.o(I32_WRAP); self.aload(3, 0); self.lget(n); self.o(I64_EQ); self.oo(&[IF, 0x40]);
        }
        self.lget(a); self.lget(m); self.lget(n); self.atom(0x49, 3, 0); self.lget(m); self.o(I64_NE); self.lset(st);
        if self.pop == Pop::Node { self.oo(&[END, END]) }
        self.lget(a); self.ic(0xfc0); self.o(I32_AND); self.ic(0); self.atom(0x17, 2, POP_LOCKS);
        self.lget(st); self.sw(rs);
    }
    fn atomic(&mut self, w: u32) {
        self.side = true;
        let size = bits(w, 31, 30);
        let (rs, o3, opc, rn, rt) = (bits(w, 20, 16), bit(w, 15), bits(w, 14, 12), bits(w, 9, 5), bits(w, 4, 0));
        let ix = [2usize, 3, 0, 1][size as usize]; // order in opcode table: i32,i64,i32.8,i32.16
        let sf = size == 3;
        if o3 && opc == 4 { let o = self.addr(rn, 0); self.aload(size, o); self.s(sf, rt); return } // ldapr
        let base = match (o3, opc) { (true, 0) => 0x41, (false, 0) => 0x1e, (false, 1) => 0x2c, (false, 2) => 0x3a, (false, 3) => 0x33, _ => { self.unimplemented(w); return } };
        let o = self.addr(rn, 0);
        self.arg(size, rs);
        if opc == 1 && !o3 { self.c(sf, -1); self.ob(sf, I32_XOR, I64_XOR) }
        self.mask(size);
        self.atom(base + ix as u8, size as u8, o);
        self.s(sf, rt);
    }
}
