//! A64 floating point and Advanced SIMD semantics.
use crate::build::*;
use crate::lift::{bit, bits};
use crate::wasm::{op::*, *};

fn vfp_expand(imm8: u32, d: bool) -> f64 {
    let s = if imm8 & 0x80 != 0 { -1.0 } else { 1.0 };
    let e = ((imm8 >> 4) & 7) as i32;
    let exp = if e & 4 != 0 { (e & 3) - 3 } else { (e & 3) + 1 };
    let m = 1.0 + (imm8 & 15) as f64 / 16.0;
    let _ = d;
    s * m * (2f64).powi(exp)
}
pub fn adv_simd_imm(op: u32, cmode: u32, imm8: u32) -> u64 {
    let i = imm8 as u64;
    let r32 = |v: u64| v | (v << 32);
    let r16 = |v: u64| r32(v | (v << 16));
    match cmode {
        0..=7 => r32(i << (8 * (cmode >> 1))),
        8..=11 => r16(i << (8 * ((cmode >> 1) & 1))),
        12 => r32((i << 8) | 0xff),
        13 => r32((i << 16) | 0xffff),
        14 if op == 0 => i * 0x0101010101010101,
        14 => { let mut v = 0u64; for b in 0..8 { if i >> b & 1 != 0 { v |= 0xffu64 << (8 * b) } } v }
        _ if op == 0 => r32((vfp_expand(imm8, false) as f32).to_bits() as u64),
        _ => vfp_expand(imm8, true).to_bits(),
    }
}
/// shuffle mask selecting whole lanes: idx(i) gives source lane (0..2n) for destination lane i
fn lanes(esz: u32, f: impl Fn(u32) -> u32) -> [u8; 16] {
    let b = 1u32 << esz;
    let mut m = [0u8; 16];
    for i in 0..16 / b { let s = f(i); for k in 0..b { m[(i * b + k) as usize] = (s * b + k) as u8 } }
    m
}

impl B {
    fn add_op(e: u32) -> u32 { [0x6e, 0x8e, 0xae, 0xce][e as usize] }
    fn sub_op(e: u32) -> u32 { [0x71, 0x91, 0xb1, 0xd1][e as usize] }
    fn splat_i(&mut self, e: u32) { self.simd([0x0f, 0x10, 0x11, 0x12][e as usize]) }
    fn extlow(&mut self, e: u32, uns: bool, hi: bool) { // widen from element size e
        let base = [0x87, 0xa7, 0xc7][e as usize];
        self.simd(base + (uns as u32) * 2 + hi as u32)
    }
    fn neg_i(&mut self, e: u32) { self.simd([0x61, 0x81, 0xa1, 0xc1][e as usize]) }
    fn abs_i(&mut self, e: u32) { self.simd([0x60, 0x80, 0xa0, 0xc0][e as usize]) }
    fn shift_op(e: u32, k: u32) -> u32 { [0x6b, 0x8b, 0xab, 0xcb][e as usize] + k } // k: 0 shl 1 shr_s 2 shr_u
    /// integer compare: stack a b. op 0 eq,1 gt_s,2 ge_s,3 gt_u,4 ge_u
    fn icmp(&mut self, e: u32, op: u32) {
        if e == 3 {
            match op {
                0 => self.simd(0xd6), 1 => self.simd(0xd9), 2 => self.simd(0xdb),
                _ => { // unsigned: flip sign bits
                    let (a, b) = (self.tmp(V128), self.tmp(V128));
                    let m = 0x8000000000000000_8000000000000000u128;
                    self.lset(b); self.lset(a);
                    self.lget(a); self.vc(m); self.simd(0x51); self.lget(b); self.vc(m); self.simd(0x51); self.simd(if op == 3 { 0xd9 } else { 0xdb });
                }
            }
        } else {
            let b = [0x23, 0x2d, 0x37][e as usize];
            self.simd(b + [0, 4, 8, 5, 9][op as usize]);
        }
    }
    fn dup_lane(&mut self, e: u32, l: u32) { let v = self.tmp(V128); self.ltee(v); self.lget(v); self.shuf(lanes(e, |_| l)) }
    /// stack: v128 whose low half holds the narrowed result; write to rd (upper half insert when q)
    fn narrow_to(&mut self, q: bool, rd: u32) {
        if !q { self.sv64(rd); return }
        let t = self.tmp(V128);
        self.lset(t); self.gv64(rd); self.lget(t); self.shuf(lanes(3, |i| i * 2)); self.sq(rd);
    }
    fn round_even_odd_shuf(&mut self, e: u32, q: bool) -> (u32, u32) {
        // stack: a b -> temps (even, odd) per pairwise semantics
        let (a, b) = (self.tmp(V128), self.tmp(V128));
        self.lset(b); self.lset(a);
        let n = 16u32 >> e;
        let (x, y) = (self.tmp(V128), self.tmp(V128));
        if q {
            self.lget(a); self.lget(b); self.shuf(lanes(e, |i| 2 * i)); self.lset(x);
            self.lget(a); self.lget(b); self.shuf(lanes(e, |i| 2 * i + 1)); self.lset(y);
        } else if e == 3 { self.unimplemented(0); // reserved encoding (data decoded as code)
        } else {
            let h = n / 4; // pairs per operand
            let f = move |i: u32, o: u32| { let i = i % (2 * h); if i < h { 2 * i + o } else { n + 2 * (i - h) + o } };
            self.lget(a); self.lget(b); self.shuf(lanes(e, |i| f(i, 0))); self.lset(x);
            self.lget(a); self.lget(b); self.shuf(lanes(e, |i| f(i, 1))); self.lset(y);
        }
        (x, y)
    }

    pub fn fp_simd(&mut self, w: u32) {
        if bits(w, 28, 24) == 0b11110 && !bit(w, 30) && !(bit(w, 29)) { self.fp_scalar(w); return }
        if bits(w, 28, 24) == 0b11111 && bits(w, 31, 29) == 0 { self.fmadd(w); return }
        if w & 0xffffcc00 == 0x4e284800 { self.unimplemented(w); return } // aes
        match bits(w, 31, 28) {
            0 | 2 | 4 | 6 => self.simd_vec(w),
            5 | 7 => self.simd_scalar(w),
            _ => self.unimplemented(w),
        }
    }

