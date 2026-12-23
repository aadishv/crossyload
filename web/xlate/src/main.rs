mod build; mod elf; mod func; mod link; mod lift; mod module; mod simd; mod wasm;
use func::*;

struct TestProg { base: u64, words: Vec<u32> }
impl Prog for TestProg {
    fn word(&self, a: u64) -> u32 { self.words[((a - self.base) / 4) as usize] }
    fn read(&self, _: u64, _: usize) -> &[u8] { &[] }
    fn func_at(&self, _: u64) -> Option<u32> { None }
    fn resolve(&self, a: u64) -> u64 { a }
    fn insum(&self, _: u32) -> u64 { 0 }
    fn rsum(&self, _: u32) -> u64 { 0 }
    fn is_setjmp(&self, _: u32) -> bool { false }
    fn noret(&self, _: u32) -> bool { false }
    fn inline(&self, _: u64) -> Option<(u64, u64, Option<u64>)> { None }
    fn cold_callee(&self, _: u64) -> bool { false }
    fn wasm_index(&self, _: u32) -> u32 { 0 }
    fn syscall_fn(&self) -> Option<u32> { None }
    fn poll_fn(&self) -> Option<u32> { None }
    fn eh_fn(&self) -> Option<u32> { None }
}
fn difftest(inp: &str, out: &str) {
    let txt = std::fs::read_to_string(inp).unwrap();
    let mut words = vec![]; let mut fs = vec![]; let base = 0x1000_0000u64;
    for l in txt.lines() {
        let s = base + words.len() as u64 * 4;
        for t in l.split_whitespace() { words.push(u32::from_str_radix(t, 16).unwrap()) }
        words.push(0xd65f03c0);
        fs.push((s, base + words.len() as u64 * 4));
    }
    let p = TestProg { base, words };
    let mut fc = Fc::new(&p, module::NIMP);
    let mut bodies = vec![]; let mut ex = vec![]; let mut un = String::new();
    for (i, (s, e)) in fs.iter().enumerate() {
        let o = fc.compile(&FuncIn { start: *s, end: *e, pads: vec![], sites: vec![], lsda: 0, special: Special::Test, poll: false, trace: false, warm: false }, true);
        if o.stats.unimpl > 0 { un += &format!("{}\n", i) }
        ex.push((format!("t{}", i), module::NIMP + module::NHELP + i as u32));
        bodies.push(o.code);
    }
    // state <-> globals copies (x0..x30 at +0, v0..v31 at +256)
    use wasm::op::*;
    for store in [false, true] {
        let mut c = vec![0u8];
        for i in 0..31u32 { let off = i * 8; if store { c.extend([LGET, 0]); c.push(GGET); wasm::uleb(&mut c, i as u64); c.extend([I64_STORE, 0]); wasm::uleb(&mut c, off as u64); } else { c.extend([LGET, 0, I64_LOAD, 0]); wasm::uleb(&mut c, off as u64); c.push(GSET); wasm::uleb(&mut c, i as u64); } }
        for i in 0..32u32 { let off = 256 + i * 16; if store { c.extend([LGET, 0]); c.push(GGET); wasm::uleb(&mut c, 32 + i as u64); c.extend([0xfd, 11, 0]); wasm::uleb(&mut c, off as u64); } else { c.extend([LGET, 0, 0xfd, 0, 0]); wasm::uleb(&mut c, off as u64); c.push(GSET); wasm::uleb(&mut c, 32 + i as u64); } }
        c.extend([0x42, 0, END]);
        ex.push((if store { "save".into() } else { "load".into() }, module::NIMP + module::NHELP + bodies.len() as u32));
        bodies.push(c);
    }
    // vector globals are exported through accessor-free memory copies: t-functions flush to globals; add export of v globals
    let m = module::write(&module::ModuleSpec { bodies: &bodies, table: &[], mem_min: 0x3000, mem_max: 0x3000, exports: ex, data: vec![], hints: vec![] });
    std::fs::write(out, m).unwrap();
    std::fs::write(format!("{}.unimpl", out), un).unwrap();
}
fn main() {
    let a: Vec<String> = std::env::args().collect();
    match a.get(1).map(|s| s.as_str()) {
        Some("difftest") => difftest(&a[2], &a[3]),
        Some("link") => link::link(&a[2..]),
        _ => eprintln!("usage: xlate difftest <in> <out.wasm>"),
    }
}
