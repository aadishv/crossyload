//! Per-function compilation: CFG recovery, register webs, structured emission.
use crate::build::*;
use crate::lift::*;
use crate::wasm::{op::*, *};

pub const M_ARGS_G: u64 = 0x1f0 | (0xffu64 << 32); // x4-x8, v0-v7 (passed in globals)
pub const M_CS: u64 = (0x7ff << 19) | (0xffu64 << 40); // x19-x29, v8-v15: plain wasm locals, never passed around
pub const M_LR: u64 = 1 << 30;
pub const M_IN_ALL: u64 = 0x1ff | (0xffu64 << 32);

#[derive(Clone, Copy, Debug, PartialEq, Eq, Default)]
pub enum Special { #[default] None, JumpOut /* longjmp */, Throw /* raise/resume a C++ exception: x0 = _Unwind_Exception* */, MemCpy, MemSet, Test }

/// What the compiler needs to know about the program.
pub trait Prog: Sync {
    fn word(&self, a: u64) -> u32;
    fn read(&self, a: u64, n: usize) -> &[u8];
    fn func_at(&self, a: u64) -> Option<u32>; // function index by entry address
    fn resolve(&self, a: u64) -> u64; // follow PLT stubs
    fn insum(&self, f: u32) -> u64;
    fn rsum(&self, f: u32) -> u64; // nonzero: may reach the GC (syscall, indirect call, poll)
    fn eh_fn(&self) -> Option<u32>;
    fn is_setjmp(&self, f: u32) -> bool;
    fn noret(&self, f: u32) -> bool;
    /// small straight-line leaf that can be expanded at its call sites: (body start, end, tail target)
    fn inline(&self, a: u64) -> Option<(u64, u64, Option<u64>)>;
    fn cold_callee(&self, a: u64) -> bool; // one-time initialisation helpers
    fn wasm_index(&self, f: u32) -> u32;
    fn syscall_fn(&self) -> Option<u32>;
    fn poll_fn(&self) -> Option<u32>;
}
pub struct FuncIn { pub start: u64, pub end: u64, pub pads: Vec<u64>, pub sites: Vec<(u64, u64, u64)>, pub lsda: u64, pub special: Special, pub poll: bool, pub trace: bool, pub warm: bool /* returns at once when called with sp == 0: lets idle threads trigger compilation */ }

#[derive(Default, Clone, Copy, Debug)]
pub struct Stats { pub unimpl: u32, pub irreducible: u32, pub tables: u32, pub badbr: u32, pub outside: u32, pub oddin: u32, pub noslot: u32, pub pops: u32 }

#[derive(Clone, Debug)]
enum Term { Goto(usize), Cond(u32, u64, usize, usize), Ret, TailB(u64), TailBr(u32), Switch(u32, Vec<usize>, u64, u64), Trap, Fall, NoRet /* call that never returns */ }
#[derive(Clone, Copy, PartialEq, Debug)]
enum Kind { Code, EntryStub, PadStub, Root, Tail /* conditional tail call */ }
/// what is known about the frame at a program point: sp / x29 relative to the entry sp, frame slots of x19..x29
#[derive(Clone, Copy, PartialEq, Debug)]
struct Fr { sp: i32, fp: i32, slot: [i32; 11] }
const UNK: i32 = i32::MIN; const NONE: i32 = i32::MIN + 1;
struct Blk { s: u64, e: u64, kind: Kind, term: Term, succ: Vec<usize>, pred: Vec<usize>, a0: usize, a1: usize, i0: usize, i1: usize }
#[derive(Clone, Copy)]
struct Ins { a0: u32, a1: u32, side: bool, dead: bool, call: u64 /* pc of a call, for exception edges */ }

pub struct Out { pub code: Vec<u8>, pub insum: u64, pub rlocal: u64, pub callees: Vec<u32>, pub rall: bool, pub kset: Vec<u64>, pub stats: Stats, pub badpc: Vec<(u64, u32)>, pub missing: Vec<u64>, pub ranges: Vec<(u64, u64)>, pub returns: bool, pub hints: Vec<(u32, u8)> }

pub struct Fc<'a, P: Prog> { p: &'a P, pub b: B, blks: Vec<Blk>, ins: Vec<Ins>, callees: Vec<u32>, rall: bool, svcs: Vec<usize>, st: Stats, badpc: Vec<(u64, u32)>, capture: std::collections::HashMap<u64, u32>, caplocal: std::collections::HashMap<u64, u32>, missing: Vec<u64>, saves: std::collections::HashMap<u64, (u8, Vec<(u8, i32)>)>, fr: Fr, bfr: Vec<Fr>, popped: std::collections::HashSet<u64>, esp: u32, pub noslot: u32, cs: u32, curcall: u64, lastsite: i32, cold: Vec<bool>, hints: Vec<(u32, u8)>, pub ninl: u32 }

pub const T_FN: u32 = 0; // type index of (i32,i64*4)->i64
pub const F_HCALL: u32 = 0; // imported function indices
pub const F_UNIMPL: u32 = 1;
pub const PEND_ADDR: i32 = 0x18000; // guest address of the "signals pending" word
pub const POP_LOCKS: u32 = 0x19000; // guest address of 64 locks, 64 bytes apart: list removals, by bits 6..11 of the head's address

impl<'a, P: Prog> Fc<'a, P> {
    pub fn new(p: &'a P, helper_base: u32) -> Self {
        Fc { p, b: B::new(helper_base), blks: vec![], ins: vec![], callees: vec![], rall: false, svcs: vec![], st: Stats::default(), badpc: vec![], capture: Default::default(), caplocal: Default::default(), missing: vec![], saves: Default::default(), fr: Fr { sp: 0, fp: UNK, slot: [NONE; 11] }, bfr: vec![], popped: Default::default(), esp: 0, noslot: 0, cs: 0, curcall: 0, lastsite: -1, cold: vec![], hints: vec![], ninl: 0 }
    }

    // ---------------------------------------------------------------- jump tables
    fn regval(&self, f: &FuncIn, mut pc: u64, r: u32, depth: u32) -> Option<u64> {
        // linear backward search for a constant definition of r before pc
        if depth > 6 { return None }
        let lim = f.start.max(pc.saturating_sub(4 * 4000));
        while pc > lim {
            pc -= 4;
            let w = self.p.word(pc);
            if bits(w, 4, 0) == r {
                if w & 0x9f000000 == 0x90000000 { let imm = sext((bits(w, 23, 5) << 2) | bits(w, 30, 29), 21); return Some((pc & !0xfff).wrapping_add((imm << 12) as u64)) }
                if w & 0x9f000000 == 0x10000000 { let imm = sext((bits(w, 23, 5) << 2) | bits(w, 30, 29), 21); return Some(pc.wrapping_add(imm as u64)) }
                if w & 0xff800000 == 0x91000000 { let k = (bits(w, 21, 10) as u64) << if bit(w, 22) { 12 } else { 0 }; return self.regval(f, pc, bits(w, 9, 5), depth + 1).map(|v| v + k) }
                if w & 0xffe0ffe0 == 0xaa0003e0 { return self.regval(f, pc, bits(w, 20, 16), depth + 1) }
                // any other plausible definition of r kills the search
                let cls = bits(w, 28, 25);
                let store = matches!(cls, 4 | 6 | 12 | 14) && !bit(w, 22);
                let fp = bit(w, 26) && matches!(cls, 4 | 6 | 12 | 14) || matches!(cls, 7 | 15);
                let br = matches!(cls, 10 | 11);
                let cmp = false;
                if !store && !fp && !br && !cmp && r != 31 { return None }
            }
        }
        None
    }
    fn jump_table(&mut self, f: &FuncIn, pc: u64, rn: u32) -> Option<(u64, u32, Vec<u64>)> {
        // br rn <- add rn, base, off{, lsl #2} | add rn, base, off ; off <- load [tbl, idx]
        let mut q = pc; let (mut base, mut off, mut sh) = (32u32, 32u32, 0);
        let lo = f.start.max(pc.saturating_sub(40 * 4));
        while q > lo { q -= 4; let w = self.p.word(q); if bits(w, 4, 0) == rn && w & 0xff200000 == 0x8b000000 && bits(w, 23, 22) == 0 { base = bits(w, 9, 5); off = bits(w, 20, 16); sh = bits(w, 15, 10); break } if bits(w, 4, 0) == rn && !matches!(bits(w, 28, 25), 4 | 6 | 12 | 14) { return None } }
        if base > 31 { return None }
        let addpc = q;
        let mut sel = None;
        for (o, bs) in [(off, base), (base, off)] {
            let mut q = addpc;
            while q > lo {
                q -= 4; let w = self.p.word(q);
                if bits(w, 4, 0) != o { continue }
                // register-offset load
                if w & 0x3b200c00 == 0x38200800 && !bit(w, 26) {
                    let (size, opc) = (bits(w, 31, 30), bits(w, 23, 22));
                    let signed = opc >= 2;
                    if opc == 0 || size == 3 { break }
                    sel = Some((q, bits(w, 9, 5), bits(w, 20, 16), size, signed, bs)); break;
                }
                break;
            }
            if sel.is_some() { break }
        }
        let (lpc, treg, ireg, size, signed, basereg) = sel?;
        let tbl = self.regval(f, lpc, treg, 0)?;
        let basev = self.regval(f, addpc, basereg, 0)?;
        // bound: nearest cmp with an immediate followed by an unsigned conditional branch
        let mut n = None;
        let mut q = lpc;
        let lo = f.start.max(lpc.saturating_sub(4 * 400));
        while q > lo {
            q -= 4; let w = self.p.word(q);
            if w & 0x7f80001f == 0x7100001f {
                let k = bits(w, 21, 10) as u64;
                let mut c = q + 4; let mut cc = 99;
                while c < q + 40 { let x = self.p.word(c); if x >> 24 == 0x54 { cc = bits(x, 3, 0); break } c += 4 }
                match cc { 8 | 9 => { n = Some(k + 1); break } 2 | 3 => { n = Some(k); break } _ => {} }
            }
            if bits(w, 4, 0) == ireg && w & 0x7f800000 == 0x12000000 { if let Some((m, _)) = decode_bitmask(bits(w, 22, 22), bits(w, 21, 16), bits(w, 15, 10), bit(w, 31)) { if m < 4096 { n = Some(m + 1); break } } }
        }
        let max = n.unwrap_or(1024).min(20000);
        let mut t = vec![];
        for i in 0..max {
            let a = tbl + (i << size);
            let d = self.p.read(a, 1 << size);
            if d.len() < 1 << size { break }
            let v: i64 = match (size, signed) { (0, false) => d[0] as i64, (0, true) => d[0] as i8 as i64, (1, false) => u16::from_le_bytes([d[0], d[1]]) as i64, (1, true) => i16::from_le_bytes([d[0], d[1]]) as i64, _ => i32::from_le_bytes([d[0], d[1], d[2], d[3]]) as i64 };
            let tgt = basev.wrapping_add((v << sh) as u64);
            if tgt < f.start || tgt >= f.end || tgt & 3 != 0 { if n.is_some() && t.is_empty() { return None } break }
            t.push(tgt);
        }
        if t.is_empty() { return None }
        Some((lpc, ireg, t))
    }