    // ------------------------------------------------------------ scalar FP
    fn fo(&mut self, d: bool, f32op: u8) { // f32 op with its f64 counterpart
        let o = if !d { f32op } else if (F32_ABS..=F32_COPYSIGN).contains(&f32op) { f32op + 14 } else if (F32_EQ..=F32_GE).contains(&f32op) { f32op + 6 } else { unreachable!() };
        self.o(o)
    }
    fn fc(&mut self, d: bool, v: f64) { if d { self.f64c(v) } else { self.f32c(v as f32) } }
    fn fty(d: bool) -> u8 { if d { F64 } else { F32 } }
    /// stack: a b -> maxnum/minnum
    fn fminmaxnm(&mut self, d: bool, max: bool) {
        let t = Self::fty(d);
        let (a, b) = (self.tmp(t), self.tmp(t));
        self.lset(b); self.lset(a);
        self.lget(a); self.lget(b); self.fo(d, if max { F32_MAX } else { F32_MIN });
        self.lget(a); self.lget(b); self.lget(b); self.fo(d, F32_EQ); self.o(SELECT); // b nan -> a
        self.lget(b); self.lget(a); self.lget(a); self.fo(d, F32_EQ); self.o(SELECT); // a nan -> b
    }
    /// round-to-integral in given mode: 0 N,1 P,2 M,3 Z,4 A
    fn round_mode(&mut self, d: bool, m: u32) {
        match m {
            0 => self.fo(d, F32_NEAREST), 1 => self.fo(d, F32_CEIL), 2 => self.fo(d, F32_FLOOR), 3 => self.fo(d, F32_TRUNC),
            _ => {
                let t = Self::fty(d);
                let (x, r) = (self.tmp(t), self.tmp(t));
                self.ltee(x); self.fo(d, F32_TRUNC); self.ltee(r);
                self.fc(d, 1.0); self.lget(x); self.fo(d, F32_COPYSIGN);
                self.fc(d, 0.0); self.lget(x); self.fo(d, F32_COPYSIGN);
                self.lget(x); self.lget(r); self.fo(d, F32_SUB); self.fo(d, F32_ABS); self.fc(d, 0.5); self.fo(d, F32_GE); self.o(SELECT);
                self.fo(d, F32_ADD);
            }
        }
    }
    fn fp_scalar(&mut self, w: u32) {
        let (rd, rn, rm) = (bits(w, 4, 0), bits(w, 9, 5), bits(w, 20, 16));
        let sf = bit(w, 31);
        let ft = bits(w, 23, 22);
        let d = ft == 1;
        if !bit(w, 21) { // fixed point
            let scale = 64 - bits(w, 15, 10);
            let m = (2f64).powi(scale as i32);
            match bits(w, 20, 16) {
                0b00010 | 0b00011 => { self.g(sf, rn); self.icvt(sf, d, bit(w, 16)); self.fc(d, 1.0 / m); self.fo(d, F32_MUL); self.sf(d, rd) }
                0b11000 | 0b11001 => { self.gf(d, rn); self.fc(d, m); self.fo(d, F32_MUL); self.sat(((sf as u8) << 2) | ((d as u8) << 1) | bit(w, 16) as u8); self.s(sf, rd) }
                _ => self.unimplemented(w),
            }
            return;
        }
        if bits(w, 15, 10) == 0 { // int conversions
            let (rm_, op) = (bits(w, 20, 19), bits(w, 18, 16));
            match (rm_, op) {
                (0, 2) | (0, 3) if ft < 2 => { self.g(sf, rn); self.icvt(sf, d, op == 3); self.sf(d, rd) }
                (0, 6) if ft == 0 => { self.gs(rn); self.o(I32_REINT); self.sw(rd) }
                (0, 6) if ft == 1 => { self.gd(rn); self.o(I64_REINT); self.sx(rd) }
                (0, 7) if ft == 0 => { if rn != 31 { self.gw(rn); self.o(F32_REINT) } else { self.f32c(0.0) } self.ss(rd) }
                (0, 7) if ft == 1 => { if rn != 31 { self.gx(rn); self.o(F64_REINT) } else { self.f64c(0.0) } self.sd(rd) }
                (1, 6) if ft == 2 => { self.gq(rn); self.simdl(0x1d, 1); self.sx(rd) }
                (1, 7) if ft == 2 => { self.gv64(rd); self.gx(rn); self.simdl(0x1e, 1); self.sq(rd) }
                (_, 0) | (_, 1) | (0, 4) | (0, 5) if ft < 2 => {
                    self.gf(d, rn);
                    let mode = if op >= 4 { 4 } else { rm_ };
                    if mode != 3 { self.round_mode(d, mode) }
                    self.sat(((sf as u8) << 2) | ((d as u8) << 1) | (op & 1) as u8);
                    self.s(sf, rd);
                }
                _ => self.unimplemented(w),
            }
            return;
        }
        if ft > 1 && !(bits(w, 14, 10) == 0b10000) { self.unimplemented(w); return }
        if bits(w, 14, 10) == 0b10000 {
            let op = bits(w, 20, 15);
            if ft == 3 { // half source
                match op { 4 | 5 => { self.gv64(rn); self.simdl(0x19, 0); self.half_to_f32(); if op == 5 { self.o(F64_PROMOTE) } self.sf(op == 5, rd) } _ => self.unimplemented(w) }
                return;
            }
            match op {
                0 => { self.gf(d, rn); self.sf(d, rd) }
                1 => { self.gf(d, rn); self.fo(d, F32_ABS); self.sf(d, rd) }
                2 => { self.gf(d, rn); self.fo(d, F32_NEG); self.sf(d, rd) }
                3 => { self.gf(d, rn); self.fo(d, F32_SQRT); self.sf(d, rd) }
                4 if d => { self.gd(rn); self.o(F32_DEMOTE); self.ss(rd) }
                5 if !d => { self.gs(rn); self.o(F64_PROMOTE); self.sd(rd) }
                7 => { self.gf(d, rn); if d { self.o(F32_DEMOTE) } self.f32_to_half(); let t = self.tmp(I32); self.lset(t); self.vc(0); self.lget(t); self.simdl(0x1a, 0); self.sq(rd) }
                8 | 14 | 15 => { self.gf(d, rn); self.round_mode(d, 0); self.sf(d, rd) }
                9 => { self.gf(d, rn); self.round_mode(d, 1); self.sf(d, rd) }
                10 => { self.gf(d, rn); self.round_mode(d, 2); self.sf(d, rd) }
                11 => { self.gf(d, rn); self.round_mode(d, 3); self.sf(d, rd) }
                12 => { self.gf(d, rn); self.round_mode(d, 4); self.sf(d, rd) }
                _ => self.unimplemented(w),
            }
            return;
        }
        if bits(w, 13, 10) == 0b1000 {
            self.gf(d, rn);
            if bit(w, 3) { self.fc(d, 0.0) } else { self.gf(d, rm) }
            self.setflags(if d { FK::FD } else { FK::FS }, None, None);
            return;
        }
        if bits(w, 12, 10) == 0b100 { let v = vfp_expand(bits(w, 20, 13), d); self.fc(d, v); self.sf(d, rd); return }
        match bits(w, 11, 10) {
            1 => {
                let t = self.tmp(I32);
                self.cond(bits(w, 15, 12)); self.lset(t);
                self.gf(d, rn); self.gf(d, rm);
                self.setflags(if d { FK::FD } else { FK::FS }, None, Some((t, bits(w, 3, 0) as u8)));
            }
            3 => { self.gf(d, rn); self.gf(d, rm); self.cond(bits(w, 15, 12)); self.o(SELECT); self.sf(d, rd) }
            _ => {
                self.gf(d, rn); self.gf(d, rm);
                match bits(w, 15, 12) {
                    0 => self.fo(d, F32_MUL), 1 => self.fo(d, F32_DIV), 2 => self.fo(d, F32_ADD), 3 => self.fo(d, F32_SUB),
                    4 => self.fo(d, F32_MAX), 5 => self.fo(d, F32_MIN), 6 => self.fminmaxnm(d, true), 7 => self.fminmaxnm(d, false),
                    8 => { self.fo(d, F32_MUL); self.fo(d, F32_NEG) }
                    _ => { self.unimplemented(w); return }
                }
                self.sf(d, rd);
            }
        }
    }
    fn icvt(&mut self, sf: bool, d: bool, uns: bool) {
        self.o(match (d, sf, uns) { (false, false, false) => F32_CVT_I32_S, (false, false, true) => F32_CVT_I32_U, (false, true, false) => F32_CVT_I64_S, (false, true, true) => F32_CVT_I64_U,
            (true, false, false) => F64_CVT_I32_S, (true, false, true) => F64_CVT_I32_U, (true, true, false) => F64_CVT_I64_S, (true, true, true) => F64_CVT_I64_U })
    }
    /// stack i32 half bits -> f32
    fn half_to_f32(&mut self) {
        let h = self.tmp(I32);
        self.lset(h);
        // normal/denormal via multiply trick; inf/nan handled by select
        self.lget(h); self.ic(0x7fff); self.o(I32_AND); self.ic(13); self.o(I32_SHL); self.o(F32_REINT); self.f32c(f32::from_bits(0x77800000)); self.o(F32_MUL); self.o(I32_REINT);
        self.lget(h); self.ic(0x3ff); self.o(I32_AND); self.ic(13); self.o(I32_SHL); self.ic(0x7f800000); self.o(I32_OR);
        self.lget(h); self.ic(0x7c00); self.o(I32_AND); self.ic(0x7c00); self.o(I32_NE); self.o(SELECT);
        self.lget(h); self.ic(0x8000); self.o(I32_AND); self.ic(16); self.o(I32_SHL); self.o(I32_OR); self.o(F32_REINT);
    }
    fn f32_to_half(&mut self) {
        let x = self.tmp(I32); let a = self.tmp(I32);
        self.o(I32_REINT); self.ltee(x); self.ic(0x7fffffff); self.o(I32_AND); self.lset(a);
        // round to 11 significant bits with the scale trick (after Fabian Giesen): handles normals, denormals and overflow
        let f = self.tmp(F32);
        // base = max(exp, min) ; r = |x|*2^112 *2^-110 + base
        self.lget(a); self.o(F32_REINT); self.f32c(f32::from_bits(0x77800000)); self.o(F32_MUL); self.f32c(f32::from_bits(0x08800000)); self.o(F32_MUL);
        let b = self.tmp(I32);
        self.lget(a); self.ic(0x7f800000); self.o(I32_AND); self.lset(b);
        self.lget(b); self.ic(0x38800000); self.lget(b); self.ic(0x38800000); self.o(I32_GT_U); self.o(SELECT); self.ic(0x07800000); self.o(I32_ADD); self.o(F32_REINT);
        self.o(F32_ADD); self.lset(f);
        self.lget(f); self.o(I32_REINT); self.ic(13); self.o(I32_SHR_U); self.ic(0x7c00); self.o(I32_AND);
        self.lget(f); self.o(I32_REINT); self.ic(0xfff); self.o(I32_AND); self.o(I32_ADD);
        self.ic(0x7e00); self.lget(a); self.ic(0x7f800000); self.o(I32_LE_U); self.o(SELECT);
        self.lget(x); self.ic(16); self.o(I32_SHR_U); self.ic(0x8000); self.o(I32_AND); self.o(I32_OR);
    }
    fn fmadd(&mut self, w: u32) {
        let (rd, rn, ra, rm) = (bits(w, 4, 0), bits(w, 9, 5), bits(w, 14, 10), bits(w, 20, 16));
        let ft = bits(w, 23, 22);
        if ft > 1 { self.unimplemented(w); return }
        let d = ft == 1;
        let (o1, o0) = (bit(w, 21), bit(w, 15));
        // fmadd a+nm ; fmsub a-nm ; fnmadd -a-nm ; fnmsub -a+nm
        if d {
            self.gf(d, ra); if o1 { self.o(F64_ABS + 1) }
            self.gf(d, rn); if o1 != o0 { self.o(F64_ABS + 1) }
            self.gf(d, rm); self.helper(H_FMA);
        } else {
            self.gf(d, ra); self.o(F64_PROMOTE); if o1 { self.o(F64_ABS + 1) }
            self.gf(d, rn); self.o(F64_PROMOTE); self.gf(d, rm); self.o(F64_PROMOTE); self.o(F64_ABS + 9);
            self.o(if o1 == o0 { F64_ABS + 7 } else { F64_ABS + 8 }); self.o(F32_DEMOTE);
        }
        self.sf(d, rd);
    }

