//! Emission builder. Every instruction is lifted twice through the same code:
//! once in scan mode (recording register accesses) and once in emit mode
//! (producing wasm using the web types computed from the scan).
use crate::wasm::{op::*, *};
use std::collections::HashMap;

pub const FL: u8 = 64; // flags pseudo register
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum View { W, X, S, D, V64, Q, Any, Flag }
/// type of a web: which wasm local holds it
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum WT { None, I32, I64, F32, F64, V64, V128, Flag }
#[derive(Clone, Copy, Debug)]
pub struct Acc { pub reg: u8, pub def: bool, pub view: View, pub k: bool, pub fl: bool, pub slot: bool }

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum FK { Sub32, Sub64, Log32, Log64, Add32, Add64, FS, FD, Mat }
#[derive(Clone, Copy, Debug)]
pub struct FI { pub k: FK, pub bc: Option<i64>, pub ccmp: Option<u8> }

pub const G_X: u32 = 0; // globals 0..=30 : x0..x30 (i64)
pub const G_TP: u32 = 31; // i64
pub const G_V: u32 = 32; // globals 32..=63 : v0..v31 (v128)
pub const G_SP: u32 = 64; // i32, only used for thread start / signal delivery

/// what a stlxr takes off a list: nothing, its first node, all of it
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum Pop { No, Node, All }

pub const H_UMULH: u32 = 0;
pub const H_SMULH: u32 = 1;
pub const H_RBIT64: u32 = 2;
pub const H_FMA: u32 = 3;

pub struct B {
    pub emit: bool,
    pub code: Vec<u8>,
    pub accs: Vec<Acc>,
    pub cur: usize,
    pub side: bool,
    pub kx: [Option<u64>; 31],
    pub wt: Vec<WT>,     // per access
    pub web: Vec<u32>,   // per access (flags only)
    pub live: Vec<bool>, // per access: def has a use
    pub skip: Vec<bool>, // per access: flush candidate not needed
    pub kset: Vec<u64>,  // constants materialised (scan mode)
    pub fmat: Vec<bool>, // per web: needs materialised nzcv
    pub finfo: HashMap<u32, FI>,
    pub ltypes: Vec<u8>, // non-param locals
    pub nparams: u32,
    pub regloc: [[u32; 5]; 65],
    pub tmps: [Vec<u32>; 5],
    pub tmpn: [usize; 5],
    pub floc: [u32; 8],
    pub helper_base: u32, // function index of internal helpers
    pub unimpl: bool,
    pub skipst: u8, // bit i: the i-th register of this store is a callee-saved spill that is not needed
    pub test: bool,
    pub mon: u32,
    pub pop: Pop,
}
fn tyix(t: u8) -> usize { (0x7f - t) as usize }
const NOL: u32 = u32::MAX;

