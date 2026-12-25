const $ = i => document.getElementById(i), q = new URLSearchParams(location.search);
const BOOT = 0x10000, log = [];
window.crw = { log, crashes: [] };
let part = '', lost = false;
const say = m => { if (!m.startsWith('[') && !m.endsWith('\n') && m.length < 40 && !/^.\//.test(m)) { part += m; return; } m = (part + m).trimEnd(); part = ''; if (!m) return; log.push(m); if (log.length > 5000) log.shift(); console.log(m); };
const status = (m, p) => { $('m').textContent = m; if (p !== undefined) $('b').firstChild.style.width = p * 100 + '%'; };
const fail = m => { crw.crashes.push(m); console.error(m); if (lost) return; $('e').style.display = 'block'; $('e').textContent += m + '\n'; };
// a worker whose script could not be loaded gives an error without a message: try again after 1, 2 and 4 s, then say so once
const again = (f, n) => { if (n < 3) { say(`[host] ${f} could not be loaded, trying again`); return new Promise(r => setTimeout(r, 1000 << n, true)); } const m = `${f} could not be loaded. Check your connection and reload the page.`; if (!crw.crashes.includes(m)) fail(m); return false; };
window.onerror = (m, f, l) => fail(`${m} (${f}:${l})`); window.onunhandledrejection = e => fail(String(e.reason && e.reason.stack || e.reason));

// --- downloads: a file that breaks off, or sends nothing for 20 s, is fetched again from the start (stored compressed, so a byte range is no use); one that fails for good stops the others
const quit = new AbortController();
async function retry(job) {
    for (let i = 0; ; i++) {
        const c = new AbortController(); let t; const alive = (s = 20, done) => { clearTimeout(t); if (s) t = setTimeout(() => done?.() || c.abort(new Error(`no data for ${s} s`)), s * 1000); };
        try { quit.signal.throwIfAborted(); alive(); return await job(AbortSignal.any([c.signal, quit.signal]), alive, i); }
        catch (e) { c.abort(); if (quit.signal.aborted) throw quit.signal.reason; if (i === 3 || e.final) { quit.abort(e); throw e; } console.warn(`download attempt ${i + 1}: ${e}`); }
        finally { clearTimeout(t); }
        await new Promise(ok => { setTimeout(ok, 1000 << i); quit.signal.addEventListener('abort', ok); });
    }
}
const get = async (url, signal) => { const r = await fetch(url, { signal }), s = r.status; if (!r.ok) throw Object.assign(new Error(`${url}: HTTP ${s}`), { final: s < 500 && s !== 408 && s !== 429 }); return r; };
const length = (r, size) => size || +r.headers.get('x-size') || +r.headers.get('content-length');
const patience = file => Promise.race([file, new Promise(ok => setTimeout(ok, 10000, null))]); // for files the game can do without, from when they are needed
// The first attempt hands over the untouched response, which Chrome needs to cache the compiled code. Its bytes can't be watched, so once `rest`, the other files, is in, it must have arrived within 30 s (compiling may take longer).
const compile = ({ url, size }, rest) => retry(async (signal, alive, i) => {
    const r = await get(url, signal); if (!i) { alive(0); rest.then(() => alive(30, () => performance.getEntriesByName(r.url).length)); return WebAssembly.compileStreaming(r); }
    const total = length(r, size); let n = 0;
    const body = r.body.pipeThrough(new TransformStream({ transform(b, to) { alive(); n += b.length; to.enqueue(b); }, flush() { alive(0); if (total && n !== total) throw new Error(`${url}: got ${n} of ${total} bytes`); } }));
    return WebAssembly.compileStreaming(new Response(body, { headers: { 'content-type': 'application/wasm' } })).catch(e => { e.final = e instanceof WebAssembly.CompileError; throw e; });
});

// --- saves live in IndexedDB; without it (db is null) the game starts empty and keeps nothing
const refused = e => { say(`[host] no saves: ${e}`); $('n').hidden = false; return null; };
let db = await new Promise((ok, no) => { const r = indexedDB.open('crossyload', 2); r.onupgradeneeded = e => { if (e.oldVersion < 1) r.result.createObjectStore('files'); if (e.oldVersion < 2) r.result.createObjectStore('shaders', { autoIncrement: true }); }; r.onsuccess = () => ok(r.result); r.onerror = () => no(r.error); }).catch(refused);
const store = m => db.transaction('files', m).objectStore('files');
// saves that can't be read must not be overwritten either
const saved = !db ? [] : await new Promise((ok, no) => { const o = [], r = store('readonly').openCursor(); r.onsuccess = () => { const c = r.result; if (!c) return ok(o); o.push([c.key, c.value]); c.continue(); }; r.onerror = () => no(r.error); }).catch(e => { db = refused(e); return []; });

const seen = !db ? [] : await new Promise(ok => { const r = db.transaction('shaders').objectStore('shaders').getAll(); r.onsuccess = () => ok(r.result); r.onerror = () => ok([]); }).catch(() => []);
// programs to prelink: those recorded in this browser plus an optional list next to the build (web/test/shaders.sh)
let shaders = seen; const listed = fetch('data/shaders.json').then(r => r.ok ? r.json() : []).catch(() => []).then(a => { shaders = [...new Map([...a, ...seen].map(x => [JSON.stringify(x), x])).values()]; });
crw.shaders = () => JSON.stringify(shaders);
// stream a file straight into guest memory: place(size) returns the destination address, or put(bytes, offset, size) stores the pieces itself
function into(U8, { url, size }, part, base, place, put) {
    let at, total, most = 0;
    return retry(async (signal, alive) => {
        const r = await get(url, signal), b = r.body.getReader(); let n = 0; if (at === undefined) at = place(total = length(r, size));
        for (;;) { alive(); const { done, value } = await b.read(); if (done) break; if (n + value.length > total) throw new Error(url + ': longer than announced'); put ? put(value, n, total) : U8.set(value, at + n); n += value.length; if (n > most) status('Loading', base + part * (most = n) / total); }
        if (n !== total) throw new Error(`${url}: got ${n} of ${total} bytes`);
        return [at, n];
    });
}
// image.bin is [n][addr,size]*n, then the segments' data in that order. No second copy in guest memory: pages once written stay resident, zeroed or not
function segments(U8) {
    const head = new Uint8Array(4096), v = new DataView(head.buffer);
    return (b, at, total) => {
        const end = at + b.length; if (at < 4096) head.set(b.subarray(0, 4096 - at), at);
        if (end < 4) return; const n = v.getUint32(0, true); let o = 4 + n * 8; if (end < o) return;
        for (let i = 0; i < n; i++) { const a = v.getUint32(4 + i * 8, true), s = v.getUint32(8 + i * 8, true), from = Math.max(o, at), to = Math.min(o + s, end); if (from < to) U8.set(b.subarray(from - at, to - at), a + from - o); o += s; }
        if (o !== total) throw new Error(`image.bin: segments end at ${o} of ${total} bytes`);
    };
}
// display refresh rate, from the median of some animation frame intervals
const refresh = new Promise(ok => { const t = []; const f = n => { t.push(n); if (t.length < 24) return requestAnimationFrame(f); const d = t.slice(1).map((x, i) => x - t[i]).sort((a, b) => a - b); const hz = 1000 / d[d.length >> 1]; ok([30, 48, 60, 72, 75, 90, 100, 120, 144, 165, 240].reduce((a, b) => Math.abs(b - hz) < Math.abs(a - hz) ? b : a)); }; requestAnimationFrame(f); setTimeout(() => ok(60), 1500); });
async function boot() {
    // (func (try_table (catch_all_ref 0)...)) and a tail call: the two newest features the module needs
    const wasm = (...b) => WebAssembly.validate(new Uint8Array([0, 97, 115, 109, 1, 0, 0, 0, 1, 4, 1, 96, 0, 0, 3, 2, 1, 0, 10, b.length + 3, 1, b.length + 1, 0, ...b]));
    if (!wasm(0x1f, 0x40, 0, 0x0b, 0x0b) || !wasm(0x12, 0, 0x0b)) throw new Error('This browser lacks WebAssembly exnref exceptions or tail calls. Use a current version of Chrome or Edge.');
    if (!crossOriginIsolated) throw new Error('This page must be served with COOP/COEP headers (use web/serve.mjs).');
    const T = performance.now(), meta = await retry(async signal => (await get('data/meta.json', signal)).json());
    const big = f => meta.files?.[f] || { url: 'data/' + f }; // web/deploy.sh hosts the large files elsewhere
    const mem = new WebAssembly.Memory({ initial: meta.pages, maximum: meta.pages, shared: true }), U8 = new Uint8Array(mem.buffer), U32 = new Uint32Array(mem.buffer), F32 = new Float32Array(mem.buffer);
    let rest; const modP = compile(big('game.wasm'), new Promise(ok => rest = ok)); modP.catch(() => {}); // its failure ends into() below
    const small = f => fetch('data/' + f).then(r => r.ok ? r.arrayBuffer() : null).catch(() => null), confP = small('firebase.conf'), warmP = small('warm.bin');
    let top = meta.pages * 65536; const alloc = n => top = Math.floor((top - n) / 4096) * 4096;
    await into(U8, big('image.bin'), .3, 0, () => 0, segments(U8));
    const wl = await patience(warmP);
    // --- workers: up as soon as the module is, so that functions compile while base.apk still downloads
    const t0 = performance.timeOrigin, idle = [], waiting = []; let count = 0, glw = null, module;
    const I32 = new Int32Array(mem.buffer);
    crw.mem = mem; crw.threads = () => count; crw.idle = () => idle.length;
    const mk = (n = 0) => {
        const t = new Worker('thread.js', { name: 'guest' + count }); count++;
        t.onmessage = ({ data: { t: k, m, ...d } }) => {
            switch (k) {
                case 'log': say(m); break;
                case 'ready': crw.inst = m; case 'idle': waiting.length ? start(t, waiting.shift()) : idle.push(t); break;
                case 'spawn': idle.length ? start(idle.pop(), m) : (waiting.push(m), mk()); break;
                case 'warmed': crw.warmNext(); if (--warming === 0) say(`[host] ${warmN} functions compiled ahead at ${(performance.now() - T | 0)} ms`); break;
                case 'crash': fail(m); break;
                case 'share': share(d); break;
                case 'exit': say(`[host] exit ${m}`); break;
                case 'persist': { if (!db) break; const st = store('readwrite'); st.transaction.onabort = () => { const m = 'Saving failed: ' + st.transaction.error; if (!crw.crashes.includes(m)) fail(m); }; d.data ? st.put(d.data, d.name) : st.delete(d.name); break; }
            }
        };
        t.onerror = async e => { if (e.message) return fail('worker: ' + e.message); t.terminate(); count--; if (await again('thread.js', n)) mk(n + 1); };
        t.postMessage({ t: 'init', module, mem, t0 }); return t;
    };
    const start = (t, rec) => rec.main || rec.t === 'warm' ? t.postMessage(rec) : t.postMessage({ t: 'run', rec, entry: U32[B + 11] });
    let warmAt = 0, warmN = 0; if (wl && !q.has('nowarm')) { warmN = wl.byteLength >> 2; warmAt = alloc(wl.byteLength); U8.set(new Uint8Array(wl), warmAt); }
    // warm-up in small interleaved slices so that all cores make progress in order of first use
    let warming = 0; const ready = modP.then(m => {
        module = m; say(`[host] module compiled at ${(performance.now() - T | 0)} ms`);
        if (warmN) { const W = Math.max(1, Math.min(6, (navigator.hardwareConcurrency || 4) - 1)), SL = 512, jobs = []; for (let i = 0; i < warmN; i += SL) jobs.push([warmAt + i * 4, Math.min(SL, warmN - i)]);
            warming = jobs.length; let running = 0; const next = () => { while (running < W && jobs.length) { const [ptr, n] = jobs.shift(); running++; const rec = { t: 'warm', ptr, n }; idle.length ? start(idle.pop(), rec) : waiting.push(rec); } }; crw.warmNext = () => { running--; next(); }; next(); }
        for (let i = 0; i < +(q.get('w') || 12); i++) mk();
    }); ready.catch(() => {});
    const apk = await into(U8, big('base.apk'), .5, .3, n => alloc(n + 16)); rest();
    status('Compiling', .85);
    await ready;
    // --- guest memory: files at the top, then main stack, then heap
    const conf = await patience(confP), files = [['/game/apk/base.apk', apk], ...(conf && q.get('net') !== '0' ? [['/game/firebase.conf', new Uint8Array(conf)]] : []), ...saved];
    const enc = new TextEncoder(), tab = alloc(files.length * 16 + 4096);
    files.forEach(([name, data], i) => { const inMem = Array.isArray(data), p = inMem ? data[0] : alloc(data.length + 16), nm = enc.encode(name), np = alloc(nm.length + 1); if (!inMem) U8.set(data, p); U8.set(nm, np); U32.set([np, nm.length, p, inMem ? data[1] : data.length], (tab >>> 2) + i * 4); });
    const stackLo = meta.heapStart, stackHi = stackLo + (8 << 20), B = BOOT >> 2;
    const cv = $('c'); let ratio, dpr;
    const size = () => (ratio = devicePixelRatio, dpr = Math.min(ratio || 1, +(q.get('dpr') || 2)), [Math.max(64, Math.round(cv.clientWidth * dpr)) & ~1, Math.max(64, Math.round(cv.clientHeight * dpr)) & ~1]);
    let [W, H] = size(); cv.width = W; cv.height = H;
    U32.set([stackHi, top, tab, files.length, W, H], B); F32[B + 6] = dpr; F32[B + 7] = crw.hz = await refresh; new Int32Array(mem.buffer)[B + 14] = -new Date().getTimezoneOffset();
    // --- initial process stack
    let sp = stackHi - 4096, s = sp + 2048; const put = t => { const b = enc.encode(t); U8.set(b, s); U8[s + b.length] = 0; const p = s; s += b.length + 1; return p; };
    const V = new BigUint64Array(mem.buffer); let k = sp >> 3; const w = v => V[k++] = BigInt(v);
    const env = ['PATH=/system/bin', 'ANDROID_ROOT=/system', 'ANDROID_DATA=/data', 'TMPDIR=/tmp', 'TZ=' + tz(), ...(q.get('env') || '').split(',').filter(Boolean), ...(q.get('latency') ? ['CR_LATENCY=1'] : []), ...(q.get('ui') ? ['CR_UI_SCALE=' + q.get('ui')] : []), 'CR_LANG=' + lang(navigator.language)];
    w(1); w(put('crossyload')); w(0); env.forEach(e => w(put(e))); w(0);
    const rnd = s; crypto.getRandomValues(new Uint8Array(16)).forEach(b => U8[s++] = b);
    for (const [a, v] of [[3, meta.phdr], [4, 56], [5, meta.phnum], [6, 4096], [7, 0], [9, meta.start], [11, 10123], [12, 10123], [13, 10123], [14, 10123], [16, 3], [17, 100], [23, 0], [25, rnd], [26, 0], [0, 0]]) { w(a); w(v); }

    if (q.has('stop')) return;
    const main = { t: 'main', main: true, start: meta.start, sp }; idle.length ? start(idle.pop(), main) : waiting.unshift(main); // ahead of the warm-up
    status('Starting', 1);
    while (!U32[B + 12]) await new Promise(r => setTimeout(r, 5));
    await patience(listed);
    let ac = null;
    // the gpu context is gone for good: stop the game behind the frozen picture and leave only the reload button
    const gone = () => { if (lost) return; lost = true; I32[B + 16] = 1; if (ac) ac.suspend(); fail('The GPU context was lost.'); $('s').style.display = 'none'; $('l').style.display = 'flex'; $('l').lastChild.onclick = () => location.reload(); $('l').lastChild.focus(); };
    for (let n = 0; ; n++) { // the canvas can be handed over only once: not before the worker and its imports have loaded
        glw = new Worker('gl.js', { type: 'module', name: 'gl' });
        const err = await new Promise(ok => { glw.onmessage = () => ok(null); glw.onerror = ok; }); if (!err) break;
        glw.terminate(); if (err.message || !await again('gl.js', n)) return; // window.onerror shows real exceptions
    }
    const off = cv.transferControlToOffscreen(); let stats = null;
    glw.onmessage = ({ data }) => { if (data.t === 'log') say(data.m); else if (data.t === 'fatal') fail(data.m); else if (data.t === 'lost') gone(); else if (data.t === 'stats') stats && stats(data.m); else if (data.t === 'shader') db?.transaction('shaders', 'readwrite').objectStore('shaders').add(data.m); else if (data.t === 'dump') crw.ondump(data.m); else if (data.t === 'shot') crw.onshot && crw.onshot(data); };
    glw.postMessage({ t: 'init', canvas: off, mem, hdr: U32[B + 12], debug: q.has('gldebug'), softEtc: q.has('softetc'), shaders }, [off]);
    crw.stats = () => new Promise(r => { stats = r; glw.postMessage({ t: 'stats' }); });
    crw.dump = (n = 1) => new Promise(r => { crw.ondump = r; glw.postMessage({ t: 'dump', n }); });
    crw.shot = fbo => new Promise(r => { crw.onshot = r; glw.postMessage({ t: 'shot', fbo }); });
    crw.png = async fbo => { // framebuffer as a PNG data URL (debugging)
        const { w, h, px, err } = await crw.shot(fbo), c = new OffscreenCanvas(w, h), x = c.getContext('2d'), im = x.createImageData(w, h);
        for (let y = 0; y < h; y++) im.data.set(px.subarray((h - 1 - y) * w * 4, (h - y) * w * 4), y * w * 4); for (let i = 3; i < im.data.length; i += 4) im.data[i] = 255;
        x.putImageData(im, 0, 0); const b = new Uint8Array(await (await c.convertToBlob()).arrayBuffer()); let s = ''; for (const v of b) s += String.fromCharCode(v); return btoa(s);
    };

    // --- display clock
    const vs = B + 8, G = U32[B + 12] >> 2; let frames = 0, last = performance.now(), prev = 0; crw.fps = 0;
    const ft = []; let lf = 0, lt = 0; crw.times = () => { const a = ft.splice(0).sort((x, y) => x - y), q = p => +(a[Math.floor(a.length * p)] || 0).toFixed(1); return { n: a.length, p50: q(.5), p95: q(.95), p99: q(.99), max: +(a.at(-1) || 0).toFixed(1), over25: a.filter(x => x > 25).length, over50: a.filter(x => x > 50).length }; };
    const tick = () => { { const f = I32[G + 4], n = performance.now(); if (f !== lf) { if (lt) ft.push((n - lt) / Math.max(1, f - lf)); lf = f; lt = n; } } Atomics.add(I32, vs, 1); Atomics.notify(I32, vs); if (devicePixelRatio !== ratio) fit(); requestAnimationFrame(tick); }; // a new ratio alone does not resize the element, and its media query is not always told
    requestAnimationFrame(tick);
    setInterval(() => { const n = performance.now(), f = I32[G + 4]; crw.fps = (f - prev) * 1000 / (n - last); prev = f; last = n; crw.frames = f; if (q.has('fps')) $('f').textContent = crw.fps.toFixed(0) + ' fps'; if (f > 2) $('s').style.display = 'none'; }, 1000);
    document.addEventListener('visibilitychange', () => { if (lost) return; I32[B + 16] = document.hidden ? 1 : 0; Atomics.add(I32, vs, 1); Atomics.notify(I32, vs); /* no frames come while hidden, but the runtime pauses the game and saves then */ if (ac) document.hidden ? ac.suspend() : ac.resume(); });

    // --- input
    const push = (type, a, x, y) => { if (lost) return; const h = I32[B + 9], p = B + 30 + (h & 255) * 4; I32[p] = type; I32[p + 1] = a; F32[p + 2] = x; F32[p + 3] = y; Atomics.store(I32, B + 9, h + 1); };
    const pt = (ty, e) => { const r = cv.getBoundingClientRect(); push(ty, 0, (e.clientX - r.left) * W / r.width, (e.clientY - r.top) * H / r.height); };
    let down = null;
    cv.addEventListener('contextmenu', e => e.preventDefault());
    cv.addEventListener('pointerdown', e => { if (e.button || down !== null) return; wheelEnd(); down = e.pointerId; cv.setPointerCapture(e.pointerId); cv.focus(); pt(0, e); audio(); });
    cv.addEventListener('pointermove', e => { if (e.pointerId === down) pt(2, e); });
    const up = e => { if (e.pointerId === down) { down = null; pt(1, e); } }; cv.addEventListener('pointerup', up);
    cv.addEventListener('pointercancel', e => { if (e.pointerId === down) { down = null; pt(5, e); } });
    // the wheel drags what is under the cursor (a > 0: the runtime drops it on the title and in a run); a = 1 gets a frame of its own; it ends cancelled, never a click
    let wh = null; const wheelEnd = () => { if (wh) { clearTimeout(wh.t); push(5, 1, wh.x, wh.y); wh = null; } };
    cv.addEventListener('wheel', e => {
        if (e.ctrlKey) return; e.preventDefault(); if (down !== null || !(e.deltaX || e.deltaY)) return;
        const r = cv.getBoundingClientRect(), k = W / r.width, u = [1, 24, r.height][e.deltaMode] * k;
        const dx = -e.deltaX * u, dy = -e.deltaY * u;
        if (!wh) { // a list only starts to follow once the touch has moved some way, so go that far first
            wh = { x: (e.clientX - r.left) * k, y: (e.clientY - r.top) * H / r.height }; push(0, 1, wh.x, wh.y);
            const d = 20 * k / Math.hypot(dx, dy); wh.x += dx * d; wh.y += dy * d; push(2, 1, wh.x, wh.y);
        }
        wh.x += dx; wh.y += dy; push(2, 2, wh.x, wh.y); clearTimeout(wh.t); wh.t = setTimeout(wheelEnd, 300); // released sooner, a list glides on for several times the turn
    }, { passive: false });
    const KEY = { ArrowUp: 19, ArrowDown: 20, ArrowLeft: 21, ArrowRight: 22, KeyW: 51, KeyA: 29, KeyS: 47, KeyD: 32, Space: 62, Enter: 66, Escape: 4 };
    addEventListener('keydown', e => { const k = KEY[e.code]; if (lost || !k || e.metaKey || e.ctrlKey) return; e.preventDefault(); if (!e.repeat) push(3, k, 0, 0); audio(); });
    addEventListener('keyup', e => { const k = KEY[e.code]; if (k) push(4, k, 0, 0); });
    crw.push = push;
    const fit = () => { const [a, b] = size(); F32[B + 6] = dpr; if (a === W && b === H) return; W = a; H = b; glw.postMessage({ t: 'resize', w: W, h: H }); I32[B + 4] = W; I32[B + 5] = H; }; new ResizeObserver(fit).observe(cv);

    // --- audio (needs a user gesture)
    const audio = async () => {
        if (lost) return;
        if (ac) { if (ac.state === 'suspended') ac.resume(); return; }
        const p = U32[B + 13]; if (!p || !U32[(p >>> 2) + 3]) return;
        ac = new AudioContext({ sampleRate: U32[(p >>> 2) + 2], latencyHint: 'interactive' }); await ac.audioWorklet.addModule('audio.js'); if (lost) return;
        new AudioWorkletNode(ac, 'crossy-out', { numberOfInputs: 0, outputChannelCount: [2], processorOptions: { sab: mem.buffer, ptr: p } }).connect(ac.destination); ac.resume();
    };
    crw.audio = () => { const p = U32[B + 13] >>> 2; if (!p) return null; const f = F32.slice(p + 4, p + 4 + 32768); let pk = 0, nz = 0; for (const v of f) { const a = Math.abs(v); if (a > pk) pk = a; if (a > 1e-4) nz++; } return { state: ac && ac.state, rate: U32[p + 2], written: U32[p], read: U32[p + 1], buffered: I32[p] - I32[p + 1], peak: +pk.toFixed(3), nonzero: +(nz / f.length).toFixed(2) }; };
}
// the game's share button: system share sheet where the browser has one, otherwise save the picture
async function share({ data, text }) {
    const png = data && data[0] === 0x89, file = data && new File([data], png ? 'crossyroad.png' : 'crossyroad.jpg', { type: png ? 'image/png' : 'image/jpeg' });
    const what = file && navigator.canShare && navigator.canShare({ files: [file] }) ? { files: [file], text } : { text };
    try { if (navigator.share) return await navigator.share(what); } catch (e) { if (e.name === 'AbortError' || e.name === 'InvalidStateError') return; } // dismissed, or the sheet is still open
    if (file) { const a = document.createElement('a'); a.href = URL.createObjectURL(file); a.download = file.name; a.click(); setTimeout(() => URL.revokeObjectURL(a.href), 10000); }
    else if (text) await navigator.clipboard.writeText(text).catch(() => {});
}
function lang(tag) { // as Java's Locale.toString(), whose Indonesian is "in"; Unity knows Chinese scripts by country only
    try {
        const l = new Intl.Locale(tag).maximize(), c = l.language === 'zh' ? l.script === 'Hant' ? 'TW' : 'CN' : l.region;
        return `${l.language === 'id' ? 'in' : l.language}_${c || 'US'}`;
    } catch { return 'en_US'; }
}
function tz() { // POSIX TZ string for the current offset (no DST rules)
    const o = new Date().getTimezoneOffset(), a = Math.abs(o); return `LCL${o < 0 ? '-' : ''}${a / 60 | 0}:${String(a % 60).padStart(2, '0')}`;
}
boot().catch(e => {
    if (!quit.signal.aborted || e instanceof WebAssembly.CompileError) return fail(e.stack || String(e));
    crw.crashes.push(String(e)); console.error(e); status('The download failed. Check your connection.'); $('b').hidden = true; $('r').hidden = false;
});
