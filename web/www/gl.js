// GL worker: owns the WebGL2 context and executes the command ring produced by runtime/gl_web.cpp.
import { SIMPLE } from './gl_gen.js';
import { decodeEtc, isEtc, isSrgb } from './etc.js';
let softEtc = false; // no ETC2 on this GPU: such textures are stored as RGBA8
const storeFmt = f => softEtc && isEtc(f) ? (isSrgb(f) ? 0x8C43 : 0x8058) : f;
let gl, canvas, I32, U32, F32, U8, U16, mem, H, RING, MASK, debug = false;
const O = { buf: [null], tex: [null], fbo: [null], rbo: [null], vao: [null], smp: [null], qry: [null], shd: [null], prog: [null], loc: [null] };
const KINDS = ['buf', 'tex', 'fbo', 'rbo', 'vao', 'smp', 'qry', 'shd', 'prog'];
const CREATE = ['createBuffer', 'createTexture', 'createFramebuffer', 'createRenderbuffer', 'createVertexArray', 'createSampler', 'createQuery', 'createShader', 'createProgram'];
const DELETE = ['deleteBuffer', 'deleteTexture', 'deleteFramebuffer', 'deleteRenderbuffer', 'deleteVertexArray', 'deleteSampler', 'deleteQuery', 'deleteShader', 'deleteProgram'];
const post = (t, m) => self.postMessage({ t, m });
const dec = new TextDecoder();
const str = (p, n) => dec.decode(U8.slice(p, p + n));
export const stats = { cmds: 0, draws: 0, frames: 0, ms: 0, syncs: 0, warmHits: 0, warmMiss: 0 };

function arr(type, p, bytes) { // typed view over shared memory for an upload of `type`
    switch (type) {
        case 0x1401: return U8.subarray(p, p + bytes);
        case 0x1400: return new Int8Array(mem.buffer, p, bytes);
        case 0x1406: if (p & 3) break; return F32.subarray(p >>> 2, (p + bytes) / 4);
        case 0x140B: case 0x1403: case 0x8363: case 0x8033: case 0x8034: if (p & 1) break; return U16.subarray(p >>> 1, (p + bytes) / 2);
        case 0x1402: if (p & 1) break; return new Int16Array(mem.buffer, p, bytes >> 1);
        case 0x1404: if (p & 3) break; return I32.subarray(p >>> 2, (p + bytes) / 4);
        default: if (p & 3) break; return U32.subarray(p >>> 2, (p + bytes) / 4);
    }
    const c = U8.slice(p, p + bytes).buffer;
    return type === 0x1406 ? new Float32Array(c) : type === 0x1404 ? new Int32Array(c) : type === 0x1402 ? new Int16Array(c) : [0x140B, 0x1403, 0x8363, 0x8033, 0x8034].includes(type) ? new Uint16Array(c) : new Uint32Array(c);
}

const EXTMAP = {
    WEBGL_compressed_texture_astc: ['GL_KHR_texture_compression_astc_ldr'], EXT_color_buffer_float: ['GL_EXT_color_buffer_float'], EXT_color_buffer_half_float: ['GL_EXT_color_buffer_half_float'],
    OES_texture_float_linear: ['GL_OES_texture_float_linear'], EXT_texture_filter_anisotropic: ['GL_EXT_texture_filter_anisotropic'], WEBGL_compressed_texture_s3tc: ['GL_EXT_texture_compression_s3tc'],
    WEBGL_compressed_texture_s3tc_srgb: ['GL_EXT_texture_compression_s3tc_srgb'], EXT_texture_compression_bptc: ['GL_EXT_texture_compression_bptc'], EXT_texture_compression_rgtc: ['GL_EXT_texture_compression_rgtc'],
    WEBGL_compressed_texture_etc: [], EXT_float_blend: ['GL_EXT_float_blend'], EXT_clip_control: [], OES_draw_buffers_indexed: [], KHR_parallel_shader_compile: [],
};
const have = {};
// --- reply writer
let w;
const putS = s => { const b = new TextEncoder().encode(s); I32[w++] = b.length; U8.set(b, w << 2); w += (b.length + 3) >> 2; };

