//! ELF loading, static linking at fixed addresses and function discovery from .eh_frame.
use std::collections::{BTreeMap, HashMap};
pub struct Sym { pub name: String, pub addr: u64, pub size: u64, pub typ: u8, pub bind: u8 }
pub struct Fde { pub start: u64, pub end: u64, pub pads: Vec<u64>, pub sites: Vec<(u64, u64, u64)>, pub lsda: u64 }
pub struct Elf { pub name: String, pub base: u64, pub end: u64, pub segs: Vec<(u64, u64, u64)>, pub text: Vec<(u64, u64)>, pub syms: Vec<Sym>, pub fdes: Vec<Fde>, pub dynamic: u64, pub got_import: HashMap<u64, String>, pub relocs: Vec<(u64, u32, u32, i64)>, pub dynsyms: Vec<(String, u64)>, pub undef: Vec<String> }

pub struct Mem { pub b: Vec<u8> } // flat guest image
impl Mem {
    pub fn r8(&self, a: u64) -> u8 { self.b[a as usize] }
    pub fn r16(&self, a: u64) -> u16 { u16::from_le_bytes(self.b[a as usize..][..2].try_into().unwrap()) }
    pub fn r32(&self, a: u64) -> u32 { u32::from_le_bytes(self.b[a as usize..][..4].try_into().unwrap()) }
    pub fn r64(&self, a: u64) -> u64 { u64::from_le_bytes(self.b[a as usize..][..8].try_into().unwrap()) }
    pub fn w32(&mut self, a: u64, v: u32) { self.b[a as usize..][..4].copy_from_slice(&v.to_le_bytes()) }
    pub fn w64(&mut self, a: u64, v: u64) { self.b[a as usize..][..8].copy_from_slice(&v.to_le_bytes()) }
}
fn cstr(d: &[u8], o: usize) -> String { let e = d[o..].iter().position(|c| *c == 0).unwrap(); String::from_utf8_lossy(&d[o..o + e]).into_owned() }
fn g16(d: &[u8], o: usize) -> u16 { u16::from_le_bytes(d[o..o + 2].try_into().unwrap()) }
fn g32(d: &[u8], o: usize) -> u32 { u32::from_le_bytes(d[o..o + 4].try_into().unwrap()) }
fn g64(d: &[u8], o: usize) -> u64 { u64::from_le_bytes(d[o..o + 8].try_into().unwrap()) }

pub fn load(path: &str, base: u64, mem: &mut Mem) -> Elf {
    let d = std::fs::read(path).unwrap_or_else(|e| panic!("{}: {}", path, e));
    let (phoff, shoff) = (g64(&d, 0x20) as usize, g64(&d, 0x28) as usize);
    let (phn, shn, shstr) = (g16(&d, 0x38) as usize, g16(&d, 0x3c) as usize, g16(&d, 0x3e) as usize);
    let name = path.rsplit('/').next().unwrap().to_string();
    let mut e = Elf { name, base, end: base, segs: vec![], text: vec![], syms: vec![], fdes: vec![], dynamic: 0, got_import: HashMap::new(), relocs: vec![], dynsyms: vec![], undef: vec![] };
    let mut ehh = 0;
    for i in 0..phn {
        let p = phoff + i * 56;
        let (t, fl, off, va, fs, ms) = (g32(&d, p), g32(&d, p + 4), g64(&d, p + 8), g64(&d, p + 16) + base, g64(&d, p + 32), g64(&d, p + 40));
        match t {
            1 => { mem.b[va as usize..][..fs as usize].copy_from_slice(&d[off as usize..][..fs as usize]); e.segs.push((va, fs, ms)); let _ = fl; e.end = e.end.max(va + ms) }
            2 => e.dynamic = va,
            0x6474e550 => ehh = va,
            _ => {}
        }
    }
    let sh = |i: usize| { let s = shoff + i * 64; (g32(&d, s), g32(&d, s + 4), g64(&d, s + 16), g64(&d, s + 24) as usize, g64(&d, s + 32) as usize, g32(&d, s + 40) as usize) };
    let _ = shstr;
    for i in 0..shn {
        let (_, ty, sa, off, size, link) = sh(i);
        if ty == 1 && g64(&d, shoff + i * 64 + 8) & 4 != 0 { e.text.push((sa + base, sa + base + size as u64)) }
        if ty == 2 || ty == 11 {
            let so = sh(link).3;
            for k in 0..size / 24 {
                let s = off + k * 24;
                let nm = cstr(&d, so + g32(&d, s) as usize);
                let (info, shndx, val, sz) = (d[s + 4], g16(&d, s + 6), g64(&d, s + 8), g64(&d, s + 16));
                if ty == 11 { e.dynsyms.push((nm.clone(), if shndx == 0 { 0 } else { val + base })); if shndx == 0 && !nm.is_empty() { e.undef.push(nm.clone()) } }
                if shndx == 0 || nm.is_empty() || shndx >= 0xff00 { continue }
                if ty == 2 || i > 0 { e.syms.push(Sym { name: nm, addr: val + base, size: sz, typ: info & 15, bind: info >> 4 }) }
            }
        }
        if ty == 4 { for k in 0..size / 24 { let s = off + k * 24; let inf = g64(&d, s + 8); e.relocs.push((g64(&d, s) + base, inf as u32, (inf >> 32) as u32, g64(&d, s + 16) as i64)) } }
    }
    if ehh != 0 { parse_eh(&mut e, mem, ehh) }
    e
}