    fn nr(&self, t: u64) -> bool { self.p.func_at(self.p.resolve(t)).map_or(false, |g| self.p.noret(g)) }
    // ---------------------------------------------------------------- CFG
    fn build(&mut self, f: &FuncIn) {
        let n = ((f.end - f.start) / 4) as usize;
        let ix = |a: u64| ((a - f.start) / 4) as usize;
        let inside = |a: u64| a >= f.start && a < f.end && a & 3 == 0;
        let mut lead = vec![false; n + 1];
        lead[0] = true;
        let mut pads = f.pads.clone();
        let mut tables: std::collections::HashMap<u64, (u64, u32, Vec<u64>)> = Default::default();
        // reachability-driven scan so that literal data between code is not decoded
        let mut seen = vec![false; n];
        let mut work = vec![f.start];
        for p in &f.pads { if inside(*p) { work.push(*p); lead[ix(*p)] = true } }
        while let Some(mut pc) = work.pop() {
            while inside(pc) && !seen[ix(pc)] {
                seen[ix(pc)] = true;
                let w = self.p.word(pc);
                match flow(w, pc) {
                    Flow::Next | Flow::Svc(_) | Flow::Blr(_) => {}
                    Flow::Bl(t) => { if let Some(g) = self.p.func_at(self.p.resolve(t)) { if self.p.is_setjmp(g) && inside(pc + 4) { pads.push(pc + 4); lead[ix(pc + 4)] = true } } if self.nr(t) { if pc + 4 < f.end { lead[ix(pc + 4)] = true } break } }
                    Flow::Cond(t) => { if inside(t) { lead[ix(t)] = true; work.push(t) } lead[(ix(pc) + 1).min(n)] = true }
                    Flow::B(t) => { if inside(t) && !(t == f.start && false) { lead[ix(t)] = true; work.push(t) } break }
                    Flow::Br(r) => { if let Some(t) = self.jump_table(f, pc, r) { self.st.tables += 1; for x in &t.2 { lead[ix(*x)] = true; work.push(*x) } tables.insert(pc, t); } break }
                    Flow::Ret | Flow::Trap => break,
                }
                pc += 4;
            }
        }
        pads.sort(); pads.dedup();
        // blocks
        let mut bi = vec![usize::MAX; n + 1];
        self.blks.clear();
        let mk = |s, e, kind| Blk { s, e, kind, term: Term::Fall, succ: vec![], pred: vec![], a0: 0, a1: 0, i0: 0, i1: 0 };
        if !pads.is_empty() { self.blks.push(mk(0, 0, Kind::Root)) }
        self.blks.push(mk(f.start, f.start, Kind::EntryStub));
        for p in &pads { self.blks.push(mk(*p, *p, Kind::PadStub)) }
        let mut i = 0;
        while i < n {
            if !seen[i] { i += 1; continue }
            let s = i;
            let id = self.blks.len();
            loop {
                bi[i] = id;
                let pc = f.start + 4 * i as u64;
                let fl = flow(self.p.word(pc), pc);
                i += 1;
                if matches!(fl, Flow::Cond(_) | Flow::B(_) | Flow::Br(_) | Flow::Ret | Flow::Trap) || matches!(fl, Flow::Bl(t) if self.nr(t)) || i >= n || lead[i] || !seen[i] { break }
            }
            self.blks.push(mk(f.start + 4 * s as u64, f.start + 4 * i as u64, Kind::Code));
        }
        let at = |a: u64| bi[ix(a)];
        let mut tails: Vec<(usize, u64, u64)> = vec![]; // from block, pc, target
        let nreal = self.blks.len();
        for id in 0..nreal {
            let (s, e, kind) = (self.blks[id].s, self.blks[id].e, self.blks[id].kind);
            let (term, succ) = match kind {
                Kind::Tail => unreachable!(),
                Kind::Root => (Term::Fall, (1..=pads.len() + 1).collect::<Vec<_>>()),
                Kind::EntryStub | Kind::PadStub => (Term::Goto(at(s)), vec![at(s)]),
                Kind::Code => {
                    let pc = e - 4; let w = self.p.word(pc);
                    let next = if inside(e) && seen[ix(e)] { Some(at(e)) } else { None };
                    match flow(w, pc) {
                        Flow::Cond(t) => {
                            let tt = if inside(t) { Some(at(t)) } else { None };
                            match (tt, next) {
                                (Some(t), Some(n)) => (Term::Cond(w, pc, t, n), if t == n { vec![t] } else { vec![t, n] }),
                                (None, Some(n)) => { let t = nreal + tails.len(); tails.push((id, pc, if let Flow::Cond(x) = flow(w, pc) { x } else { 0 })); (Term::Cond(w, pc, t, n), vec![t, n]) }
                                _ => (Term::Trap, vec![]),
                            }
                        }
                        Flow::B(t) => if inside(t) { (Term::Goto(at(t)), vec![at(t)]) } else { (Term::TailB(t), vec![]) },
                        Flow::Br(r) => if let Some((lpc, ireg, t)) = tables.remove(&pc) { let ts: Vec<usize> = t.iter().map(|x| at(*x)).collect(); let mut su = ts.clone(); su.sort(); su.dedup(); self.capture.insert(lpc, ireg); (Term::Switch(r, ts, lpc, pc), su) } else { (Term::TailBr(r), vec![]) },
                        Flow::Ret => (Term::Ret, vec![]),
                        Flow::Trap => (Term::Trap, vec![]),
                        Flow::Bl(t) if self.nr(t) => (Term::NoRet, vec![]),
                        _ => match next { Some(n) => (Term::Goto(n), vec![n]), None => (Term::Trap, vec![]) },
                    }
                }
            };
            self.blks[id].term = term;
            for s in &succ { if *s < nreal { self.blks[*s].pred.push(id) } }
            self.blks[id].succ = succ;
        }
        for (from, pc, t) in tails { let mut b = mk(pc + 4, pc + 4, Kind::Tail); b.term = Term::TailB(t); b.pred.push(from); self.blks.push(b) }
    }

