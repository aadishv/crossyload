//! Module assembly.
use crate::build::*;
use crate::wasm::{op::*, *};

pub const NIMP: u32 = 2; // hcall, unimpl
pub const NHELP: u32 = 4;
pub struct ModuleSpec<'a> { pub bodies: &'a [Vec<u8>], pub table: &'a [u32], pub mem_min: u64, pub mem_max: u64, pub exports: Vec<(String, u32)>, pub data: Vec<(u64, Vec<u8>)>, pub hints: Vec<(u32, Vec<(u32, u8)>)> /* body index -> (offset, likely) */ }

fn helpers() -> Vec<Vec<u8>> {
    let mut out = vec![];
    // umulh(a,b)
    let mut b = B::new(0); b.emit = true; b.nparams = 2;
    fn mulh(b: &mut B, signed: bool) {
        let v: Vec<u32> = (0..5).map(|_| b.new_local(I64)).collect();
        let (al, ah, bl, bh, t) = (v[0], v[1], v[2], v[3], v[4]);
        let sh = if signed { I64_SHR_S } else { I64_SHR_U };
        b.lget(0); b.lc(0xffffffff); b.o(I64_AND); b.lset(al); b.lget(0); b.lc(32); b.o(sh); b.lset(ah);
        b.lget(1); b.lc(0xffffffff); b.o(I64_AND); b.lset(bl); b.lget(1); b.lc(32); b.o(sh); b.lset(bh);
        // t = ah*bl + (al*bl >> 32)
        b.lget(ah); b.lget(bl); b.o(I64_MUL); b.lget(al); b.lget(bl); b.o(I64_MUL); b.lc(32); b.o(I64_SHR_U); b.o(I64_ADD); b.lset(t);
        // ah*bh + (t >> 32) + ((al*bh + (t & mask)) >> 32)
        b.lget(ah); b.lget(bh); b.o(I64_MUL); b.lget(t); b.lc(32); b.o(sh); b.o(I64_ADD);
        b.lget(al); b.lget(bh); b.o(I64_MUL); b.lget(t); b.lc(0xffffffff); b.o(I64_AND); b.o(I64_ADD); b.lc(32); b.o(sh); b.o(I64_ADD); b.o(END);
    }
    fn fin(b: &B) -> Vec<u8> { let mut c = vec![]; uleb(&mut c, b.ltypes.len() as u64); for &t in &b.ltypes { c.push(1); c.push(t) } c.extend_from_slice(&b.code); c }
    mulh(&mut b, false); out.push(fin(&b));
    let mut b = B::new(0); b.emit = true; b.nparams = 2; mulh(&mut b, true); out.push(fin(&b));
    let mut b = B::new(0); b.emit = true; b.nparams = 1;
    for (m, s) in [(0x5555555555555555u64, 1), (0x3333333333333333, 2), (0x0f0f0f0f0f0f0f0f, 4)] {
        b.lget(0); b.lc(s); b.o(I64_SHR_U); b.lc(m as i64); b.o(I64_AND); b.lget(0); b.lc(m as i64); b.o(I64_AND); b.lc(s); b.o(I64_SHL); b.o(I64_OR); b.lset(0);
    }
    b.lget(0); b.simd(0x12); b.vc(0); b.shuf([7, 6, 5, 4, 3, 2, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0]); b.simdl(0x1d, 0); b.o(END); out.push(fin(&b));
    // fma(a,n,m): bionic's pow needs the product unrounded. Adds back the exact errors of product (Dekker) and sum (Knuth)
    let mut b = B::new(0); b.emit = true; b.nparams = 3;
    const ADD: u8 = F64_ABS + 7; const SUB: u8 = F64_ABS + 8; const MUL: u8 = F64_ABS + 9;
    let v: Vec<u32> = (0..7).map(|_| b.new_local(F64)).collect();
    let (p, s, nh, nl, mh, ml, t) = (v[0], v[1], v[2], v[3], v[4], v[5], v[6]);
    for (x, h, l) in [(1, nh, nl), (2, mh, ml)] {
        b.lget(x); b.f64c(134217729.0); b.o(MUL); b.ltee(t); b.lget(t); b.lget(x); b.o(SUB); b.o(SUB); b.lset(h); b.lget(x); b.lget(h); b.o(SUB); b.lset(l);
    }
    b.lget(1); b.lget(2); b.o(MUL); b.lset(p); b.lget(0); b.lget(p); b.o(ADD); b.lset(s);
    // nl*ml - (((p - nh*mh) - nl*mh) - nh*ml)
    b.lget(nl); b.lget(ml); b.o(MUL); b.lget(p); for (x, y) in [(nh, mh), (nl, mh), (nh, ml)] { b.lget(x); b.lget(y); b.o(MUL); b.o(SUB) } b.o(SUB);
    // + (a - (s - t)) + (p - t) with t = s - a
    b.lget(0); b.lget(s); b.lget(s); b.lget(0); b.o(SUB); b.ltee(t); b.o(SUB); b.o(SUB); b.lget(p); b.lget(t); b.o(SUB); b.o(ADD); b.o(ADD); b.lset(t);
    // s alone when the error is 0 (keeps -0) or not finite
    b.lget(s); b.lget(t); b.o(ADD); b.lget(s); b.lget(t); b.o(F64_ABS); b.f64c(0.0); b.o(F64_GT); b.lget(t); b.o(F64_ABS); b.f64c(f64::INFINITY); b.o(F64_LT); b.o(I32_AND); b.o(SELECT); b.o(END); out.push(fin(&b));
    out
}