impl B {
    pub fn new(helper_base: u32) -> B {
        B { emit: false, code: vec![], accs: vec![], cur: 0, side: false, kx: [None; 31], wt: vec![], web: vec![], live: vec![], skip: vec![], kset: vec![], fmat: vec![], finfo: HashMap::new(),
            ltypes: vec![], nparams: 5, regloc: [[NOL; 5]; 65], tmps: Default::default(), tmpn: [0; 5], floc: [NOL; 8], helper_base, unimpl: false, skipst: 0, test: false, mon: NOL, pop: Pop::No }
    }
    pub fn reset(&mut self) {
        self.emit = false; self.code.clear(); self.accs.clear(); self.cur = 0; self.kx = [None; 31];
        self.wt.clear(); self.web.clear(); self.live.clear(); self.skip.clear(); self.kset.clear(); self.fmat.clear(); self.finfo.clear(); self.ltypes.clear();
        self.regloc = [[NOL; 5]; 65];
        for t in &mut self.tmps { t.clear() }
        self.tmpn = [0; 5]; self.floc = [NOL; 8]; self.unimpl = false; self.mon = NOL;
        for i in 0..4 { self.regloc[i][tyix(I64)] = 1 + i as u32; }
    }
    pub fn begin_insn(&mut self) { self.side = false; self.tmpn = [0; 5]; }
    pub fn new_local(&mut self, t: u8) -> u32 { self.ltypes.push(t); self.nparams + self.ltypes.len() as u32 - 1 }
    pub fn tmp(&mut self, t: u8) -> u32 {
        if !self.emit { return 0; }
        let i = tyix(t);
        let n = self.tmpn[i];
        self.tmpn[i] += 1;
        if n == self.tmps[i].len() { let l = self.new_local(t); self.tmps[i].push(l); }
        self.tmps[i][n]
    }
    fn rl(&mut self, r: u8, t: u8) -> u32 {
        let v = self.regloc[r as usize][tyix(t)];
        if v != NOL { return v; }
        let l = self.new_local(t);
        self.regloc[r as usize][tyix(t)] = l;
        l
    }
    // ---- raw emission
    pub fn o(&mut self, b: u8) { if self.emit { self.code.push(b) } }
    pub fn oo(&mut self, bs: &[u8]) { if self.emit { self.code.extend_from_slice(bs) } }
    pub fn u(&mut self, v: u64) { if self.emit { uleb(&mut self.code, v) } }
    pub fn simd(&mut self, o: u32) { if self.emit { self.code.push(0xfd); uleb(&mut self.code, o as u64) } }
    pub fn simdl(&mut self, o: u32, lane: u8) { if self.emit { self.code.push(0xfd); uleb(&mut self.code, o as u64); self.code.push(lane) } }
    pub fn sat(&mut self, o: u8) { if self.emit { self.code.push(0xfc); self.code.push(o) } }
    pub fn ic(&mut self, v: i32) { if self.emit { self.code.push(0x41); sleb(&mut self.code, v as i64) } }
    pub fn lc(&mut self, v: i64) { if self.emit { self.code.push(0x42); sleb(&mut self.code, v) } }
    pub fn f32c(&mut self, v: f32) { if self.emit { self.code.push(0x43); self.code.extend_from_slice(&v.to_le_bytes()) } }
    pub fn f64c(&mut self, v: f64) { if self.emit { self.code.push(0x44); self.code.extend_from_slice(&v.to_le_bytes()) } }
    pub fn vc(&mut self, v: u128) { if self.emit { self.code.push(0xfd); self.code.push(12); self.code.extend_from_slice(&v.to_le_bytes()) } }
    pub fn shuf(&mut self, l: [u8; 16]) { if self.emit { self.code.push(0xfd); self.code.push(13); self.code.extend_from_slice(&l) } }
    pub fn lget(&mut self, l: u32) { if self.emit { self.code.push(LGET); uleb(&mut self.code, l as u64) } }
    pub fn lset(&mut self, l: u32) { if self.emit { self.code.push(LSET); uleb(&mut self.code, l as u64) } }
    pub fn ltee(&mut self, l: u32) { if self.emit { self.code.push(LTEE); uleb(&mut self.code, l as u64) } }
    pub fn gget(&mut self, g: u32) { if self.emit { self.code.push(GGET); uleb(&mut self.code, g as u64) } }
    pub fn gset(&mut self, g: u32) { if self.emit { self.code.push(GSET); uleb(&mut self.code, g as u64) } }
    pub fn mem(&mut self, o: u8, off: u32) { if self.emit { self.code.push(o); self.code.push(0); uleb(&mut self.code, off as u64) } }
    pub fn vmem(&mut self, o: u32, off: u32) { if self.emit { self.simd(o); self.code.push(0); uleb(&mut self.code, off as u64) } }
    pub fn vmeml(&mut self, o: u32, off: u32, lane: u8) { if self.emit { self.vmem(o, off); self.code.push(lane) } }
    pub fn atom(&mut self, o: u8, align: u8, off: u32) { if self.emit { self.code.push(0xfe); self.code.push(o); self.code.push(align); uleb(&mut self.code, off as u64) } }
    pub fn fence(&mut self) { self.oo(&[0xfe, 3, 0]) }
    pub fn helper(&mut self, h: u32) { let f = self.helper_base + h; self.o(CALL); self.u(f as u64) }