    // ---------------------------------------------------------------- shared scan/emit of a block body
    fn stub(&mut self, id: usize, sp: Special) {
        let kind = self.blks[id].kind;
        for r in 0..31u8 {
            match kind {
                Kind::EntryStub => if sp == Special::Test { self.b.def_from_global(r, false) } else if r < 4 { self.b.def_from_global(r, true) } else if r < 9 { self.b.def_from_global(r, false) } else { self.b.def_undef(r) },
                _ => if r < 2 { self.b.def_from_global(r, false) } else if r < 19 || r == 30 { self.b.def_undef(r) }, // x19-x29 keep their locals
            }
        }
        for r in 32..64u8 { if kind == Kind::EntryStub && (r < 40 || sp == Special::Test) { self.b.def_from_global(r, false) } else if kind == Kind::EntryStub || !(40..48).contains(&r) { self.b.def_undef(r) } }
        self.b.def_undef(FL);
    }
    fn clobber(&mut self) {
        self.b.def_from_global(1, false);
        for r in 2..19u8 { self.b.def_undef(r) }
        self.b.def_undef(30);
        for r in 32..36u8 { self.b.def_from_global(r, false) }
        for r in (36..40u8).chain(48..64) { self.b.def_undef(r) }
        self.b.def_undef(FL);
    }
    fn args(&mut self, inm: u64, gc: bool) {
        for r in 0..64u8 { if (inm & M_ARGS_G) >> r & 1 != 0 { self.b.flush(r) } }
        if gc { self.spills() }
    }
    fn spills(&mut self) {
        for i in 0..11 {
            let s = self.fr.slot[i];
            if i == 10 && self.fr.fp != UNK { continue } // x29 is the frame pointer here
            if s == NONE { continue }
            if s == UNK { if !self.b.emit { self.noslot += 1 } continue }
            if self.fr.sp != UNK { self.b.spill(19 + i as u8, 0, s - self.fr.sp) } else { let e = self.esp; self.b.spill(19 + i as u8, e, s) }
        }
    }
    /// remember which call-site range is active so that the handler lookup knows where we are
    fn site(&mut self, f: &FuncIn, pc: u64) {
        self.curcall = pc;
        if f.sites.is_empty() || !self.b.emit { return }
        let k = f.sites.iter().position(|s| pc >= s.0 && pc < s.1).map_or(0, |i| (f.sites[i].0 - f.start) as i32 + 1);
        if k != self.lastsite { let c = self.cs; self.b.ic(k); self.b.lset(c); self.lastsite = k }
    }
    // ---- frame tracking (decode only); returns true if the frame is popped: a second body or a jump back to the start may follow
    fn track(&mut self, w: u32, pc: u64) -> bool {
        let sp = self.fr.sp;
        self.track1(w, pc);
        let pop = sp != 0 && self.fr.sp == 0;
        if pop { self.fr.slot.fill(NONE) }
        pop
    }
    fn track1(&mut self, w: u32, pc: u64) {
        let fr = &mut self.fr;
        let (rd, rn) = (bits(w, 4, 0), bits(w, 9, 5));
        if let Some((_, v)) = self.saves.get(&pc) { for (r, o) in v { fr.slot[*r as usize - 19] = *o } }
        if w & 0x7f000000 == 0x11000000 || w & 0x7f000000 == 0x51000000 { // add/sub imm
            let mut k = bits(w, 21, 10) as i32; if bit(w, 22) { k <<= 12 } if bit(w, 30) { k = -k }
            let b = if rn == 31 { fr.sp } else if rn == 29 { fr.fp } else { UNK };
            let v = if b == UNK { UNK } else { b + k };
            if rd == 31 { fr.sp = v } else if rd == 29 { fr.fp = v }
            return;
        }
        if w & 0x7f200000 == 0x0b200000 || w & 0x7f200000 == 0x4b200000 { if rd == 31 { fr.sp = UNK } if rd == 29 { fr.fp = UNK } return }
        if bits(w, 28, 23) == 0b100100 && rd == 31 && bits(w, 30, 29) != 3 { fr.sp = UNK; return }
        let cls = bits(w, 28, 25);
        if matches!(cls, 4 | 6 | 12 | 14) {
            if rn == 31 {
                if bits(w, 29, 27) == 0b101 { let sz = if bit(w, 26) { 2 + bits(w, 31, 30) } else { 2 + (bits(w, 31, 30) >> 1) }; if bit(w, 23) && fr.sp != UNK { fr.sp += (sext(bits(w, 21, 15), 7) << sz) as i32 } }
                else if bits(w, 29, 27) == 0b111 && !bit(w, 24) && !bit(w, 21) && bit(w, 10) && fr.sp != UNK { fr.sp += sext(bits(w, 20, 12), 9) as i32 }
                else if bits(w, 29, 27) == 0b001 && bit(w, 23) && bit(w, 26) { fr.sp = UNK }
            }
            if bit(w, 22) && !bit(w, 26) && (rd == 29 || bits(w, 29, 27) == 0b101 && bits(w, 14, 10) == 29) { fr.fp = UNK }
        } else if rd == 29 && !matches!(cls, 10 | 11 | 7 | 15) { fr.fp = UNK }
    }
    /// find the prologue stores that spill the caller's callee-saved registers; returns true if any
    fn find_saves(&mut self, f: &FuncIn) -> bool {
        let nb = self.blks.len(); let _ = f;
        // must-still-hold-entry-value analysis over x19-x30, v8-v15
        let track: u64 = (0xfffu64 << 19) | (0xffu64 << 40);
        let mut inn = vec![track; nb]; let mut seen = vec![false; nb]; let mut work = vec![0usize]; seen[0] = true;
        let mut out: Vec<(u64, u8, Vec<(u8, usize)>)> = vec![];
        for pass in 0..2 {
            if pass == 1 { work = (0..nb).filter(|b| seen[*b]).collect() }
            while let Some(id) = work.pop() {
                let mut st = inn[id]; let bl = &self.blks[id];
                if bl.kind == Kind::PadStub { st = 0 }
                let mut pc = bl.s;
                for ii in bl.i0..bl.i1 {
                    if bl.kind == Kind::Code && pass == 1 && pc < bl.e {
                        let w = self.p.word(pc);
                        if bits(w, 9, 5) == 31 && matches!(bits(w, 28, 25), 4 | 6 | 12 | 14) {
                            let regs: Option<(u32, Option<u32>, bool)> = if bits(w, 29, 27) == 0b101 && !bit(w, 22) && (if bit(w, 26) { bits(w, 31, 30) == 1 } else { bits(w, 31, 30) == 2 }) { Some((bits(w, 4, 0), Some(bits(w, 14, 10)), bit(w, 26))) }
                                else if bits(w, 31, 27) == 0b11111 && bits(w, 23, 22) == 0 && (bit(w, 24) || !bit(w, 21) && bits(w, 11, 10) != 2) { Some((bits(w, 4, 0), None, bit(w, 26))) } else { None };
                            if let Some((a, b, v)) = regs {
                                let ok = |r: u32| { let k = if v { r + 32 } else { r }; r != 31 && track >> k & 1 != 0 && st >> k & 1 != 0 };
                                let mut m = 0u8; let mut sl = vec![];
                                if ok(a) { m |= 1; if !v && a < 30 { sl.push((a as u8, 0)) } }
                                if let Some(b) = b { if ok(b) { m |= 2; if !v && b < 30 { sl.push((b as u8, 8)) } } }
                                if m != 0 { out.push((pc, m, sl)) }
                            }
                        }
                    }
                    for ai in self.ins[ii].a0 as usize..self.ins[ii].a1 as usize { let a = &self.b.accs[ai]; if a.def && a.reg < 64 && bl.kind != Kind::EntryStub { st &= !(1u64 << a.reg) } }
                    if bl.kind == Kind::Code && pc < bl.e && self.popped.contains(&pc) { st = track } // all restored
                    pc += 4;
                }
                if pass == 0 { for &s in &self.blks[id].succ { let n = inn[s] & st; if !seen[s] || n != inn[s] { inn[s] = n; seen[s] = true; work.push(s) } } }
            }
        }
        if out.is_empty() { return false }
        for (pc, m, sl) in out { self.saves.insert(pc, (m, sl.into_iter().map(|(r, o)| (r, o as i32)).collect())); }
        true
    }
    /// forward dataflow of the frame state; resolves slot offsets of `saves` to entry-sp-relative ones
    fn frames(&mut self) {
        let nb = self.blks.len();
        let start = Fr { sp: 0, fp: UNK, slot: [NONE; 11] };
        // slot offsets first need the sp at the save
        for round in 0..2 {
            let mut inn: Vec<Option<Fr>> = vec![None; nb]; inn[0] = Some(start); let mut work = vec![0usize];
            let mut all = [NONE; 11]; for (_, v) in self.saves.values() { for (r, o) in v { let x = &mut all[*r as usize - 19]; *x = if *x == NONE || *x == *o { *o } else { UNK } } }
            while let Some(id) = work.pop() {
                self.fr = inn[id].unwrap();
                let (s, e, kind) = (self.blks[id].s, self.blks[id].e, self.blks[id].kind);
                if kind == Kind::PadStub { self.fr = Fr { sp: UNK, fp: UNK, slot: all } }
                if kind == Kind::Code { let mut pc = s; while pc < e { let w = self.p.word(pc);
                    if round == 0 { if let Some((_, v)) = self.saves.get_mut(&pc) { // address of the store
                        let base = if bits(w, 29, 27) == 0b101 { let k = (sext(bits(w, 21, 15), 7) << 3) as i32; if bits(w, 24, 23) == 1 { 0 } else { k } } else if bit(w, 24) { (bits(w, 21, 10) << 3) as i32 } else if bits(w, 11, 10) == 1 { 0 } else { sext(bits(w, 20, 12), 9) as i32 };
                        if self.fr.sp == UNK { v.clear() } else if v.iter().all(|x| x.1 == 0 || x.1 == 8) { for x in v.iter_mut() { x.1 += self.fr.sp + base } }
                    } }
                    if self.track(w, pc) { self.popped.insert(pc); } else { self.popped.remove(&pc); } pc += 4 } }
                let o = self.fr;
                for s in self.blks[id].succ.clone() {
                    let n = match inn[s] { None => o, Some(i) => { let j = |a: i32, b: i32| if a == b { a } else if a == NONE { b } else if b == NONE { a } else { UNK }; let k = |a: i32, b: i32| if a == b { a } else { UNK }; Fr { sp: k(i.sp, o.sp), fp: k(i.fp, o.fp), slot: core::array::from_fn(|x| j(i.slot[x], o.slot[x])) } } };
                    if inn[s] != Some(n) { inn[s] = Some(n); work.push(s) }
                }
            }
            self.bfr = inn.into_iter().map(|x| x.unwrap_or(start)).collect();
        }
    }
    fn push_args(&mut self, inm: u64) {
        self.b.gsp();
        for i in 0..4 { if inm >> i & 1 != 0 { self.b.gxv(i, View::Any) } else { self.b.lc(0) } }
    }
    fn callee(&mut self, t: u64) -> Option<(u32, u64, u64)> {
        let t = self.p.resolve(t);
        let g = match self.p.func_at(t) { Some(g) => g, None => { if !self.b.emit { self.missing.push(t) } return None } };
        if !self.b.emit { self.callees.push(g) }
        Some((g, self.p.insum(g), self.p.rsum(g)))
    }
    fn call_direct(&mut self, t: u64, pc: u64) {
        let mut t = self.p.resolve(t);
        for _ in 0..4 { // expand tiny leaves in place: they work on the same registers
            let Some((s, e, tail)) = self.p.inline(t) else { break };
            let mut a = s; while a < e { let w = self.p.word(a); self.b.lift(w, a); a += 4 }
            self.b.side = true; if !self.b.emit { self.ninl += 1 }
            match tail { Some(x) => t = self.p.resolve(x), None => return }
        }
        let Some((g, inm, rm)) = self.callee(t) else { self.bad(pc); self.b.side = true; self.b.unimpl = false; return };
        self.args(inm, rm != 0);
        self.push_args(inm);
        self.b.o(CALL); let wi = self.p.wasm_index(g); self.b.u(wi as u64);
        self.b.def_result(); self.clobber(); self.b.side = true;
    }
    fn bad(&mut self, pc: u64) {
        let w = self.p.word(pc);
        if !self.b.emit { self.st.unimpl += 1; self.badpc.push((pc, w)); }
        self.b.lc(pc as i64); self.b.ic(w as i32); self.b.o(CALL); self.b.u(F_UNIMPL as u64);
    }
    fn insn(&mut self, w: u32, pc: u64, f: &FuncIn) {
        self.b.skipst = self.saves.get(&pc).map_or(0, |s| s.0);
        if matches!(flow(w, pc), Flow::Bl(_) | Flow::Blr(_) | Flow::Svc(_)) { self.site(f, pc) }
        self.b.pop = self.pop(w, pc, f); if self.b.pop != Pop::No && !self.b.emit { self.st.pops += 1 }
        self.insn1(w, pc);
        self.b.skipst = 0; self.b.pop = Pop::No;
        self.track(w, pc);
    }
    /// ldaxr xT,[xH]; cbz xT; ldr xN,[xT]; stlxr xN,[xH] or ldaxr; tst xT,#3; b.ne; ldr; cbz xN; stlxr or ldaxr; cbz; stlxr xzr
    fn pop(&self, w: u32, pc: u64, f: &FuncIn) -> Pop {
        if w & 0xffe07c00 != 0xc8007c00 { return Pop::No }
        let at = |k: u64| if pc >= f.start + 4 * k { self.p.word(pc - 4 * k) } else { 0 };
        let (n, cbz) = (bits(w, 4, 0), |x: u32, r: u32| x & 0xff00001f == 0xb4000000 | r);
        let ldaxr = |x: u32, t: u32| x == 0xc85ffc00 | w & 0x3e0 | t;
        if n == 31 { let t = bits(at(2), 4, 0); return if cbz(at(1), t) && ldaxr(at(2), t) { Pop::All } else { Pop::No } }
        let k = if cbz(at(1), n) { 2 } else { 1 };
        let t = bits(at(k), 9, 5);
        let ok = at(k) == 0xf9400000 | t << 5 | n && if k == 1 { cbz(at(2), t) && ldaxr(at(3), t) } else { at(3) & 0xff00001f == 0x54000001 && at(4) == 0xf240041f | t << 5 && ldaxr(at(5), t) };
        if ok { Pop::Node } else { Pop::No }
    }
    fn insn1(&mut self, w: u32, pc: u64) {
        match flow(w, pc) {
            Flow::Bl(t) => { self.b.begin_insn(); self.call_direct(t, pc) }
            Flow::Blr(r) => {
                self.b.begin_insn(); self.b.side = true;
                if !self.b.emit { self.rall = true }
                self.args(M_IN_ALL, true);
                self.push_args(M_IN_ALL);
                self.b.gw(r); self.b.mem(I32_LOAD, 0);
                self.b.o(CALL_IND); self.b.u(T_FN as u64); self.b.u(0);
                self.b.def_result(); self.clobber();
            }
            Flow::Svc(n) => {
                self.b.begin_insn(); self.b.side = true;
                if !self.b.emit { self.rall = true; self.svcs.push(self.ins.len()) }
                self.b.flush(4); self.b.flush(5); self.spills();
                if n == 0 {
                    self.b.gx(8); self.b.gset(G_X + 7);
                    self.push_args(0xf);
                    self.b.o(CALL);
                    match self.p.syscall_fn() { Some(g) => { let wi = self.p.wasm_index(g); self.b.u(wi as u64); if !self.b.emit { self.callees.push(g) } } None => { self.b.u(0) } }
                } else if n == 2 { // futex wait: same arguments and results as the wasm instruction
                    self.b.gw(0); self.b.gw(1); self.b.gx(2); self.b.atom(1, 2, 0); self.b.o(I64_EXT_U);
                } else if n == 3 { // futex wake
                    self.b.gw(0); self.b.gw(1); self.b.atom(0, 2, 0); self.b.o(I64_EXT_U);
                } else {
                    self.b.ic(n as i32); self.push_args(0xf);
                    self.b.o(CALL); self.b.u(F_HCALL as u64);
                }
                self.b.def_result();
            }
            _ => {
                if self.b.emit { if let Some(l) = self.caplocal.get(&pc).copied() { let r = self.capture[&pc]; self.b.begin_insn(); self.b.gw(r); self.b.lset(l) } }
                else if let Some(r) = self.capture.get(&pc).copied() { self.b.begin_insn(); self.b.gw(r) }
                let u0 = self.b.unimpl; self.b.unimpl = false;
                let l0 = self.b.code.len(); let a0 = if self.b.emit { self.b.cur } else { self.b.accs.len() };
                self.b.lift(w, pc);
                if self.capture.contains_key(&pc) { self.b.side = true }
                if self.b.unimpl {
                    // drop partial output, report at run time
                    if self.b.emit { self.b.code.truncate(l0); self.b.cur = a0; } else { self.b.accs.truncate(a0); }
                    self.bad(pc); self.b.side = true;
                }
                self.b.unimpl = u0;
            }
        }
    }
    fn body(&mut self, id: usize, f: &FuncIn) {
        let sp = f.special; self.fr = self.bfr[id]; self.lastsite = -1;
        let (s, e, kind) = (self.blks[id].s, self.blks[id].e, self.blks[id].kind);
        self.b.kx = [None; 31];
        if kind != Kind::Code { if kind != Kind::Root && kind != Kind::Tail { self.ins_wrap(|c| c.stub(id, sp), true, id, 0) } return }
        let isterm = matches!(self.blks[id].term, Term::Cond(..) | Term::Ret | Term::TailB(_) | Term::TailBr(_) | Term::Switch(..)) || matches!(self.blks[id].term, Term::Goto(_)) && matches!(flow(self.p.word(e - 4), e - 4), Flow::B(_)) || matches!(self.blks[id].term, Term::Trap) && matches!(flow(self.p.word(e - 4), e - 4), Flow::Trap | Flow::Cond(_));
        let end = if isterm { e - 4 } else { e };
        let mut pc = s; let mut k = 0;
        while pc < end { let w = self.p.word(pc); self.ins_wrap(|c| c.insn(w, pc, f), false, id, k); k += 1; pc += 4 }
    }
    fn ins_wrap(&mut self, f: impl FnOnce(&mut Self), force: bool, id: usize, k: usize) {
        if self.b.emit {
            let i = self.ins[self.blks[id].i0 + k + 0];
            debug_assert_eq!(self.b.cur, i.a0 as usize);
            let l = self.b.code.len();
            f(self);
            if i.dead { self.b.code.truncate(l) }
            debug_assert!(self.b.cur == i.a1 as usize, "cursor mismatch");
        } else {
            let a0 = self.b.accs.len() as u32; self.curcall = 0;
            f(self);
            let side = self.b.side || force;
            self.ins.push(Ins { a0, a1: self.b.accs.len() as u32, side, dead: false, call: self.curcall });
        }
    }
    /// register traffic of the terminator (evaluates operands onto the stack in emit mode)
    fn term_regs(&mut self, id: usize, f: &FuncIn) {
        let t = self.blks[id].term.clone();
        self.b.begin_insn();
        match t {
            Term::Cond(w, _, _, _) => self.b.branch_cond(w),
            Term::Ret => {
                if f.special == Special::Test { for r in 0..64u8 { if r != 31 { self.b.flush(r) } } self.b.lc(0); self.b.o(RETURN); return }
                if f.special == Special::JumpOut { self.jump_out(30); return }
                for r in 0..64u8 { if (2 | 0xfu64 << 32) >> r & 1 != 0 { self.b.flush(r) } }
                self.b.gxv(0, View::Any); self.b.o(RETURN);
            }
            Term::TailB(t) => {
                let pc = self.blks[id].e - 4; let mut t = self.p.resolve(t);
                if f.special == Special::None { for _ in 0..4 {
                    let Some((s, e, tail)) = self.p.inline(t) else { break };
                    let mut a = s; while a < e { let w = self.p.word(a); self.b.lift(w, a); a += 4 }
                    match tail { Some(x) => t = self.p.resolve(x), None => { for r in 0..64u8 { if (2 | 0xfu64 << 32) >> r & 1 != 0 { self.b.flush(r) } } self.b.gxv(0, View::Any); self.b.o(RETURN); return } }
                } }
                match self.callee(t) {
                    Some((g, inm, _)) => {
                        if f.special == Special::JumpOut { self.bad(pc); self.b.o(UNREACHABLE); return }
                        self.args(inm, false);
                        self.push_args(inm); self.b.o(RCALL); let wi = self.p.wasm_index(g); self.b.u(wi as u64);
                    }
                    None => { self.bad(pc); self.b.o(UNREACHABLE) }
                }
            }
            Term::TailBr(r) => {
                if f.special == Special::JumpOut { self.jump_out(r); return }
                if !self.b.emit { self.rall = true }
                self.args(M_IN_ALL, false);
                self.push_args(M_IN_ALL); self.b.gw(r); self.b.mem(I32_LOAD, 0);
                self.b.o(RCALL_IND); self.b.u(T_FN as u64); self.b.u(0);
            }
            Term::NoRet => self.b.o(UNREACHABLE),
            Term::Trap => { let pc = self.blks[id].e - 4; self.b.lc(pc as i64); self.b.ic(-1); self.b.o(CALL); self.b.u(F_UNIMPL as u64); self.b.o(UNREACHABLE) }
            _ => {}
        }
    }
    fn jump_out(&mut self, r: u32) {
        self.b.flush(0); self.b.flush(1);
        self.b.gxv(r, View::Any); self.b.gsp(); self.b.o(THROW); self.b.u(0);
    }