pub fn write(m: &ModuleSpec) -> Vec<u8> {
    let mut o = b"\0asm\x01\0\0\0".to_vec();
    let mut s = vec![];
    let ft = |s: &mut Vec<u8>, p: &[u8], r: &[u8]| { s.push(0x60); uleb(s, p.len() as u64); s.extend_from_slice(p); uleb(s, r.len() as u64); s.extend_from_slice(r) };
    uleb(&mut s, 9);
    ft(&mut s, &[I32, I64, I64, I64, I64], &[I64]);
    ft(&mut s, &[], &[I64, I32]);
    ft(&mut s, &[I64, I64], &[I64]);
    ft(&mut s, &[I64], &[I64]);
    ft(&mut s, &[I32, I32, I64, I64, I64, I64], &[I64]);
    ft(&mut s, &[I64, I32], &[]);
    ft(&mut s, &[I32, I32, I64, I64, I64, I64], &[I64]); // invoke(addr, sp, x0..x3)
    ft(&mut s, &[I32, I32], &[]); // warm(list, count)
    ft(&mut s, &[F64, F64, F64], &[F64]);
    section(&mut o, 1, &s);
    s.clear(); uleb(&mut s, 3);
    name(&mut s, "e"); name(&mut s, "hcall"); s.push(0); uleb(&mut s, 4);
    name(&mut s, "e"); name(&mut s, "unimpl"); s.push(0); uleb(&mut s, 5);
    name(&mut s, "e"); name(&mut s, "mem"); s.push(2); s.push(3); uleb(&mut s, m.mem_min); uleb(&mut s, m.mem_max);
    section(&mut o, 2, &s);
    let n = m.bodies.len() as u64;
    s.clear(); uleb(&mut s, n + NHELP as u64 + 2);
    s.push(2); s.push(2); s.push(3); s.push(8);
    for _ in 0..n { s.push(0) }
    s.push(6); s.push(7);
    section(&mut o, 3, &s);
    s.clear(); s.push(1); s.push(0x70); s.push(0); uleb(&mut s, m.table.len() as u64 + 1); section(&mut o, 4, &s);
    s.clear(); s.push(1); s.push(0); uleb(&mut s, 5); section(&mut o, 13, &s); // tag
    s.clear(); uleb(&mut s, 65);
    for i in 0..65u32 { if i < 32 { s.extend_from_slice(&[I64, 1, 0x42, 0, 0x0b]) } else if i < 64 { s.push(V128); s.push(1); s.push(0xfd); s.push(12); s.extend_from_slice(&[0; 16]); s.push(0x0b) } else { s.extend_from_slice(&[I32, 1, 0x41, 0, 0x0b]) } }
    section(&mut o, 6, &s);
    let inv = NIMP + NHELP + n as u32;
    s.clear(); uleb(&mut s, m.exports.len() as u64 + 33 + 4);
    for i in 0..32u32 { name(&mut s, &format!("g{}", i)); s.push(3); uleb(&mut s, i as u64) }
    name(&mut s, "gsp"); s.push(3); uleb(&mut s, G_SP as u64);
    name(&mut s, "tag"); s.push(4); s.push(0);
    name(&mut s, "tab"); s.push(1); s.push(0);
    name(&mut s, "invoke"); s.push(0); uleb(&mut s, inv as u64);
    name(&mut s, "warm"); s.push(0); uleb(&mut s, inv as u64 + 1);
    for (nm, f) in &m.exports { name(&mut s, nm); s.push(0); uleb(&mut s, *f as u64) }
    section(&mut o, 7, &s);
    s.clear(); s.push(1); s.push(0); s.extend_from_slice(&[0x41, 1, 0x0b]); uleb(&mut s, m.table.len() as u64); for f in m.table { uleb(&mut s, *f as u64) } section(&mut o, 9, &s);
    if !m.hints.is_empty() {
        s.clear(); name(&mut s, "metadata.code.branch_hint"); uleb(&mut s, m.hints.len() as u64);
        for (f, h) in &m.hints { uleb(&mut s, (NIMP + NHELP + f) as u64); uleb(&mut s, h.len() as u64); for (o, v) in h { uleb(&mut s, *o as u64); s.push(1); s.push(*v) } }
        section(&mut o, 0, &s);
    }
    let mut c = vec![]; uleb(&mut c, n + NHELP as u64 + 2);
    for h in helpers().iter().chain(m.bodies.iter()) { uleb(&mut c, h.len() as u64); c.extend_from_slice(h) }
    let inv = [0u8, LGET, 1, LGET, 2, LGET, 3, LGET, 4, LGET, 5, LGET, 0, I32_LOAD, 0, 0, CALL_IND, 0, 0, END];
    uleb(&mut c, inv.len() as u64); c.extend_from_slice(&inv);
    // call every listed table entry with sp == 0
    let wf = [0u8, LOOP, 0x40, LGET, 1, IF, 0x40, 0x41, 0, 0x42, 0, 0x42, 0, 0x42, 0, 0x42, 0, LGET, 0, I32_LOAD, 2, 0, CALL_IND, 0, 0, DROP, LGET, 0, 0x41, 4, I32_ADD, LSET, 0, LGET, 1, 0x41, 1, I32_SUB, LSET, 1, BR, 1, END, END, END];
    uleb(&mut c, wf.len() as u64); c.extend_from_slice(&wf);
    section(&mut o, 10, &c);
    if !m.data.is_empty() {
        s.clear(); uleb(&mut s, m.data.len() as u64);
        for (a, d) in &m.data { s.push(0); s.push(0x41); sleb(&mut s, *a as u32 as i32 as i64); s.push(0x0b); uleb(&mut s, d.len() as u64); s.extend_from_slice(d) }
        section(&mut o, 11, &s);
    }
    o
}