    // ---- register access
    fn acc(&mut self, reg: u8, def: bool, view: View) -> usize {
        if !self.emit { self.accs.push(Acc { reg, def, view, k: false, fl: false, slot: false }); return 0; }
        let i = self.cur;
        debug_assert!(self.accs[i].reg == reg && self.accs[i].def == def, "access mismatch at {} {:?} vs {} {}", i, self.accs[i], reg, def);
        self.cur += 1;
        i
    }
    /// push the W view of a GPR (31 = zero)
    pub fn gw(&mut self, r: u32) {
        if r == 31 { self.ic(0); return; }
        if let Some(k) = self.kx[r as usize] { self.ic(k as i32); return; }
        let i = self.acc(r as u8, false, View::W);
        if self.emit {
            match self.wt[i] {
                WT::I32 => { let l = self.rl(r as u8, I32); self.lget(l) }
                WT::I64 => { let l = self.rl(r as u8, I64); self.lget(l); self.o(I32_WRAP) }
                _ => self.ic(0),
            }
        }
    }
    pub fn gx(&mut self, r: u32) { self.gxv(r, View::X) }
    pub fn gxv(&mut self, r: u32, v: View) {
        if r == 31 { self.lc(0); return; }
        if let Some(k) = self.kx[r as usize] { self.lc(k as i64); return; }
        let i = self.acc(r as u8, false, v);
        if self.emit {
            match self.wt[i] {
                WT::I32 => { let l = self.rl(r as u8, I32); self.lget(l); self.o(I64_EXT_U) }
                WT::I64 => { let l = self.rl(r as u8, I64); self.lget(l) }
                _ => self.lc(0),
            }
        }
    }
    pub fn g(&mut self, sf: bool, r: u32) { if sf { self.gx(r) } else { self.gw(r) } }
    pub fn gsp(&mut self) { self.lget(0) }
    /// 31 = sp
    pub fn gxs(&mut self, r: u32) { if r == 31 { self.gsp(); self.o(I64_EXT_U) } else { self.gx(r) } }
    pub fn gws(&mut self, r: u32) { if r == 31 { self.gsp() } else { self.gw(r) } }
    pub fn gs_(&mut self, sf: bool, r: u32) { if sf { self.gxs(r) } else { self.gws(r) } }
    pub fn sw(&mut self, r: u32) {
        if r == 31 { self.o(DROP); return; }
        self.kx[r as usize] = None;
        let i = self.acc(r as u8, true, View::W);
        if self.emit {
            match (self.live[i], self.wt[i]) {
                (false, _) | (_, WT::None) => self.o(DROP),
                (_, WT::I32) => { let l = self.rl(r as u8, I32); self.lset(l) }
                _ => { let l = self.rl(r as u8, I64); self.o(I64_EXT_U); self.lset(l) }
            }
        }
    }
    pub fn sx(&mut self, r: u32) {
        if r == 31 { self.o(DROP); return; }
        self.kx[r as usize] = None;
        let i = self.acc(r as u8, true, View::X);
        if self.emit {
            match (self.live[i], self.wt[i]) {
                (false, _) | (_, WT::None) => self.o(DROP),
                (_, WT::I32) => { let l = self.rl(r as u8, I32); self.o(I32_WRAP); self.lset(l) }
                _ => { let l = self.rl(r as u8, I64); self.lset(l) }
            }
        }
    }
    pub fn s(&mut self, sf: bool, r: u32) { if sf { self.sx(r) } else { self.sw(r) } }
    pub fn ss_(&mut self, sf: bool, r: u32) {
        if r == 31 { if sf { self.o(I32_WRAP) } self.lset(0); self.side = true; } else { self.s(sf, r) }
    }
    /// define a register as a known constant
    pub fn setk(&mut self, sf: bool, r: u32, v: u64) {
        if r == 31 { return; }
        if !self.emit && sf { self.kset.push(v) }
        if sf && v > 0xffff_ffff { self.lc(v as i64); self.sx(r) } else { self.ic(v as i32); self.sw(r) }
        self.kx[r as usize] = Some(if sf { v } else { v & 0xffff_ffff });
    }
    // ---- FP / vector
    pub fn gs(&mut self, r: u32) {
        let i = self.acc(32 + r as u8, false, View::S);
        if self.emit { let t = self.wt[i]; self.pushv(r, t); match t {
            WT::F32 => {}
            WT::F64 => { self.o(I64_REINT); self.o(I32_WRAP); self.o(F32_REINT) }
            WT::None => {}
            _ => self.simdl(0x1f, 0),
        } if t == WT::None { self.f32c(0.0) } }
    }
    pub fn gd(&mut self, r: u32) {
        let i = self.acc(32 + r as u8, false, View::D);
        if self.emit { let t = self.wt[i]; self.pushv(r, t); match t {
            WT::F64 => {}
            WT::F32 => { self.o(I32_REINT); self.o(I64_EXT_U); self.o(F64_REINT) }
            WT::None => self.f64c(0.0),
            _ => self.simdl(0x21, 0),
        } }
    }
    pub fn gf(&mut self, d: bool, r: u32) { if d { self.gd(r) } else { self.gs(r) } }
    fn pushv(&mut self, r: u32, t: WT) {
        let ty = match t { WT::F32 => F32, WT::F64 => F64, WT::V64 | WT::V128 => V128, _ => return };
        let l = self.rl(32 + r as u8, ty);
        self.lget(l);
    }
    /// v128 whose low 64 bits are valid (upper half unspecified)
    pub fn gv64(&mut self, r: u32) { self.gvv(r, View::V64) }
    pub fn gq(&mut self, r: u32) { self.gvv(r, View::Q) }
    pub fn gvv(&mut self, r: u32, view: View) {
        let i = self.acc(32 + r as u8, false, view);
        if self.emit { let t = self.wt[i]; match t {
            WT::F32 => { self.vc(0); self.pushv(r, t); self.simdl(0x20, 0) }
            WT::F64 if view == View::V64 || view == View::Any => { self.pushv(r, t); self.simd(0x14) }
            WT::F64 => { self.vc(0); self.pushv(r, t); self.simdl(0x22, 0) }
            WT::V64 if view == View::Q => { self.pushv(r, t); self.clean64() }
            WT::V64 | WT::V128 => self.pushv(r, t),
            _ => self.vc(0),
        } }
    }
    pub fn clean64(&mut self) { self.vc(0); self.shuf([0, 1, 2, 3, 4, 5, 6, 7, 16, 16, 16, 16, 16, 16, 16, 16]) }
    pub fn gv(&mut self, q: bool, r: u32) { if q { self.gq(r) } else { self.gv64(r) } }
    fn sfin(&mut self, r: u32, i: usize) -> Option<WT> {
        let _ = r;
        if !self.live[i] || self.wt[i] == WT::None { self.o(DROP); None } else { Some(self.wt[i]) }
    }
    pub fn ss(&mut self, r: u32) {
        let i = self.acc(32 + r as u8, true, View::S);
        if self.emit { if let Some(t) = self.sfin(r, i) { match t {
            WT::F32 => { let l = self.rl(32 + r as u8, F32); self.lset(l) }
            WT::F64 => { self.o(I32_REINT); self.o(I64_EXT_U); self.o(F64_REINT); let l = self.rl(32 + r as u8, F64); self.lset(l) }
            _ => { let t = self.tmp(F32); self.lset(t); self.vc(0); self.lget(t); self.simdl(0x20, 0); let l = self.rl(32 + r as u8, V128); self.lset(l) }
        } } }
    }
    pub fn sd(&mut self, r: u32) {
        let i = self.acc(32 + r as u8, true, View::D);
        if self.emit { if let Some(t) = self.sfin(r, i) { match t {
            WT::F32 => { self.o(I64_REINT); self.o(I32_WRAP); self.o(F32_REINT); let l = self.rl(32 + r as u8, F32); self.lset(l) }
            WT::F64 => { let l = self.rl(32 + r as u8, F64); self.lset(l) }
            WT::V64 => { self.simd(0x14); let l = self.rl(32 + r as u8, V128); self.lset(l) }
            _ => { let t = self.tmp(F64); self.lset(t); self.vc(0); self.lget(t); self.simdl(0x22, 0); let l = self.rl(32 + r as u8, V128); self.lset(l) }
        } } }
    }
    pub fn sf(&mut self, d: bool, r: u32) { if d { self.sd(r) } else { self.ss(r) } }
    pub fn sv64(&mut self, r: u32) {
        let i = self.acc(32 + r as u8, true, View::V64);
        if self.emit { if let Some(t) = self.sfin(r, i) { match t {
            WT::F32 => { self.simdl(0x1f, 0); let l = self.rl(32 + r as u8, F32); self.lset(l) }
            WT::F64 => { self.simdl(0x21, 0); let l = self.rl(32 + r as u8, F64); self.lset(l) }
            WT::V64 => { let l = self.rl(32 + r as u8, V128); self.lset(l) }
            _ => { self.clean64(); let l = self.rl(32 + r as u8, V128); self.lset(l) }
        } } }
    }
    pub fn sq(&mut self, r: u32) {
        let i = self.acc(32 + r as u8, true, View::Q);
        if self.emit { if let Some(t) = self.sfin(r, i) { match t {
            WT::F32 => { self.simdl(0x1f, 0); let l = self.rl(32 + r as u8, F32); self.lset(l) }
            WT::F64 => { self.simdl(0x21, 0); let l = self.rl(32 + r as u8, F64); self.lset(l) }
            _ => { let l = self.rl(32 + r as u8, V128); self.lset(l) }
        } } }
    }
    pub fn sv(&mut self, q: bool, r: u32) { if q { self.sq(r) } else { self.sv64(r) } }
    /// 64-bit load into a vector register: [addr on stack]
    pub fn load_d(&mut self, r: u32, off: u32) {
        let i = self.acc(32 + r as u8, true, View::D);
        if self.emit {
            if !self.live[i] || self.wt[i] == WT::None { self.o(DROP); return; }
            match self.wt[i] {
                WT::F64 => { self.mem(F64_LOAD, off); let l = self.rl(32 + r as u8, F64); self.lset(l) }
                WT::F32 => { self.mem(F32_LOAD, off); let l = self.rl(32 + r as u8, F32); self.lset(l) }
                _ => { self.vmem(0x5d, off); let l = self.rl(32 + r as u8, V128); self.lset(l) }
            }
        }
    }
    pub fn load_s(&mut self, r: u32, off: u32) {
        let i = self.acc(32 + r as u8, true, View::S);
        if self.emit {
            if !self.live[i] || self.wt[i] == WT::None { self.o(DROP); return; }
            match self.wt[i] {
                WT::F32 => { self.mem(F32_LOAD, off); let l = self.rl(32 + r as u8, F32); self.lset(l) }
                WT::F64 => { self.mem(0x35, off); self.o(F64_REINT); let l = self.rl(32 + r as u8, F64); self.lset(l) }
                _ => { self.vmem(0x5c, off); let l = self.rl(32 + r as u8, V128); self.lset(l) }
            }
        }
    }