    // ---------------------------------------------------------------- driver
    pub fn compile(&mut self, f: &FuncIn, emit: bool) -> Out {
        self.b.reset(); self.blks.clear(); self.ins.clear(); self.callees.clear(); self.rall = false; self.svcs.clear();
        self.st = Stats::default(); self.badpc.clear(); self.missing.clear(); self.capture.clear(); self.caplocal.clear();
        match f.special {
            Special::MemCpy | Special::MemSet => {
                let mut c = vec![0u8]; // no locals
                c.extend_from_slice(&[LGET, 1, I32_WRAP]);
                c.extend_from_slice(&[LGET, 2, I32_WRAP, LGET, 3, I32_WRAP]);
                if f.special == Special::MemCpy { c.extend_from_slice(&[0xfc, 10, 0, 0]) } else { c.extend_from_slice(&[0xfc, 11, 0]) }
                c.extend_from_slice(&[LGET, 1, END]);
                return Out { code: c, insum: 7, rlocal: 0, callees: vec![], rall: false, kset: vec![], stats: self.st, badpc: vec![], missing: vec![], ranges: vec![(f.start, f.end)], returns: !matches!(f.special, Special::Throw), hints: vec![] };
            }
            Special::Throw => return Out { code: vec![0, LGET, 1, 0x41, 1, THROW, 0, END], insum: 1, rlocal: 0, callees: vec![], rall: false, kset: vec![], stats: self.st, badpc: vec![], missing: vec![], ranges: vec![(f.start, f.end)], returns: !matches!(f.special, Special::Throw), hints: vec![] },
            _ => {}
        }
        self.b.test = f.special == Special::Test;
        self.build(f);
        if f.poll { self.rall = true }
        self.saves.clear(); self.popped.clear(); self.noslot = 0;
        self.bfr = vec![Fr { sp: UNK, fp: UNK, slot: [NONE; 11] }; self.blks.len()];
        self.scan(f);
        if f.special != Special::Test {
            self.frames(); // fills popped
            let any = self.find_saves(f);
            self.frames();
            if std::env::var("XDBG").map_or(false, |v| u64::from_str_radix(&v, 16) == Ok(f.start)) && emit { eprintln!("saves {:?}", self.saves); for (i, b) in self.blks.iter().enumerate() { eprintln!("{} {:x}-{:x} {:?} -> {:?} {:?}", i, b.s, b.e, b.kind, b.succ, self.bfr[i]) } }
            if any || self.rall || !self.callees.is_empty() { self.b.accs.clear(); self.b.kset.clear(); self.ins.clear(); self.callees.clear(); self.svcs.clear(); self.missing.clear(); self.badpc.clear(); let t = self.st; self.st = Stats { tables: t.tables, ..Default::default() }; self.noslot = 0; self.scan(f); }
        }
        let na = self.b.accs.len(); let nb = self.blks.len();
        // --- dirty / overwritten forward dataflow
        self.b.skip = vec![false; na];
        let test = f.special == Special::Test;
        let mut passthru = 0u64; // global-held arguments handed on to a callee untouched: still inputs of this function
        {
            let mut inn = vec![(0u64, 0u64, 0u64); nb]; // dirty, overwritten, may still hold the entry value
            inn[0].2 = M_ARGS_G | M_LR;
            let mut have = vec![false; nb];
            let mut work: Vec<usize> = vec![0]; have[0] = true;
            let svc: std::collections::HashSet<usize> = self.svcs.iter().copied().collect();
            let mut last = false;
            loop {
                while let Some(id) = work.pop() {
                    let (mut d, mut ow, mut en) = inn[id];
                    if self.blks[id].kind == Kind::PadStub { d |= M_CS }
                    let bl = &self.blks[id];
                    for ii in bl.i0..bl.i1 {
                        let isret = ii + 1 == bl.i1 && matches!(bl.term, Term::Ret | Term::TailB(_) | Term::TailBr(_)) && f.special == Special::None;
                        for ai in self.ins[ii].a0 as usize..self.ins[ii].a1 as usize {
                            let a = &self.b.accs[ai];
                            if a.reg >= 64 { continue }
                            let m = 1u64 << a.reg;
                            if a.def { if self.blks[id].kind != Kind::EntryStub { en &= !m } if matches!(a.view, View::Any | View::Flag) { d &= !m } else { d |= m } }
                            else if a.fl {
                                let real = test || d & m != 0; let _ = isret;
                                if last { self.b.skip[ai] = !real; if !real && !a.slot { passthru |= en & m } }
                                if real { d &= !m; ow |= m }
                            }
                        }
                        if !svc.is_empty() && svc.contains(&ii) { d |= M_ARGS_G }
                    }
                    if !last { for &s in &bl.succ { let n = (inn[s].0 | d, inn[s].1 | ow, inn[s].2 | en); if !have[s] || n != inn[s] { inn[s] = n; have[s] = true; work.push(s) } } }
                }
                if last { break }
                last = true;
                work = (0..nb).collect();
            }
        }
        // --- exception edges: registers a landing pad needs must be alive at the calls that can reach it
        let pads: Vec<(usize, u64)> = (0..nb).filter(|b| self.blks[*b].kind == Kind::PadStub).map(|b| (b, self.blks[b].s)).collect();
        let sj: Vec<usize> = pads.iter().filter(|p| !f.pads.contains(&p.1)).map(|p| p.0).collect(); // setjmp returns: reachable from any call
        let reach = |pc: u64| -> Vec<usize> { let mut v = sj.clone(); if let Some(s) = f.sites.iter().find(|s| pc >= s.0 && pc < s.1) { if let Some(p) = pads.iter().find(|p| p.1 == s.2) { v.push(p.0) } } v };
        let mut edge: Vec<Vec<usize>> = vec![];
        let mut eix = vec![usize::MAX; if pads.is_empty() { 0 } else { self.ins.len() }];
        if !pads.is_empty() { for (i, x) in self.ins.iter().enumerate() { if x.call != 0 { let r = reach(x.call); if !r.is_empty() { eix[i] = edge.len(); edge.push(r) } } } }
        // --- liveness
        let mask = |r: u8| 1u128 << r;
        let csm = M_CS as u128;
        let mut padin = vec![0u128; nb]; // callee-saved live-in of each landing pad
        let mut livein = vec![0u128; nb]; let mut liveout = vec![0u128; nb];
        let rpo = self.rpo();
        let (mut gen, mut kill);
        loop {
            gen = vec![0u128; nb]; kill = vec![0u128; nb];
            for id in 0..nb {
                let bl = &self.blks[id];
                let (mut g, mut k) = (0u128, 0u128);
                for ii in bl.i0..bl.i1 {
                    if !eix.is_empty() && eix[ii] != usize::MAX { for &p in &edge[eix[ii]] { g |= padin[p] & !k } }
                    for ai in self.ins[ii].a0 as usize..self.ins[ii].a1 as usize { let a = &self.b.accs[ai]; if a.def { k |= mask(a.reg) } else if !a.k && !self.b.skip[ai] && k & mask(a.reg) == 0 { g |= mask(a.reg) } }
                }
                gen[id] = g; kill[id] = k;
            }
            loop {
                let mut ch = false;
                for &id in rpo.iter().rev() {
                    let mut o = 0; for &s in &self.blks[id].succ { o |= livein[s] }
                    let i = gen[id] | (o & !kill[id]);
                    if o != liveout[id] || i != livein[id] { liveout[id] = o; livein[id] = i; ch = true }
                }
                if !ch { break }
            }
            let mut ch = false;
            for &(p, _) in &pads { let v = livein[p] & csm; if v != padin[p] { padin[p] = v; ch = true } }
            if !ch { break }
        }
        // --- per-access liveness + DCE, webs
        let mut live = vec![false; na];
        for &id in &rpo {
            let mut l = liveout[id];
            for ii in (self.blks[id].i0..self.blks[id].i1).rev() {
                let ins = self.ins[ii];
                let r = ins.a0 as usize..ins.a1 as usize;
                if !ins.side && r.clone().all(|ai| { let a = &self.b.accs[ai]; !a.def || l & mask(a.reg) == 0 }) { self.ins[ii].dead = true; continue }
                for ai in r.rev() { let a = self.b.accs[ai]; if a.def { live[ai] = l & mask(a.reg) != 0; l &= !mask(a.reg) } else if a.slot { if l & mask(a.reg) == 0 { self.b.skip[ai] = true } } else if !a.k && !self.b.skip[ai] { l |= mask(a.reg) } }
                if !eix.is_empty() && eix[ii] != usize::MAX { for &p in &edge[eix[ii]] { l |= padin[p] } }
            }
        }
        let entry = if self.blks[0].kind == Kind::Root { 1 } else { 0 };
        let elive = livein[self.blks[entry].succ[0]] as u64;
        let insum = (elive | passthru) & M_IN_ALL;
        let rlocal = 0;
        if elive & !M_IN_ALL != 0 { self.st.oddin += 1 }
        let mut out = Out { code: vec![], insum, rlocal, callees: self.callees.clone(), rall: self.rall, kset: std::mem::take(&mut self.b.kset), stats: self.st, badpc: self.badpc.clone(), missing: std::mem::take(&mut self.missing), ranges: self.blks.iter().filter(|b| b.kind == Kind::Code).map(|b| (b.s, b.e)).collect(), returns: f.special == Special::Test || self.blks.iter().any(|b| match b.term { Term::Ret | Term::TailBr(_) => f.special != Special::JumpOut, Term::TailB(t) => !self.nr(t), _ => false }), hints: vec![] };
        if !emit { return out }
        const NN: u32 = u32::MAX;
        let mut uf: Vec<u32> = vec![];
        fn find(u: &mut Vec<u32>, mut x: u32) -> u32 { while u[x as usize] != x { u[x as usize] = u[u[x as usize] as usize]; x = u[x as usize] } x }
        let mut lin = vec![[NN; 65]; nb];
        for &id in &rpo { let mut l = livein[id]; while l != 0 { let r = l.trailing_zeros(); l &= l - 1; lin[id][r as usize] = uf.len() as u32; uf.push(uf.len() as u32) } }
        let mut web = vec![NN; na];
        let mut undef_at_end = vec![];
        for &id in &rpo {
            let mut cur = lin[id];
            for ii in self.blks[id].i0..self.blks[id].i1 {
                if self.ins[ii].dead { continue }
                if !eix.is_empty() && eix[ii] != usize::MAX { for &p in &edge[eix[ii]] { let mut l = padin[p]; while l != 0 { let r = l.trailing_zeros() as usize; l &= l - 1; let c = cur[r]; if c == NN { continue } let (x, y) = (find(&mut uf, c), find(&mut uf, lin[p][r])); if x != y { uf[x as usize] = y } } } }
                for ai in self.ins[ii].a0 as usize..self.ins[ii].a1 as usize {
                    let a = &self.b.accs[ai];
                    if a.def { let n = uf.len() as u32; uf.push(n); cur[a.reg as usize] = n; web[ai] = n } else if (!a.k || a.slot) && !self.b.skip[ai] { web[ai] = cur[a.reg as usize] }
                }
            }
            for &s in &self.blks[id].succ {
                let mut l = livein[s];
                while l != 0 { let r = l.trailing_zeros() as usize; l &= l - 1; let c = cur[r]; if c == NN { undef_at_end.push(id); continue } let (x, y) = (find(&mut uf, c), find(&mut uf, lin[s][r])); if x != y { uf[x as usize] = y } }
            }
        }
        // type resolution. bits: 0 W/S-def,1 X/D-def,2 V64,3 Q,4 flex ; uses in high bits
        let nw = uf.len();
        let mut tm = vec![0u16; nw]; let mut ndef = vec![0u32; nw];
        for ai in 0..na {
            if web[ai] == NN { continue }
            let r = find(&mut uf, web[ai]) as usize; web[ai] = r as u32;
            let a = &self.b.accs[ai];
            let bitn = match a.view { View::W | View::S => 0, View::X | View::D => 1, View::V64 => 2, View::Q => 3, View::Any => 4, View::Flag => 5 };
            if a.def { ndef[r] += 1; if a.reg == FL && a.view == View::Flag { tm[r] |= 1 } else { tm[r] |= 1 << bitn } }
            else if a.slot { }
            else { let bitn = if a.view == View::Any && (40..48).contains(&a.reg) { 1 } else { bitn }; tm[r] |= 0x100 << bitn }
        }
        let mut wt = vec![WT::None; na];
        for ai in 0..na {
            if web[ai] == NN { continue }
            let a = &self.b.accs[ai]; let t = tm[web[ai] as usize];
            let (d, u) = (t & 0x1f, t >> 8);
            wt[ai] = if a.reg == FL { WT::Flag }
            else if d == 0 { WT::None }
            else if a.reg < 32 { if d & 2 != 0 { WT::I64 } else if d & 16 != 0 { if u & !1 == 0 { WT::I32 } else { WT::I64 } } else { WT::I32 } }
            else {
                let flex = d & 16 != 0; let dd = d & 15;
                let uu = if flex && u & 16 != 0 { u | 8 } else { u & 15 };
                if dd & !1 == 0 && uu & !1 == 0 { WT::F32 }
                else if !flex && dd == 1 && (uu & 3) != 0 && uu & 2 == 0 { WT::F32 }
                else if dd & !2 == 0 && uu & !3 == 0 { WT::F64 }
                else if !flex && dd == 2 && uu & 3 != 0 { WT::F64 }
                else if dd & 9 == 0 && (!flex || uu & 8 == 0) { WT::V64 }
                else { WT::V128 }
            };
        }
        let mut fmat = vec![false; nw];
        for ai in 0..na { if web[ai] != NN && self.b.accs[ai].reg == FL && ndef[web[ai] as usize] > 1 { fmat[web[ai] as usize] = true } }
        self.b.wt = wt; self.b.web = web; self.b.live = live; self.b.fmat = fmat;
        self.b.emit = true;
        self.b.code.clear();
        // --- emission
        if self.bfr.iter().any(|b| b.sp == UNK) && f.special != Special::Test { self.esp = self.b.new_local(I32); self.b.lget(0); let e = self.esp; self.b.lset(e) }
        if !f.sites.is_empty() { self.cs = self.b.new_local(I32) }
        let mut caps: Vec<u64> = self.capture.keys().copied().collect(); caps.sort();
        for pc in caps { let l = self.b.new_local(I32); self.caplocal.insert(pc, l); }
        if f.warm { self.b.oo(&[LGET, 0, I32_EQZ, IF, 0x40, 0x42, 0, RETURN, END]); }
        if f.poll { if let Some(g) = self.p.poll_fn() { // args stay in locals; globals must survive so the handler saves them itself
            self.b.ic(PEND_ADDR); self.b.mem(I32_LOAD, 0); self.b.oo(&[IF, 0x40]); self.b.gsp(); for i in 0..4 { self.b.lget(1 + i) } self.b.o(CALL); let wi = self.p.wasm_index(g); self.b.u(wi as u64); self.b.o(DROP); self.b.o(END); } }
        if f.trace { self.b.ic(99); self.b.gsp(); for i in 0..4 { self.b.lget(1 + i) } self.b.o(CALL); self.b.u(F_HCALL as u64); self.b.o(DROP); }
        self.hints.clear();
        self.cold = vec![false; nb];
        for i in 0..nb { let b = &self.blks[i]; self.cold[i] = b.kind == Kind::PadStub || matches!(b.term, Term::NoRet | Term::Trap) || b.kind == Kind::Code && { let mut pc = b.s; let mut c = false; while pc < b.e { if let Flow::Bl(t) = flow(self.p.word(pc), pc) { if self.p.cold_callee(self.p.resolve(t)) { c = true } } pc += 4 } c } }
        loop { let mut ch = false; for i in 0..nb { let b = &self.blks[i]; if !self.cold[i] && b.kind == Kind::Code && !b.succ.is_empty() && b.succ.iter().all(|s| self.cold[*s] && *s != i && matches!(self.blks[*s].term, Term::NoRet | Term::Trap)) { self.cold[i] = true; ch = true } } if !ch { break } }
        let red = self.structured(f, &rpo);
        if !red { self.st.irreducible += 1; self.dispatch(f, &rpo) }
        self.b.o(UNREACHABLE); self.b.o(END);
        self.st.noslot = self.noslot; out.stats = self.st;
        let mut c = vec![];
        let mut runs: Vec<(u32, u8)> = vec![];
        for &t in &self.b.ltypes { match runs.last_mut() { Some(r) if r.1 == t => r.0 += 1, _ => runs.push((1, t)) } }
        uleb(&mut c, runs.len() as u64);
        for (n, t) in runs { uleb(&mut c, n as u64); c.push(t) }
        let hl = c.len() as u32; out.hints = self.hints.iter().map(|h| (h.0 + hl, h.1)).collect();
        c.extend_from_slice(&self.b.code);
        out.code = c;
        out
    }
    fn scan(&mut self, f: &FuncIn) {
        for id in 0..self.blks.len() {
            self.blks[id].a0 = self.b.accs.len(); self.blks[id].i0 = self.ins.len();
            self.body(id, f);
            self.ins_wrap(|c| { c.term_regs(id, f); c.b.side = true }, true, id, 0);
            self.blks[id].a1 = self.b.accs.len(); self.blks[id].i1 = self.ins.len();
        }
    }
    fn rpo(&self) -> Vec<usize> {
        let nb = self.blks.len();
        let mut seen = vec![false; nb]; let mut post = vec![]; let mut st = vec![(0usize, 0usize)]; seen[0] = true;
        while let Some((n, i)) = st.pop() {
            // visit successors in reverse so that fallthrough code stays close
            let su = &self.blks[n].succ;
            if i < su.len() { st.push((n, i + 1)); let s = su[i]; if !seen[s] { seen[s] = true; st.push((s, 0)) } } else { post.push(n) }
        }
        post.reverse(); post
    }
    fn emit_body(&mut self, id: usize, f: &FuncIn) {
        self.b.cur = self.blks[id].a0;
        self.body(id, f);
        let ti = self.blks[id].i1 - 1;
        debug_assert_eq!(self.b.cur, self.ins[ti].a0 as usize);
        self.term_regs(id, f);
    }

