// Software ETC2/EAC decoder for GPUs without WEBGL_compressed_texture_etc (most x86 desktops).
const MOD = [[2, 8], [5, 17], [9, 29], [13, 42], [18, 60], [24, 80], [33, 106], [47, 183]], DIST = [3, 6, 11, 16, 23, 32, 41, 64];
const EAC = [[-3, -6, -9, -15, 2, 5, 8, 14], [-3, -7, -10, -13, 2, 6, 9, 12], [-2, -5, -8, -13, 1, 4, 7, 12], [-2, -4, -6, -13, 1, 3, 5, 12], [-3, -6, -8, -12, 2, 5, 7, 11], [-3, -7, -9, -11, 2, 6, 8, 10], [-4, -7, -8, -11, 3, 6, 7, 10], [-3, -5, -8, -11, 2, 4, 7, 10], [-2, -6, -8, -10, 1, 5, 7, 9], [-2, -5, -8, -10, 1, 4, 7, 9], [-2, -4, -8, -10, 1, 3, 7, 9], [-2, -5, -7, -10, 1, 4, 6, 9], [-3, -4, -7, -10, 2, 3, 6, 9], [-1, -2, -3, -10, 0, 1, 2, 9], [-4, -6, -8, -9, 3, 5, 7, 8], [-3, -5, -7, -9, 2, 4, 6, 8]];
const c8 = v => v < 0 ? 0 : v > 255 ? 255 : v, x4 = v => v * 17, x5 = v => v << 3 | v >> 2, x6 = v => v << 2 | v >> 4, x7 = v => v << 1 | v >> 6;
function color(s, o, out, punch) { // 8 bytes at s[o] -> 16 RGBA texels
    const hi = (s[o] << 24 | s[o + 1] << 16 | s[o + 2] << 8 | s[o + 3]) >>> 0, lo = (s[o + 4] << 24 | s[o + 5] << 16 | s[o + 6] << 8 | s[o + 7]) >>> 0;
    const b = (h, l) => hi >>> (l - 32) & ((1 << (h - l + 1)) - 1), diff = b(33, 33), opaque = !punch || diff; let r1, g1, b1, r2, g2, b2;
    const sel = i => (lo >>> (16 + i) & 1) << 1 | lo >>> i & 1, set = (i, r, g, bl, a = 255) => { const p = ((i & 3) * 4 + (i >> 2)) * 4; out[p] = c8(r); out[p + 1] = c8(g); out[p + 2] = c8(bl); out[p + 3] = a; };
    if (!punch && !diff) { r1 = x4(b(63, 60)); r2 = x4(b(59, 56)); g1 = x4(b(55, 52)); g2 = x4(b(51, 48)); b1 = x4(b(47, 44)); b2 = x4(b(43, 40)); }
    else {
        const s3 = v => v > 3 ? v - 8 : v, R = b(63, 59), G = b(55, 51), B = b(47, 43), dr = R + s3(b(58, 56)), dg = G + s3(b(50, 48)), db = B + s3(b(42, 40));
        if (dr < 0 || dr > 31 || dg < 0 || dg > 31) { // T / H
            const T = dr < 0 || dr > 31; let c1, c2, d;
            if (T) { c1 = [x4(b(60, 59) << 2 | b(57, 56)), x4(b(55, 52)), x4(b(51, 48))]; c2 = [x4(b(47, 44)), x4(b(43, 40)), x4(b(39, 36))]; d = DIST[b(35, 34) << 1 | b(32, 32)]; }
            else { c1 = [b(62, 59), b(58, 56) << 1 | b(52, 52), b(51, 51) << 3 | b(49, 47)]; c2 = [b(46, 43), b(42, 39), b(38, 35)]; d = b(34, 34) << 2 | b(32, 32) << 1; if ((c1[0] << 8 | c1[1] << 4 | c1[2]) >= (c2[0] << 8 | c2[1] << 4 | c2[2])) d |= 1; d = DIST[d]; c1 = c1.map(x4); c2 = c2.map(x4); }
            const a = (c, k) => c.map(v => v + k), P = T ? [c1, a(c2, d), c2, a(c2, -d)] : [a(c1, d), a(c1, -d), a(c2, d), a(c2, -d)];
            for (let i = 0; i < 16; i++) { const k = sel(i); if (!opaque && k === 2) set(i, 0, 0, 0, 0); else set(i, ...P[k]); } return;
        }
        if (db < 0 || db > 31) { // planar
            const RO = x6(b(62, 57)), GO = x7(b(56, 56) << 6 | b(54, 49)), BO = x6(b(48, 48) << 5 | b(44, 43) << 3 | b(41, 39)), RH = x6(b(38, 34) << 1 | b(32, 32)), GH = x7(lo >>> 25), BH = x6(lo >>> 19 & 63), RV = x6(lo >>> 13 & 63), GV = x7(lo >>> 6 & 127), BV = x6(lo & 63);
            for (let i = 0; i < 16; i++) { const x = i >> 2, y = i & 3; set(i, (x * (RH - RO) + y * (RV - RO) + 4 * RO + 2) >> 2, (x * (GH - GO) + y * (GV - GO) + 4 * GO + 2) >> 2, (x * (BH - BO) + y * (BV - BO) + 4 * BO + 2) >> 2); } return;
        }
        r1 = x5(R); g1 = x5(G); b1 = x5(B); r2 = x5(dr); g2 = x5(dg); b2 = x5(db);
    }
    const t1 = MOD[b(39, 37)], t2 = MOD[b(36, 34)], flip = b(32, 32);
    for (let i = 0; i < 16; i++) { const two = flip ? (i & 3) > 1 : i > 7, t = two ? t2 : t1, k = sel(i); if (!opaque && k === 2) { set(i, 0, 0, 0, 0); continue; } const m = !opaque && !(k & 1) ? 0 : (k & 2 ? -1 : 1) * t[k & 1]; two ? set(i, r2 + m, g2 + m, b2 + m) : set(i, r1 + m, g1 + m, b1 + m); }
}
function alpha(s, o, out) { const base = s[o], mul = s[o + 1] >> 4, t = EAC[s[o + 1] & 15]; for (let i = 0; i < 16; i++) { const bit = i * 3, by = o + 2 + (bit >> 3), v = (s[by] << 8 | (by + 1 < o + 8 ? s[by + 1] : 0)) >> (13 - (bit & 7)) & 7; out[((i & 3) * 4 + (i >> 2)) * 4 + 3] = c8(base + t[v] * mul); } }
export const isEtc = f => f === 0x8D64 || f >= 0x9274 && f <= 0x9279;
export const isSrgb = f => f === 0x9275 || f === 0x9277 || f === 0x9279;
export function decodeEtc(fmt, w, h, src) { // -> RGBA8
    const out = new Uint8Array(w * h * 4), px = new Uint8Array(64), eac = fmt >= 0x9278, punch = fmt === 0x9276 || fmt === 0x9277, step = eac ? 16 : 8; let o = 0;
    for (let y = 0; y < h; y += 4) for (let x = 0; x < w; x += 4, o += step) { color(src, eac ? o + 8 : o, px, punch); if (eac) alpha(src, o, px); for (let j = 0; j < 4 && y + j < h; j++) for (let i = 0; i < 4 && x + i < w; i++) { const d = ((y + j) * w + x + i) * 4, p = (j * 4 + i) * 4; out[d] = px[p]; out[d + 1] = px[p + 1]; out[d + 2] = px[p + 2]; out[d + 3] = px[p + 3]; } }
    return out;
}