function reflect(id) {
    const p = O.prog[id]; w = U32[H + 7] >> 2;
    const ok = gl.getProgramParameter(p, gl.LINK_STATUS);
    I32[w++] = ok ? 1 : 0;
    let log = ok ? '' : gl.getProgramInfoLog(p) || 'link failed';
    if (!ok) { for (const s of gl.getAttachedShaders(p) || []) if (!gl.getShaderParameter(s, gl.COMPILE_STATUS)) log += '\n' + gl.getShaderInfoLog(s); post('log', '[gl] ' + log); log = log.slice(0, 4000); }
    putS(log);
    if (!ok) { I32[w++] = 0; I32[w++] = 0; I32[w++] = 0; return; }
    let n = gl.getProgramParameter(p, gl.ACTIVE_ATTRIBUTES), at = w++, c = 0;
    for (let i = 0; i < n; i++) { const a = gl.getActiveAttrib(p, i); if (!a) continue; putS(a.name); I32[w++] = a.type; I32[w++] = a.size; I32[w++] = gl.getAttribLocation(p, a.name); c++; }
    I32[at] = c;
    n = gl.getProgramParameter(p, gl.ACTIVE_UNIFORMS); I32[w++] = n;
    const ix = [...Array(n).keys()]; const q = e => n ? gl.getActiveUniforms(p, ix, e) : [];
    const blk = q(gl.UNIFORM_BLOCK_INDEX), off = q(gl.UNIFORM_OFFSET), as = q(gl.UNIFORM_ARRAY_STRIDE), ms = q(gl.UNIFORM_MATRIX_STRIDE), rm = q(gl.UNIFORM_IS_ROW_MAJOR);
    for (let i = 0; i < n; i++) {
        const u = gl.getActiveUniform(p, i); let loc = -1;
        if (blk[i] < 0) { loc = O.loc.length; const base = u.name.endsWith('[0]') ? u.name.slice(0, -3) : null; for (let k = 0; k < u.size; k++) O.loc.push(gl.getUniformLocation(p, base !== null ? `${base}[${k}]` : u.name)); }
        putS(u.name); I32[w++] = u.type; I32[w++] = u.size; I32[w++] = loc; I32[w++] = blk[i]; I32[w++] = off[i]; I32[w++] = as[i]; I32[w++] = ms[i]; I32[w++] = rm[i] ? 1 : 0;
    }
    n = gl.getProgramParameter(p, gl.ACTIVE_UNIFORM_BLOCKS); I32[w++] = n;
    for (let i = 0; i < n; i++) {
        const g = e => gl.getActiveUniformBlockParameter(p, i, e);
        putS(gl.getActiveUniformBlockName(p, i)); I32[w++] = g(gl.UNIFORM_BLOCK_DATA_SIZE); I32[w++] = g(gl.UNIFORM_BLOCK_BINDING); I32[w++] = g(gl.UNIFORM_BLOCK_REFERENCED_BY_VERTEX_SHADER) ? 1 : 0; I32[w++] = g(gl.UNIFORM_BLOCK_REFERENCED_BY_FRAGMENT_SHADER) ? 1 : 0;
        const x = g(gl.UNIFORM_BLOCK_ACTIVE_UNIFORM_INDICES); I32[w++] = x.length; for (const v of x) I32[w++] = v;
    }
}
function sync(p) {
    const what = I32[p + 1], seq = I32[p + 2], a = p + 3, R = H + 8, rep = U32[H + 7] >> 2; stats.syncs++;
    switch (what) {
        case 1: { // caps
            const e = gl.getExtension('WEBGL_debug_renderer_info'); w = rep;
            putS([e ? gl.getParameter(e.UNMASKED_RENDERER_WEBGL) : 'WebGL', ...Object.keys(EXTMAP).filter(x => have[x]).flatMap(x => EXTMAP[x])].join('\n')); break;
        }
        case 2: { let v = null; try { v = gl.getParameter(I32[a]); } catch { } gl.getError(); v = v == null ? [] : typeof v === 'object' && 'length' in v ? [...v] : [+v]; if (v.some(Number.isNaN)) v = [0]; I32[rep] = v.length; v.forEach((x, i) => I32[rep + 1 + i] = Math.min(x, 0x7fffffff)); break; }
        case 3: reflect(I32[a]); break;
        case 4: I32[R] = gl.checkFramebufferStatus(I32[a]); break;
        case 5: { const [x, y, ww, h, f, t, ptr] = I32.subarray(a, a + 7); if (f & 0x40000000) { gl.readPixels(x, y, ww, h, f & 0x3fffffff, t, ptr); break; } const bytes = ww * h * (t === 0x1406 ? 16 : t === 0x140B ? 8 : 4); const v = arr(t, ptr >>> 0, bytes); gl.readPixels(x, y, ww, h, f, t, v, 0); break; }
        case 6: { let v = null; try { v = gl.getInternalformatParameter(I32[a], I32[a + 1], gl.SAMPLES); } catch { } gl.getError(); v = v ? [...v] : []; I32[rep] = v.length; v.forEach((x, i) => I32[rep + 1 + i] = x); break; }
        case 7: { const n = I32[a + 2], tmp = new Uint8Array(n), lb = logical(I32[a]); if (lb && !lb.type) { if (lb.pend) tmp.set(lb.pend.data.subarray(I32[a + 1], I32[a + 1] + n)); } else gl.getBufferSubData(up(I32[a]), I32[a + 1], tmp); U8.set(tmp, U32[a + 3]); break; }
        case 8: break;
        case 9: I32[R] = gl.getError(); break;
    }
    Atomics.store(I32, H + 3, seq); Atomics.notify(I32, H + 3);
}
let swz = 0;
// WebGL fixes a buffer's type (index vs. other) at its very first bind, but Unity fills index buffers
// through ARRAY/COPY_WRITE. Buffers are therefore wrappers {gl, type, pend}: until the first use that
// reveals the type (1 index, 2 other), contents stay in `pend`. Later uploads use COPY_WRITE, which
// accepts both types; ARRAY_BUFFER is only physically bound when a vertex attribute needs it.
const AB = 0x8892, EB = 0x8893, CW = 0x8F37;
let lAB = null, lCW = null, pAB = null, pCW = null; // logical / physical bindings
function bindTyped(target, b) { // physically bind b, creating its storage on first use
    gl.bindBuffer(target, b ? b.gl : null);
    if (b && !b.type) { b.type = target === EB ? 1 : 2; if (b.pend) { gl.bufferData(target, b.pend.data, b.pend.usage); b.pend = null; } }
}
const logical = t => t === AB ? lAB : t === CW ? lCW : undefined;
const up = t => { const b = logical(t); if (b === undefined) return t; if (pCW !== b) { bindTyped(CW, b); pCW = b; } return CW; };
// WebGL has no texture swizzle. Unity uses it for Alpha8 textures (R8 storage, rgb = 0, a = red), which
// is exactly what the legacy ALPHA format does, so such textures are re-created with it.
// Programs are built when linked, from recorded sources. Sources seen in earlier sessions are compiled and
// linked in the background at startup (`warm`), so a link during play usually just picks up a finished program.
const warm = new Map(); let warmQueue = [];
const keyOf = (v, f, a) => v + '\0' + f + '\0' + a;
function build(v, f, attribs) {
    const p = gl.createProgram();
    for (const [t, src] of [[gl.VERTEX_SHADER, v], [gl.FRAGMENT_SHADER, f]]) { const s = gl.createShader(t); gl.shaderSource(s, src); gl.compileShader(s); gl.attachShader(p, s); gl.deleteShader(s); }
    for (const [i, n] of attribs) gl.bindAttribLocation(p, i, n);
    gl.linkProgram(p); return p;
}
function link(id) {
    const r = pinfo[id]; let v = '', f = ''; for (const s of r.shaders) if (s.type === gl.VERTEX_SHADER) v = s.src; else f = s.src;
    const k = keyOf(v, f, JSON.stringify(r.attribs)), w = warm.get(k);
    if (O.prog[id]) gl.deleteProgram(O.prog[id]);
    if (w && w.length) { O.prog[id] = w.pop(); stats.warmHits++; if (!w.length) warmQueue.push({ v, f, a: r.attribs, spare: true }); return; }
    O.prog[id] = build(v, f, r.attribs); stats.warmMiss++;
    if (!w) { warm.set(k, []); post('shader', { v, f, a: r.attribs }); } warmQueue.push({ v, f, a: r.attribs, spare: true });
}
function warmStep(n) { // a few per idle slot: compilation itself runs in the GPU process
    while (n-- > 0 && warmQueue.length) { const { v, f, a, spare } = warmQueue.shift(), k = keyOf(v, f, JSON.stringify(a)); const l = warm.get(k) || []; l.push(build(v, f, a)); warm.set(k, l); if (!warmQueue.length && !spare) { gl.flush(); post('log', `[gl] ${warm.size} programs prelinked`); } }
}
const pinfo = [];
let unit = 0; const bound = new Map(), tinfo = []; // (unit, target) -> texture id ; id -> { w, h, levels, params, alpha, used }
const tcur = t => bound.get(unit * 65536 + (t >= 0x8515 && t <= 0x851A ? 0x8513 : t)) || 0;
function toAlpha(t, id) {
    const i = tinfo[id]; if (i.alpha) return; i.alpha = true;
    if (!i.w) return; // storage not allocated yet
    if (i.used) post('log', `[gl] texture ${id} switched to alpha after an upload`);
    gl.deleteTexture(O.tex[id]); O.tex[id] = gl.createTexture(); gl.bindTexture(t, O.tex[id]); allocAlpha(t, i);
    for (const [k, v] of i.params) gl.texParameteri(t, k, v);
}
function allocAlpha(t, i) {
    const m = (v, l) => Math.max(1, v >> l);
    for (let l = 0; l < i.levels; l++) if (i.d) gl.texImage3D(t, l, gl.ALPHA, m(i.w, l), m(i.h, l), t === gl.TEXTURE_3D ? m(i.d, l) : i.d, 0, gl.ALPHA, gl.UNSIGNED_BYTE, null); else gl.texImage2D(t, l, gl.ALPHA, m(i.w, l), m(i.h, l), 0, gl.ALPHA, gl.UNSIGNED_BYTE, null);
    gl.texParameteri(t, 0x813D, i.levels - 1);
}
const vtx = () => { if (pAB !== lAB) { bindTyped(AB, lAB); pAB = lAB; } };
function exec(op, p, n) {
    switch (op) {
        case 0: return;
        case 1: { const k = I32[p + 1]; if (k === 8) { pinfo[I32[p + 2]] = { shaders: [], attribs: [] }; O.prog[I32[p + 2]] = null; return; } O[KINDS[k]][I32[p + 2]] = k === 7 ? { type: I32[p + 3], src: '' } : k === 0 ? { gl: gl.createBuffer(), type: 0, pend: null } : gl[CREATE[k]](); if (k === 1) tinfo[I32[p + 2]] = { w: 0, h: 0, levels: 1, params: new Map(), alpha: false, used: false }; return; }
        case 2: { const k = I32[p + 1], t = O[KINDS[k]], i = I32[p + 2]; if (k === 7) { t[i] = null; return; } if (t[i]) { if (k === 0) { const b = t[i]; if (lAB === b) lAB = null; if (lCW === b) lCW = null; if (pAB === b) pAB = null; if (pCW === b) pCW = null; gl.deleteBuffer(b.gl); } else gl[DELETE[k]](t[i]); t[i] = null; } return; }
        case 3: { const sz = I32[p + 3], d = U32[p + 4]; let u = I32[p + 2]; if (!u) u = gl.DYNAMIC_DRAW; const lb = logical(I32[p + 1]); if (lb && !lb.type) { lb.pend = { usage: u, data: d ? U8.slice(d, d + sz) : new Uint8Array(sz) }; return; } const t = up(I32[p + 1]); if (d) gl.bufferData(t, U8.subarray(d, d + sz), u); else gl.bufferData(t, sz, u); return; }
        case 4: { const d = U32[p + 4], lb = logical(I32[p + 1]); if (lb && !lb.type) { if (lb.pend) lb.pend.data.set(U8.subarray(d, d + I32[p + 3]), I32[p + 2]); return; } gl.bufferSubData(up(I32[p + 1]), I32[p + 2], U8.subarray(d, d + I32[p + 3])); return; }
        case 5: {
            const k = I32[p + 1], l = O.loc[I32[p + 2]], s = p + 3, c = n - 2; if (!l) return;
            switch (k) {
                case 1: gl.uniform1fv(l, F32, s, c); return; case 2: gl.uniform2fv(l, F32, s, c); return; case 3: gl.uniform3fv(l, F32, s, c); return; case 4: gl.uniform4fv(l, F32, s, c); return;
                case 5: gl.uniform1iv(l, I32, s, c); return; case 6: gl.uniform2iv(l, I32, s, c); return; case 7: gl.uniform3iv(l, I32, s, c); return; case 8: gl.uniform4iv(l, I32, s, c); return;
                case 9: gl.uniform1uiv(l, U32, s, c); return; case 10: gl.uniform2uiv(l, U32, s, c); return; case 11: gl.uniform3uiv(l, U32, s, c); return; case 12: gl.uniform4uiv(l, U32, s, c); return;
                case 13: gl.uniformMatrix3fv(l, false, F32, s, c); return; case 14: gl.uniformMatrix4fv(l, false, F32, s, c); return;
            } return;
        }
        case 6: { const s = O.shd[I32[p + 1]]; if (s) s.src = str(U32[p + 3], I32[p + 2]); return; }
        case 7: {
            let [sub, dim, t, lvl, ifmt, x, y, z, ww, h, d, fmt, type, pbo, off] = I32.subarray(p + 1, p + 16); const ti = tinfo[tcur(t)]; if (ti) { ti.used = true; if (ti.alpha && fmt === 0x1903) { fmt = 0x1906; ifmt = 0x1906; } if (!sub && !ti.w && lvl === 0) { ti.w = ww; ti.h = h; } }
            const bytes = I32[p + 16], ptr = U32[p + 17];
            const src = pbo ? off : ptr ? arr(type, ptr, bytes) : null;
            if (dim === 2) { if (sub) gl.texSubImage2D(t, lvl, x, y, ww, h, fmt, type, src); else gl.texImage2D(t, lvl, ifmt, ww, h, 0, fmt, type, src); }
            else if (sub) gl.texSubImage3D(t, lvl, x, y, z, ww, h, d, fmt, type, src); else gl.texImage3D(t, lvl, ifmt, ww, h, d, 0, fmt, type, src);
            return;
        }
        case 8: {
            const [sub, dim, t, lvl, fmt, x, y, z, ww, h, d, pbo, off] = I32.subarray(p + 1, p + 14), bytes = I32[p + 14], ptr = U32[p + 15];
            if (softEtc && isEtc(fmt)) {
                const px = decodeEtc(fmt, ww, h, U8.subarray(ptr, ptr + bytes)); // one layer per upload
                if (dim === 2) { if (sub) gl.texSubImage2D(t, lvl, x, y, ww, h, gl.RGBA, gl.UNSIGNED_BYTE, px); else gl.texImage2D(t, lvl, storeFmt(fmt), ww, h, 0, gl.RGBA, gl.UNSIGNED_BYTE, px); }
                else { const n = bytes / d, all = new Uint8Array(ww * h * 4 * d); for (let i = 0; i < d; i++) all.set(decodeEtc(fmt, ww, h, U8.subarray(ptr + i * n, ptr + (i + 1) * n)), i * ww * h * 4); if (sub) gl.texSubImage3D(t, lvl, x, y, z, ww, h, d, gl.RGBA, gl.UNSIGNED_BYTE, all); else gl.texImage3D(t, lvl, storeFmt(fmt), ww, h, d, 0, gl.RGBA, gl.UNSIGNED_BYTE, all); }
                return;
            }
            const a = pbo ? [bytes, off] : [U8.subarray(ptr, ptr + bytes)];
            if (dim === 2) { if (sub) gl.compressedTexSubImage2D(t, lvl, x, y, ww, h, fmt, ...a); else gl.compressedTexImage2D(t, lvl, fmt, ww, h, 0, ...a); }
            else if (sub) gl.compressedTexSubImage3D(t, lvl, x, y, z, ww, h, d, fmt, ...a); else gl.compressedTexImage3D(t, lvl, fmt, ww, h, d, 0, ...a);
            return;
        }
        case 9: gl.invalidateFramebuffer(I32[p + 1], [...I32.subarray(p + 3, p + 3 + I32[p + 2])]); return;
        case 10: gl.drawBuffers([...I32.subarray(p + 2, p + 2 + I32[p + 1])]); return;
        case 11: { const k = I32[p + 1], b = I32[p + 2], i = I32[p + 3]; if (k === 0) gl.clearBufferfv(b, i, F32.slice(p + 4, p + 8)); else if (k === 1) gl.clearBufferiv(b, i, I32.slice(p + 4, p + 8)); else gl.clearBufferuiv(b, i, U32.slice(p + 4, p + 8)); return; }
        case 13: sync(p); return;
        case 14: pinfo[I32[p + 1]].attribs.push([I32[p + 2], str(U32[p + 4], I32[p + 3])]); return;
        case 35: case 41: case 73: return; // compileShader, detachShader, validateProgram
        case 17: { const s = O.shd[I32[p + 2]]; if (s) pinfo[I32[p + 1]].shaders.push(s); return; } // attachShader
        case 55: link(I32[p + 1]); return;
        case 18: { const t = I32[p + 1], b = O.buf[I32[p + 2]] || null; if (t === AB) lAB = b; else if (t === CW) lCW = b; else bindTyped(t, b); return; }
        case 19: { const b = O.buf[I32[p + 3]] || null; if (b && !b.type) bindTyped(I32[p + 1], b); gl.bindBufferBase(I32[p + 1], I32[p + 2], b ? b.gl : null); return; }
        case 20: { const b = O.buf[I32[p + 3]] || null; if (b && !b.type) bindTyped(I32[p + 1], b); gl.bindBufferRange(I32[p + 1], I32[p + 2], b ? b.gl : null, I32[p + 4], I32[p + 5]); return; }
        case 75: vtx(); gl.vertexAttribIPointer(I32[p + 1], I32[p + 2], I32[p + 3], I32[p + 4], I32[p + 5]); return;
        case 76: vtx(); gl.vertexAttribPointer(I32[p + 1], I32[p + 2], I32[p + 3], I32[p + 4], I32[p + 5], I32[p + 6]); return;
        case 36: { const r = I32[p + 1], t = I32[p + 2]; gl.copyBufferSubData(r === AB || r === CW ? (bindTyped(0x8F36, logical(r)), 0x8F36) : r, up(t), I32[p + 3], I32[p + 4], I32[p + 5]); return; }
        case 16: unit = I32[p + 1] - 0x84C0; gl.activeTexture(I32[p + 1]); return;
        case 24: { const t = I32[p + 1], id = I32[p + 2]; bound.set(unit * 65536 + t, id); gl.bindTexture(t, O.tex[id] || null); return; }
        case 68: { // texStorage2D
            const t = I32[p + 1], i = tinfo[tcur(t)]; if (i) { i.levels = I32[p + 2]; i.w = I32[p + 4]; i.h = I32[p + 5]; if (i.alpha && I32[p + 3] === 0x8229) { allocAlpha(t, i); return; } }
            gl.texStorage2D(t, I32[p + 2], storeFmt(I32[p + 3]), I32[p + 4], I32[p + 5]); return;
        }
        case 69: { // texStorage3D
            const t = I32[p + 1], i = tinfo[tcur(t)]; if (i) { i.levels = I32[p + 2]; i.w = I32[p + 4]; i.h = I32[p + 5]; i.d = I32[p + 6]; if (i.alpha && I32[p + 3] === 0x8229) { allocAlpha(t, i); return; } }
            gl.texStorage3D(t, I32[p + 2], storeFmt(I32[p + 3]), I32[p + 4], I32[p + 5], I32[p + 6]); return;
        }
        case 67: { // texParameteri
            const t = I32[p + 1], n = I32[p + 2], v = I32[p + 3], id = tcur(t), i = tinfo[id];
            if (n >= 0x8E42 && n <= 0x8E45) { if (n === 0x8E45 && v === 0x1903 && i) toAlpha(t, id); else if (v !== 0x1903 + n - 0x8E42 && !(v === 0 && n !== 0x8E45) && !swz++) post('log', `[gl] unsupported texture swizzle ${n.toString(16)}=${v.toString(16)}`); return; }
            if (i) i.params.set(n, v); gl.texParameteri(t, n, v); return;
        }
        default: { const f = SIMPLE[op]; if (!f) { post('log', '[gl] bad op ' + op); return; } f[1](gl, I32, F32, O, p); }
    }
}
let dump = 0, dumpLog = [];
let lastErr = 0, shot = null, resize = null;
// Runs until the ring is empty or a frame boundary was reached. Returns true at a frame boundary.
function drain() {
    let tail = Atomics.load(I32, H + 1), head = Atomics.load(I32, H), cnt = 0;
    while (tail !== head) {
        const p = RING + (tail & MASK), hd = I32[p], op = hd & 255, n = hd >>> 8;
        if (op === 12) {
            const f = I32[p + 1];
            if (dump && --dump === 0) { self.postMessage({ t: 'dump', m: dumpLog.join('\n') }); dumpLog = []; }
            if (shot) { const s = shot; shot = null; const prev = gl.getParameter(gl.READ_FRAMEBUFFER_BINDING), ww = canvas.width, h = canvas.height, px = new Uint8Array(ww * h * 4); gl.bindFramebuffer(gl.READ_FRAMEBUFFER, s.fbo ? O.fbo[s.fbo] : null); gl.readPixels(0, 0, ww, h, gl.RGBA, gl.UNSIGNED_BYTE, px); gl.bindFramebuffer(gl.READ_FRAMEBUFFER, prev); self.postMessage({ t: 'shot', err: gl.getError(), w: ww, h, px }, [px.buffer]); }
            tail = (tail + n + 1) | 0; Atomics.store(I32, H + 1, tail); Atomics.notify(I32, H + 1);
            Atomics.store(I32, H + 4, f); Atomics.notify(I32, H + 4); stats.frames++;
            return true;
        }
        if (dump) dumpLog.push(`${SIMPLE[op] ? SIMPLE[op][0] : ['nop', 'gen', 'del', 'bufferData', 'bufferSubData', 'uniform', 'shaderSource', 'texImage', 'compressedTexImage', 'invalidate', 'drawBuffers', 'clearBuffer', 'swap', 'sync'][op] || op}(${[...I32.subarray(p + 1, p + 1 + Math.min(n, 10))].map(x => x > 99999 || x < -999 ? '0x' + (x >>> 0).toString(16) : x > 255 ? '0x' + x.toString(16) : x).join(',')})`);
        try { exec(op, p, n); } catch (e) { post('log', `[gl] op ${op} ${SIMPLE[op] ? SIMPLE[op][0] : ''}: ${e.message}`); if (op === 13) { Atomics.store(I32, H + 3, I32[p + 2]); Atomics.notify(I32, H + 3); } }
        if (debug) { const e = gl.getError(); if (e && lastErr++ < 25) post('log', `[gl] error 0x${e.toString(16)} after op ${op} ${SIMPLE[op] ? SIMPLE[op][0] : ''} (${[...I32.subarray(p + 1, p + 1 + Math.min(n, 16))].map(x => '0x' + (x >>> 0).toString(16)).join(', ')})`); }
        tail = (tail + n + 1) | 0; stats.cmds++;
        if ((++cnt & 63) === 0 || op === 13) { Atomics.store(I32, H + 1, tail); Atomics.notify(I32, H + 1); head = Atomics.load(I32, H); }
        else if (tail === head) head = Atomics.load(I32, H);
    }
    Atomics.store(I32, H + 1, tail); Atomics.notify(I32, H + 1);
    return false;
}
const chan = new MessageChannel(); let wake = null; chan.port1.onmessage = () => { const r = wake; wake = null; r && r(); };
const nextTask = () => new Promise(r => { wake = r; chan.port2.postMessage(0); });
async function loop() {
    for (;;) {
        const t0 = performance.now();
        const frame = drain(); stats.ms += performance.now() - t0;
        if (resize && frame) { canvas.width = resize[0]; canvas.height = resize[1]; resize = null; }
        if (frame) { await nextTask(); continue; } // returning to the event loop presents the canvas
        if (warmQueue.length) { warmStep(2); await nextTask(); continue; }
        Atomics.store(I32, H + 2, 1);
        const h = Atomics.load(I32, H);
        if (h !== Atomics.load(I32, H + 1)) { Atomics.store(I32, H + 2, 0); continue; }
        if (Atomics.waitAsync) { const r = Atomics.waitAsync(I32, H, h, 100); if (r.async) await r.value; } else await new Promise(r => setTimeout(r, 1));
        Atomics.store(I32, H + 2, 0);
    }
}
self.onmessage = e => {
    const d = e.data;
    if (d.t === 'init') {
        ({ canvas, mem, debug } = d); H = d.hdr >> 2;
        I32 = new Int32Array(mem.buffer); U32 = new Uint32Array(mem.buffer); F32 = new Float32Array(mem.buffer); U8 = new Uint8Array(mem.buffer); U16 = new Uint16Array(mem.buffer);
        RING = U32[H + 6] >> 2; MASK = U32[H + 5] - 1;
        gl = canvas.getContext('webgl2', { alpha: false, depth: true, stencil: true, antialias: false, powerPreference: 'high-performance', preserveDrawingBuffer: false });
        if (!gl) { post('fatal', 'WebGL 2 is not available in this browser'); return; }
        canvas.addEventListener('webglcontextlost', () => post('fatal', 'The GPU context was lost. Reload the page to continue.'));
        for (const x of Object.keys(EXTMAP)) have[x] = !!gl.getExtension(x);
        softEtc = d.softEtc || !have.WEBGL_compressed_texture_etc; if (softEtc) post('log', '[gl] decoding ETC2 textures in software');
        gl.pixelStorei(gl.UNPACK_COLORSPACE_CONVERSION_WEBGL, gl.NONE);
        warmQueue = d.shaders || [];
        loop().catch(e => post('fatal', 'GL worker: ' + e.stack));
    } else if (d.t === 'shot') shot = { fbo: d.fbo };
    else if (d.t === 'resize') resize = [d.w, d.h];
    else if (d.t === 'dump') dump = d.n + 1;
    else if (d.t === 'stats') { post('stats', { ...stats }); }
};
post('up');
