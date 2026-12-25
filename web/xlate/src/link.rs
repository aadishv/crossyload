//! Whole-program driver: prelink, discover functions, summarise, translate, write module + image.
use crate::build::*;
use crate::elf::*;
use crate::func::*;
use crate::lift::*;
use crate::module;
use crate::wasm::{op::*, *};
use std::collections::{BTreeMap, HashMap, HashSet};
use std::sync::atomic::{AtomicUsize, Ordering};

struct World { mem: Mem, funcs: Vec<FuncIn>, at: HashMap<u64, u32>, ins: Vec<u64>, rs: Vec<u64>, setjmp: HashSet<u32>, sys: Option<u32>, poll: Option<u32>, eh: Option<u32>, nr: Vec<bool>, inl: HashMap<u64, (u64, u64, Option<u64>)>, cold: HashSet<u64>, plt: HashMap<u64, u64> }
impl Prog for World {
    fn word(&self, a: u64) -> u32 { self.mem.r32(a) }
    fn read(&self, a: u64, n: usize) -> &[u8] { self.mem.b.get(a as usize..a as usize + n).unwrap_or(&[]) }
    fn func_at(&self, a: u64) -> Option<u32> { self.at.get(&a).copied() }
    fn resolve(&self, a: u64) -> u64 { self.plt.get(&a).copied().unwrap_or(a) }
    fn insum(&self, f: u32) -> u64 { self.ins[f as usize] }
    fn rsum(&self, f: u32) -> u64 { self.rs[f as usize] }
    fn is_setjmp(&self, f: u32) -> bool { self.setjmp.contains(&f) }
    fn noret(&self, f: u32) -> bool { self.nr.get(f as usize).copied().unwrap_or(false) }
    fn inline(&self, a: u64) -> Option<(u64, u64, Option<u64>)> { self.inl.get(&a).copied() }
    fn cold_callee(&self, a: u64) -> bool { self.cold.contains(&a) }
    fn wasm_index(&self, f: u32) -> u32 { module::NIMP + module::NHELP + f }
    fn syscall_fn(&self) -> Option<u32> { self.sys }
    fn poll_fn(&self) -> Option<u32> { self.poll }
    fn eh_fn(&self) -> Option<u32> { self.eh }
}
fn par<T: Send>(w: &World, n: usize, emit: bool, f: impl Fn(usize, Out) -> T + Sync) -> Vec<T> {
    let next = AtomicUsize::new(0);
    let th = std::thread::available_parallelism().map(|x| x.get()).unwrap_or(4);
    let mut res: Vec<Option<T>> = (0..n).map(|_| None).collect();
    let parts: Vec<Vec<(usize, T)>> = std::thread::scope(|s| {
        let hs: Vec<_> = (0..th).map(|_| std::thread::Builder::new().stack_size(512 << 20).spawn_scoped(s, || {
            let mut fc = Fc::new(w, module::NIMP); let mut v = vec![];
            loop { let i = next.fetch_add(256, Ordering::Relaxed); if i >= n { break } for k in i..(i + 256).min(n) { let o = fc.compile(&w.funcs[k], emit); v.push((k, f(k, o))) } }
            v
        }).unwrap()).collect();
        hs.into_iter().map(|h| h.join().unwrap()).collect()
    });
    for p in parts { for (k, t) in p { res[k] = Some(t) } }
    res.into_iter().map(|x| x.unwrap()).collect()
}

