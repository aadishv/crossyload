// One guest thread per worker. The compiled module and the memory are shared; registers live in this instance's globals.
let traced = 0, X, mem, I32, U8, t0, inst;
const EXIT = { exit: true };
const N = BigInt, dec = new TextDecoder();
const post = (t, m) => self.postMessage({ t, m });
function hcall(n, sp, a, b, c, d) {
    switch (n) {
        case 2: { const r = Atomics.wait(I32, Number(a) >>> 2, Number(b) | 0, c < 0n ? Infinity : Number(c) / 1e6); return r === 'ok' ? 0n : r === 'not-equal' ? 1n : 2n; }
        case 3: return N(Atomics.notify(I32, Number(a) >>> 2, Number(b)));
        case 4: return a ? N(Math.round((performance.timeOrigin + performance.now()) * 1000)) * 1000n : N(Math.round((performance.timeOrigin - t0 + performance.now()) * 1e6)) + 1000000000n;
        case 1: { const p = Number(a); post('log', dec.decode(U8.slice(p, p + Number(b)))); return 0n; }
        case 5: post('spawn', Number(a)); return 0n;
        case 6: throw EXIT;
        case 11: { const p = Number(a), t = Number(c); self.postMessage({ t: 'share', data: b ? U8.slice(p, p + Number(b)) : null, text: dec.decode(U8.slice(t, t + Number(d))) }); return 0n; }
        case 99: if (traced++ < 40) post('log', `[trace] ${[a, b, c, d].map(x => BigInt.asUintN(64, x).toString(16))} ${new Error().stack.split('\n').slice(2).join('\n')}`); return 0n;
        case 7: post('log', '[host] exit ' + a + ' ' + new Error().stack); post('exit', Number(a)); throw EXIT;
        case 8: { const l = Number(b), p = Number(a); for (let o = 0; o < l; o += 65536) { const x = new Uint8Array(Math.min(65536, l - o)); crypto.getRandomValues(x); U8.set(x, p + o); } return 0n; }
        case 9: { const np = Number(a), name = dec.decode(U8.slice(np, np + Number(b))); self.postMessage({ t: 'persist', name, data: c ? U8.slice(Number(c), Number(c) + Number(d)) : null }); return 0n; }
        case 10: {
            try {
                const p = Number(a), s = dec.decode(U8.slice(p, p + Number(d))), i = s.indexOf('\n\n'), [url, ...hs] = s.slice(0, i).split('\n');
                const x = new XMLHttpRequest(); x.open('POST', url, false); x.setRequestHeader('Content-Type', 'application/json');
                for (const h of hs) { const k = h.indexOf(':'); if (k > 0) x.setRequestHeader(h.slice(0, k), h.slice(k + 1).trim()); }
                x.send(s.slice(i + 2)); if (x.status !== 200) return -1n;
                const o = new TextEncoder().encode(x.responseText), n = Math.min(o.length, Number(b)); U8.set(o.subarray(0, n), Number(c)); return N(n);
            } catch (e) { post('log', '[http] ' + e.message); return -1n; }
        }
    }
    return -38n;
}
function unimpl(pc, w) { throw new Error(w === -1 ? `trap instruction at 0x${pc.toString(16)}` : `untranslated instruction ${(w >>> 0).toString(16)} at 0x${pc.toString(16)}`); }
function run(f, who) {
    try { f(); return true; }
    catch (e) {
        if (e === EXIT) return true;
        post('crash', `${who}: ${e.stack || e}\n` + [...Array(31).keys()].map(i => `x${i}=${BigInt.asUintN(64, X['g' + i].value).toString(16)}`).join(' '));
        return false;
    }
}
self.onmessage = e => {
    const d = e.data;
    if (d.t === 'init') {
        mem = d.mem; t0 = d.t0; I32 = new Int32Array(mem.buffer); U8 = new Uint8Array(mem.buffer);
        const s = performance.now();
        Error.stackTraceLimit = 40; inst = new WebAssembly.Instance(d.module, { e: { mem, hcall, unimpl } }); X = inst.exports;
        post('ready', performance.now() - s);
    } else if (d.t === 'warm') { // compile functions ahead of their first use (they return at once for sp == 0)
        const s = performance.now(); run(() => X.warm(d.ptr, d.n), 'warm-up'); post('warmed', performance.now() - s); post('idle');
    } else if (d.t === 'main') {
        run(() => X.invoke(d.start, d.sp, 0n, 0n, 0n, 0n), 'main thread');
    } else if (d.t === 'run') {
        const r = d.rec >>> 2; // Rec: tid,pending,mask(8),waitAddr,sleepWord,clearTid,stack,tls,fn,arg
        const rd = o => (I32[r + (o >> 2)] >>> 0), rq = o => N(rd(o)) | (N(rd(o + 4)) << 32n);
        for (let i = 0; i < 31; i++) X['g' + i].value = 0n;
        X.g31.value = rq(40);
        if (run(() => X.invoke(d.entry, Number(rq(32)), N(d.rec), 0n, 0n, 0n), 'thread ' + rd(0))) post('idle');
    }
};