    // ------------------------------------------------------------ SIMD scalar
    fn simd_scalar(&mut self, w: u32) {
        let u = bit(w, 29);
        let (rd, rn, rm) = (bits(w, 4, 0), bits(w, 9, 5), bits(w, 20, 16));
        let sz = bits(w, 23, 22);
        if !bit(w, 24) {
            if bits(w, 23, 21) == 0 && bits(w, 15, 10) == 1 && !u { // dup scalar
                let i5 = rm; let e = i5.trailing_zeros(); let l = i5 >> (e + 1);
                self.gvidx(rn, e, l);
                match e {
                    2 => { self.simdl(0x1f, l as u8); self.ss(rd) }
                    3 => { self.simdl(0x21, l as u8); self.sd(rd) }
                    _ => { self.simdl(if e == 0 { 0x16 } else { 0x19 }, l as u8); let t = self.tmp(I32); self.lset(t); self.vc(0); self.lget(t); self.simdl(if e == 0 { 0x17 } else { 0x1a }, 0); self.sq(rd) }
                }
                return;
            }
            if bit(w, 21) && bits(w, 11, 10) == 2 && bits(w, 20, 17) == 0 { self.scalar_2misc(w); return }
            if bit(w, 21) && bits(w, 11, 10) == 2 && bits(w, 20, 17) == 8 { // pairwise
                match (bits(w, 16, 12), u) {
                    (0b11011, false) => { let t = self.tmp(V128); self.gq(rn); self.ltee(t); self.simdl(0x1d, 0); self.lget(t); self.simdl(0x1d, 1); self.o(I64_ADD); self.o(F64_REINT); self.sd(rd) }
                    (0b01101, true) | (0b01100, true) | (0b01111, true) => {
                        let d = bit(w, 22); let t = self.tmp(V128);
                        self.gv(d, rn); self.ltee(t); self.simdl(if d { 0x21 } else { 0x1f }, 0); self.lget(t); self.simdl(if d { 0x21 } else { 0x1f }, 1);
                        match (bits(w, 16, 12), bit(w, 23)) { (0b01101, false) => self.fo(d, F32_ADD), (0b01100, z) => self.fminmaxnm(d, !z), (0b01111, z) => self.fo(d, if z { F32_MIN } else { F32_MAX }), _ => { self.unimplemented(w); return } }
                        self.sf(d, rd);
                    }
                    _ => self.unimplemented(w),
                }
                return;
            }
            if bit(w, 21) && bit(w, 10) { // three same
                let op = bits(w, 15, 11);
                let d = bit(w, 22);
                if op >= 0b11000 {
                    match (u, bit(w, 23), op) {
                        (true, true, 0b11010) => { self.gf(d, rn); self.gf(d, rm); self.fo(d, F32_SUB); self.fo(d, F32_ABS); self.sf(d, rd) }
                        (false, false, 0b11111) => { self.recps(d, rn, rm); self.sf(d, rd) }
                        (false, true, 0b11111) => { self.rsqrts(d, rn, rm); self.sf(d, rd) }
                        (false, false, 0b11011) => { self.gf(d, rn); self.gf(d, rm); self.fo(d, F32_MUL); self.sf(d, rd) }
                        (_, _, 0b11100) | (_, _, 0b11101) => {
                            let abs = op == 0b11101;
                            self.gf(d, rn); if abs { self.fo(d, F32_ABS) } self.gf(d, rm); if abs { self.fo(d, F32_ABS) }
                            self.fo(d, match (u, bit(w, 23)) { (false, _) => F32_EQ, (true, false) => F32_GE, _ => F32_GT });
                            self.mask_scalar(d); self.sf(d, rd);
                        }
                        _ => self.unimplemented(w),
                    }
                    return;
                }
                if sz == 3 { // 64-bit integer ops via vector path
                    match op {
                        0b10000 => { self.gd(rn); self.o(I64_REINT); self.gd(rm); self.o(I64_REINT); self.o(if u { I64_SUB } else { I64_ADD }); self.o(F64_REINT); self.sd(rd) }
                        0b00110 | 0b00111 | 0b10001 => {
                            self.gd(rn); self.o(I64_REINT); self.gd(rm); self.o(I64_REINT);
                            match (op, u) { (0b00110, false) => self.o(I64_GT_S), (0b00110, true) => self.o(I64_GT_U), (0b00111, false) => self.o(I64_GE_S), (0b00111, true) => self.o(I64_GE_U), (_, true) => self.o(I64_EQ), _ => { self.o(I64_AND); self.o(I64_EQZ); self.o(I32_EQZ) } }
                            self.mask_scalar(true); self.sd(rd);
                        }
                        0b01000 => { self.gv64(rn); self.gv64(rm); self.vshift(3, !u, false); self.sv64(rd) }
                        _ => self.unimplemented(w),
                    }
                    return;
                }
                self.unimplemented(w);
                return;
            }
            self.unimplemented(w);
            return;
        }
        if !bit(w, 23) && bit(w, 10) { // shift by immediate, 64-bit
            let immh = bits(w, 22, 19); let immb = bits(w, 22, 16);
            if immh & 8 != 0 {
                let r = 128 - immb; let l = immb - 64;
                let gi = |s: &mut B, r: u32| { s.gd(r); s.o(I64_REINT) };
                match (bits(w, 15, 11), u) {
                    (0b00000, false) => { gi(self, rn); self.lc((r.min(63)) as i64); self.o(I64_SHR_S) }
                    (0b00000, true) => { if r == 64 { self.lc(0) } else { gi(self, rn); self.lc(r as i64); self.o(I64_SHR_U) } }
                    (0b00010, false) => { gi(self, rd); gi(self, rn); self.lc((r.min(63)) as i64); self.o(I64_SHR_S); self.o(I64_ADD) }
                    (0b00010, true) => { gi(self, rd); if r < 64 { gi(self, rn); self.lc(r as i64); self.o(I64_SHR_U); self.o(I64_ADD) } }
                    (0b01010, false) => { gi(self, rn); self.lc(l as i64); self.o(I64_SHL) }
                    (0b11100, _) => { gi(self, rn); self.icvt(true, true, u); self.f64c((2f64).powi(-(r as i32))); self.fo(true, F32_MUL); self.sd(rd); return }
                    (0b11111, _) => { self.gd(rn); self.f64c((2f64).powi(r as i32)); self.fo(true, F32_MUL); self.sat(6 | u as u8) }
                    _ => { self.unimplemented(w); return }
                }
                self.o(F64_REINT); self.sd(rd);
            } else if immh & 4 != 0 && (bits(w, 15, 11) == 0b11100 || bits(w, 15, 11) == 0b11111) {
                let r = 64 - immb;
                self.gs(rn);
                if bits(w, 15, 11) == 0b11100 { self.o(I32_REINT); self.icvt(false, false, u); self.f32c((2f32).powi(-(r as i32))); self.fo(false, F32_MUL) }
                else { self.f32c((2f32).powi(r as i32)); self.fo(false, F32_MUL); self.sat(u as u8); self.o(F32_REINT) }
                self.ss(rd);
            } else { self.unimplemented(w) }
            return;
        }
        if !bit(w, 10) { // by element
            let d = bit(w, 22);
            let (m, l) = if d { (rm, bits(w, 11, 11)) } else { (rm, (bits(w, 11, 11) << 1) | bits(w, 21, 21)) };
            if sz >= 2 {
                let elem = |s: &mut B| { s.gvidx(m, if d { 3 } else { 2 }, l); s.simdl(if d { 0x21 } else { 0x1f }, l as u8) };
                match (bits(w, 15, 12), u) {
                    (0b1001, false) => { self.gf(d, rn); elem(self); self.fo(d, F32_MUL); self.sf(d, rd); return }
                    (0b0001, false) | (0b0101, false) => { self.gf(d, rd); self.gf(d, rn); elem(self); self.fo(d, F32_MUL); self.fo(d, if bits(w, 15, 12) == 1 { F32_ADD } else { F32_SUB }); self.sf(d, rd); return }
                    _ => {}
                }
            }
        }
        self.unimplemented(w);
    }
    /// push vector register for reading element l of size e, using the cheaper view when l is in the low half
    fn gvidx(&mut self, r: u32, e: u32, l: u32) { if (l << e) < 8 { self.gv64(r) } else { self.gq(r) } }
    fn mask_scalar(&mut self, d: bool) { let t = self.tmp(I32); self.lset(t); self.ic(0); self.lget(t); self.o(I32_SUB); if d { self.o(I64_EXT_S); self.o(F64_REINT) } else { self.o(F32_REINT) } }
    /// push a*b with inf*0 treated as 0 (frecps/frsqrts special case)
    fn mul_nz(&mut self, d: bool, rn: u32, rm: u32) {
        let t = Self::fty(d); let (a, b, p) = (self.tmp(t), self.tmp(t), self.tmp(t));
        self.gf(d, rn); self.lset(a); self.gf(d, rm); self.lset(b);
        self.lget(a); self.lget(b); self.fo(d, F32_MUL); self.ltee(p); self.fc(d, 0.0);
        self.lget(p); self.lget(p); self.fo(d, F32_EQ); self.lget(a); self.lget(a); self.fo(d, F32_NE); self.o(I32_OR); self.lget(b); self.lget(b); self.fo(d, F32_NE); self.o(I32_OR); self.o(SELECT);
    }
    fn vmul_nz(&mut self, d: bool, q: bool, rn: u32, rm: u32) {
        let (a, b, p) = (self.tmp(V128), self.tmp(V128), self.tmp(V128));
        let (eq, ne) = if d { (0x47, 0x48) } else { (0x41, 0x42) };
        self.gv(q, rn); self.lset(a); self.gv(q, rm); self.lset(b);
        self.lget(a); self.lget(b); self.simd(if d { 0xf2 } else { 0xe6 }); self.ltee(p);
        self.lget(p); self.lget(p); self.simd(ne); self.lget(a); self.lget(a); self.simd(eq); self.simd(0x4e); self.lget(b); self.lget(b); self.simd(eq); self.simd(0x4e); self.simd(0x4f);
    }
    fn recps(&mut self, d: bool, rn: u32, rm: u32) { self.fc(d, 2.0); self.mul_nz(d, rn, rm); self.fo(d, F32_SUB) }
    fn rsqrts(&mut self, d: bool, rn: u32, rm: u32) { self.fc(d, 3.0); self.mul_nz(d, rn, rm); self.fo(d, F32_SUB); self.fc(d, 0.5); self.fo(d, F32_MUL) }
    fn scalar_2misc(&mut self, w: u32) {
        let u = bit(w, 29);
        let (rd, rn) = (bits(w, 4, 0), bits(w, 9, 5));
        let (op, sz) = (bits(w, 16, 12), bits(w, 23, 22));
        let d = bit(w, 22);
        let hi = bit(w, 23);
        match op {
            0b11101 if !hi => { self.gf(d, rn); if d { self.o(I64_REINT) } else { self.o(I32_REINT) } self.icvt(d, d, u); self.sf(d, rd) }
            0b11010 | 0b11011 | 0b11100 => {
                let mode = match (op, hi) { (0b11010, false) => 0, (0b11010, true) => 1, (0b11011, false) => 2, (0b11011, true) => 3, (0b11100, false) => 4, _ => { self.unimplemented(w); return } };
                self.gf(d, rn); if mode != 3 { self.round_mode(d, mode) }
                self.sat(((d as u8) << 2) | ((d as u8) << 1) | u as u8); if d { self.o(F64_REINT) } else { self.o(F32_REINT) } self.sf(d, rd);
            }
            0b11101 if !u => { self.fc(d, 1.0); self.gf(d, rn); self.fo(d, F32_DIV); self.sf(d, rd) } // frecpe (full precision)
            0b11101 => { self.fc(d, 1.0); self.gf(d, rn); self.fo(d, F32_SQRT); self.fo(d, F32_DIV); self.sf(d, rd) }
            0b01100 | 0b01101 | 0b01110 if hi => {
                self.gf(d, rn); self.fc(d, 0.0);
                self.fo(d, match (op, u) { (0b01100, false) => F32_GT, (0b01100, true) => F32_GE, (0b01101, false) => F32_EQ, (0b01101, true) => F32_LE, _ => F32_LT });
                self.mask_scalar(d); self.sf(d, rd);
            }
            0b01000 | 0b01001 | 0b01010 if sz == 3 => {
                self.gd(rn); self.o(I64_REINT); self.lc(0);
                self.o(match (op, u) { (0b01000, false) => I64_GT_S, (0b01000, true) => I64_GE_S, (0b01001, false) => I64_EQ, (0b01001, true) => I64_LE_S, _ => I64_LT_S });
                self.mask_scalar(true); self.sd(rd);
            }
            0b01011 if sz == 3 => {
                self.lc(0); self.gd(rn); self.o(I64_REINT); self.o(I64_SUB);
                if !u { let t = self.tmp(I64); self.lset(t); self.gd(rn); self.o(I64_REINT); self.lget(t); self.lget(t); self.lc(0); self.o(I64_LE_S); self.o(SELECT) }
                self.o(F64_REINT); self.sd(rd);
            }
            0b10010 if u && sz < 3 => { self.gq(rn); self.vc(0); self.sqxt(sz, 1); self.clean_to(sz); self.sq(rd) }
            0b10100 if sz < 3 => { self.gq(rn); self.sqxt_pre(sz, u); self.clean_to(sz); self.sq(rd) }
            _ => self.unimplemented(w),
        }
    }
    fn clean_to(&mut self, sz: u32) { self.vc(match sz { 0 => 0xff, 1 => 0xffff, _ => 0xffff_ffff }); self.simd(0x4e) }
    /// stack: x, dummy(v128) -> narrow with kind 0 signed->signed, 1 signed->unsigned
    fn sqxt(&mut self, sz: u32, kind: u32) {
        match sz {
            0 => self.simd(0x65 + kind),
            1 => self.simd(0x85 + kind),
            _ => {
                // 64 -> 32 : clamp per lane
                self.o(DROP);
                let x = self.tmp(V128); self.lset(x);
                let (lo, hi): (i64, i64) = if kind == 0 { (i32::MIN as i64, i32::MAX as i64) } else { (0, u32::MAX as i64) };
                self.clamp64(x, lo, hi);
            }
        }
    }
    fn clamp64(&mut self, x: u32, lo: i64, hi: i64) {
        let k = |v: i64| (v as u64 as u128) | ((v as u64 as u128) << 64);
        self.vc(k(hi)); self.lget(x); self.lget(x); self.vc(k(hi)); self.simd(0xd9); self.simd(0x52); self.lset(x);
        self.vc(k(lo)); self.lget(x); self.lget(x); self.vc(k(lo)); self.simd(0xd8); self.simd(0x52); self.lset(x);
        self.lget(x); self.lget(x); self.shuf(lanes(2, |i| (i * 2) & 3));
    }
    /// stack: x -> [us]qxtn result in low half
    fn sqxt_pre(&mut self, sz: u32, u: bool) {
        if !u { self.vc(0); self.sqxt(sz, 0); return }
        match sz {
            0 => { self.vc(0x00ff00ff00ff00ff00ff00ff00ff00ff); self.simd(0x97); self.vc(0); self.simd(0x66) }
            1 => { self.vc(0x0000ffff0000ffff0000ffff0000ffff); self.simd(0xb7); self.vc(0); self.simd(0x86) }
            _ => { // unsigned 64->32: high word non-zero -> all ones
                let x = self.tmp(V128); self.ltee(x);
                self.vc(0xffffffffffffffffffffffffffffffff); self.lget(x); self.lc(32); self.o(I32_WRAP); self.simd(0xcd); self.vc(0); self.simd(0xd6); self.simd(0x52);
                // bitselect(x, ones, hi==0)
                let y = self.tmp(V128); self.ltee(y); self.lget(y); self.shuf(lanes(2, |i| (i * 2) & 3));
            }
        }
    }
    /// per-lane variable shift. stack: a, b(shift, signed byte per lane)
    fn vshift(&mut self, e: u32, signed: bool, round: bool) {
        let (a, b, r) = (self.tmp(V128), self.tmp(V128), self.tmp(V128));
        self.lset(b); self.lset(a); self.vc(0); self.lset(r);
        let n = 16u32 >> e;
        let wide = e == 3;
        let t = if wide { I64 } else { I32 };
        let (x, s) = (self.tmp(t), self.tmp(I32));
        for l in 0..n {
            let l8 = l as u8;
            self.lget(b); self.simdl(0x15, (l << e) as u8); self.lset(s);
            self.lget(a);
            match (e, signed) { (0, true) => self.simdl(0x15, l8), (0, false) => self.simdl(0x16, l8), (1, true) => self.simdl(0x18, l8), (1, false) => self.simdl(0x19, l8), (2, _) => self.simdl(0x1b, l8), _ => self.simdl(0x1d, l8) }
            self.lset(x);
            let w = if wide { 64 } else { 32 };
            let es = 8 << e;
            let sz = |b: &mut B| { b.lget(s); if wide { b.o(I64_EXT_S) } };
            // s >= es -> 0 ; s >= 0 -> x << s ; s > -es -> x >> -s ; else sign fill
            self.lget(r);
            self.lget(s); self.ic(0); self.o(I32_GE_S);
            self.oo(&[IF, t]);
            self.lget(x); sz(self); self.ob(wide, I32_SHL, I64_SHL); self.c(wide, 0); self.lget(s); self.ic(es); self.o(I32_LT_S); self.o(SELECT);
            self.o(ELSE);
            if round {
                // (x >> (n-1)) + 1 >> 1
                self.lget(x); self.c(wide, -1); sz(self); self.ob(wide, I32_SUB, I64_SUB); self.ob(wide, if signed { I32_SHR_S } else { I32_SHR_U }, if signed { I64_SHR_S } else { I64_SHR_U });
                self.c(wide, 1); self.ob(wide, I32_ADD, I64_ADD); self.c(wide, 1); self.ob(wide, if signed { I32_SHR_S } else { I32_SHR_U }, if signed { I64_SHR_S } else { I64_SHR_U });
                self.c(wide, 0); self.lget(s); self.ic(-es); self.o(I32_GE_S); self.o(SELECT);
            } else {
                self.lget(x); self.c(wide, 0); sz(self); self.ob(wide, I32_SUB, I64_SUB); self.ob(wide, if signed { I32_SHR_S } else { I32_SHR_U }, if signed { I64_SHR_S } else { I64_SHR_U });
                if signed { self.lget(x); self.c(wide, w - 1); self.ob(wide, I32_SHR_S, I64_SHR_S) } else { self.c(wide, 0) }
                self.lget(s); self.ic(-es); self.o(I32_GT_S); self.o(SELECT);
            }
            self.o(END);
            self.simdl([0x17, 0x1a, 0x1c, 0x1e][e as usize], l8); self.lset(r);
        }
        self.lget(r);
    }

