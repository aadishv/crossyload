#!/bin/bash
# Deploy the finished build (web/build.sh): big files to S3, the page to Vercel as prebuilt output.
# usage: [BUCKET=name] [SKIP_PACK=1] deploy.sh [vercel deploy args]
set -e
cd "$(dirname "$0")/.."
export BUCKET=${BUCKET:-crossyload-aadishv}
[ -n "$SKIP_PACK" ] || node web/pack.mjs 11
node - <<'N'
const fs = require('fs'), { createHash } = require('crypto'), { execFileSync, spawnSync } = require('child_process');
const out = '.vercel/output', src = 'work/www-data', B = process.env.BUCKET, files = {};
fs.rmSync(out, { recursive: true, force: true }); fs.cpSync('web/www', out + '/static', { recursive: true }); fs.mkdirSync(out + '/static/data');
for (const f of ['game.wasm', 'image.bin', 'base.apk']) { // stored brotli-compressed under a content hash, so they can be cached forever
    const br = `${src}/${f}.br`, key = createHash('sha256').update(fs.readFileSync(br)).digest('hex').slice(0, 16) + '/' + f;
    if (spawnSync('aws', ['s3api', 'head-object', '--bucket', B, '--key', key], { stdio: 'ignore' }).status)
        execFileSync('aws', ['s3', 'cp', br, `s3://${B}/${key}`, '--no-progress', '--content-encoding', 'br', '--content-type', f.endsWith('.wasm') ? 'application/wasm' : 'application/octet-stream', '--cache-control', 'public, max-age=31536000, immutable'], { stdio: 'inherit' });
    files[f] = { url: `https://${B}.s3.amazonaws.com/${key}`, size: fs.statSync(`${src}/${f}`).size };
}
for (const f of ['firebase.conf', 'warm.bin', 'shaders.json']) if (fs.existsSync(`${src}/${f}`)) fs.copyFileSync(`${src}/${f}`, `${out}/static/data/${f}`);
fs.writeFileSync(out + '/static/data/meta.json', JSON.stringify({ ...JSON.parse(fs.readFileSync(src + '/meta.json')), files }));
fs.writeFileSync(out + '/config.json', JSON.stringify({ version: 3, routes: [{ src: '/.*', continue: true, headers: { 'Cross-Origin-Opener-Policy': 'same-origin', 'Cross-Origin-Embedder-Policy': 'require-corp', 'Cross-Origin-Resource-Policy': 'same-origin' } }, { handle: 'filesystem' }] }, null, 1));
N
pnpm dlx vercel deploy --prebuilt "$@"