    // ---- structured emission (dominator tree, "Beyond Relooper")
    fn structured(&mut self, f: &FuncIn, rpo: &[usize]) -> bool {
        let nb = self.blks.len();
        let mut num = vec![usize::MAX; nb];
        for (i, &b) in rpo.iter().enumerate() { num[b] = i }
        let mut idom = vec![usize::MAX; nb]; idom[rpo[0]] = rpo[0];
        loop {
            let mut ch = false;
            for &b in &rpo[1..] {
                let mut nd = usize::MAX;
                for &p in &self.blks[b].pred { if idom[p] == usize::MAX { continue } nd = if nd == usize::MAX { p } else { let (mut a, mut c) = (nd, p); while a != c { while num[a] > num[c] { a = idom[a] } while num[c] > num[a] { c = idom[c] } } a } }
                if nd != idom[b] { idom[b] = nd; ch = true }
            }
            if !ch { break }
        }
        let mut lh = vec![false; nb]; let mut merge = vec![false; nb];
        for &b in rpo {
            let mut fwd = 0;
            for &p in &self.blks[b].pred {
                if num[p] == usize::MAX { continue }
                if num[p] >= num[b] { let mut x = p; while num[x] > num[b] { x = idom[x] } if x != b { return false } lh[b] = true } else { fwd += 1; if matches!(self.blks[p].term, Term::Switch(..)) || self.blks[p].kind == Kind::Root { merge[b] = true } }
            }
            if fwd > 1 { merge[b] = true }
        }
        let mut kids = vec![vec![]; nb];
        for &b in &rpo[1..] { if merge[b] { kids[idom[b]].push(b) } } // rpo order
        let mut cx = Cx { num, lh, merge, kids, st: vec![] };
        if self.blks[0].kind == Kind::Root {
            let sel = self.b.new_local(I32); let tpc = self.b.new_local(I64); let tsp = self.b.new_local(I32);
            self.b.oo(&[LOOP, 0x40, BLOCK]); self.b.u(1); // type 1: ()->(i64,i32)
            self.b.oo(&[TRY_TABLE, 0x40, 1, 0, 0, 0]); // catch tag0 -> label 0 (the block)
            cx.st.push(Lab::Other); cx.st.push(Lab::Other); cx.st.push(Lab::Other);
            self.root_sel(sel);
            self.tree(0, f, &mut cx, Some(sel));
            self.b.o(END); self.b.o(UNREACHABLE); self.b.o(END);
            self.catch_tail(sel, tpc, tsp, f);
            self.b.o(END);
        } else { self.tree(0, f, &mut cx, None) }
        true
    }
    fn root_sel(&mut self, _sel: u32) {}
    /// stack: payload (i64), sp or 1. longjmp carries (target pc, sp); a C++ exception (object, 1).
    fn catch_tail(&mut self, sel: u32, tpc: u32, tsp: u32, f: &FuncIn) {
        self.b.lset(tsp); self.b.lset(tpc);
        let pads: Vec<(usize, u64)> = self.blks[0].succ[1..].iter().enumerate().map(|(i, b)| (i + 1, self.blks[*b].s)).collect();
        if let (false, Some(eh)) = (f.sites.is_empty(), self.p.eh_fn()) {
            let c = self.cs;
            self.b.lget(tsp); self.b.ic(1); self.b.o(I32_EQ); self.b.oo(&[IF, 0x40]); self.b.lget(c); self.b.oo(&[IF, 0x40]);
            // eh_find(object, lsda, function start, call site offset) -> pad | selector << 32 ; also leaves x0/x1 for the pad
            self.b.gsp(); self.b.lget(tpc); self.b.lc(f.lsda as i64); self.b.lc(f.start as i64); self.b.lget(c); self.b.ic(1); self.b.o(I32_SUB); self.b.o(I64_EXT_U);
            self.b.o(CALL); let wi = self.p.wasm_index(eh); self.b.u(wi as u64);
            let r = self.b.new_local(I64); self.b.ltee(r); self.b.lc(32); self.b.o(I64_SHR_S); self.b.gset(G_X + 1); self.b.lget(tpc); self.b.gset(G_X);
            let q = self.b.new_local(I32); self.b.lget(r); self.b.o(I32_WRAP); self.b.lset(q);
            for (i, s) in &pads { self.b.lget(q); self.b.ic(*s as i32); self.b.o(I32_EQ); self.b.oo(&[IF, 0x40]); self.b.ic(*i as i32); self.b.lset(sel); self.b.o(BR); self.b.u(3); self.b.o(END) }
            self.b.o(END); self.b.o(END);
        }
        if pads.iter().any(|p| !f.pads.contains(&p.1)) {
            self.b.lget(tsp); self.b.lget(0); self.b.o(I32_EQ); self.b.oo(&[IF, 0x40]);
            for (i, s) in &pads { if f.pads.contains(s) { continue } self.b.lget(tpc); self.b.lc(*s as i64); self.b.o(I64_EQ); self.b.oo(&[IF, 0x40]); self.b.ic(*i as i32); self.b.lset(sel); self.b.o(BR); self.b.u(2); self.b.o(END) }
            self.b.o(END);
        }
        self.b.lget(tpc); self.b.lget(tsp); self.b.o(THROW); self.b.u(0);
    }
    /// hint for the branch instruction about to be emitted: is `taken` / `other` cold?
    fn hint(&mut self, taken: usize, other: usize) { let (a, b) = (self.cold[taken], self.cold[other]); if a != b { self.hints.push((self.b.code.len() as u32, !a as u8)) } }
    fn tree(&mut self, x: usize, f: &FuncIn, cx: &mut Cx, sel: Option<u32>) {
        let kids = cx.kids[x].clone();
        if cx.lh[x] { self.b.oo(&[LOOP, 0x40]); cx.st.push(Lab::Loop(x)) }
        for &y in kids.iter().rev() { self.b.oo(&[BLOCK, 0x40]); cx.st.push(Lab::Block(y)) }
        // node body + terminator
        if self.blks[x].kind == Kind::Root {
            let s = self.blks[x].succ.clone();
            self.b.lget(sel.unwrap()); self.b.o(BR_TABLE); self.b.u(s.len() as u64);
            for t in s.iter().chain([&s[0]]) { let d = cx.depth(*t, false); self.b.u(d as u64) }
        } else {
            self.emit_body(x, f);
            match self.blks[x].term.clone() {
                Term::Goto(t) => self.goto(x, t, f, cx),
                Term::Cond(_, pc, t, n) => {
                    if t == usize::MAX { self.b.oo(&[IF, 0x40]); self.bad(pc); self.b.o(UNREACHABLE); self.b.o(END); self.goto(x, n, f, cx) }
                    else if t == n { self.b.o(DROP); self.goto(x, t, f, cx) }
                    else if cx.is_br(x, t) { let d = cx.depth(t, cx.back(x, t)); self.hint(t, n); self.b.o(BR_IF); self.b.u(d as u64); self.goto(x, n, f, cx) }
                    else if cx.is_br(x, n) { let d = cx.depth(n, cx.back(x, n)); self.b.o(I32_EQZ); self.hint(n, t); self.b.o(BR_IF); self.b.u(d as u64); self.goto(x, t, f, cx) }
                    else { self.hint(t, n); self.b.oo(&[IF, 0x40]); cx.st.push(Lab::Other); self.tree(t, f, cx, None); cx.st.pop(); self.b.o(END); self.tree(n, f, cx, None) }
                }
                Term::Switch(_, ts, lpc, _) => {
                    let l = self.caplocal[&lpc];
                    self.b.lget(l); self.b.o(BR_TABLE); self.b.u(ts.len() as u64);
                    for t in ts.iter().chain([&ts[0]]) { let d = cx.depth(*t, cx.back(x, *t)); self.b.u(d as u64) }
                }
                _ => {}
            }
        }
        for &y in kids.iter() { cx.st.pop(); self.b.o(END); self.tree(y, f, cx, None) }
        if cx.lh[x] { cx.st.pop(); self.b.o(END); self.b.o(UNREACHABLE) }
    }
    fn goto(&mut self, x: usize, t: usize, f: &FuncIn, cx: &mut Cx) {
        if cx.is_br(x, t) { let d = cx.depth(t, cx.back(x, t)); self.b.o(BR); self.b.u(d as u64) } else { self.tree(t, f, cx, None) }
    }