    // ------------------------------------------------------------ SIMD vector
    fn simd_vec(&mut self, w: u32) {
        let q = bit(w, 30);
        let u = bit(w, 29);
        let (rd, rn, rm) = (bits(w, 4, 0), bits(w, 9, 5), bits(w, 20, 16));
        let sz = bits(w, 23, 22);
        if !bit(w, 24) {
            if bit(w, 21) {
                if bit(w, 10) { self.three_same(w); return }
                if !bit(w, 11) { self.three_diff(w); return }
                if bits(w, 20, 17) == 0 { self.two_misc(w); return }
                if bits(w, 20, 17) == 8 { self.across(w); return }
                self.unimplemented(w); return;
            }
            // bit21 == 0
            if bits(w, 23, 21) == 0 && bit(w, 10) { self.copy(w); return }
            if u && !bit(w, 15) && !bit(w, 10) && sz == 0 { // ext
                let i = bits(w, 14, 11);
                self.gv(q, rn); self.gv(q, rm);
                if q { self.shuf(core::array::from_fn(|k| (k as u32 + i) as u8)) } else { self.shuf(core::array::from_fn(|k| { let p = (k as u32 & 7) + i; if p < 8 { p as u8 } else { (p - 8 + 16) as u8 } })) }
                self.sv(q, rd); return;
            }
            if !u && !bit(w, 15) && bits(w, 11, 10) == 0 && sz == 0 { // tbl/tbx
                let n = bits(w, 14, 13) + 1; let tbx = bit(w, 12);
                let (ix, acc) = (self.tmp(V128), self.tmp(V128));
                self.gv(q, rm); self.lset(ix);
                for k in 0..n {
                    self.gq((rn + k) & 31); self.lget(ix);
                    if k > 0 { self.vc(0x10101010101010101010101010101010 * k as u128); self.simd(0x71) }
                    self.simd(0x0e);
                    if k > 0 { self.lget(acc); self.simd(0x50) }
                    self.lset(acc);
                }
                if tbx { self.gv(q, rd); self.lget(ix); self.vc(0x01010101010101010101010101010101 * (16 * n) as u128); self.simd(0x2c); self.simd(0x4e); self.lget(acc); self.simd(0x50) } else { self.lget(acc) }
                self.sv(q, rd); return;
            }
            if !u && !bit(w, 15) && bits(w, 11, 10) == 2 { // zip/uzp/trn
                let op = bits(w, 14, 12);
                let n = (if q { 16u32 } else { 8 }) >> sz;
                let full = 16u32 >> sz;
                let m = |i: u32| { let i = i % n; let (v, l) = match op {
                    1 | 5 => { let o = (op == 5) as u32; if i < n / 2 { (0, 2 * i + o) } else { (1, 2 * (i - n / 2) + o) } }
                    2 | 6 => { let o = (op == 6) as u32; (i & 1, (i & !1) + o) }
                    _ => { let b = if op == 7 { n / 2 } else { 0 }; (i & 1, b + i / 2) }
                }; v * full + l };
                if ![1, 2, 3, 5, 6, 7].contains(&op) { self.unimplemented(w); return }
                self.gv(q, rn); self.gv(q, rm); self.shuf(lanes(sz, m)); self.sv(q, rd); return;
            }
            self.unimplemented(w);
            return;
        }
        if !bit(w, 23) && bit(w, 10) {
            if bits(w, 22, 19) == 0 { self.mod_imm(w) } else { self.shift_imm(w) }
            return;
        }
        if !bit(w, 10) { self.by_elem(w); return }
        self.unimplemented(w);
    }
    fn mod_imm(&mut self, w: u32) {
        let q = bit(w, 30); let op = bits(w, 29, 29); let cm = bits(w, 15, 12);
        let rd = bits(w, 4, 0);
        if bit(w, 11) { self.unimplemented(w); return }
        let imm = adv_simd_imm(op, cm, (bits(w, 18, 16) << 5) | bits(w, 9, 5));
        let v = imm as u128 | ((imm as u128) << 64);
        if cm < 12 && cm & 1 == 1 { // orr / bic immediate
            self.gv(q, rd);
            if op == 0 { self.vc(v); self.simd(0x50) } else { self.vc(!v); self.simd(0x4e) }
            self.sv(q, rd); return;
        }
        let v = if op == 1 && cm < 14 { !v } else { v };
        if q { self.vc(v); self.sq(rd) } else { self.f64c(f64::from_bits(v as u64)); self.sd(rd) }
    }
    fn copy(&mut self, w: u32) {
        let (q, op) = (bit(w, 30), bit(w, 29));
        let (rd, rn, i5, i4) = (bits(w, 4, 0), bits(w, 9, 5), bits(w, 20, 16), bits(w, 14, 11));
        if i5 & 15 == 0 { self.unimplemented(w); return }
        let e = i5.trailing_zeros(); let l = i5 >> (e + 1);
        if op { // ins element
            let sl = i4 >> e;
            self.gq(rd); self.gvidx(rn, e, sl);
            self.shuf(lanes(e, |i| if i == l { (16 >> e) + sl } else { i }));
            self.sq(rd); return;
        }
        match i4 {
            0 => { self.gvidx(rn, e, l); self.dup_lane(e, l); self.sv(q, rd) }
            1 => { if e == 3 { self.gx(rn) } else { self.gw(rn) } self.splat_i(e); self.sv(q, rd) }
            3 => { self.gq(rd); if e == 3 { self.gx(rn) } else { self.gw(rn) } self.simdl([0x17, 0x1a, 0x1c, 0x1e][e as usize], l as u8); self.sq(rd) }
            5 => { self.gvidx(rn, e, l); self.simdl([0x15, 0x18, 0x1b][e as usize], l as u8); if q { self.o(I64_EXT_S); self.sx(rd) } else { self.sw(rd) } }
            7 => { self.gvidx(rn, e, l); self.simdl([0x16, 0x19, 0x1b, 0x1d][e as usize], l as u8); self.s(e == 3, rd) }
            _ => self.unimplemented(w),
        }
    }
    fn three_same(&mut self, w: u32) {
        let (q, u, sz) = (bit(w, 30), bit(w, 29), bits(w, 23, 22));
        let (rd, rn, rm) = (bits(w, 4, 0), bits(w, 9, 5), bits(w, 20, 16));
        let op = bits(w, 15, 11);
        if op == 0b00011 { // logical
            let k = (u as u32) * 4 + sz;
            if k == 2 && rn == rm { self.gv(q, rn); self.sv(q, rd); return }
            match k {
                0..=4 => { self.gv(q, rn); self.gv(q, rm); match k { 0 => self.simd(0x4e), 1 => self.simd(0x4f), 2 => self.simd(0x50), 3 => { self.simd(0x4d); self.simd(0x50) } _ => self.simd(0x51) } }
                5 => { self.gv(q, rn); self.gv(q, rm); self.gv(q, rd); self.simd(0x52) } // bsl: rd selects rn
                6 => { self.gv(q, rn); self.gv(q, rd); self.gv(q, rm); self.simd(0x52) } // bit: rm selects rn into rd
                _ => { self.gv(q, rd); self.gv(q, rn); self.gv(q, rm); self.simd(0x52) } // bif
            }
            self.sv(q, rd); return;
        }
        if op >= 0b11000 { // FP
            let d = bit(w, 22); let hi = bit(w, 23);
            let f = |s32: u32| if d { s32 + 0x0c } else { s32 }; // f32x4 arithmetic -> f64x2
            let two = |s: &mut B| { s.gv(q, rn); s.gv(q, rm) };
            match (u, hi, op) {
                (false, _, 0b11001) => { self.gv(q, rd); two(self); self.simd(f(0xe6)); self.simd(f(if hi { 0xe5 } else { 0xe4 })) }
                (false, false, 0b11010) => { two(self); self.simd(f(0xe4)) }
                (false, true, 0b11010) => { two(self); self.simd(f(0xe5)) }
                (true, false, 0b11011) | (false, false, 0b11011) => { two(self); self.simd(f(0xe6)) }
                (true, false, 0b11111) => { two(self); self.simd(f(0xe7)) }
                (true, true, 0b11010) => { two(self); self.simd(f(0xe5)); self.simd(f(0xe0)) }
                (false, false, 0b11110) => { two(self); self.simd(f(0xe9)) }
                (false, true, 0b11110) => { two(self); self.simd(f(0xe8)) }
                (false, _, 0b11000) => { // fmaxnm/fminnm
                    let (a, b) = (self.tmp(V128), self.tmp(V128));
                    two(self); self.lset(b); self.lset(a);
                    let ne = if d { 0x48 } else { 0x42 };
                    self.lget(b); self.lget(a); self.lget(a); self.lget(b); self.simd(f(if hi { 0xe8 } else { 0xe9 }));
                    self.lget(b); self.lget(b); self.simd(ne); self.simd(0x52); // b nan -> a
                    self.lget(a); self.lget(a); self.simd(ne); self.simd(0x52);
                }
                (_, _, 0b11100) | (true, _, 0b11101) => {
                    let abs = op == 0b11101;
                    self.gv(q, rn); if abs { self.simd(f(0xe0)) } self.gv(q, rm); if abs { self.simd(f(0xe0)) }
                    let o = match (u, hi) { (false, false) => 0, (true, false) => 5, (true, true) => 3, _ => { self.unimplemented(w); return } };
                    self.simd(if d { 0x47 } else { 0x41 } + o);
                }
                (true, _, 0b11010) | (true, _, 0b11110) | (true, _, 0b11000) => { // faddp, fmaxp/fminp, *nmp
                    two(self);
                    let (x, y) = self.round_even_odd_shuf(if d { 3 } else { 2 }, q);
                    if op == 0b11000 {
                        let ne = if d { 0x48 } else { 0x42 };
                        self.lget(y); self.lget(x); self.lget(x); self.lget(y); self.simd(f(if hi { 0xe8 } else { 0xe9 }));
                        self.lget(y); self.lget(y); self.simd(ne); self.simd(0x52); self.lget(x); self.lget(x); self.simd(ne); self.simd(0x52);
                    } else { self.lget(x); self.lget(y); self.simd(f(if op == 0b11010 { 0xe4 } else if hi { 0xe8 } else { 0xe9 })) }
                }
                (false, false, 0b11111) => { self.vk(d, 2.0); self.vmul_nz(d, q, rn, rm); self.simd(f(0xe5)) }
                (false, true, 0b11111) => { self.vk(d, 3.0); self.vmul_nz(d, q, rn, rm); self.simd(f(0xe5)); self.vk(d, 0.5); self.simd(f(0xe6)) }
                _ => { self.unimplemented(w); return }
            }
            self.sv(q, rd); return;
        }
        let two = |s: &mut B| { s.gv(q, rn); s.gv(q, rm) };
        match op {
            0b10000 => { two(self); self.simd(if u { Self::sub_op(sz) } else { Self::add_op(sz) }) }
            0b10010 => { // mla/mls
                self.gv(q, rd); two(self); self.mul_i(sz); self.simd(if u { Self::sub_op(sz) } else { Self::add_op(sz) })
            }
            0b10011 if !u && sz < 3 => { two(self); self.mul_i(sz) }
            0b10001 => { two(self); if u { self.icmp(sz, 0) } else { self.simd(0x4e); self.vc(0); self.icmp(sz, 0); self.simd(0x4d) } }
            0b00110 => { two(self); self.icmp(sz, if u { 3 } else { 1 }) }
            0b00111 => { two(self); self.icmp(sz, if u { 4 } else { 2 }) }
            0b01100 | 0b01101 if sz < 3 => { two(self); let b = [0x76, 0x96, 0xb6][sz as usize]; self.simd(b + if op == 0b01100 { 2 } else { 0 } + u as u32) }
            0b01110 | 0b01111 if sz < 3 => { // abd / aba
                let (a, b) = (self.tmp(V128), self.tmp(V128));
                two(self); self.lset(b); self.lset(a);
                let m = [0x76, 0x96, 0xb6][sz as usize] + u as u32;
                if op == 0b01111 { self.gv(q, rd) }
                self.lget(a); self.lget(b); self.simd(m + 2); self.lget(a); self.lget(b); self.simd(m); self.simd(Self::sub_op(sz));
                if op == 0b01111 { self.simd(Self::add_op(sz)) }
            }
            0b10111 => { two(self); let (x, y) = self.round_even_odd_shuf(sz, q); self.lget(x); self.lget(y); self.simd(Self::add_op(sz)) }
            0b10100 | 0b10101 if sz < 3 => { two(self); let (x, y) = self.round_even_odd_shuf(sz, q); self.lget(x); self.lget(y); self.simd([0x76, 0x96, 0xb6][sz as usize] + if op == 0b10100 { 2 } else { 0 } + u as u32) }
            0b01000 => { two(self); self.vshift(sz, !u, false) }
            0b01010 => { two(self); self.vshift(sz, !u, true) }
            0b00000 | 0b00010 | 0b00100 if sz < 3 => { // hadd, rhadd, hsub
                let (a, b) = (self.tmp(V128), self.tmp(V128));
                two(self); self.lset(b); self.lset(a);
                let sh = Self::shift_op(sz, if u { 2 } else { 1 });
                let half = |s: &mut B, l: u32| { s.lget(l); s.ic(1); s.simd(sh) };
                let ones = |s: &mut B| { s.vc(match sz { 0 => 0x01010101010101010101010101010101, 1 => 0x00010001000100010001000100010001, _ => 0x00000001000000010000000100000001 }) };
                half(self, a); half(self, b); self.simd(if op == 0b00100 { Self::sub_op(sz) } else { Self::add_op(sz) });
                self.lget(a); self.lget(b);
                match op { 0 => self.simd(0x4e), 0b00010 => self.simd(0x50), _ => { let (x, y) = (self.tmp(V128), self.tmp(V128)); self.lset(y); self.lset(x); self.lget(y); self.lget(x); self.simd(0x4f) } }
                ones(self); self.simd(0x4e);
                self.simd(if op == 0b00100 { Self::sub_op(sz) } else { Self::add_op(sz) });
            }
            0b00001 | 0b00101 if sz < 2 => { two(self); let b = [0x6f, 0x8f][sz as usize]; self.simd(b + u as u32 + if op == 0b00101 { 3 } else { 0 }) }
            0b00001 | 0b00101 => { // 32/64-bit saturating add/sub
                let (a, b, r) = (self.tmp(V128), self.tmp(V128), self.tmp(V128));
                two(self); self.lset(b); self.lset(a);
                let sub = op == 0b00101;
                self.lget(a); self.lget(b); self.simd(if sub { Self::sub_op(sz) } else { Self::add_op(sz) }); self.lset(r);
                if u {
                    // add: overflow if r < a -> ones ; sub: a < b -> 0
                    if sub { self.lget(r); self.lget(b); self.lget(a); self.icmp(sz, 3); self.simd(0x4f) }
                    else { self.lget(r); self.lget(a); self.lget(r); self.icmp(sz, 3); self.simd(0x50) }
                } else {
                    // overflow when (a^r)&(b^r) (add) or (a^b)&(a^r) (sub) negative -> saturate to sign(a)
                    let n = (8u32 << sz) - 1;
                    self.lget(a); self.ic(n as i32); self.simd(Self::shift_op(sz, 1));
                    self.vc(if sz == 2 { 0x7fffffff7fffffff7fffffff7fffffff } else { 0x7fffffffffffffff7fffffffffffffff }); self.simd(0x51);
                    self.lget(r);
                    if sub { self.lget(a); self.lget(b); self.simd(0x51); self.lget(a); self.lget(r); self.simd(0x51) } else { self.lget(a); self.lget(r); self.simd(0x51); self.lget(b); self.lget(r); self.simd(0x51) }
                    self.simd(0x4e); self.ic(n as i32); self.simd(Self::shift_op(sz, 1)); self.simd(0x52);
                }
            }
            0b10110 if sz == 1 && !u => { // sqdmulh (without the single saturating corner case of q15mulr rounding)
                let (a, b) = (self.tmp(V128), self.tmp(V128));
                two(self); self.lset(b); self.lset(a);
                let k = self.tmp(V128);
                self.lget(a); self.lget(b); self.simd(0xbc); self.ic(15); self.simd(0xac); self.lget(a); self.lget(b); self.simd(0xbd); self.ic(15); self.simd(0xac); self.simd(0x85); self.lset(k); self.lget(k);
            }
            _ => { self.unimplemented(w); return }
        }
        self.sv(q, rd);
    }
    fn vk(&mut self, d: bool, v: f64) {
        if d { let b = v.to_bits() as u128; self.vc(b | b << 64) } else { let b = (v as f32).to_bits() as u128; self.vc(b | b << 32 | b << 64 | b << 96) }
    }
    fn mul_i(&mut self, e: u32) {
        match e {
            1 => self.simd(0x95), 2 => self.simd(0xb5), 3 => self.simd(0xd5),
            _ => { // i8x16.mul via 16-bit
                let (a, b) = (self.tmp(V128), self.tmp(V128));
                self.lset(b); self.lset(a);
                let m = 0x00ff00ff00ff00ff00ff00ff00ff00ffu128;
                self.lget(a); self.lget(b); self.simd(0x95); self.vc(m); self.simd(0x4e);
                self.lget(a); self.ic(8); self.simd(0x8d); self.lget(b); self.ic(8); self.simd(0x8d); self.simd(0x95); self.ic(8); self.simd(0x8b);
                self.simd(0x50);
            }
        }
    }
    fn three_diff(&mut self, w: u32) {
        let (q, u, sz) = (bit(w, 30), bit(w, 29), bits(w, 23, 22));
        let (rd, rn, rm) = (bits(w, 4, 0), bits(w, 9, 5), bits(w, 20, 16));
        let op = bits(w, 15, 12);
        if sz == 3 { self.unimplemented(w); return }
        let mulop = [0x9c, 0xbc, 0xdc][sz as usize] + (u as u32) * 2 + q as u32;
        let wide = |s: &mut B, r: u32| { s.gv(q, r); s.extlow(sz, u, q) };
        match op {
            0 => { wide(self, rn); wide(self, rm); self.simd(Self::add_op(sz + 1)); self.sq(rd) }
            1 => { self.gq(rn); wide(self, rm); self.simd(Self::add_op(sz + 1)); self.sq(rd) }
            2 => { wide(self, rn); wide(self, rm); self.simd(Self::sub_op(sz + 1)); self.sq(rd) }
            3 => { self.gq(rn); wide(self, rm); self.simd(Self::sub_op(sz + 1)); self.sq(rd) }
            4 | 6 => { // addhn / subhn (u = rounding)
                self.gq(rn); self.gq(rm); self.simd(if op == 4 { Self::add_op(sz + 1) } else { Self::sub_op(sz + 1) });
                if u { let k = 1u128 << ((8 << sz) - 1); let mut c = 0u128; let mut i = 0; while i < 128 { c |= k << i; i += 16 << sz } self.vc(c); self.simd(Self::add_op(sz + 1)) }
                let t = self.tmp(V128); self.ltee(t); self.lget(t); self.shuf(lanes(sz, |i| (2 * i + 1) % (16 >> sz))); self.narrow_to(q, rd);
            }
            5 | 7 => { // abal / abdl
                let (a, b) = (self.tmp(V128), self.tmp(V128));
                wide(self, rn); self.lset(a); wide(self, rm); self.lset(b);
                if op == 5 { self.gq(rd) }
                self.lget(a); self.lget(b); self.simd(Self::sub_op(sz + 1)); self.abs_i(sz + 1);
                if op == 5 { self.simd(Self::add_op(sz + 1)) }
                self.sq(rd);
            }
            8 => { self.gq(rd); self.gv(q, rn); self.gv(q, rm); self.simd(mulop); self.simd(Self::add_op(sz + 1)); self.sq(rd) }
            10 => { self.gq(rd); self.gv(q, rn); self.gv(q, rm); self.simd(mulop); self.simd(Self::sub_op(sz + 1)); self.sq(rd) }
            12 => { self.gv(q, rn); self.gv(q, rm); self.simd(mulop); self.sq(rd) }
            _ => self.unimplemented(w),
        }
    }
    fn two_misc(&mut self, w: u32) {
        let (q, u, sz) = (bit(w, 30), bit(w, 29), bits(w, 23, 22));
        let (rd, rn) = (bits(w, 4, 0), bits(w, 9, 5));
        let op = bits(w, 16, 12);
        let d = bit(w, 22); let hi = bit(w, 23);
        let f = |s32: u32| if d { s32 + 0x0c } else { s32 };
        match (op, u) {
            (0, _) if sz == 3 || (u && sz == 2) => { self.unimplemented(w); return }
            (0, false) => { self.gv(q, rn); self.vc(0); self.shuf(core::array::from_fn(|i| { let b = (8 >> sz) as usize; let e = i >> sz; let g = e / b; (((g * b + (b - 1 - e % b)) << sz) + (i & ((1 << sz) - 1))) as u8 })) }
            (0, true) => { self.gv(q, rn); self.vc(0); self.shuf(core::array::from_fn(|i| { let b = (4 >> sz) as usize; let e = i >> sz; let g = e / b; (((g * b + (b - 1 - e % b)) << sz) + (i & ((1 << sz) - 1))) as u8 })) }
            (1, false) => { self.gv(q, rn); self.vc(0); self.shuf(core::array::from_fn(|i| (i ^ 1) as u8)) }
            (2, _) | (6, _) if sz < 2 => { if op == 6 { self.gv(q, rd) } self.gv(q, rn); self.simd(if sz == 0 { 0x7c } else { 0x7e } + u as u32); if op == 6 { self.simd(Self::add_op(sz + 1)) } }
            (2, _) | (6, _) => { let (a, uu) = (self.tmp(V128), u); if op == 6 { self.gv(q, rd) } self.gv(q, rn); self.lset(a);
                if q { self.lget(a); self.lget(a); self.shuf(lanes(2, |i| [0, 2, 1, 3][i as usize])); let b = self.tmp(V128); self.ltee(b); self.extlow(2, uu, false); self.lget(b); self.extlow(2, uu, true); self.simd(0xce) }
                else { self.lget(a); self.extlow(2, uu, false); let b = self.tmp(V128); self.ltee(b); self.lget(b); self.lget(b); self.shuf(lanes(3, |_| 1)); self.simd(0xce) }
                if op == 6 { self.simd(0xce) } }
            (3, false) | (4, false) | (3, true) => { self.unimplemented(w); return }
            (4, true) => { // clz
                let e = sz; let a = self.tmp(V128); let r = self.tmp(V128);
                self.gv(q, rn); self.lset(a); self.vc(0); self.lset(r);
                for l in 0..16u32 >> e {
                    self.lget(r); self.lget(a); self.simdl([0x16, 0x19, 0x1b][e as usize], l as u8); self.o(I32_CLZ); self.ic([24, 16, 0][e as usize]); self.o(I32_SUB); self.simdl([0x17, 0x1a, 0x1c][e as usize], l as u8); self.lset(r);
                }
                self.lget(r);
            }
            (5, false) => { self.gv(q, rn); self.simd(0x62) }
            (5, true) if sz == 0 => { self.gv(q, rn); self.simd(0x4d) }
            (5, true) => { // rbit bytes
                let a = self.tmp(V128); self.gv(q, rn); self.lset(a);
                let nib = 0x0f0e0d0c0b0a09080706050403020100u128; let _ = nib;
                let rev: [u8; 16] = core::array::from_fn(|i| (i as u8).reverse_bits());
                let revh = u128::from_le_bytes(rev); let revl = u128::from_le_bytes(rev.map(|b| b >> 4));
                self.vc(revh); self.lget(a); self.vc(0x0f0f0f0f0f0f0f0f0f0f0f0f0f0f0f0f); self.simd(0x4e); self.simd(0x0e);
                self.vc(revl); self.lget(a); self.ic(4); self.simd(0x6d); self.simd(0x0e); self.simd(0x50);
            }
            (7, _) => { self.unimplemented(w); return }
            (8, false) => { self.gv(q, rn); self.vc(0); self.icmp(sz, 1) }
            (8, true) => { self.gv(q, rn); self.vc(0); self.icmp(sz, 2) }
            (9, false) => { self.gv(q, rn); self.vc(0); self.icmp(sz, 0) }
            (9, true) => { self.vc(0); self.gv(q, rn); self.icmp(sz, 2) }
            (10, false) => { self.vc(0); self.gv(q, rn); self.icmp(sz, 1) }
            (11, false) => { self.gv(q, rn); self.abs_i(sz) }
            (11, true) => { self.gv(q, rn); self.neg_i(sz) }
            (12..=14, _) if hi => { self.gv(q, rn); self.vc(0); let o = match (op, u) { (12, false) => 3, (12, true) => 5, (13, false) => 0, (13, true) => 4, (14, false) => 2, _ => { self.unimplemented(w); return } }; self.simd(if d { 0x47 } else { 0x41 } + o) }
            (15, false) if hi => { self.gv(q, rn); self.simd(f(0xe0)) }
            (15, true) if hi => { self.gv(q, rn); self.simd(f(0xe1)) }
            (18, false) => { let t = self.tmp(V128); self.gq(rn); self.ltee(t); self.lget(t); self.shuf(lanes(sz, |i| (2 * i) % (16 >> sz))); self.narrow_to(q, rd); return }
            (18, true) => { self.gq(rn); self.vc(0); self.sqxt(sz, 1); self.narrow_to(q, rd); return }
            (20, _) => { self.gq(rn); self.sqxt_pre(sz, u); self.narrow_to(q, rd); return }
            (19, true) => { self.gv(q, rn); self.extlow(sz, true, q); self.ic(8 << sz); self.simd(Self::shift_op(sz + 1, 0)); self.sq(rd); return } // shll
            (22, false) if sz == 1 => { self.gq(rn); self.simd(0x5e); self.narrow_to(q, rd); return } // fcvtn
            (22, false) if sz == 0 => { // f32x4 -> f16x4
                let (a, r) = (self.tmp(V128), self.tmp(V128)); self.gq(rn); self.lset(a); self.vc(0); self.lset(r);
                for l in 0..4u8 { self.lget(r); self.lget(a); self.simdl(0x1f, l); self.f32_to_half(); self.simdl(0x1a, l); self.lset(r) }
                self.lget(r); self.narrow_to(q, rd); return;
            }
            (23, false) if sz == 1 => { self.gv(q, rn); if q { let t = self.tmp(V128); self.ltee(t); self.lget(t); self.shuf(lanes(3, |_| 1)) } self.simd(0x5f); self.sq(rd); return } // fcvtl
            (23, false) if sz == 0 => {
                let (a, r) = (self.tmp(V128), self.tmp(V128)); self.gv(q, rn); self.lset(a); self.vc(0); self.lset(r);
                for l in 0..4u8 { self.lget(r); self.lget(a); self.simdl(0x19, l + if q { 4 } else { 0 }); self.half_to_f32(); self.simdl(0x20, l); self.lset(r) }
                self.lget(r); self.sq(rd); return;
            }
            (24, _) | (25, _) => { // frint n/a/p x / m/z/i
                self.gv(q, rn);
                let m = match (op, u, hi) { (24, false, false) | (25, true, false) | (25, true, true) => 0, (24, false, true) => 1, (25, false, false) => 2, (25, false, true) => 3, _ => 4 };
                self.vround(d, m);
            }
            (26..=28, _) if !(op == 28 && hi) => {
                self.gv(q, rn);
                let m = match (op, hi) { (26, false) => 0, (26, true) => 1, (27, false) => 2, (27, true) => 3, _ => 4 };
                if m != 3 { self.vround(d, m) }
                if !d { self.simd(0xf8 + u as u32) } else { let (a, r) = (self.tmp(V128), self.tmp(V128)); self.lset(a); self.vc(0); self.lset(r); for l in 0..2u8 { self.lget(r); self.lget(a); self.simdl(0x21, l); self.sat(6 + u as u8); self.simdl(0x1e, l); self.lset(r) } self.lget(r) }
            }
            (29, _) if !hi => { self.gv(q, rn); self.vicvt(d, u) }
            (29, false) => { self.vk(d, 1.0); self.gv(q, rn); self.simd(f(0xe7)) } // frecpe
            (29, true) => { self.vk(d, 1.0); self.gv(q, rn); self.simd(if d { 0xef } else { 0xe3 }); self.simd(f(0xe7)) }
            (31, true) if hi => { self.gv(q, rn); self.simd(if d { 0xef } else { 0xe3 }) }
            _ => { self.unimplemented(w); return }
        }
        self.sv(q, rd);
    }
    fn vicvt(&mut self, d: bool, u: bool) {
        if !d { self.simd(0xfa + u as u32); return }
        let (a, r) = (self.tmp(V128), self.tmp(V128)); self.lset(a); self.vc(0); self.lset(r);
        for l in 0..2u8 { self.lget(r); self.lget(a); self.simdl(0x1d, l); self.icvt(true, true, u); self.simdl(0x22, l); self.lset(r) }
        self.lget(r)
    }
    fn vround(&mut self, d: bool, m: u32) {
        if m < 4 { self.simd(if d { [0x94, 0x74, 0x75, 0x7a] } else { [0x6a, 0x67, 0x68, 0x69] }[m as usize]); return }
        // round half away: t = trunc(x); t + (|x-t| >= .5 ? copysign(1,x) : 0), sign preserved
        let (x, t) = (self.tmp(V128), self.tmp(V128));
        let f = |s32: u32| if d { s32 + 0x0c } else { s32 };
        let sign = if d { 0x80000000000000008000000000000000u128 } else { 0x80000000800000008000000080000000 };
        self.ltee(x); self.simd(if d { 0x7a } else { 0x69 }); self.lset(t);
        self.lget(t); self.lget(x); self.lget(t); self.simd(f(0xe5)); self.simd(f(0xe0)); self.vk(d, 0.5); self.simd(if d { 0x4c } else { 0x46 }); self.vk(d, 1.0); self.simd(0x4e);
        self.lget(x); self.vc(sign); self.simd(0x4e); self.simd(0x50); self.simd(f(0xe4));
    }
    fn across(&mut self, w: u32) {
        let (q, u, sz) = (bit(w, 30), bit(w, 29), bits(w, 23, 22));
        let (rd, rn) = (bits(w, 4, 0), bits(w, 9, 5));
        let op = bits(w, 16, 12);
        let put = |s: &mut B, e: u32| { // stack i32 -> scalar element in rd
            if e == 2 { s.o(F32_REINT); s.ss(rd) } else { let t = s.tmp(I32); s.lset(t); s.vc(0); s.lget(t); s.simdl([0x17, 0x1a][e as usize], 0); s.sq(rd) } };
        let v = self.tmp(V128);
        self.gv(q, rn); self.lset(v);
        // fold helper
        let fold = |s: &mut B, o: u32| {
            let mut n = if q { 8u8 } else { 4 };
            while n >= 1 << sz { s.lget(v); s.lget(v); s.lget(v); s.shuf(core::array::from_fn(|i| ((i as u8 + n) & 15) as u8)); s.simd(o); s.lset(v); n /= 2 }
        };
        let ext = |s: &mut B| { s.lget(v); s.simdl([0x16, 0x19, 0x1b][sz as usize], 0) };
        match (op, u) {
            (0b11011, false) => { fold(self, Self::add_op(sz)); ext(self); put(self, sz) }
            (0b01010, _) if sz < 3 => { fold(self, [0x78, 0x98, 0xb8][sz as usize] + u as u32); ext(self); put(self, sz) }
            (0b11010, _) if sz < 3 => { fold(self, [0x76, 0x96, 0xb6][sz as usize] + u as u32); ext(self); put(self, sz) }
            (0b00011, _) if sz < 2 => { // addlv
                if !q { self.lget(v); self.clean64(); self.lset(v) }
                self.lget(v); self.simd(if sz == 0 { 0x7c } else { 0x7e } + u as u32); self.lset(v);
                if sz == 0 { self.lget(v); self.simd(if u { 0x7f } else { 0x7e }); self.lset(v) }
                self.lget(v); self.lget(v); self.lget(v); self.shuf(lanes(3, |_| 1)); self.simd(0xae); self.lset(v);
                self.lget(v); self.simdl(0x1b, 0); self.lget(v); self.simdl(0x1b, 1); self.o(I32_ADD);
                put(self, sz + 1);
            }
            (0b01100, true) | (0b01111, true) => { // fmaxnmv/fminnmv/fmaxv/fminv
                let hi = bit(w, 23); let nm = op == 0b01100;
                let e = |s: &mut B, l: u8| { s.lget(v); s.simdl(0x1f, l) };
                let f = |s: &mut B| if nm { s.fminmaxnm(false, !hi) } else { s.o(if hi { F32_MIN } else { F32_MAX }) };
                e(self, 0); e(self, 1); f(self); e(self, 2); e(self, 3); f(self); f(self); self.ss(rd);
            }
            _ => self.unimplemented(w),
        }
    }
    fn shift_imm(&mut self, w: u32) {
        let (q, u) = (bit(w, 30), bit(w, 29));
        let (rd, rn) = (bits(w, 4, 0), bits(w, 9, 5));
        let immh = bits(w, 22, 19); let imm = bits(w, 22, 16);
        let e = 31 - immh.leading_zeros();
        let es = 8u32 << e;
        let r = 2 * es - imm; let l = imm - es;
        let op = bits(w, 15, 11);
        let shr = |s: &mut B, u: bool| { if r == es { if u { s.o(DROP); s.vc(0) } else { s.ic(es as i32 - 1); s.simd(Self::shift_op(e, 1)) } } else { s.ic(r as i32); s.simd(Self::shift_op(e, if u { 2 } else { 1 })) } };
        let rnd = |s: &mut B, u: bool| { // rounding right shift: ((x >> (r-1)) + 1) >> 1 without overflow = (x>>r) + ((x>>(r-1))&1)
            let x = s.tmp(V128); s.ltee(x); shr(s, u);
            s.lget(x); if r > 1 { s.ic(r as i32 - 1); s.simd(Self::shift_op(e, 2)) } let mut c = 0u128; let mut i = 0; while i < 128 { c |= 1u128 << i; i += es } s.vc(c); s.simd(0x4e); s.simd(Self::add_op(e)) };
        match op {
            0b00000 => { self.gv(q, rn); shr(self, u); self.sv(q, rd) }
            0b00010 => { self.gv(q, rd); self.gv(q, rn); shr(self, u); self.simd(Self::add_op(e)); self.sv(q, rd) }
            0b00100 => { self.gv(q, rn); rnd(self, u); self.sv(q, rd) }
            0b00110 => { self.gv(q, rd); self.gv(q, rn); rnd(self, u); self.simd(Self::add_op(e)); self.sv(q, rd) }
            0b01010 if !u => { self.gv(q, rn); self.ic(l as i32); self.simd(Self::shift_op(e, 0)); self.sv(q, rd) }
            0b01010 | 0b01000 if u => { // sli / sri
                let em: u64 = if es == 64 { !0 } else { (1 << es) - 1 };
                let m = if op == 0b01010 { (em << l) & em } else if r == es { 0 } else { em >> r };
                let mut c = 0u128; let mut i = 0; while i < 128 { c |= (m as u128) << i; i += es }
                self.gv(q, rn); if op == 0b01010 { self.ic(l as i32); self.simd(Self::shift_op(e, 0)) } else { shr(self, true) }
                self.gv(q, rd); self.vc(c); self.simd(0x52); self.sv(q, rd);
            }
            0b01110 if u => { // uqshl immediate
                let x = self.tmp(V128);
                self.gv(q, rn); self.lset(x);
                self.lget(x); self.ic(l as i32); self.simd(Self::shift_op(e, 0));
                self.lget(x); self.lget(x); self.ic(l as i32); self.simd(Self::shift_op(e, 0)); self.ic(l as i32); self.simd(Self::shift_op(e, 2)); self.icmp(e, 0); self.simd(0x4d); self.simd(0x50); self.sv(q, rd);
            }
            0b10100 => { self.gv(q, rn); self.extlow(e, u, q); if l > 0 { self.ic(l as i32); self.simd(Self::shift_op(e + 1, 0)) } self.sq(rd) }
            0b10000 | 0b10001 | 0b10010 | 0b10011 => { // narrowing right shifts, source elements are 2*es
                let round = op & 1 == 1; let sat = op & 2 != 0 || u;
                let uns_src = u && op & 2 != 0;
                let x = self.tmp(V128);
                let we = e + 1;
                self.gq(rn);
                let k = if uns_src || !sat { 2 } else { 1 };
                if round { self.ltee(x); self.ic(r as i32); self.simd(Self::shift_op(we, k)); self.lget(x); if r > 1 { self.ic(r as i32 - 1); self.simd(Self::shift_op(we, 2)) } let mut c = 0u128; let mut i = 0; while i < 128 { c |= 1u128 << i; i += 2 * es } self.vc(c); self.simd(0x4e); self.simd(Self::add_op(we)) }
                else { self.ic(r as i32); self.simd(Self::shift_op(we, k)) }
                if !sat { let t = self.tmp(V128); self.ltee(t); self.lget(t); self.shuf(lanes(e, |i| (2 * i) % (16 >> e))) }
                else if op & 2 == 0 { self.vc(0); self.sqxt(e, 1) } // sqshrun
                else { self.sqxt_pre(e, u) }
                self.narrow_to(q, rd);
            }
            0b11100 | 0b11111 if e >= 2 => {
                let d = e == 3; self.gv(q, rn);
                let f = |s32: u32| if d { s32 + 0x0c } else { s32 };
                if op == 0b11100 { self.vicvt(d, u); self.vk(d, (2f64).powi(-(r as i32))); self.simd(f(0xe6)) }
                else if !d { self.vk(d, (2f64).powi(r as i32)); self.simd(f(0xe6)); self.simd(0xf8 + u as u32) }
                else { self.o(DROP); self.unimplemented(w); return }
                self.sv(q, rd);
            }
            _ => self.unimplemented(w),
        }
    }
    fn by_elem(&mut self, w: u32) {
        let (q, u, sz) = (bit(w, 30), bit(w, 29), bits(w, 23, 22));
        let (rd, rn) = (bits(w, 4, 0), bits(w, 9, 5));
        let (l, m, h) = (bits(w, 21, 21), bits(w, 20, 20), bits(w, 11, 11));
        let op = bits(w, 15, 12);
        let (e, rm, ix);
        let fp = matches!((op, u), (1, false) | (5, false) | (9, _));
        if fp { if sz < 2 { self.unimplemented(w); return } }
        match sz { 1 => { e = 1; rm = bits(w, 19, 16); ix = h << 2 | l << 1 | m } 2 => { e = 2; rm = bits(w, 20, 16); ix = h << 1 | l } 3 => { e = 3; rm = bits(w, 20, 16); ix = h } _ => { self.unimplemented(w); return } }
        let elem = |s: &mut B| { s.gvidx(rm, e, ix); s.dup_lane(e, ix) };
        if fp {
            let d = e == 3; let f = |s32: u32| if d { s32 + 0x0c } else { s32 };
            if op != 9 { self.gv(q, rd) }
            self.gv(q, rn); elem(self); self.simd(f(0xe6));
            if op == 1 { self.simd(f(0xe4)) } else if op == 5 { self.simd(f(0xe5)) }
            self.sv(q, rd); return;
        }
        if e == 3 { self.unimplemented(w); return }
        let mulop = [0, 0xbc, 0xdc][e as usize] + (u as u32) * 2 + q as u32;
        match (op, u) {
            (8, false) => { self.gv(q, rn); elem(self); self.mul_i(e); self.sv(q, rd) }
            (0, true) | (4, true) => { self.gv(q, rd); self.gv(q, rn); elem(self); self.mul_i(e); self.simd(if op == 0 { Self::add_op(e) } else { Self::sub_op(e) }); self.sv(q, rd) }
            (10, _) => { self.gv(q, rn); elem(self); self.simd(mulop); self.sq(rd) }
            (2, _) | (6, _) => { self.gq(rd); self.gv(q, rn); elem(self); self.simd(mulop); self.simd(if op == 2 { Self::add_op(e + 1) } else { Self::sub_op(e + 1) }); self.sq(rd) }
            _ => self.unimplemented(w),
        }
    }