struct Rd<'a> { m: &'a Mem, p: u64 }
impl<'a> Rd<'a> {
    fn u8(&mut self) -> u8 { self.p += 1; self.m.r8(self.p - 1) }
    fn uleb(&mut self) -> u64 { let (mut r, mut s) = (0u64, 0); loop { let b = self.u8(); r |= ((b & 0x7f) as u64) << s; s += 7; if b & 0x80 == 0 { return r } } }
    fn sleb(&mut self) -> i64 { let (mut r, mut s) = (0i64, 0); loop { let b = self.u8(); r |= ((b & 0x7f) as i64) << s; s += 7; if b & 0x80 == 0 { if s < 64 && b & 0x40 != 0 { r |= -1 << s } return r } } }
    fn enc(&mut self, e: u8) -> u64 {
        if e == 0xff { return 0 }
        let at = self.p;
        let v = match e & 15 { 0 | 4 | 12 => { self.p += 8; self.m.r64(at) as i64 } 1 => self.uleb() as i64, 9 => self.sleb(), 2 => { self.p += 2; self.m.r16(at) as i64 } 10 => { self.p += 2; self.m.r16(at) as i16 as i64 } 3 => { self.p += 4; self.m.r32(at) as i64 } _ => { self.p += 4; self.m.r32(at) as i32 as i64 } };
        if v == 0 { return 0 }
        match e & 0x70 { 0x10 => at.wrapping_add(v as u64), _ => v as u64 }
    }
}
fn parse_eh(e: &mut Elf, m: &Mem, hdr: u64) {
    let n = m.r32(hdr + 8) as u64;
    let mut cies: HashMap<u64, (u8, u8, bool)> = HashMap::new();
    for i in 0..n {
        let fde = hdr.wrapping_add(m.r32(hdr + 12 + i * 8 + 4) as i32 as i64 as u64);
        let cie = fde + 4 - m.r32(fde + 4) as u64;
        let (fenc, lenc, has) = *cies.entry(cie).or_insert_with(|| {
            let mut r = Rd { m, p: cie + 8 };
            r.u8();
            let mut aug = vec![]; loop { let c = r.u8(); if c == 0 { break } aug.push(c) }
            r.uleb(); r.sleb(); r.uleb();
            let (mut f, mut l) = (0, 0xff);
            if aug.first() == Some(&b'z') { r.uleb(); for c in &aug[1..] { match c { b'R' => f = r.u8(), b'L' => l = r.u8(), b'P' => { let x = r.u8(); r.enc(x); } _ => {} } } }
            (f, l, aug.first() == Some(&b'z'))
        });
        let mut r = Rd { m, p: fde + 8 };
        let start = r.enc(fenc);
        let len = r.enc(fenc & 15);
        let mut pads = vec![]; let mut sites = vec![]; let mut lsda_at = 0;
        if has { r.uleb(); if lenc != 0xff { let lsda = r.enc(lenc); if lsda != 0 { lsda_at = lsda;
            let mut q = Rd { m, p: lsda };
            let lp = q.u8(); let lpb = if lp == 0xff { start } else { q.enc(lp) };
            let tt = q.u8(); if tt != 0xff { q.uleb(); }
            let cs = q.u8(); let cl = q.uleb(); let end = q.p + cl;
            while q.p < end { let (a, n) = (q.enc(cs), q.enc(cs)); let l = q.enc(cs); q.uleb(); if l != 0 { pads.push(lpb + l); sites.push((start + a, start + a + n, lpb + l)) } }
        } } }
        pads.sort(); pads.dedup();
        if len > 0 { e.fdes.push(Fde { start, end: start + len, pads, sites, lsda: lsda_at }) }
    }
}
/// resolve relocations of a module against `find`
pub fn relocate(e: &mut Elf, mem: &mut Mem, find: &dyn Fn(&str) -> Option<u64>, missing: &mut BTreeMap<String, u32>) {
    for &(at, ty, sym, add) in &e.relocs {
        match ty {
            1027 => mem.w64(at, e.base.wrapping_add(add as u64)),
            257 | 1025 | 1026 => {
                let (nm, local) = &e.dynsyms[sym as usize];
                let v = if *local != 0 { *local } else { match find(nm) { Some(v) => v, None => { *missing.entry(nm.clone()).or_default() += 1; 0 } } };
                if ty == 1026 { e.got_import.insert(at, nm.clone()); }
                mem.w64(at, if v == 0 { 0 } else { v.wrapping_add(add as u64) });
            }
            1032 => {} // IRELATIVE: runtime applies these itself
            _ => eprintln!("{}: unhandled relocation {} at {:x}", e.name, ty, at),
        }
    }
}