    // ---- irreducible fallback: loop + br_table over all blocks
    fn dispatch(&mut self, f: &FuncIn, rpo: &[usize]) {
        let st = self.b.new_local(I32);
        let root = self.blks[0].kind == Kind::Root;
        let (sel, tpc, tsp) = (self.b.new_local(I32), self.b.new_local(I64), self.b.new_local(I32));
        let nb = self.blks.len();
        let mut pos = vec![0u32; nb]; let list: Vec<usize> = rpo.iter().copied().filter(|b| self.blks[*b].kind != Kind::Root).collect();
        for (i, b) in list.iter().enumerate() { pos[*b] = i as u32 }
        let n = list.len() as u32;
        if root {
            self.b.oo(&[LOOP, 0x40, BLOCK]); self.b.u(1); self.b.oo(&[TRY_TABLE, 0x40, 1, 0, 0, 0]);
            let s = self.blks[0].succ.clone();
            // sel -> state
            self.b.ic(pos[s[0]] as i32); self.b.lset(st);
            for (i, b) in s.iter().enumerate().skip(1) { self.b.lget(sel); self.b.ic(i as i32); self.b.o(I32_EQ); self.b.oo(&[IF, 0x40]); self.b.ic(pos[*b] as i32); self.b.lset(st); self.b.o(END) }
        } else { self.b.ic(pos[rpo[0]] as i32); self.b.lset(st) }
        self.b.oo(&[LOOP, 0x40]);
        for _ in 0..n { self.b.oo(&[BLOCK, 0x40]) }
        self.b.lget(st); self.b.o(BR_TABLE); self.b.u(n as u64); for i in 0..n { self.b.u(i as u64) } self.b.u(0);
        for (i, &x) in list.iter().enumerate() {
            self.b.o(END);
            let d = n - 1 - i as u32; // depth of the loop label
            self.emit_body(x, f);
            let go = |s: &mut Self, t: usize, extra: u32| { s.b.ic(pos[t] as i32); s.b.lset(st); s.b.o(BR); s.b.u((d + extra) as u64) };
            match self.blks[x].term.clone() {
                Term::Goto(t) => go(self, t, 0),
                Term::Cond(_, pc, t, nx) => { self.b.oo(&[IF, 0x40]); if t == usize::MAX { self.bad(pc); self.b.o(UNREACHABLE) } else { go(self, t, 1) } self.b.o(END); go(self, nx, 0) }
                Term::Switch(_, ts, lpc, _) => { // map through nested ifs is too slow; use a second table of constants
                    let l = self.caplocal[&lpc]; let m = ts.len() as u32;
                    for _ in 0..m { self.b.oo(&[BLOCK, 0x40]) }
                    self.b.lget(l); self.b.o(BR_TABLE); self.b.u(m as u64); for i in 0..m { self.b.u(i as u64) } self.b.u(0);
                    for (i, t) in ts.iter().enumerate() { self.b.o(END); go(self, *t, m - 1 - i as u32) }
                }
                _ => {}
            }
        }
        self.b.o(END); self.b.o(UNREACHABLE);
        if root { self.b.o(END); self.b.o(UNREACHABLE); self.b.o(END); self.catch_tail(sel, tpc, tsp, f); self.b.o(END) }
    }
}
#[derive(Clone, Copy, PartialEq, Debug)]
enum Lab { Loop(usize), Block(usize), Other }
struct Cx { num: Vec<usize>, lh: Vec<bool>, merge: Vec<bool>, kids: Vec<Vec<usize>>, st: Vec<Lab> }
impl Cx {
    fn back(&self, x: usize, t: usize) -> bool { self.num[t] <= self.num[x] && self.lh[t] }
    fn is_br(&self, x: usize, t: usize) -> bool { self.back(x, t) || self.merge[t] }
    fn depth(&self, t: usize, back: bool) -> usize {
        let want = if back { Lab::Loop(t) } else { Lab::Block(t) };
        for (i, l) in self.st.iter().rev().enumerate() { if *l == want { return i } }
        panic!("label not found: {:?} in {:?}", want, self.st)
    }
}
