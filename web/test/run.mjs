#!/usr/bin/env node
// Headless driver: run.mjs [--secs N] [--shots t1,t2] [--keys "t:code,..."] [--taps "t:x:y,..."] [--url suffix] [--out dir] [--size WxH]
import { spawn } from 'child_process'; import fs from 'fs'; import zlib from 'zlib';
const A = Object.fromEntries(process.argv.slice(2).join(' ').split(/\s*--/).filter(Boolean).map(x => { const i = x.indexOf(' '); return i < 0 ? [x, '1'] : [x.slice(0, i), x.slice(i + 1).trim()]; }));
const secs = +(A.secs || 60), TMP = process.env.CR_TMP || '/tmp', out = A.out || TMP + '/crw', port = +(A.port || process.env.CR_PORT || 8099); fs.mkdirSync(out, { recursive: true });
const srv = spawn(process.execPath, [new URL('../serve.mjs', import.meta.url).pathname, port], { stdio: 'inherit' });
const prof = A.profile || TMP + '/crw-profile'; if (A.fresh) fs.rmSync(prof, { recursive: true, force: true });
await new Promise(r => setTimeout(r, 400));
const chrome = process.env.CHROME || (await import('child_process')).execSync('ls $HOME/.cache/ms-playwright/chromium-*/chrome-linux*/chrome 2>/dev/null | tail -1 | grep . || command -v chromium google-chrome | head -1', { encoding: 'utf8' }).trim();
// without a GPU everything is drawn in software: fine for function, meaningless for frame times
const gpu = fs.existsSync('/dev/dri') ? ['--ignore-gpu-blocklist', '--enable-gpu', '--use-angle=gles-egl'] : ['--use-angle=swiftshader', '--enable-unsafe-swiftshader'];
const cr = spawn('systemd-run', ['--user', '--scope', '-q', ...(process.env.CR_SLICE ? ['--slice=' + process.env.CR_SLICE] : []), '-p', 'MemoryMax=' + (process.env.MEM || '4600M'), '-p', 'MemorySwapMax=100M', chrome, '--js-flags=' + (process.env.CHROME ? '' : '--experimental-wasm-exnref ') + (process.env.JSF || ''), '--headless=new', '--no-sandbox', '--password-store=basic', ...gpu, '--remote-debugging-port=' + (port + 1), '--user-data-dir=' + prof, '--window-size=' + (A.size || '960x600').replace('x', ','), '--autoplay-policy=no-user-gesture-required', '--mute-audio', ...(A.flags ? A.flags.split('|') : []), `http://127.0.0.1:${port}/?${A.url || 'fps'}`], { stdio: ['ignore', 'pipe', 'pipe'] });
const elog = fs.createWriteStream(out + '/chromium.log'); cr.stderr.pipe(elog); cr.stdout.pipe(fs.createWriteStream(out + '/stdout.log'));
process.on('SIGTERM', () => bye(3)); process.on('uncaughtException', e => { console.log('driver exception ' + e.stack); bye(4); });
const bye = c => { cr.kill('SIGKILL'); srv.kill(); process.exit(c); };
const sleep = ms => new Promise(r => setTimeout(r, ms));
let tgt; for (let i = 0; i < 100 && !tgt; i++) { await sleep(200); try { tgt = (await (await fetch(`http://127.0.0.1:${port + 1}/json`)).json()).find(t => t.type === 'page' && t.url.includes('127.0.0.1')); } catch { } }
const ws = new WebSocket(tgt.webSocketDebuggerUrl); await new Promise(r => ws.onopen = r);
let id = 0; const pend = new Map(), T0 = Date.now(), log = fs.createWriteStream(out + '/console.log');
const sess = new Map();
const send = (method, params = {}, to = 8000, sessionId) => new Promise((r, j) => { const i = ++id; pend.set(i, [r, j]); setTimeout(() => j(new Error('timeout ' + method)), to); ws.send(JSON.stringify({ id: i, method, params, sessionId })); });
const line = s => { const l = `${((Date.now() - T0) / 1000).toFixed(2)} ${s}`; log.write(l + '\n'); if (!A.quiet) console.log(l.slice(0, 6000)); };
ws.onmessage = e => { const m = JSON.parse(e.data); if (m.id) { const [r, j] = pend.get(m.id); m.error ? j(new Error(m.error.message)) : r(m.result); } else if (m.method === 'Runtime.consoleAPICalled') line((m.params.type === 'error' ? 'ERR ' : '') + m.params.args.map(a => a.value ?? a.description).join(' ')); else if (m.method === 'Runtime.exceptionThrown') line('EXC ' + JSON.stringify(m.params.exceptionDetails).slice(0, 800)); else if (m.method === 'Target.attachedToTarget') sess.set(m.params.sessionId, m.params.targetInfo.title || m.params.targetInfo.url); else if (m.method === 'Network.loadingFailed') line('NETFAIL ' + JSON.stringify(m.params).slice(0, 200)); else if (m.method === 'Network.responseReceived' && A.net) line('net ' + m.params.response.status + ' ' + m.params.response.url); else if (m.method === 'Inspector.targetCrashed') { line('TARGET CRASHED'); bye(2); } };
const ev = async (x) => { const r = await send('Runtime.evaluate', { expression: x, awaitPromise: true, returnByValue: true }); return r.exceptionDetails ? 'EXC ' + JSON.stringify(r.exceptionDetails).slice(0, 300) : r.result.value; };
for (const m of ['Runtime.enable', 'Page.enable', 'Inspector.enable']) { line('cdp ' + m); await Promise.race([send(m), sleep(3000)]); }
{ const [w, h] = (A.view || '1280x614').split('x').map(Number); await send('Emulation.setDeviceMetricsOverride', { width: w, height: h, deviceScaleFactor: 1, mobile: false }); } // same layout in every browser
const evs = [];
if (A.profile_at) { // --profile_at start:secs : sampling CPU profile of every worker
    await send('Target.setAutoAttach', { autoAttach: true, waitForDebuggerOnStart: false, flatten: true });
    const [t, n] = A.profile_at.split(':').map(Number);
    evs.push([t, async () => {
        const ss = [...sess.keys()]; await Promise.all(ss.map(async s => { await send('Profiler.enable', {}, 8000, s).catch(() => {}); await send('Profiler.setSamplingInterval', { interval: 500 }, 8000, s).catch(() => {}); await send('Profiler.start', {}, 8000, s).catch(() => {}); }));
        await sleep(n * 1000); const all = [];
        await Promise.all(ss.map(async s => { const r = await send('Profiler.stop', {}, 60000, s).catch(e => (line('prof ' + e.message), null)); if (r) all.push([sess.get(s), r.profile]); }));
        fs.writeFileSync(out + '/profile.json', JSON.stringify(all)); line(`profiled ${all.length} workers`);
    }]);
} const shots = (A.shots || '').split(',').filter(Boolean).map(Number);
for (const s of shots) evs.push([s, async () => { const r = await send('Page.captureScreenshot', { format: 'png' }); fs.writeFileSync(`${out}/shot-${s}.png`, Buffer.from(r.data, 'base64')); line('shot ' + s); }]);
for (const k of (A.keys || '').split(',').filter(Boolean)) { const [t, c] = k.split(':'); evs.push([+t, async () => { await ev(`crw.push(3,${c},0,0)`); await sleep(80); await ev(`crw.push(4,${c},0,0)`); }]); }
for (const k of (A.taps || '').split(',').filter(Boolean)) { const [t, x, y] = k.split(':'); evs.push([+t, async () => { const o = { x: +x, y: +y, button: 'left', clickCount: 1 }; await send('Input.dispatchMouseEvent', { type: 'mousePressed', ...o }); await sleep(80); await send('Input.dispatchMouseEvent', { type: 'mouseReleased', ...o }); line(`tap ${x},${y}`); }]); }
for (const k of (A.fbo || '').split(',').filter(Boolean)) { const [t, f] = k.split(':'); evs.push([+t, async () => { const b = await ev(`crw.png(${f})`); fs.writeFileSync(`${out}/fbo-${t}-${f}.png`, Buffer.from(b, 'base64')); line(`fbo ${f} saved ${b.length}`); }]); }
for (const k of (A.resize || '').split(',').filter(Boolean)) { const [t, w, h] = k.split(':').map(Number); evs.push([t, async () => { await send('Emulation.setDeviceMetricsOverride', { width: w, height: h, deviceScaleFactor: 1, mobile: false }); line(`resize ${w}x${h}`); }]); }
if (A.save) { const i = A.save.indexOf(':'), j = A.save.lastIndexOf(':'); evs.push([+A.save.slice(0, i), async () => { const v = await ev(A.save.slice(i + 1, j)); fs.writeFileSync(A.save.slice(j + 1), v); line(`saved ${v.length} bytes`); }]); }
if (A.eval) for (const k of A.eval.split(';;')) { const i = k.indexOf(':'); evs.push([+k.slice(0, i), async () => line('eval ' + JSON.stringify(await ev(k.slice(i + 1))))]); }
for (let t = 5; t < secs; t += 5) evs.push([t, async () => line('-- ' + await ev(`(async()=>{const s=crw.stats?await crw.stats():{};return JSON.stringify({fps:+(crw.fps||0).toFixed(1),frames:crw.frames,threads:crw.threads&&crw.threads(),idle:crw.idle&&crw.idle(),crashes:crw.crashes.length,ft:crw.times&&crw.times(),...s})})()`))]);
if (A.profile_slow) { // --profile_slow ms : once the average main-thread frame cost stays above ms (after 60 s), take a profile and stop
    const lim = +A.profile_slow; let hits = 0, busy = false;
    setInterval(async () => {
        if (busy || Date.now() - T0 < 60000) return; const v = +(await ev(`(crw.log.filter(l => l.includes('perf:')).at(-1) || '').replace(/.*p50 ([0-9.]+).*/s, '$1')`).catch(() => 0));
        hits = v > lim ? hits + 1 : 0; if (hits < 3) return; busy = true; line(`slow state: p50 ${v} ms`);
        const r = await send('Page.captureScreenshot', { format: 'png' }); fs.writeFileSync(out + '/slow.png', Buffer.from(r.data, 'base64'));
        await send('Target.setAutoAttach', { autoAttach: true, waitForDebuggerOnStart: false, flatten: true }); await sleep(1000);
        const ss = [...sess.keys()].filter(k => /^guest/.test(sess.get(k))); for (const k of ss) { await send('Profiler.enable', {}, 8000, k).catch(() => {}); await send('Profiler.setSamplingInterval', { interval: 300 }, 8000, k).catch(() => {}); await send('Profiler.start', {}, 8000, k).catch(() => {}); }
        await sleep(5000); const all = []; for (const k of ss) { const q = await send('Profiler.stop', {}, 60000, k).catch(() => null); if (q) all.push([sess.get(k), q.profile]); }
        fs.writeFileSync(out + '/profile.json', JSON.stringify(all)); line(`profiled ${all.length} workers`); bye(0);
    }, 4000);
}
evs.sort((a, b) => a[0] - b[0]); const N0 = Date.now();
for (const [t, f] of evs) { const d = t * 1000 - (Date.now() - N0); if (d > 0) await sleep(d); await f().catch(e => line('driver: ' + e.message)); }
const d = secs * 1000 - (Date.now() - N0); if (d > 0) await sleep(d); await send('Browser.close', {}, 3000).catch(() => {}); await sleep(1500); bye(0);