pub fn link(a: &[String]) {
    let t0 = std::time::Instant::now();
    let mut opt: HashMap<String, String> = HashMap::new(); let mut libs = vec![];
    let mut i = 0; while i < a.len() { if let Some(k) = a[i].strip_prefix("--") { opt.insert(k.into(), a[i + 1].clone()); i += 2 } else { libs.push(a[i].clone()); i += 1 } }
    let out = opt["out"].clone();
    let mut mem = Mem { b: vec![0; 0x0a00_0000] };
    let mut es = vec![load(&opt["runtime"], 0, &mut mem)];
    for l in &libs { let (p, b) = l.split_once('@').unwrap(); es.push(load(p, u64::from_str_radix(b, 16).unwrap(), &mut mem)) }
    // --- symbols provided by the runtime
    let mut rsym: HashMap<String, u64> = HashMap::new();
    for pass in 0..2 { for s in &es[0].syms { if (s.bind != 0) == (pass == 0) && s.addr != 0 && s.typ != 4 { rsym.entry(s.name.clone()).or_insert(s.addr); } } }
    let exports: Vec<HashMap<String, u64>> = es.iter().map(|e| e.dynsyms.iter().filter(|s| s.1 != 0).cloned().collect()).collect();
    let mut missing = BTreeMap::new();
    for k in 1..es.len() {
        let find = |n: &str| rsym.get(n).copied().or_else(|| { let k = format!("_ZL{}{}", n.len(), n); rsym.iter().find(|s| s.0.starts_with(&k) && !s.0[k.len()..].starts_with(|c: char| c.is_ascii_digit())).map(|s| *s.1) }).or_else(|| exports.iter().skip(1).find_map(|x| x.get(n).copied()));
        let mut e = std::mem::replace(&mut es[k], Elf { name: String::new(), base: 0, end: 0, segs: vec![], text: vec![], syms: vec![], fdes: vec![], dynamic: 0, got_import: HashMap::new(), relocs: vec![], dynsyms: vec![], undef: vec![] });
        relocate(&mut e, &mut mem, &find, &mut missing); es[k] = e;
    }
    if !missing.is_empty() { println!("unresolved imports: {:?}", missing) }
    let mt = rsym["crw_modules"];
    for (i, e) in es[1..].iter().enumerate() {
        let p = mt + i as u64 * 80; for j in 0..10 { mem.w64(p + j * 8, 0) }
        mem.b[p as usize..][..e.name.len()].copy_from_slice(e.name.as_bytes()); mem.w64(p + 48, e.base); mem.w64(p + 56, e.end - e.base); mem.w64(p + 64, e.dynamic);
    }
    // --- native debugging image
    if let Some(p) = opt.get("native") {
        let mut segs = vec![]; for e in &es[1..] { for s in &e.segs { segs.push(*s) } } segs.push((mt, 640, 640));
        let mut o = (segs.len() as u64).to_le_bytes().to_vec(); let mut off = 8 + segs.len() as u64 * 32; off = (off + 4095) & !4095;
        let mut at = off; for s in &segs { for v in [s.0, at, s.1, s.2] { o.extend(v.to_le_bytes()) } at += s.1 } o.resize(off as usize, 0);
        for s in &segs { o.extend(&mem.b[s.0 as usize..][..s.1 as usize]) }
        std::fs::write(p, o).unwrap(); println!("wrote native image");
        if !opt.contains_key("wasm") { return }
    }
    if let Some(p) = opt.get("patches") { let mut n = 0; for l in std::fs::read_to_string(p).unwrap_or_default().lines() { let v: Vec<&str> = l.split_whitespace().collect(); if v.len() == 3 && v[0] == "insn" { let h = |s: &str| u64::from_str_radix(s.trim_start_matches("0x"), 16).unwrap(); mem.w32(h(v[1]), h(v[2]) as u32); n += 1 } } println!("{} single instructions patched", n); }
    // --- undo lld's Cortex-A53 erratum 843419 stubs: `b stub` ... stub: `<moved ldr/str>; b back`
    let mut undone = 0;
    for e in &es[1..] { let fs: HashSet<u64> = e.fdes.iter().map(|f| f.start).collect(); for &(s, en) in &e.text { let mut a = s; while a + 4 <= en {
        if let Flow::B(t) = flow(mem.r32(a), a) { if t + 8 <= en && t > a + 0x4000 && !fs.contains(&t) && matches!(bits(mem.r32(t), 28, 25), 4 | 6 | 12 | 14) { if let Flow::B(b) = flow(mem.r32(t + 4), t + 4) { if b == a + 4 && matches!(flow(mem.r32(t), t), Flow::Next) { let x = mem.r32(t); mem.w32(a, x); undone += 1 } } } }
        a += 4;
    } } }
    println!("{} erratum stubs folded back", undone);
    // --- PLT stubs
    let mut plt = HashMap::new();
    for e in &es { for &(s, en) in &e.text { let mut a = s; while a + 16 <= en {
        let (w0, w1, w3) = (mem.r32(a), mem.r32(a + 4), mem.r32(a + 12));
        if w3 == 0xd61f0220 && w0 & 0x9f00001f == 0x90000010 && w1 & 0xffc003ff == 0xf9400211 { let imm = sext((bits(w0, 23, 5) << 2) | bits(w0, 30, 29), 21); let g = (a & !0xfff).wrapping_add((imm << 12) as u64) + bits(w1, 21, 10) as u64 * 8; let v = mem.r64(g); if v != 0 { plt.insert(a, v); } a += 16 } else { a += 4 }
    } } }
    println!("{} plt stubs", plt.len());
    // --- functions
    let mut funcs: Vec<FuncIn> = vec![]; let mut at = HashMap::new();
    for e in &mut es { for f in std::mem::take(&mut e.fdes) { if plt.contains_key(&f.start) { continue } if !at.contains_key(&f.start) { at.insert(f.start, funcs.len() as u32); funcs.push(FuncIn { start: f.start, end: f.end, pads: f.pads, sites: f.sites, lsda: f.lsda, special: Special::None, poll: false, trace: false, warm: false }) } } }
    let mut fsyms: Vec<(u64, u64)> = es[0].syms.iter().filter(|s| s.typ == 2 && s.size > 0).map(|s| (s.addr, s.size)).collect(); fsyms.sort(); fsyms.dedup();
    for (s, z) in fsyms { if !at.contains_key(&s) && !plt.contains_key(&s) { at.insert(s, funcs.len() as u32); funcs.push(FuncIn { start: s, end: s + z, pads: vec![], sites: vec![], lsda: 0, special: Special::None, poll: false, trace: false, warm: false }) } }
    let text: Vec<(u64, u64)> = es.iter().flat_map(|e| e.text.clone()).collect();
    let in_text = |a: u64| a & 3 == 0 && text.iter().any(|t| a >= t.0 && a < t.1);
    let mut starts: Vec<u64> = funcs.iter().map(|f| f.start).collect(); starts.sort();
    let add_fn = |a: u64, funcs: &mut Vec<FuncIn>, at: &mut HashMap<u64, u32>, starts: &Vec<u64>| {
        if at.contains_key(&a) { return }
        let i = starts.partition_point(|s| *s <= a);
        // inside another function: compile the tail as a separate function
        let te = text.iter().find(|t| a >= t.0 && a < t.1).unwrap().1;
        let end = if i > 0 { let g = &funcs[at[&starts[i - 1]] as usize]; if a < g.end { g.end } else { starts.get(i).copied().unwrap_or(te).min(te) } } else { starts.get(i).copied().unwrap_or(te).min(te) };
        at.insert(a, funcs.len() as u32); funcs.push(FuncIn { start: a, end, pads: vec![], sites: vec![], lsda: 0, special: Special::None, poll: false, trace: false, warm: false });
    };
    // address-taken code from data relocations
    let mut taken: HashSet<u64> = HashSet::new();
    for e in &es[1..] { for r in &e.relocs { let v = mem.r64(r.0); if in_text(v) { taken.insert(v); } } }
    for s in es[0].segs.clone() { let mut p = (s.0 + 7) & !7; while p + 8 <= s.0 + s.1 { let v = mem.r64(p); if at.contains_key(&v) { taken.insert(v); } p += 8 } }
    let mut odd = 0; let mut order: Vec<u64> = taken.iter().copied().collect(); order.sort(); for v in order { // sorted: keeps the output reproducible
        let v = plt.get(&v).copied().unwrap_or(v); if !at.contains_key(&v) { odd += 1; add_fn(v, &mut funcs, &mut at, &starts) } }
    println!("{} functions, {} address-taken, {} without unwind info ({:?})", funcs.len(), taken.len(), odd, t0.elapsed());
    // --- special functions
    let mut setjmp = HashSet::new();
    let fnof = |n: &str| rsym.get(n).and_then(|a| at.get(a)).copied();
    for n in ["longjmp", "_longjmp", "siglongjmp"] { if let Some(f) = fnof(n) { funcs[f as usize].special = Special::JumpOut } }
    for n in ["setjmp", "_setjmp", "sigsetjmp"] { if let Some(f) = fnof(n) { setjmp.insert(f); } }
    for n in ["_Unwind_RaiseException", "_Unwind_Resume", "_Unwind_Resume_or_Rethrow"] { if let Some(f) = fnof(n) { funcs[f as usize].special = Special::Throw } }
    for n in ["memcpy", "memmove"] { let f = fnof(n).expect(n); funcs[f as usize].special = Special::MemCpy }
    funcs[fnof("memset").unwrap() as usize].special = Special::MemSet;
    for n in ["malloc", "free", "pthread_mutex_lock", "pthread_mutex_unlock"] { funcs[fnof(n).expect(n) as usize].poll = true }
    // --- patches
    let mut pat: Vec<(String, u64, u64)> = vec![]; let mut cold: HashSet<u64> = HashSet::new();
    if let Some(p) = opt.get("patches") { for l in std::fs::read_to_string(p).unwrap_or_default().lines() { let v: Vec<&str> = l.split_whitespace().collect(); if v.len() < 2 || v[0].starts_with('#') || v[0] == "insn" { continue } let a = u64::from_str_radix(v[1].trim_start_matches("0x"), 16).unwrap(); if v[0] == "cold" { cold.insert(a); continue } let b = if v[0] == "throw" { funcs[at[&a] as usize].special = Special::Throw; continue } else if v[0] == "ret" { v[2].parse().unwrap() } else { *rsym.get(v[2]).unwrap_or_else(|| panic!("no symbol {}", v[2])) }; pat.push((v[0].into(), a, b)) } }
    println!("{} patches", pat.len());
    let sys = fnof("crw_syscall"); let poll = fnof("crw_poll"); let eh = fnof("crw_eh_find");
    let mut w = World { mem, funcs, at, ins: vec![], rs: vec![], setjmp, sys, poll, eh, nr: vec![], inl: HashMap::new(), cold, plt };
    if let Some(t) = opt.get("trace") { for a in t.split(',') { if a != "throw" { let f = w.at[&u64::from_str_radix(a, 16).unwrap()]; w.funcs[f as usize].trace = true } } }
    // --- tiny leaves worth expanding at their call sites
    {
        let skip: HashSet<u64> = pat.iter().map(|p| p.1).collect();
        for f in &w.funcs {
            if f.special != Special::None || f.poll || f.trace || !f.pads.is_empty() || skip.contains(&f.start) { continue }
            let mut pc = f.start; let mut k = 0; let mut r = None;
            while pc < f.end && k <= 8 {
                let x = w.mem.r32(pc);
                if x & 0xfffff01f == 0xd503201f { pc += 4; continue } // nop / bti
                match flow(x, pc) {
                    Flow::Ret => { r = Some((f.start, pc, None)); break }
                    Flow::B(t) if k <= 4 && !(t >= f.start && t < f.end) => { r = Some((f.start, pc, Some(t))); break }
                    Flow::Next => {}
                    _ => break,
                }
                let cls = bits(x, 28, 25); let mem_op = matches!(cls, 4 | 6 | 12 | 14);
                // no stack use, no exclusives / system instructions, no callee-saved registers
                if matches!(cls, 10 | 11) || mem_op && bits(x, 29, 24) == 8 { break }
                if (mem_op || matches!(cls, 8 | 9)) && bits(x, 9, 5) == 31 && !(bits(x, 28, 23) == 0b100100 || bits(x, 28, 23) == 0b100101 || bits(x, 28, 24) == 0b10000) { break }
                if matches!(cls, 8 | 9) && bits(x, 4, 0) == 31 && bit(x, 29) == false && bits(x, 28, 23) != 0b100101 { break }
                if bits(x, 28, 21) == 0b01011001 { break } // extended register forms may involve sp
                if [bits(x, 4, 0), bits(x, 9, 5)].iter().any(|r| (18..31).contains(r)) && !matches!(cls, 7 | 15) { break }
                k += 1; pc += 4;
            }
            if let Some(v) = r { w.inl.insert(f.start, v); }
        }
        // an instruction we cannot translate must keep reporting its own address: leave such functions alone
        println!("{} inlinable leaves/thunks", w.inl.len());
    }
    let mut warm: Vec<u32> = vec![]; // in order of first use
    let replaced: HashSet<u64> = pat.iter().map(|p| p.1).collect(); // their bodies are swapped later and would really run
    if let Some(p) = opt.get("warm") { for l in std::fs::read_to_string(p).unwrap_or_default().lines() { if let Some(f) = u64::from_str_radix(l.trim(), 16).ok().and_then(|a| w.at.get(&a)).copied() { let g = &mut w.funcs[f as usize]; if g.special == Special::None && !g.warm && !replaced.contains(&g.start) { g.warm = true; warm.push(f) } } } println!("{} functions compiled ahead of use", warm.len()) }
    // --- summaries
    let mut kset: HashSet<u64> = HashSet::new();
    let mut sums: Vec<(u64, u64, Vec<u32>, bool)>;
    loop {
        let mut nj = 0;
        for f in w.funcs.iter_mut() { let mut p = f.start; let (mut a, mut b) = (false, false); if f.end - f.start < 60 { continue } while p < f.end.min(f.start + 400) { let x = w.mem.r32(p); if x == 0xa9410c02 { a = true } if x == 0x9100021f || x == 0x9100003f { b = true } p += 4 } if a && b && f.special == Special::None && false { f.special = Special::JumpOut; nj += 1; f.trace = opt.get("trace").map_or(false, |t| t.contains("throw")) } }
        println!("{} unwinder resume functions", nj);
        let n = w.funcs.len(); w.ins = vec![M_IN_ALL; n]; w.rs = vec![!0; n];
        let r = par(&w, n, false, |_, o| (o.insum, o.returns, o.callees, o.rall, o.missing, o.kset));
        let mut miss: Vec<u64> = vec![]; sums = Vec::with_capacity(n);
        let pset: HashSet<u64> = pat.iter().map(|p| p.1).collect(); let mut nn = 0; w.nr.resize(n, false);
        for (i, (_, ret, ..)) in r.iter().enumerate() { if !ret && !w.nr[i] && !pset.contains(&w.funcs[i].start) { w.nr[i] = true; nn += 1 } }
        for (i, r, c, all, m, k) in r { let r = r as u64; miss.extend(m); for x in k { if in_text(x) { kset.insert(x); } } sums.push((i, r, c, all)) }
        miss.sort(); miss.dedup(); miss.retain(|a| in_text(*a) && !w.at.contains_key(a));
        let km: Vec<u64> = kset.iter().map(|a| w.plt.get(a).copied().unwrap_or(*a)).filter(|a| !w.at.contains_key(a) && starts.binary_search(a).is_err() && { let i = starts.partition_point(|s| s <= a); i == 0 || *a >= w.funcs[w.at[&starts[i - 1]] as usize].end }).filter(|a| w.mem.r32(*a) != 0).collect();
        let km = { let mut k = km; k.sort(); k.dedup(); k };
        println!("scan: {} functions, {} new branch targets, {} new address-taken, {} new noreturn ({:?})", n, miss.len(), km.len(), nn, t0.elapsed());
        if miss.is_empty() && km.is_empty() && nn == 0 { println!("{} functions never return", w.nr.iter().filter(|x| **x).count()); break }
        let mut fs = std::mem::take(&mut w.funcs); let mut at = std::mem::take(&mut w.at);
        for a in miss.into_iter().chain(km) { add_fn(a, &mut fs, &mut at, &starts) }
        w.funcs = fs; w.at = at;
    }
    let n = w.funcs.len();
    let patched: HashSet<u32> = pat.iter().map(|p| *w.at.get(&p.1).unwrap_or_else(|| panic!("patch target {:x} is not a function", p.1))).collect();
    { // least fixpoint of callee-saved registers possibly read below each function
        let mut callers: Vec<Vec<u32>> = vec![vec![]; n];
        let mut rs: Vec<u64> = sums.iter().map(|s| if s.3 { 1 } else { 0 }).collect();
        for p in &patched { rs[*p as usize] = 1 }
        for (i, s) in sums.iter().enumerate() { for c in &s.2 { callers[*c as usize].push(i as u32) } }
        let mut work: Vec<u32> = (0..n as u32).collect();
        while let Some(f) = work.pop() { let r = rs[f as usize]; for &c in &callers[f as usize] { if rs[c as usize] | r != rs[c as usize] { rs[c as usize] |= r; work.push(c) } } }
        println!("{} functions can never reach the GC", rs.iter().filter(|r| **r == 0).count());
        w.rs = rs;
        if let Some(p) = opt.get("pure") { // functions whose whole call tree is direct calls: comparable natively
            let svc: Vec<bool> = (0..n).map(|i| w.sys.map_or(false, |g| sums[i].2.contains(&g))).collect(); let ind = opt.contains_key("indirect"); // also allow indirect calls
            let mut im: Vec<bool> = if ind { svc } else { sums.iter().map(|s| s.3).collect() }; let mut work: Vec<u32> = (0..n as u32).filter(|f| im[*f as usize]).collect();
            while let Some(f) = work.pop() { for &c in &callers[f as usize] { if !im[c as usize] { im[c as usize] = true; work.push(c) } } }
            let mut o = String::new(); for i in 0..n { if !im[i] && w.funcs[i].special == Special::None { o += &format!("{:x} {}\n", w.funcs[i].start, w.wasm_index(i as u32)) } } std::fs::write(p, o).unwrap();
        }
    }
    let fix = |w: &mut World, v: Vec<u64>| { w.ins = v; for p in &patched { w.ins[*p as usize] = M_IN_ALL } if let Some(p) = w.poll { w.ins[p as usize] = M_IN_ALL } };
    fix(&mut w, sums.iter().map(|s| s.0).collect());
    for _ in 0..2 { let v = par(&w, n, false, |_, o| o.insum); fix(&mut w, v) }
    println!("summaries done ({:?})", t0.elapsed());
    // --- translate
    if let Some(d) = opt.get("dump") {
        let mut bodies = vec![vec![0u8, UNREACHABLE, END]; n]; let mut ex = vec![];
        for a in d.split(',') { let f = w.at[&u64::from_str_radix(a, 16).unwrap()]; let mut fc = Fc::new(&w, module::NIMP); let o = fc.compile(&w.funcs[f as usize], true); println!("{}: func {} in={:x} rs={:x} wasm {} bytes, arm {} bytes {:?}", a, w.wasm_index(f), w.ins[f as usize], w.rs[f as usize], o.code.len(), w.funcs[f as usize].end - w.funcs[f as usize].start, o.stats); bodies[f as usize] = o.code; ex.push((format!("f_{}", a), w.wasm_index(f))); }
        std::fs::write(format!("{}/dump.wasm", out), module::write(&module::ModuleSpec { bodies: &bodies, table: &[], mem_min: 1024, mem_max: 1024, exports: ex, data: vec![], hints: vec![] })).unwrap();
        return;
    }
    let irr = std::sync::Mutex::new(vec![]);
    let r = par(&w, n, true, |i, o| { if o.stats.noslot > 0 && i % 997 == 0 { println!("  noslot {:x} x{}", w.funcs[i].start, o.stats.noslot) } if o.stats.irreducible > 0 { irr.lock().unwrap().push((w.funcs[i].start, w.funcs[i].end - w.funcs[i].start, w.funcs[i].pads.len(), o.code.len())) } (o.code, o.stats, o.badpc, o.ranges, o.hints) });
    { let v = irr.lock().unwrap(); let mut s = String::new(); for x in v.iter() { s += &format!("{:x} {} {} {}\n", x.0, x.1, x.2, x.3) } std::fs::write(format!("{}/irreducible.txt", out), s).unwrap(); }
    let mut bodies = Vec::with_capacity(n); let mut st = Stats::default(); let mut bad: BTreeMap<u32, (u32, u64)> = BTreeMap::new(); let mut ranges = vec![]; let mut badlog = String::new();
    let mut hints = vec![]; for (i, (c, s, b, rg, h)) in r.into_iter().enumerate() { if !h.is_empty() { hints.push((i as u32, h)) } bodies.push(c); st.unimpl += s.unimpl; st.irreducible += s.irreducible; st.tables += s.tables; st.outside += s.outside; st.oddin += s.oddin; st.noslot += s.noslot; st.pops += s.pops; for (pc, x) in b { let e = bad.entry(x & 0xffe0fc00).or_insert((0, pc)); e.0 += 1; badlog += &format!("{:x} {:08x}\n", pc, x) } ranges.extend(rg) }
    println!("translated {} functions, {:.1} MB wasm code, {:?} ({:?})", n, bodies.iter().map(|b| b.len()).sum::<usize>() as f64 / 1e6, st, t0.elapsed());
    std::fs::write(format!("{}/unimplemented.txt", out), badlog).unwrap();
    // --- function table: index is stored in the first word of each function
    let mut tset: Vec<u32> = taken.iter().chain(kset.iter()).filter_map(|a| w.at.get(&w.resolve(*a)).copied()).collect();
    for e in &es[1..] { for s in &e.dynsyms { if let Some(f) = w.at.get(&s.1) { tset.push(*f) } } }
    for s in ["crw_thread_entry", "_start", "crw_poll"] { tset.push(w.at[&rsym[s]]) }
    for p in &pat { if p.0 != "ret" { tset.push(w.at[&p.2]) } tset.push(w.at[&p.1]) }
    tset.extend(warm.iter()); tset.sort(); tset.dedup();
    let mut table: Vec<u32> = tset.iter().map(|f| w.wasm_index(*f)).collect();
    println!("table: {} entries", table.len());
    for (s, e) in &ranges { w.mem.b[*s as usize..*e as usize].fill(0) }
    // PLT stubs whose address is taken behave like their target
    for (i, f) in tset.iter().enumerate() { let a = w.funcs[*f as usize].start; w.mem.w32(a, i as u32 + 1) }
    for a in taken.iter().chain(kset.iter()) { if let Some(t) = w.plt.get(a) { let v = w.mem.r32(*t); w.mem.w32(*a, v) } }
    { let tt: HashSet<u32> = tset.iter().copied().collect(); let mut n = 0; for e in &es[..1] { for s in &e.segs { let mut p = (s.0 + 7) & !7; while p + 8 <= s.0 + s.1 { let v = w.mem.r64(p); if in_text(v) && w.at.get(&v).map_or(true, |f| !tt.contains(f)) { n += 1; if n < 12 { println!("  data word {:x} -> code {:x} (known function: {})", p, v, w.at.contains_key(&v)) } } p += 8 } } } println!("{} suspicious code pointers in runtime data", n); }
    { let ix: HashMap<u32, u32> = tset.iter().enumerate().map(|(i, f)| (*f, i as u32 + 1)).collect(); let mut o = vec![]; for f in &warm { o.extend(ix[f].to_le_bytes()) } std::fs::write(format!("{}/warm.bin", out), o).unwrap(); }
    // --- apply patches
    let mut hk = 0u64; let hooks = rsym["crw_hook_orig"]; let mut stub = 0x3f0000u64;
    for h in 0..128 { w.mem.w64(hooks + h * 8, 0) }
    for (k, a, v) in &pat {
        let f = w.at[a] as usize;
        let jump = |t: u64| { let mut c = vec![0u8]; for i in 0..5 { c.extend([LGET, i]) } c.push(RCALL); uleb(&mut c, w.wasm_index(w.at[&t]) as u64); c.push(END); c };
        match k.as_str() {
            "ret" => { let mut c = vec![0u8, 0x42]; sleb(&mut c, *v as i64); c.push(END); bodies[f] = c }
            "jump" => bodies[f] = jump(*v),
            _ => { let o = std::mem::replace(&mut bodies[f], jump(*v)); let ix = bodies.len() as u32; bodies.push(o); table.push(w.wasm_index(ix)); w.mem.w32(stub, table.len() as u32); w.mem.w64(hooks + hk * 16, *a); w.mem.w64(hooks + hk * 16 + 8, stub); hk += 1; stub += 8 }
        }
    }
    let mut ex = vec![];
    if opt.contains_key("testing") { // helpers for test/fn_cmp.mjs
        let base = module::NIMP + module::NHELP + bodies.len() as u32;
        let mut c = vec![0u8]; for i in 4..9u32 { c.extend([LGET, 0, I64_LOAD, 0]); uleb(&mut c, i as u64 * 8); c.push(GSET); uleb(&mut c, i as u64) }
        for i in 0..8u32 { c.extend([LGET, 0, 0xfd, 0, 0]); uleb(&mut c, 80 + i as u64 * 16); c.push(GSET); uleb(&mut c, 32 + i as u64) } c.extend([0x42, 0, END]); bodies.push(c); ex.push(("setargs".into(), base));
        let mut c = vec![0u8]; for i in 0..4u32 { c.extend([LGET, 0, GGET]); uleb(&mut c, 32 + i as u64); c.extend([0xfd, 11, 0]); uleb(&mut c, 80 + i as u64 * 16) } c.extend([0x42, 0, END]); bodies.push(c); ex.push(("getv".into(), base + 1));
        std::fs::write(format!("{}/test.n", out), format!("{}", n)).unwrap();
        for i in 0..n { table.push(w.wasm_index(i as u32)) } // so that every function is callable by index
    }
    let mp: u64 = opt.get("pages").map(|s| s.parse().unwrap()).unwrap_or(65536);
    let m = module::write(&module::ModuleSpec { bodies: &bodies, table: &table, mem_min: mp, mem_max: mp, exports: ex, data: vec![], hints: { let ps: HashSet<u32> = patched.iter().copied().collect(); hints.retain(|h| !ps.contains(&h.0)); hints } });
    std::fs::write(format!("{}/{}", out, if opt.contains_key("testing") { "test.wasm" } else { "game.wasm" }), &m).unwrap();
    // --- memory image: [n][addr,size]*n data
    let mut segs: Vec<(u64, u64)> = vec![(0x3f0000, 4096)]; for e in &es { for s in &e.segs { segs.push((s.0, s.1)) } } segs.sort();
    let mut o = (segs.len() as u32).to_le_bytes().to_vec(); for s in &segs { o.extend((s.0 as u32).to_le_bytes()); o.extend((s.1 as u32).to_le_bytes()) } for s in &segs { o.extend(&w.mem.b[s.0 as usize..][..s.1 as usize]) }
    std::fs::write(format!("{}/{}", out, if opt.contains_key("testing") { "test.img" } else { "image.bin" }), &o).unwrap();
    let mut names: HashMap<u64, &str> = HashMap::new(); for e in &es { for s in e.syms.iter().filter(|s| s.typ == 2).chain(e.syms.iter().filter(|s| s.typ == 0 && !s.name.starts_with("$"))) { { names.entry(s.addr).or_insert(&s.name); } } }
    let mut sm = String::new(); for (i, f) in w.funcs.iter().enumerate() { sm += &format!("{} {:x} {}\n", w.wasm_index(i as u32), f.start, names.get(&f.start).unwrap_or(&"")) }
    std::fs::write(format!("{}/symbols.txt", out), sm).unwrap();
    let e = |n: &str| rsym[n];
    std::fs::write(format!("{}/meta.json", out), format!("{{\"start\":{},\"phdr\":{},\"phnum\":{},\"pages\":{},\"heapStart\":{}}}", e("_start"), 0x400040, w.mem.r16(0x400038), mp, 0x0a000000)).unwrap();
    println!("wrote {:.1} MB module, {:.1} MB image ({:?})", m.len() as f64 / 1e6, o.len() as f64 / 1e6, t0.elapsed());
}
