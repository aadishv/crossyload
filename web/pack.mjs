#!/usr/bin/env node
// Assemble work/www-data: slimmed APK, module, memory image, each with a brotli version. usage: pack.mjs [quality, 0 = no brotli]
import fs from 'fs'; import zlib from 'zlib'; import path from 'path'; import { fileURLToPath } from 'url'; import { pipeline } from 'stream/promises'; import { execFileSync } from 'child_process';
const root = path.join(path.dirname(fileURLToPath(import.meta.url)), '..'), out = path.join(root, 'work/www-data'), q = +(process.argv[2] ?? 9);
fs.mkdirSync(out, { recursive: true });
for (const f of ['game.wasm', 'image.bin', 'meta.json', 'warm.bin']) { const s = path.join(root, 'work/out', f), d = path.join(out, f); fs.rmSync(d, { force: true }); fs.symlinkSync(s, d); }
const shared = process.env.CROSSYLOAD_SHARED; // see web/env.sh
if (shared) for (const f of ['base.apk', 'shaders.json']) { const s = path.join(shared, f === 'base.apk' ? 'slim.apk' : f), d = path.join(out, f); if (!fs.existsSync(d) && fs.existsSync(s)) fs.symlinkSync(s, d); }
if (!fs.existsSync(path.join(out, 'base.apk'))) execFileSync('python3', [path.join(root, 'web/slim-apk.py'), path.join(root, 'crossyroad/base.apk'), path.join(out, 'base.apk')], { stdio: 'inherit' });
if (fs.existsSync(path.join(root, 'game/firebase.conf'))) fs.copyFileSync(path.join(root, 'game/firebase.conf'), path.join(out, 'firebase.conf'));
if (q) await Promise.all(['game.wasm', 'image.bin', 'base.apk'].map(async f => {
    const t = Date.now(), d = path.join(out, f), size = fs.statSync(d).size;
    await pipeline(fs.createReadStream(d), zlib.createBrotliCompress({ params: { [zlib.constants.BROTLI_PARAM_QUALITY]: q, [zlib.constants.BROTLI_PARAM_LGWIN]: 24, [zlib.constants.BROTLI_PARAM_SIZE_HINT]: size } }), fs.createWriteStream(d + '.br.tmp'));
    fs.renameSync(d + '.br.tmp', d + '.br'); console.log(`${f}: ${(size / 1e6).toFixed(1)} MB -> ${(fs.statSync(d + '.br').size / 1e6).toFixed(1)} MB (${((Date.now() - t) / 1000).toFixed(0)} s)`);
}));