    // ---- globals <-> registers (call boundaries). view Any does not influence typing
    /// define reg from its global (flexible type)
    pub fn def_from_global(&mut self, reg: u8, from_param: bool) {
        if reg < 31 { self.kx[reg as usize] = None; }
        let i = self.acc(reg, true, View::Any);
        if !self.emit || !self.live[i] { return; }
        let t = self.wt[i];
        if reg < 32 {
            if from_param {
                if t == WT::I32 { self.lget(1 + reg as u32); self.o(I32_WRAP); let l = self.rl(reg, I32); self.lset(l) }
                return; // I64 local *is* the parameter
            }
            match t {
                WT::I32 => { self.gget(G_X + reg as u32); self.o(I32_WRAP); let l = self.rl(reg, I32); self.lset(l) }
                WT::I64 => { self.gget(G_X + reg as u32); let l = self.rl(reg, I64); self.lset(l) }
                _ => {}
            }
        } else {
            let g = G_V + reg as u32 - 32;
            match t {
                WT::F32 => { self.gget(g); self.simdl(0x1f, 0); let l = self.rl(reg, F32); self.lset(l) }
                WT::F64 => { self.gget(g); self.simdl(0x21, 0); let l = self.rl(reg, F64); self.lset(l) }
                WT::V64 | WT::V128 => { self.gget(g); let l = self.rl(reg, V128); self.lset(l) }
                _ => {}
            }
        }
    }
    pub fn def_undef(&mut self, reg: u8) {
        if reg < 31 { self.kx[reg as usize] = None; }
        self.acc(reg, true, View::Flag); // View::Flag on non-flag reg = undefined value
    }
    /// candidate write-back of a register to its global; `skip[acc]` decides whether it really happens
    pub fn flush(&mut self, reg: u8) {
        let k = if reg < 31 { self.kx[reg as usize] } else { None };
        if !self.emit { let view = if self.test && reg >= 32 { View::Q } else { View::Any }; self.accs.push(Acc { reg, def: false, view, k: k.is_some(), fl: true, slot: false }); return }
        let i = self.cur;
        if self.skip[i] || (k.is_none() && self.wt[i] == WT::None) { self.cur += 1; return }
        if let Some(k) = k { self.cur += 1; self.lc(k as i64); self.gset(G_X + reg as u32); return }
        if reg < 31 { self.gxv(reg as u32, View::Any); self.gset(G_X + reg as u32) }
        else { let v = if self.test { View::Q } else { View::Any }; self.gvv(reg as u32 - 32, v); self.gset(G_V + reg as u32 - 32) }
    }
    /// make a callee-saved register visible to the garbage collector: spill it to its frame slot
    /// (addr: local holding the base, offset). Only pointer-sized values that are live matter.
    pub fn spill(&mut self, reg: u8, base: u32, off: i32) {
        if !self.emit { self.accs.push(Acc { reg, def: false, view: View::Any, k: true, fl: true, slot: true }); return }
        let i = self.cur; self.cur += 1;
        if self.skip[i] || self.wt[i] != WT::I64 { return }
        self.lget(base); let o = if off >= 0 { off as u32 } else { self.ic(off); self.o(I32_ADD); 0 };
        let l = self.rl(reg, I64); self.lget(l); self.mem(I64_STORE, o);
    }
    /// is the most recently emitted definition dead? (used to drop unneeded loads)
    pub fn last_dead(&self) -> bool { self.emit && self.cur > 0 && self.accs[self.cur - 1].def && !self.live[self.cur - 1] }
    /// x0 result of a call, on the stack
    pub fn def_result(&mut self) {
        self.kx[0] = None;
        let i = self.acc(0, true, View::Any);
        if self.emit { match (self.live[i], self.wt[i]) {
            (true, WT::I32) => { self.o(I32_WRAP); let l = self.rl(0, I32); self.lset(l) }
            (true, WT::I64) => { let l = self.rl(0, I64); self.lset(l) }
            _ => self.o(DROP),
        } }
    }

