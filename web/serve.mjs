#!/usr/bin/env node
// Static server for the web build with the headers SharedArrayBuffer needs. usage: serve.mjs [port] [host]
import http from 'http'; import fs from 'fs'; import path from 'path'; import { fileURLToPath } from 'url';
const root = path.dirname(fileURLToPath(import.meta.url)), port = +(process.argv[2] || 8080), host = process.argv[3] || '127.0.0.1';
// a compressed copy is only usable if it is newer than the file it was made from
const fresh = f => { try { return fs.statSync(f + '.br').mtimeMs >= fs.statSync(f).mtimeMs; } catch { return false; } };
const T = { '.html': 'text/html', '.js': 'text/javascript', '.wasm': 'application/wasm', '.json': 'application/json' };
http.createServer((q, r) => {
    let p = decodeURIComponent(new URL(q.url, 'http://x').pathname); if (p.endsWith('/')) p += 'index.html';
    const f = p.startsWith('/data/') ? path.join(root, '../work/www-data', p.slice(6)) : path.join(root, 'www', p);
    const H = { 'Cross-Origin-Opener-Policy': 'same-origin', 'Cross-Origin-Embedder-Policy': 'require-corp', 'Cross-Origin-Resource-Policy': 'same-origin' };
    if (p.includes('..')) { r.writeHead(403); return r.end(); }
    const br = /\bbr\b/.test(q.headers['accept-encoding'] || '') && fresh(f), file = br ? f + '.br' : f;
    fs.stat(file, (e, s) => {
        if (e || !s.isFile()) { r.writeHead(404, H); return r.end(); }
        const tag = `"${s.size.toString(36)}-${s.mtimeMs.toString(36)}"`;
        Object.assign(H, { 'Content-Type': T[path.extname(f)] || 'application/octet-stream', 'Cache-Control': 'no-cache', ETag: tag, 'Content-Length': s.size });
        if (br) { H['Content-Encoding'] = 'br'; H['x-size'] = fs.existsSync(f) ? fs.statSync(f).size : 0; }
        if (q.headers['if-none-match'] === tag) { r.writeHead(304, H); return r.end(); }
        r.writeHead(200, H); fs.createReadStream(file).pipe(r);
    });
}).listen(port, host, () => console.log(`http://${host === '0.0.0.0' ? 'localhost' : host}:${port}/`));