    // ------------------------------------------------------------ structure load/store
    /// stack: nothing; combine bytes from `src` temps: want(i) = (vector index, byte)
    fn gather(&mut self, src: &[u32], want: impl Fn(usize) -> (usize, u8)) {
        if src.len() == 1 { self.lget(src[0]); self.vc(0); self.shuf(core::array::from_fn(|i| want(i).1)); return }
        self.lget(src[0]); self.lget(src[1]);
        self.shuf(core::array::from_fn(|i| { let (v, b) = want(i); if v == 0 { b } else if v == 1 { 16 + b } else { 0 } }));
        for k in 2..src.len() { self.lget(src[k]); self.shuf(core::array::from_fn(|i| { let (v, b) = want(i); if v == k { 16 + b } else { i as u8 } })) }
    }
    pub fn simd_struct(&mut self, w: u32) {
        let q = bit(w, 30);
        let (rt, rn, rm) = (bits(w, 4, 0), bits(w, 9, 5), bits(w, 20, 16));
        let (l, post) = (bit(w, 22), bit(w, 23));
        if bit(w, 31) || bits(w, 29, 25) != 0b00110 { self.unimplemented(w); return }
        if !l { self.side = true }
        let total: i64;
        let base = self.tmp(I32);
        let o = self.addr(rn, 0); let _ = o; self.lset(base);
        if !bit(w, 24) {
            let (rpt, sel) = match bits(w, 15, 12) { 0 => (1, 4), 2 => (4, 1), 4 => (1, 3), 6 => (3, 1), 7 => (1, 1), 8 => (1, 2), 10 => (2, 1), _ => { self.unimplemented(w); return } };
            let e = bits(w, 11, 10);
            let vb = if q { 16u32 } else { 8 };
            let n = rpt * sel;
            total = (n * vb) as i64;
            let reg = |i: u32| (rt + i) & 31;
            if sel == 1 {
                for i in 0..n { self.lget(base); let off = i * vb; if l { if q { self.vmem(0, off); self.sq(reg(i)) } else { self.load_d(reg(i), off) } } else if q { self.gq(reg(i)); self.vmem(11, off) } else { self.gd(reg(i)); self.mem(F64_STORE, off) } }
            } else {
                let es = 1u32 << e; let ne = vb / es;
                let t: Vec<u32> = (0..n).map(|_| self.tmp(V128)).collect();
                if l {
                    for i in 0..n { self.lget(base); self.vmem(if q { 0 } else { 0x5d }, i * vb); self.lset(t[i as usize]) }
                    for r in 0..n {
                        self.gather(&t, |b| { let b = b as u32; let el = (b / es) % ne; let p = (el * n + r) * es + b % es; ((p / vb) as usize, (p % vb) as u8) });
                        self.sv(q, reg(r));
                    }
                } else {
                    for i in 0..n { self.gv(q, reg(i)); self.lset(t[i as usize]) }
                    for v in 0..n {
                        self.lget(base);
                        self.gather(&t, |b| { let p = v * vb + (b as u32 % vb); let el = p / es; ((el % n) as usize, ((el / n) * es + p % es) as u8) });
                        if q { self.vmem(11, v * vb) } else { self.vmeml(0x5b, v * vb, 0) }
                    }
                }
            }
        } else {
            let (r, op, s, size) = (bits(w, 21, 21), bits(w, 15, 13), bits(w, 12, 12), bits(w, 11, 10));
            let n = ((op & 1) << 1 | r) + 1;
            let scale = op >> 1;
            let reg = |i: u32| (rt + i) & 31;
            if scale == 3 { // replicate
                total = (n << size) as i64;
                for i in 0..n { self.lget(base); self.vmem([7, 8, 9, 10][size as usize], i << size); self.sv(q, reg(i)) }
            } else {
                let (e, ix) = match scale { 0 => (0, (q as u32) << 3 | s << 2 | size), 1 => (1, (q as u32) << 2 | s << 1 | size >> 1), _ => if size & 1 == 0 { (2, (q as u32) << 1 | s) } else { (3, q as u32) } };
                total = (n << e) as i64;
                for i in 0..n {
                    self.lget(base);
                    if l { self.gq(reg(i)); self.vmeml(0x54 + e, i << e, ix as u8); self.sq(reg(i)) }
                    else { self.gvidx(reg(i), e, ix); self.vmeml(0x58 + e, i << e, ix as u8) }
                }
            }
        }
        if post {
            let s = self.side;
            if rm == 31 { if rn == 31 { self.gsp(); self.ic(total as i32); self.o(I32_ADD); self.lset(0); self.side = true } else { self.gx(rn); self.lc(total); self.o(I64_ADD); self.sx(rn) } }
            else { self.gxs(rn); self.gx(rm); self.o(I64_ADD); self.ss_(true, rn) }
            self.side |= s;
        }
    }
}