    // ---- flags. locals: 0,1 = i32 a,b; 2,3 = i64 a,b; 4,5 = fp (f64 local; f32 promoted); 6 = ccmp cond; 7 = nzcv
    fn fl(&mut self, i: usize) -> u32 {
        if self.floc[i] == NOL { let t = [I32, I32, I64, I64, F64, F64, I32, I32][i]; self.floc[i] = self.new_local(t); }
        self.floc[i]
    }
    /// stack: a b (b omitted when bc is Some). ccmp: Some((tmp local with cond, nzcv))
    pub fn setflags(&mut self, k: FK, bc: Option<i64>, ccmp: Option<(u32, u8)>) {
        let i = self.acc(FL, true, View::Flag);
        if !self.emit { return; }
        if !self.live[i] { if bc.is_none() { self.o(DROP) } self.o(DROP); return; }
        let base = match k { FK::Sub32 | FK::Log32 | FK::Add32 => 0, FK::Sub64 | FK::Log64 | FK::Add64 => 2, _ => 4 };
        if bc.is_none() { let l = self.fl(base + 1); if k == FK::FS { self.o(F64_PROMOTE) } self.lset(l); }
        let l = self.fl(base);
        if k == FK::FS { self.o(F64_PROMOTE) }
        self.lset(l);
        if let Some((t, _)) = ccmp { let l = self.fl(6); self.lget(t); self.lset(l); }
        let fi = FI { k: if k == FK::FS { FK::FD } else { k }, bc, ccmp: ccmp.map(|c| c.1) };
        let w = self.web[i];
        if self.fmat[w as usize] {
            self.condfi(&fi, 4); self.ic(3); self.o(I32_SHL);
            self.condfi(&fi, 0); self.ic(2); self.o(I32_SHL); self.o(I32_OR);
            self.condfi(&fi, 2); self.ic(1); self.o(I32_SHL); self.o(I32_OR);
            self.condfi(&fi, 6); self.o(I32_OR);
            let l = self.fl(7); self.lset(l);
            self.finfo.insert(w, FI { k: FK::Mat, bc: None, ccmp: None });
        } else { self.finfo.insert(w, fi); }
    }
    pub fn cond(&mut self, c: u32) {
        if c >= 14 { self.ic(1); return; }
        let i = self.acc(FL, false, View::Flag);
        if !self.emit { return; }
        let w = self.web[i];
        if w == u32::MAX { self.ic(0); return; }
        let fi = if self.fmat[w as usize] { FI { k: FK::Mat, bc: None, ccmp: None } } else {
            match self.finfo.get(&w) { Some(f) => *f, None => { self.ic(0); return } } };
        self.condfi(&fi, c);
    }
    fn condfi(&mut self, f: &FI, c: u32) {
        if let Some(imm) = f.ccmp {
            let k = nzcv_cond(imm, c);
            let mut g = *f; g.ccmp = None;
            self.condfi(&g, c);
            let l = self.fl(6);
            // cond ? C(a,b) : k
            if k { self.lget(l); self.o(I32_EQZ); self.o(I32_OR) } else { self.lget(l); self.o(I32_AND) }
            return;
        }
        let (is64, base) = match f.k { FK::Sub32 | FK::Log32 | FK::Add32 => (false, 0), FK::Sub64 | FK::Log64 | FK::Add64 => (true, 2), _ => (false, 4) };
        match f.k {
            FK::Mat => {
                let l = self.fl(7);
                let bit = |b: &mut B, n: i32| { b.lget(l); b.ic(n); b.o(I32_SHR_U); b.ic(1); b.o(I32_AND) };
                match c >> 1 {
                    0 => bit(self, 2), 1 => bit(self, 1), 2 => bit(self, 3), 3 => bit(self, 0),
                    4 => { bit(self, 1); bit(self, 2); self.o(I32_EQZ); self.o(I32_AND) }
                    5 => { bit(self, 3); bit(self, 0); self.o(I32_EQ) }
                    _ => { bit(self, 2); self.o(I32_EQZ); bit(self, 3); bit(self, 0); self.o(I32_EQ); self.o(I32_AND) }
                }
                if c & 1 == 1 { self.o(I32_EQZ) }
            }
            FK::FD => {
                let a = self.fl(4); let b = self.fl(5);
                // (op, negate)
                let (o, neg) = match c { 0 => (F64_EQ, false), 1 => (F64_NE, false), 2 => (F64_LT, true), 3 => (F64_LT, false), 4 => (F64_LT, false), 5 => (F64_LT, true),
                    8 => (F64_LE, true), 9 => (F64_LE, false), 10 => (F64_GE, false), 11 => (F64_GE, true), 12 => (F64_GT, false), 13 => (F64_GT, true), _ => (0, false) };
                if o == 0 { // VS / VC : unordered
                    self.lget(a); self.lget(a); self.o(F64_NE); self.lget(b); self.lget(b); self.o(F64_NE); self.o(I32_OR);
                    if c == 7 { self.o(I32_EQZ) }
                    return;
                }
                self.lget(a); self.lget(b); self.o(o);
                if neg { self.o(I32_EQZ) }
            }
            _ => {
                let a = self.fl(base);
                let pa = |s: &mut B| s.lget(a);
                let bb = if f.bc.is_none() { self.fl(base + 1) } else { 0 };
                let pb = |s: &mut B| match f.bc { Some(k) => if is64 { s.lc(k) } else { s.ic(k as i32) }, None => s.lget(bb) };
                let o = |s: &mut B, o32: u8, o64: u8| s.o(if is64 { o64 } else { o32 });
                match f.k {
                    FK::Sub32 | FK::Sub64 => {
                        let (x, y) = match c { 0 => (I32_EQ, I64_EQ), 1 => (I32_NE, I64_NE), 2 => (I32_GE_U, I64_GE_U), 3 => (I32_LT_U, I64_LT_U), 8 => (I32_GT_U, I64_GT_U), 9 => (I32_LE_U, I64_LE_U),
                            10 => (I32_GE_S, I64_GE_S), 11 => (I32_LT_S, I64_LT_S), 12 => (I32_GT_S, I64_GT_S), 13 => (I32_LE_S, I64_LE_S), _ => (0, 0) };
                        if x != 0 {
                            if c < 2 && f.bc == Some(0) { pa(self); o(self, I32_EQZ, I64_EQZ); if c == 1 { self.o(I32_EQZ) } return; }
                            pa(self); pb(self); o(self, x, y); return;
                        }
                        if c < 6 { pa(self); pb(self); o(self, I32_SUB, I64_SUB); }
                        else { // V = ((a^b) & (a^(a-b))) < 0
                            pa(self); pb(self); o(self, I32_XOR, I64_XOR); pa(self); pa(self); pb(self); o(self, I32_SUB, I64_SUB); o(self, I32_XOR, I64_XOR); o(self, I32_AND, I64_AND); }
                        if is64 { self.lc(0) } else { self.ic(0) }
                        if c & 1 == 0 { o(self, I32_LT_S, I64_LT_S) } else { o(self, I32_GE_S, I64_GE_S) }
                    }
                    FK::Log32 | FK::Log64 => match c {
                        0 => { pa(self); o(self, I32_EQZ, I64_EQZ) }
                        1 => { pa(self); if is64 { self.lc(0) } else { self.ic(0) } o(self, I32_NE, I64_NE) }
                        2 | 6 | 8 => self.ic(0),
                        3 | 7 | 9 => self.ic(1),
                        4 | 11 => { pa(self); if is64 { self.lc(0) } else { self.ic(0) } o(self, I32_LT_S, I64_LT_S) }
                        5 | 10 => { pa(self); if is64 { self.lc(0) } else { self.ic(0) } o(self, I32_GE_S, I64_GE_S) }
                        12 => { pa(self); if is64 { self.lc(0) } else { self.ic(0) } o(self, I32_GT_S, I64_GT_S) }
                        _ => { pa(self); if is64 { self.lc(0) } else { self.ic(0) } o(self, I32_LE_S, I64_LE_S) }
                    },
                    _ => { // adds
                        let sum = |s: &mut B| { pa(s); pb(s); o(s, I32_ADD, I64_ADD) };
                        let zero = |s: &mut B| if is64 { s.lc(0) } else { s.ic(0) };
                        let z = |s: &mut B| { sum(s); o(s, I32_EQZ, I64_EQZ) };
                        let cf = |s: &mut B| { sum(s); pa(s); o(s, I32_LT_U, I64_LT_U) };
                        let n = |s: &mut B| { sum(s); zero(s); o(s, I32_LT_S, I64_LT_S) };
                        let v = |s: &mut B| { sum(s); pa(s); o(s, I32_XOR, I64_XOR); sum(s); pb(s); o(s, I32_XOR, I64_XOR); o(s, I32_AND, I64_AND); zero(s); o(s, I32_LT_S, I64_LT_S) };
                        match c >> 1 {
                            0 => z(self), 1 => cf(self), 2 => n(self), 3 => v(self),
                            4 => { cf(self); z(self); self.o(I32_EQZ); self.o(I32_AND) }
                            5 => { n(self); v(self); self.o(I32_EQ) }
                            _ => { z(self); self.o(I32_EQZ); n(self); v(self); self.o(I32_EQ); self.o(I32_AND) }
                        }
                        if c & 1 == 1 { self.o(I32_EQZ) }
                    }
                }
            }
        }
    }
}
pub fn nzcv_cond(f: u8, c: u32) -> bool {
    let (n, z, cc, v) = (f & 8 != 0, f & 4 != 0, f & 2 != 0, f & 1 != 0);
    let r = match c >> 1 { 0 => z, 1 => cc, 2 => n, 3 => v, 4 => cc && !z, 5 => n == v, 6 => n == v && !z, _ => return true };
    r != (c & 1 == 1)
}
impl B {
    /// stack: nzcv (i32)
    pub fn setflags_mat(&mut self) {
        let i = self.acc_flag_def();
        if !self.emit { return; }
        if !self.live[i] { self.o(DROP); return; }
        let l = self.fl(7); self.lset(l);
        let w = self.web[i];
        self.finfo.insert(w, FI { k: FK::Mat, bc: None, ccmp: None });
    }
    fn acc_flag_def(&mut self) -> usize { self.acc(FL, true, View::Flag) }
}
