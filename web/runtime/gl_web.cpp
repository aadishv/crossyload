// EGL + GLES3 implemented as a command stream: calls are encoded into a ring in shared memory and
// executed by a dedicated worker that owns the WebGL2 context (see ../www/gl.js).
#include "crw.h"
#include "../../loader/common.h"
#include <mcpelauncher/linker.h>
#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>
#include <string.h>
#include <algorithm>
#include <map>
#include <string>
#include <vector>

static constexpr uint32_t RW = 1u << 21; // ring words (8 MB)
static constexpr uint32_t REPLY = 1u << 18;
static struct {
    volatile uint32_t head, tail, asleep, replySeq, swaps, size, ring, reply; // 0..7
    volatile uint32_t ret[8];                                                 // 8..15
    volatile uint32_t stats[16];
} H __attribute__((aligned(64)));
static uint32_t g_ringMem[RW] __attribute__((aligned(4096)));
static uint32_t g_reply[REPLY / 4];
static uint32_t g_pos, g_len, g_seq;
static bool g_stub;
uint32_t* gl_ring_info() { H.size = RW; H.ring = (uint32_t)(uintptr_t)g_ringMem; H.reply = (uint32_t)(uintptr_t)g_reply; return (uint32_t*)&H; }
void gl_native_stub() { g_stub = true; gl_ring_info(); }

static void kick() { if (H.asleep) { H.asleep = 0; if (!g_stub) h_futex_wake(&H.head, 1); } }
static void gl_space(uint32_t need) {
    if (g_stub) { H.tail = H.head; return; }
    for (;;) {
        uint32_t t = __atomic_load_n(&H.tail, __ATOMIC_ACQUIRE);
        if (H.head + need - t <= RW) return;
        kick(); crw_futex_wait(&H.tail, t, 50000000);
    }
}
static inline uint32_t* gl_cmd(uint32_t op, uint32_t n) {
    uint32_t p = H.head & (RW - 1);
    if (__builtin_expect(H.head + n + 1 - H.tail > RW - 64 || g_stub, 0)) gl_space(n + 1);
    if (__builtin_expect(p + n + 1 > RW, 0)) { // pad to the end
        uint32_t r = RW - p; gl_space(r + n + 1);
        g_ringMem[p] = (r - 1) << 8; __atomic_store_n(&H.head, H.head + r, __ATOMIC_RELEASE); p = 0;
    }
    g_ringMem[p] = op | n << 8; g_len = n + 1;
    return g_ringMem + p;
}
static inline void gl_commit() { __atomic_store_n(&H.head, H.head + g_len, __ATOMIC_SEQ_CST); if (H.asleep) kick(); }
static inline uint32_t fbits(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
namespace gli { // same names as the C API, so lookups below resolve here
#include "gl_gen.h"

enum { NOP = 0, OP_GEN = 1, OP_DEL, OP_BUFDATA, OP_BUFSUB, OP_UNIFORM, OP_SHSRC, OP_TEXIMG, OP_CTEXIMG, OP_INVAL, OP_DRAWBUFS, OP_CLEARBUF, OP_SWAP, OP_SYNC, OP_ATTRLOC, OP_CREATE, /*16.. generated*/ };
enum { S_CAPS = 1, S_GETI, S_REFLECT, S_FBSTATUS, S_READPIX, S_INTFMT, S_GETBUF, S_FINISH, S_ERROR };

static uint32_t gl_sync(uint32_t what, uint32_t a = 0, uint32_t b = 0, uint32_t c = 0, uint32_t d = 0, uint32_t e = 0, uint32_t f = 0, uint32_t g = 0) {
    if (g_stub) { H.ret[0] = what == S_FBSTATUS ? GL_FRAMEBUFFER_COMPLETE : 0; memset(g_reply, 0, 64); if (what == S_REFLECT) g_reply[0] = 1; return H.ret[0]; }
    uint32_t s = ++g_seq;
    uint32_t* p = gl_cmd(OP_SYNC, 9); p[1] = what; p[2] = s; p[3] = a; p[4] = b; p[5] = c; p[6] = d; p[7] = e; p[8] = f; p[9] = g; gl_commit(); kick();
    H.stats[0]++;
    for (;;) { uint32_t r = __atomic_load_n(&H.replySeq, __ATOMIC_ACQUIRE); if (r == s) return H.ret[0]; crw_futex_wait(&H.replySeq, r, 100000000); }
}
// payload commands: small data travels in the ring, big data is read in place while we wait
static void gl_payload(uint32_t op, const uint32_t* a, uint32_t n, const void* data, uint32_t bytes) {
    bool big = bytes > 1u << 20;
    uint32_t w = big || !data ? 0 : (bytes + 3) / 4;
    uint32_t* p = gl_cmd(op, n + 2 + w);
    for (uint32_t i = 0; i < n; i++) p[1 + i] = a[i];
    p[1 + n] = bytes; p[2 + n] = !data ? 0 : big ? (uint32_t)(uintptr_t)data : (uint32_t)(uintptr_t)(p + 3 + n);
    if (w) memcpy(p + 3 + n, data, bytes);
    gl_commit();
    if (big) gl_sync(S_FINISH);
}

// ---------------------------------------------------------------- tracked state
struct BufInfo { uint32_t size = 0; uint8_t* map = nullptr; uint32_t mapOff = 0, mapLen = 0, access = 0; };
static std::vector<BufInfo> g_bufs(1);
static uint32_t g_bound[16]; // by slot
static uint32_t g_fbDraw, g_fbRead, g_prog, g_vao, g_rbo, g_act = GL_TEXTURE0, g_vp[4], g_sc[4], g_unpackAlign = 4, g_unpackRow, g_unpackImg, g_packAlign = 4, g_packRow, g_skipR, g_skipP, g_skipI;
static std::map<uint32_t, uint32_t> g_vaoElem; static std::map<uint64_t, uint32_t> g_texBind;
static int slot(int t) { switch (t) { case GL_ARRAY_BUFFER: return 0; case GL_ELEMENT_ARRAY_BUFFER: return 1; case GL_UNIFORM_BUFFER: return 2; case GL_PIXEL_UNPACK_BUFFER: return 3; case GL_PIXEL_PACK_BUFFER: return 4; case GL_COPY_READ_BUFFER: return 5; case GL_COPY_WRITE_BUFFER: return 6; case GL_TRANSFORM_FEEDBACK_BUFFER: return 7; } return 8; }

static void glBindBuffer(int t, unsigned b) { g_bound[slot(t)] = b; if (t == GL_ELEMENT_ARRAY_BUFFER) g_vaoElem[g_vao] = b; enc_glBindBuffer(t, b); }
static void glBindBufferBase(int t, int i, unsigned b) { g_bound[slot(t)] = b; enc_glBindBufferBase(t, i, b); }
static void glBindBufferRange(int t, int i, unsigned b, long off, long sz) { g_bound[slot(t)] = b; enc_glBindBufferRange(t, i, b, off, sz); }
static void glBindVertexArray(unsigned v) { g_vao = v; g_bound[1] = g_vaoElem[v]; enc_glBindVertexArray(v); }
static void glBindFramebuffer(int t, unsigned f) { if (t != GL_READ_FRAMEBUFFER) g_fbDraw = f; if (t != GL_DRAW_FRAMEBUFFER) g_fbRead = f; enc_glBindFramebuffer(t, f); }
static void glUseProgram(unsigned p) { g_prog = p; enc_glUseProgram(p); }
static void glActiveTexture(int t) { g_act = t; enc_glActiveTexture(t); }
static void glBindTexture(int t, unsigned x) { g_texBind[(uint64_t)g_act << 32 | (uint32_t)t] = x; enc_glBindTexture(t, x); }
static void glBindSampler(int u, unsigned s) { enc_glBindSampler(u, s); }
static void glBindRenderbuffer(int t, unsigned r) { g_rbo = r; enc_glBindRenderbuffer(t, r); }
static void glViewport(int x, int y, int w, int h) { g_vp[0] = x; g_vp[1] = y; g_vp[2] = w; g_vp[3] = h; enc_glViewport(x, y, w, h); }
static void glScissor(int x, int y, int w, int h) { g_sc[0] = x; g_sc[1] = y; g_sc[2] = w; g_sc[3] = h; enc_glScissor(x, y, w, h); }
static void glEnable(int c) { if (c == 0x92E0 || c == 0x8242 || c == 0x8DB9) return; enc_glEnable(c); } // debug output, framebuffer_srgb
static void glDisable(int c) { if (c == 0x92E0 || c == 0x8242 || c == 0x8DB9) return; enc_glDisable(c); }
static void glPixelStorei(int n, int v) {
    switch (n) { case GL_UNPACK_ALIGNMENT: g_unpackAlign = v; break; case GL_UNPACK_ROW_LENGTH: g_unpackRow = v; break; case GL_UNPACK_IMAGE_HEIGHT: g_unpackImg = v; break; case GL_PACK_ALIGNMENT: g_packAlign = v; break; case GL_PACK_ROW_LENGTH: g_packRow = v; break;
        case GL_UNPACK_SKIP_ROWS: g_skipR = v; break; case GL_UNPACK_SKIP_PIXELS: g_skipP = v; break; case GL_UNPACK_SKIP_IMAGES: g_skipI = v; break; }
    enc_glPixelStorei(n, v);
}
static void glReadBuffer(int b) { enc_glReadBuffer(b); }
static void glDrawElements(int m, int n, int t, const void* i) { enc_glDrawElements(m, n, t, i); }
static void glDrawElementsInstanced(int m, int n, int t, const void* i, int c) { enc_glDrawElementsInstanced(m, n, t, i, c); }
static int fixfmt(int f) { return f == 0x81A5 ? 0x81A5 : f; }
static void glRenderbufferStorage(int t, int f, int w, int h) { enc_glRenderbufferStorage(t, fixfmt(f), w, h); }
static void glTexStorage2D(int t, int l, int f, int w, int h) { enc_glTexStorage2D(t, l, f, w, h); }
static void glTexStorage3D(int t, int l, int f, int w, int h, int d) { enc_glTexStorage3D(t, l, f, w, h, d); }
static void glFramebufferTexture2D(int t, int a, int tt, unsigned x, int l) { enc_glFramebufferTexture2D(t, a, tt, x, l); }
static void glFramebufferTextureLayer(int t, int a, unsigned x, int l, int z) { enc_glFramebufferTextureLayer(t, a, x, l, z); }
static void glFramebufferRenderbuffer(int t, int a, int rt, unsigned r) { enc_glFramebufferRenderbuffer(t, a, rt, r); }
static void glCopyTexImage2D(int t, int l, int f, int x, int y, int w, int h, int b) { enc_glCopyTexImage2D(t, l, f, x, y, w, h, b); }

// ---------------------------------------------------------------- objects
enum { K_BUF, K_TEX, K_FBO, K_RBO, K_VAO, K_SMP, K_QRY, K_SHD, K_PROG };
static uint32_t g_next[9];
static void gen(uint32_t k, int n, uint32_t* o) { for (int i = 0; i < n; i++) { o[i] = ++g_next[k]; uint32_t* p = gl_cmd(OP_GEN, 3); p[1] = k; p[2] = o[i]; p[3] = 0; gl_commit(); } }
static void del(uint32_t k, int n, const uint32_t* o) { for (int i = 0; i < n; i++) if (o[i]) { uint32_t* p = gl_cmd(OP_DEL, 2); p[1] = k; p[2] = o[i]; gl_commit(); } }
static void glGenBuffers(int n, uint32_t* o) { gen(K_BUF, n, o); if (g_bufs.size() <= g_next[K_BUF]) g_bufs.resize(g_next[K_BUF] + 256); }
static void glDeleteBuffers(int n, const uint32_t* o) { for (int i = 0; i < n; i++) if (o[i]) { free(g_bufs[o[i]].map); g_bufs[o[i]] = BufInfo(); for (auto& b : g_bound) if (b == o[i]) b = 0; } del(K_BUF, n, o); }
#define GENDEL(N, K) static void glGen##N(int n, uint32_t* o) { gen(K, n, o); } static void glDelete##N(int n, const uint32_t* o) { del(K, n, o); }
GENDEL(Textures, K_TEX) GENDEL(Framebuffers, K_FBO) GENDEL(Renderbuffers, K_RBO) GENDEL(VertexArrays, K_VAO) GENDEL(Samplers, K_SMP) GENDEL(Queries, K_QRY)
static unsigned glCreateShader(int t) { uint32_t id = ++g_next[K_SHD]; uint32_t* p = gl_cmd(OP_GEN, 3); p[1] = K_SHD; p[2] = id; p[3] = t; gl_commit(); return id; }
static unsigned glCreateProgram() { uint32_t id = ++g_next[K_PROG]; uint32_t* p = gl_cmd(OP_GEN, 3); p[1] = K_PROG; p[2] = id; p[3] = 0; gl_commit(); return id; }

// ---------------------------------------------------------------- buffers
static BufInfo& cur(int t) { return g_bufs[g_bound[slot(t)]]; }
static void glBufferData(int t, long sz, const void* d, int usage) { cur(t).size = sz; uint32_t a[] = {(uint32_t)t, (uint32_t)usage}; gl_payload(OP_BUFDATA, a, 2, d, sz); }
static void glBufferSubData(int t, long off, long sz, const void* d) { if (!sz) return; uint32_t a[] = {(uint32_t)t, (uint32_t)off}; gl_payload(OP_BUFSUB, a, 2, d, sz); }
static void* glMapBufferRange(int t, long off, long len, unsigned acc) {
    BufInfo& b = cur(t);
    if (b.map) return nullptr;
    b.map = (uint8_t*)malloc(len ? len : 1); b.mapOff = off; b.mapLen = len; b.access = acc;
    if ((acc & GL_MAP_READ_BIT) || ((acc & GL_MAP_WRITE_BIT) && !(acc & (GL_MAP_INVALIDATE_RANGE_BIT | GL_MAP_INVALIDATE_BUFFER_BIT | GL_MAP_FLUSH_EXPLICIT_BIT | GL_MAP_UNSYNCHRONIZED_BIT)))) gl_sync(S_GETBUF, t, off, len, (uint32_t)(uintptr_t)b.map);
    if ((acc & GL_MAP_INVALIDATE_BUFFER_BIT) && !g_stub) { uint32_t* p = gl_cmd(OP_BUFDATA, 4); p[1] = t; p[2] = 0; p[3] = b.size; p[4] = 0; gl_commit(); }
    return b.map;
}
static void glFlushMappedBufferRange(int t, long off, long len) { BufInfo& b = cur(t); if (b.map) glBufferSubData(t, b.mapOff + off, len, b.map + off); }
static unsigned char glUnmapBuffer(int t) {
    BufInfo& b = cur(t); if (!b.map) return 0;
    if ((b.access & GL_MAP_WRITE_BIT) && !(b.access & GL_MAP_FLUSH_EXPLICIT_BIT)) glBufferSubData(t, b.mapOff, b.mapLen, b.map);
    free(b.map); b.map = nullptr; return 1;
}

// ---------------------------------------------------------------- uniforms
static void uni(uint32_t kind, int loc, int words, const void* d) { if (loc < 0 || words <= 0) return; uint32_t* p = gl_cmd(OP_UNIFORM, 2 + words); p[1] = kind; p[2] = loc; memcpy(p + 3, d, words * 4); gl_commit(); }
#define UV(n) static void glUniform##n##fv(int l, int c, const float* v) { uni(n, l, c * n, v); } static void glUniform##n##iv(int l, int c, const int* v) { uni(4 + n, l, c * n, v); } static void glUniform##n##uiv(int l, int c, const unsigned* v) { uni(8 + n, l, c * n, v); }
UV(1) UV(2) UV(3) UV(4)
static void glUniformMatrix3fv(int l, int c, unsigned char, const float* v) { uni(13, l, c * 9, v); }
static void glUniformMatrix4fv(int l, int c, unsigned char, const float* v) { uni(14, l, c * 16, v); }

// ---------------------------------------------------------------- textures
static uint32_t bpp(int fmt, int type) {
    switch (type) { case GL_UNSIGNED_SHORT_5_6_5: case GL_UNSIGNED_SHORT_4_4_4_4: case GL_UNSIGNED_SHORT_5_5_5_1: return 2; case GL_UNSIGNED_INT_2_10_10_10_REV: case GL_UNSIGNED_INT_10F_11F_11F_REV: case GL_UNSIGNED_INT_5_9_9_9_REV: case GL_UNSIGNED_INT_24_8: return 4; case GL_FLOAT_32_UNSIGNED_INT_24_8_REV: return 8; }
    int c = 4; switch (fmt) { case GL_RED: case GL_RED_INTEGER: case GL_ALPHA: case GL_LUMINANCE: case GL_DEPTH_COMPONENT: c = 1; break; case GL_RG: case GL_RG_INTEGER: case GL_LUMINANCE_ALPHA: c = 2; break; case GL_RGB: case GL_RGB_INTEGER: c = 3; break; }
    int s = 1; switch (type) { case GL_SHORT: case GL_UNSIGNED_SHORT: case GL_HALF_FLOAT: case 0x8D61: s = 2; break; case GL_INT: case GL_UNSIGNED_INT: case GL_FLOAT: s = 4; break; }
    return c * s;
}
static void teximg(int sub, int dim, int t, int lvl, int ifmt, int x, int y, int z, int w, int h, int d, int fmt, int type, const void* px) {
    if (type == 0x8D61) type = GL_HALF_FLOAT;
    uint32_t b = bpp(fmt, type), rl = g_unpackRow ? g_unpackRow : w, row = (rl * b + g_unpackAlign - 1) & ~(g_unpackAlign - 1), img = row * (g_unpackImg ? g_unpackImg : h);
    uint32_t bytes = w && h && d ? img * (d - 1) + row * (h - 1) + w * b + g_skipI * img + g_skipR * row + g_skipP * b : 0;
    bool pbo = g_bound[3] != 0;
    uint32_t a[] = {(uint32_t)sub, (uint32_t)dim, (uint32_t)t, (uint32_t)lvl, (uint32_t)ifmt, (uint32_t)x, (uint32_t)y, (uint32_t)z, (uint32_t)w, (uint32_t)h, (uint32_t)d, (uint32_t)fmt, (uint32_t)type, pbo, pbo ? (uint32_t)(uintptr_t)px : 0};
    gl_payload(OP_TEXIMG, a, 15, pbo ? nullptr : px, bytes);
}
static void glTexImage2D(int t, int l, int f, int w, int h, int, int fmt, int ty, const void* p) { teximg(0, 2, t, l, f, 0, 0, 0, w, h, 1, fmt, ty, p); }
static void glTexSubImage2D(int t, int l, int x, int y, int w, int h, int fmt, int ty, const void* p) { teximg(1, 2, t, l, 0, x, y, 0, w, h, 1, fmt, ty, p); }
static void glTexImage3D(int t, int l, int f, int w, int h, int d, int, int fmt, int ty, const void* p) { teximg(0, 3, t, l, f, 0, 0, 0, w, h, d, fmt, ty, p); }
static void glTexSubImage3D(int t, int l, int x, int y, int z, int w, int h, int d, int fmt, int ty, const void* p) { teximg(1, 3, t, l, 0, x, y, z, w, h, d, fmt, ty, p); }
static void cteximg(int sub, int dim, int t, int l, int f, int x, int y, int z, int w, int h, int d, int sz, const void* p) {
    bool pbo = g_bound[3] != 0;
    uint32_t a[] = {(uint32_t)sub, (uint32_t)dim, (uint32_t)t, (uint32_t)l, (uint32_t)f, (uint32_t)x, (uint32_t)y, (uint32_t)z, (uint32_t)w, (uint32_t)h, (uint32_t)d, pbo, pbo ? (uint32_t)(uintptr_t)p : 0};
    gl_payload(OP_CTEXIMG, a, 13, pbo ? nullptr : p, sz);
}
static void glCompressedTexImage2D(int t, int l, int f, int w, int h, int, int sz, const void* p) { cteximg(0, 2, t, l, f, 0, 0, 0, w, h, 1, sz, p); }
static void glCompressedTexSubImage2D(int t, int l, int x, int y, int w, int h, int f, int sz, const void* p) { cteximg(1, 2, t, l, f, x, y, 0, w, h, 1, sz, p); }
static void glCompressedTexImage3D(int t, int l, int f, int w, int h, int d, int, int sz, const void* p) { cteximg(0, 3, t, l, f, 0, 0, 0, w, h, d, sz, p); }
static void glCompressedTexSubImage3D(int t, int l, int x, int y, int z, int w, int h, int d, int f, int sz, const void* p) { cteximg(1, 3, t, l, f, x, y, z, w, h, d, sz, p); }
static void glTexParameteriv(int t, int n, const int* v) { glTexParameteri(t, n, v[0]); }
static void glVertexAttrib4fv(int i, const float* v) { glVertexAttrib4f(i, v[0], v[1], v[2], v[3]); }
static void glInvalidateFramebuffer(int t, int n, const uint32_t* a) { uint32_t* p = gl_cmd(OP_INVAL, 2 + n); p[1] = t; p[2] = n; for (int i = 0; i < n; i++) p[3 + i] = a[i]; gl_commit(); }
static void glDrawBuffers(int n, const uint32_t* a) { uint32_t* p = gl_cmd(OP_DRAWBUFS, 1 + n); p[1] = n; for (int i = 0; i < n; i++) p[2 + i] = a[i]; gl_commit(); }
static void clearbuf(int kind, int b, int i, const void* v) { int n = b == GL_COLOR ? 4 : 1; uint32_t* p = gl_cmd(OP_CLEARBUF, 7); p[1] = kind; p[2] = b; p[3] = i; memcpy(p + 4, v, n * 4); gl_commit(); }
static void glClearBufferfv(int b, int i, const float* v) { clearbuf(0, b, i, v); }
static void glClearBufferiv(int b, int i, const int* v) { clearbuf(1, b, i, v); }
static void glClearBufferuiv(int b, int i, const unsigned* v) { clearbuf(2, b, i, v); }
static void glReadPixels(int x, int y, int w, int h, int f, int t, void* p) { if (g_bound[4]) { gl_sync(S_READPIX, x, y, w, h, f | 0x40000000, t, (uint32_t)(uintptr_t)p); return; } gl_sync(S_READPIX, x, y, w, h, f, t, (uint32_t)(uintptr_t)p); }

// ---------------------------------------------------------------- shaders / programs
struct Uni { std::string name; uint32_t type, size; int loc, block, offset, astride, mstride, rowmaj; };
struct Attr { std::string name; uint32_t type, size; int loc; };
struct Blk { std::string name; uint32_t size, binding, vs, fs; std::vector<uint32_t> idx; };
struct Prog { bool ready = false; uint32_t linked = 0; std::string log; std::vector<Uni> u; std::vector<Attr> a; std::vector<Blk> b; std::map<std::string, int> loc; };
static std::map<uint32_t, Prog> g_progs;
static std::map<uint32_t, std::string> g_src;
static void glShaderSource(unsigned s, int n, const char* const* str, const int* len) {
    std::string o; for (int i = 0; i < n; i++) o.append(str[i], len && len[i] >= 0 ? (size_t)len[i] : strlen(str[i]));
    uint32_t a[] = {s}; gl_payload(OP_SHSRC, a, 1, o.data(), o.size());
}
static void glLinkProgram(unsigned p) { g_progs[p] = Prog(); enc_glLinkProgram(p); }
static void glDeleteProgram(unsigned p) { g_progs.erase(p); del(K_PROG, 1, &p); }
static void glDeleteShader(unsigned s) { del(K_SHD, 1, &s); }
static void glBindAttribLocation(unsigned p, unsigned i, const char* n) { uint32_t a[] = {p, i}; gl_payload(OP_ATTRLOC, a, 2, n, strlen(n)); }
static uint32_t g_links; static int64_t g_linkNs;
static Prog& prog(unsigned id) {
    Prog& p = g_progs[id];
    if (p.ready) return p;
    p.ready = true; int64_t t0 = g_stub ? 0 : h_clock(0); gl_sync(S_REFLECT, id); if (!g_stub) g_linkNs += h_clock(0) - t0; g_links++;
    const uint32_t* r = g_reply; auto w = [&] { return *r++; };
    auto s = [&] { uint32_t n = w(); std::string x((const char*)r, n); r += (n + 3) / 4; return x; };
    p.linked = w(); p.log = s(); uint32_t n = w();
    for (uint32_t i = 0; i < n; i++) { Attr a; a.name = s(); a.type = w(); a.size = w(); a.loc = w(); p.a.push_back(a); }
    n = w();
    for (uint32_t i = 0; i < n; i++) { Uni u; u.name = s(); u.type = w(); u.size = w(); u.loc = w(); u.block = w(); u.offset = w(); u.astride = w(); u.mstride = w(); u.rowmaj = w(); p.u.push_back(u);
        if (u.loc >= 0) { p.loc[u.name] = u.loc; auto b = u.name.rfind("[0]"); if (b != std::string::npos && b + 3 == u.name.size()) { std::string t = u.name.substr(0, b); p.loc[t] = u.loc; for (uint32_t k = 1; k < u.size; k++) p.loc[t + "[" + std::to_string(k) + "]"] = u.loc + k; } } }
    n = w();
    for (uint32_t i = 0; i < n; i++) { Blk b; b.name = s(); b.size = w(); b.binding = w(); b.vs = w(); b.fs = w(); uint32_t k = w(); while (k--) b.idx.push_back(w()); p.b.push_back(b); }
    if (!p.linked) crw_log("[gl] program %u failed to link: %s", id, p.log.c_str());
    return p;
}
static void glGetProgramiv(unsigned id, int n, int* v) {
    if (n == GL_PROGRAM_BINARY_LENGTH) { *v = 0; return; }
    if (n == GL_DELETE_STATUS) { *v = 0; return; }
    Prog& p = prog(id); size_t m = 0;
    switch (n) {
    case GL_LINK_STATUS: case GL_VALIDATE_STATUS: *v = p.linked; return; case GL_INFO_LOG_LENGTH: *v = p.log.empty() ? 0 : p.log.size() + 1; return; case GL_ATTACHED_SHADERS: *v = 2; return;
    case GL_ACTIVE_ATTRIBUTES: *v = p.a.size(); return; case GL_ACTIVE_UNIFORMS: *v = p.u.size(); return; case GL_ACTIVE_UNIFORM_BLOCKS: *v = p.b.size(); return;
    case GL_ACTIVE_ATTRIBUTE_MAX_LENGTH: for (auto& a : p.a) m = std::max(m, a.name.size() + 1); *v = m; return;
    case GL_ACTIVE_UNIFORM_MAX_LENGTH: for (auto& a : p.u) m = std::max(m, a.name.size() + 1); *v = m; return;
    case GL_ACTIVE_UNIFORM_BLOCK_MAX_NAME_LENGTH: for (auto& a : p.b) m = std::max(m, a.name.size() + 1); *v = m; return;
    }
    *v = 0;
}
static void putstr(const std::string& s, int cap, int* len, char* o) { int n = cap > 0 ? std::min<int>(cap - 1, s.size()) : 0; if (o && cap > 0) { memcpy(o, s.data(), n); o[n] = 0; } if (len) *len = n; }
static void glGetProgramInfoLog(unsigned id, int c, int* l, char* o) { putstr(prog(id).log, c, l, o); }
static void glGetShaderiv(unsigned, int n, int* v) { *v = n == GL_COMPILE_STATUS ? 1 : 0; }
static void glGetShaderInfoLog(unsigned, int c, int* l, char* o) { putstr("", c, l, o); }
static void glGetShaderSource(unsigned, int c, int* l, char* o) { putstr("", c, l, o); }
static int glGetUniformLocation(unsigned id, const char* n) { Prog& p = prog(id); auto i = p.loc.find(n); return i == p.loc.end() ? -1 : i->second; }
static int glGetAttribLocation(unsigned id, const char* n) { for (auto& a : prog(id).a) if (a.name == n) return a.loc; return -1; }
static void glGetActiveAttrib(unsigned id, unsigned i, int c, int* l, int* sz, unsigned* ty, char* o) { Prog& p = prog(id); if (i >= p.a.size()) return; *sz = p.a[i].size; *ty = p.a[i].type; putstr(p.a[i].name, c, l, o); }
static void glGetActiveUniform(unsigned id, unsigned i, int c, int* l, int* sz, unsigned* ty, char* o) { Prog& p = prog(id); if (i >= p.u.size()) return; *sz = p.u[i].size; *ty = p.u[i].type; putstr(p.u[i].name, c, l, o); }
static unsigned glGetUniformBlockIndex(unsigned id, const char* n) { Prog& p = prog(id); for (size_t i = 0; i < p.b.size(); i++) if (p.b[i].name == n) return i; return GL_INVALID_INDEX; }
static void glGetActiveUniformBlockName(unsigned id, unsigned i, int c, int* l, char* o) { Prog& p = prog(id); if (i < p.b.size()) putstr(p.b[i].name, c, l, o); }
static void glGetActiveUniformBlockiv(unsigned id, unsigned i, int n, int* v) {
    Prog& p = prog(id); if (i >= p.b.size()) return; Blk& b = p.b[i];
    switch (n) { case GL_UNIFORM_BLOCK_DATA_SIZE: *v = b.size; break; case GL_UNIFORM_BLOCK_BINDING: *v = b.binding; break; case GL_UNIFORM_BLOCK_NAME_LENGTH: *v = b.name.size() + 1; break; case GL_UNIFORM_BLOCK_ACTIVE_UNIFORMS: *v = b.idx.size(); break;
        case GL_UNIFORM_BLOCK_ACTIVE_UNIFORM_INDICES: for (size_t k = 0; k < b.idx.size(); k++) v[k] = b.idx[k]; break; case GL_UNIFORM_BLOCK_REFERENCED_BY_VERTEX_SHADER: *v = b.vs; break; case GL_UNIFORM_BLOCK_REFERENCED_BY_FRAGMENT_SHADER: *v = b.fs; break; }
}
static void glGetActiveUniformsiv(unsigned id, int c, const unsigned* ix, int n, int* v) {
    Prog& p = prog(id);
    for (int i = 0; i < c; i++) { if (ix[i] >= p.u.size()) { v[i] = -1; continue; } Uni& u = p.u[ix[i]];
        switch (n) { case GL_UNIFORM_TYPE: v[i] = u.type; break; case GL_UNIFORM_SIZE: v[i] = u.size; break; case GL_UNIFORM_NAME_LENGTH: v[i] = u.name.size() + 1; break; case GL_UNIFORM_BLOCK_INDEX: v[i] = u.block; break; case GL_UNIFORM_OFFSET: v[i] = u.offset; break; case GL_UNIFORM_ARRAY_STRIDE: v[i] = u.astride; break; case GL_UNIFORM_MATRIX_STRIDE: v[i] = u.mstride; break; case GL_UNIFORM_IS_ROW_MAJOR: v[i] = u.rowmaj; break; } }
}
static void glGetUniformIndices(unsigned id, int c, const char* const* n, unsigned* o) { Prog& p = prog(id); for (int i = 0; i < c; i++) { o[i] = GL_INVALID_INDEX; for (size_t k = 0; k < p.u.size(); k++) if (p.u[k].name == n[i] || p.u[k].name == std::string(n[i]) + "[0]") { o[i] = k; break; } } }
static void glGetUniformiv(unsigned, int, int* v) { *v = 0; }
static void glProgramParameteri(unsigned, int, int) {}
static void glProgramBinary(unsigned, int, const void*, int) {}
static void glGetProgramBinary(unsigned, int, int* l, unsigned* f, void*) { if (l) *l = 0; if (f) *f = 0; }

// ---------------------------------------------------------------- queries
static std::vector<std::string> g_ext; static std::string g_extAll, g_renderer = "ANGLE (WebGL)", g_vendor = "Google Inc.";
static std::map<uint32_t, std::vector<int>> g_caps;
static void caps() {
    static bool done; if (done) return; done = true;
    gl_sync(S_CAPS);
    const uint32_t* r = g_reply; uint32_t n = *r++;
    std::string s((const char*)r, n); size_t i = 0; int k = 0;
    while (i < s.size()) { size_t e = s.find('\n', i); if (e == std::string::npos) e = s.size(); std::string x = s.substr(i, e - i); i = e + 1; if (k == 0) g_renderer = x; else if (!x.empty()) { g_ext.push_back(x); g_extAll += (g_extAll.empty() ? "" : " ") + x; } k++; }
    crw_log("[gl] %s, extensions: %s", g_renderer.c_str(), g_extAll.c_str());
}
static const unsigned char* glGetString(int n) {
    caps(); const char* s = "";
    switch (n) { case GL_VENDOR: s = g_vendor.c_str(); break; case GL_RENDERER: s = g_renderer.c_str(); break; case GL_VERSION: s = "OpenGL ES 3.0 (WebGL 2.0)"; break; case GL_SHADING_LANGUAGE_VERSION: s = "OpenGL ES GLSL ES 3.00"; break; case GL_EXTENSIONS: s = g_extAll.c_str(); break; default: return nullptr; }
    return (const unsigned char*)s;
}
static const unsigned char* glGetStringi(int n, unsigned i) { caps(); return n == GL_EXTENSIONS && i < g_ext.size() ? (const unsigned char*)g_ext[i].c_str() : nullptr; }
static void glGetIntegerv(int n, int* v) {
    switch (n) {
    case GL_NUM_EXTENSIONS: caps(); *v = g_ext.size(); return; case GL_MAJOR_VERSION: *v = 3; return; case GL_MINOR_VERSION: *v = 0; return;
    case GL_DRAW_FRAMEBUFFER_BINDING: *v = g_fbDraw; return; case GL_READ_FRAMEBUFFER_BINDING: *v = g_fbRead; return; case GL_RENDERBUFFER_BINDING: *v = g_rbo; return; case GL_CURRENT_PROGRAM: *v = g_prog; return; case GL_ACTIVE_TEXTURE: *v = g_act; return;
    case GL_VERTEX_ARRAY_BINDING: *v = g_vao; return; case GL_ARRAY_BUFFER_BINDING: *v = g_bound[0]; return; case GL_ELEMENT_ARRAY_BUFFER_BINDING: *v = g_bound[1]; return; case GL_UNIFORM_BUFFER_BINDING: *v = g_bound[2]; return;
    case GL_TEXTURE_BINDING_2D: *v = g_texBind[(uint64_t)g_act << 32 | GL_TEXTURE_2D]; return; case GL_TEXTURE_BINDING_CUBE_MAP: *v = g_texBind[(uint64_t)g_act << 32 | GL_TEXTURE_CUBE_MAP]; return;
    case GL_VIEWPORT: memcpy(v, g_vp, 16); return; case GL_SCISSOR_BOX: memcpy(v, g_sc, 16); return; case GL_NUM_PROGRAM_BINARY_FORMATS: *v = 0; return; case GL_NUM_COMPRESSED_TEXTURE_FORMATS: *v = 0; return; case GL_COMPRESSED_TEXTURE_FORMATS: case GL_PROGRAM_BINARY_FORMATS: return; case GL_NUM_SHADER_BINARY_FORMATS: *v = 0; return;
    case GL_UNPACK_ALIGNMENT: *v = g_unpackAlign; return; case GL_PACK_ALIGNMENT: *v = g_packAlign; return; case 0x821E /*CONTEXT_FLAGS*/: *v = 0; return;
    }
    auto it = g_caps.find(n);
    if (it == g_caps.end()) {
        gl_sync(S_GETI, n); uint32_t c = std::min<uint32_t>(g_reply[0], 16); std::vector<int> x(c); memcpy(x.data(), g_reply + 1, c * 4); if (g_stub) x = {n == GL_MAX_TEXTURE_SIZE || n == GL_MAX_RENDERBUFFER_SIZE ? 8192 : n == GL_MAX_UNIFORM_BLOCK_SIZE ? 65536 : 16};
        if (x.empty()) crw_log("[gl] glGetIntegerv(0x%x): no value", n);
        it = g_caps.emplace(n, x).first;
    }
    for (size_t i = 0; i < it->second.size(); i++) v[i] = it->second[i];
    if (it->second.empty()) *v = 0;
}
static void glGetFloatv(int n, float* v) { int x[16] = {0}; glGetIntegerv(n, x); *v = x[0]; }
static void glGetInteger64v(int n, int64_t* v) { int x[16] = {0}; glGetIntegerv(n, x); *v = x[0]; }
static void glGetBooleanv(int n, unsigned char* v) { int x[16] = {0}; glGetIntegerv(n, x); *v = x[0] != 0; }
static unsigned glGetError() { return 0; }
static unsigned char glIsEnabled(int) { return 0; }
static unsigned char glIsVertexArray(unsigned v) { return v != 0; }
static unsigned glCheckFramebufferStatus(int t) { return gl_sync(S_FBSTATUS, t); }
static void glGetInternalformativ(int t, int f, int n, int c, int* v) {
    static std::map<uint64_t, std::vector<int>> cache; uint64_t k = (uint64_t)t << 32 | (uint32_t)f; auto it = cache.find(k);
    if (it == cache.end()) { gl_sync(S_INTFMT, t, f); std::vector<int> x(std::min<uint32_t>(g_reply[0], 16)); memcpy(x.data(), g_reply + 1, x.size() * 4); it = cache.emplace(k, x).first; }
    if (n == GL_NUM_SAMPLE_COUNTS) { if (c > 0) *v = it->second.size(); } else for (int i = 0; i < c && i < (int)it->second.size(); i++) v[i] = it->second[i];
}
static void glGetShaderPrecisionFormat(int, int p, int* r, int* q) { bool f = p <= GL_HIGH_FLOAT; r[0] = f ? 127 : 31; r[1] = f ? 127 : 30; *q = f ? 23 : 0; }
static void glGetFramebufferAttachmentParameteriv(int, int, int n, int* v) { switch (n) { case GL_FRAMEBUFFER_ATTACHMENT_DEPTH_SIZE: *v = 24; break; case GL_FRAMEBUFFER_ATTACHMENT_RED_SIZE: case GL_FRAMEBUFFER_ATTACHMENT_GREEN_SIZE: case GL_FRAMEBUFFER_ATTACHMENT_BLUE_SIZE: case GL_FRAMEBUFFER_ATTACHMENT_ALPHA_SIZE: case GL_FRAMEBUFFER_ATTACHMENT_STENCIL_SIZE: *v = 8; break; case GL_FRAMEBUFFER_ATTACHMENT_COLOR_ENCODING: *v = GL_LINEAR; break; default: *v = 0; } }
static void glGetRenderbufferParameteriv(int, int, int* v) { *v = 0; }
static void glGetTexParameteriv(int, int, int* v) { *v = 0; }
static void glGetVertexAttribiv(unsigned, int, int* v) { *v = 0; }
static void glGetQueryiv(int, int, int* v) { *v = 0; }
static void glGetQueryObjectuiv(unsigned, int n, unsigned* v) { *v = n == GL_QUERY_RESULT_AVAILABLE; }
static void glFlush() { kick(); }
static void glFinish() { gl_sync(S_FINISH); }
static GLsync glFenceSync(int, int) { kick(); uint32_t h = H.head; return (GLsync)(uintptr_t)(h ? h : 1); }
static unsigned glClientWaitSync(GLsync s, int, uint64_t ns) {
    uint32_t want = (uint32_t)(uintptr_t)s; bool first = true;
    for (;;) { uint32_t t = __atomic_load_n(&H.tail, __ATOMIC_ACQUIRE); if (g_stub || (int32_t)(t - want) >= 0) return first ? GL_ALREADY_SIGNALED : GL_CONDITION_SATISFIED; if (!ns) return GL_TIMEOUT_EXPIRED; kick(); first = false; if (crw_futex_wait(&H.tail, t, std::min<uint64_t>(ns, 100000000)) == 2 && ns < 100000000) return GL_TIMEOUT_EXPIRED; }
}
static void glWaitSync(GLsync, int, uint64_t) {}
static void glDeleteSync(GLsync) {}
static unsigned char glIsSync(GLsync) { return 1; }

} // namespace gli
// ---------------------------------------------------------------- EGL
static __thread EGLContext t_ctx; static __thread EGLSurface t_surf;
extern "C" {
EGLDisplay eglGetDisplay(EGLNativeDisplayType) { return (EGLDisplay)1; }
EGLBoolean eglInitialize(EGLDisplay, EGLint* a, EGLint* b) { if (a) *a = 1; if (b) *b = 4; return 1; }
EGLBoolean eglTerminate(EGLDisplay) { return 1; }
EGLint eglGetError() { return EGL_SUCCESS; }
const char* eglQueryString(EGLDisplay, EGLint n) { return n == EGL_VERSION ? "1.4 crossyload" : n == EGL_VENDOR ? "WebGL" : n == EGL_CLIENT_APIS ? "OpenGL_ES" : ""; }
EGLBoolean eglChooseConfig(EGLDisplay, const EGLint*, EGLConfig* c, EGLint n, EGLint* k) { if (c && n > 0) c[0] = (EGLConfig)1; if (k) *k = 1; return 1; }
EGLBoolean eglGetConfigs(EGLDisplay d, EGLConfig* c, EGLint n, EGLint* k) { return eglChooseConfig(d, nullptr, c, n, k); }
EGLBoolean eglGetConfigAttrib(EGLDisplay, EGLConfig, EGLint a, EGLint* v) {
    switch (a) { case EGL_RED_SIZE: case EGL_GREEN_SIZE: case EGL_BLUE_SIZE: case EGL_ALPHA_SIZE: case EGL_STENCIL_SIZE: *v = 8; break; case EGL_BUFFER_SIZE: *v = 32; break; case EGL_DEPTH_SIZE: *v = 24; break; case EGL_SURFACE_TYPE: *v = EGL_WINDOW_BIT | EGL_PBUFFER_BIT; break; case EGL_RENDERABLE_TYPE: case EGL_CONFORMANT: *v = 0x44; break; case EGL_CONFIG_ID: case EGL_NATIVE_VISUAL_ID: *v = 1; break; case EGL_CONFIG_CAVEAT: *v = EGL_NONE; break; case EGL_COLOR_BUFFER_TYPE: *v = EGL_RGB_BUFFER; break; case EGL_MAX_SWAP_INTERVAL: *v = 1; break; default: *v = 0; } return 1; }
EGLSurface eglCreateWindowSurface(EGLDisplay, EGLConfig, EGLNativeWindowType, const EGLint*) { return (EGLSurface)2; }
EGLSurface eglCreatePbufferSurface(EGLDisplay, EGLConfig, const EGLint*) { return (EGLSurface)3; }
EGLBoolean eglDestroySurface(EGLDisplay, EGLSurface) { return 1; }
EGLContext eglCreateContext(EGLDisplay, EGLConfig, EGLContext, const EGLint*) { static int n = 3; return (EGLContext)(uintptr_t)++n; }
EGLBoolean eglDestroyContext(EGLDisplay, EGLContext) { return 1; }
EGLBoolean eglMakeCurrent(EGLDisplay, EGLSurface d, EGLSurface, EGLContext c) { t_ctx = c; t_surf = d; return 1; }
EGLContext eglGetCurrentContext() { return t_ctx; }
EGLSurface eglGetCurrentSurface(EGLint) { return t_surf; }
EGLDisplay eglGetCurrentDisplay() { return (EGLDisplay)1; }
EGLBoolean eglQuerySurface(EGLDisplay, EGLSurface s, EGLint a, EGLint* v) { if (a == EGL_WIDTH) *v = s == (EGLSurface)3 ? 1 : (int)g_window.widthPx; else if (a == EGL_HEIGHT) *v = s == (EGLSurface)3 ? 1 : (int)g_window.heightPx; else *v = 0; return 1; }
EGLBoolean eglQueryContext(EGLDisplay, EGLContext, EGLint a, EGLint* v) { *v = a == EGL_CONTEXT_CLIENT_VERSION ? 3 : a == EGL_CONFIG_ID ? 1 : 0; return 1; }
EGLBoolean eglSurfaceAttrib(EGLDisplay, EGLSurface, EGLint, EGLint) { return 1; }
EGLBoolean eglSwapInterval(EGLDisplay, EGLint) { return 1; }
EGLBoolean eglBindAPI(EGLenum) { return 1; }
EGLBoolean eglReleaseThread() { return 1; }
EGLBoolean eglSwapBuffers(EGLDisplay, EGLSurface) {
    static uint32_t n;
    uint32_t* p = gl_cmd(gli::OP_SWAP, 1); p[1] = ++n; gl_commit(); kick();
    if (g_stub) return 1;
    for (;;) { uint32_t d = __atomic_load_n(&H.swaps, __ATOMIC_ACQUIRE); if ((int32_t)(n - d) <= 2) break; crw_futex_wait(&H.swaps, d, 100000000); } // at most two frames queued
    return 1;
}
__eglMustCastToProperFunctionPointerType eglGetProcAddress(const char* name);
}
#define N(x) {#x, (void*)x}
namespace gli { static const SymbolMap& gltab() {
    static const SymbolMap t = { GL_GEN_TABLE
        N(glBindBuffer), N(glBindBufferBase), N(glBindBufferRange), N(glBindVertexArray), N(glBindFramebuffer), N(glUseProgram), N(glActiveTexture), N(glBindTexture), N(glBindSampler), N(glBindRenderbuffer), N(glViewport), N(glScissor), N(glEnable), N(glDisable), N(glPixelStorei), N(glReadBuffer), N(glDrawElements), N(glDrawElementsInstanced), N(glRenderbufferStorage), N(glTexStorage2D), N(glTexStorage3D), N(glFramebufferTexture2D), N(glFramebufferTextureLayer), N(glFramebufferRenderbuffer), N(glCopyTexImage2D),
        N(glGenBuffers), N(glDeleteBuffers), N(glGenTextures), N(glDeleteTextures), N(glGenFramebuffers), N(glDeleteFramebuffers), N(glGenRenderbuffers), N(glDeleteRenderbuffers), N(glGenVertexArrays), N(glDeleteVertexArrays), N(glGenSamplers), N(glDeleteSamplers), N(glGenQueries), N(glDeleteQueries), N(glCreateShader), N(glCreateProgram), N(glDeleteProgram), N(glDeleteShader), N(glBufferData), N(glBufferSubData), N(glMapBufferRange), N(glFlushMappedBufferRange), N(glUnmapBuffer),
        N(glUniform1fv), N(glUniform2fv), N(glUniform3fv), N(glUniform4fv), N(glUniform1iv), N(glUniform2iv), N(glUniform3iv), N(glUniform4iv), N(glUniform1uiv), N(glUniform2uiv), N(glUniform3uiv), N(glUniform4uiv), N(glUniformMatrix3fv), N(glUniformMatrix4fv), N(glTexImage2D), N(glTexSubImage2D), N(glTexImage3D), N(glTexSubImage3D), N(glCompressedTexImage2D), N(glCompressedTexSubImage2D), N(glCompressedTexImage3D), N(glCompressedTexSubImage3D), N(glTexParameteriv), N(glVertexAttrib4fv), N(glInvalidateFramebuffer), N(glDrawBuffers), N(glClearBufferfv), N(glClearBufferiv), N(glClearBufferuiv), N(glReadPixels),
        N(glShaderSource), N(glLinkProgram), N(glBindAttribLocation), N(glGetProgramiv), N(glGetProgramInfoLog), N(glGetShaderiv), N(glGetShaderInfoLog), N(glGetShaderSource), N(glGetUniformLocation), N(glGetAttribLocation), N(glGetActiveAttrib), N(glGetActiveUniform), N(glGetUniformBlockIndex), N(glGetActiveUniformBlockName), N(glGetActiveUniformBlockiv), N(glGetActiveUniformsiv), N(glGetUniformIndices), N(glGetUniformiv), N(glProgramParameteri), N(glProgramBinary), N(glGetProgramBinary),
        N(glGetString), N(glGetStringi), N(glGetIntegerv), N(glGetFloatv), N(glGetInteger64v), N(glGetBooleanv), N(glGetError), N(glIsEnabled), N(glIsVertexArray), N(glCheckFramebufferStatus), N(glGetInternalformativ), N(glGetShaderPrecisionFormat), N(glGetFramebufferAttachmentParameteriv), N(glGetRenderbufferParameteriv), N(glGetTexParameteriv), N(glGetVertexAttribiv), N(glGetQueryiv), N(glGetQueryObjectuiv), N(glFlush), N(glFinish), N(glFenceSync), N(glClientWaitSync), N(glWaitSync), N(glDeleteSync), N(glIsSync) };
    return t;
} }
using gli::gltab;
static const SymbolMap& egltab() {
    static const SymbolMap t = {N(eglGetDisplay), N(eglInitialize), N(eglTerminate), N(eglGetError), N(eglQueryString), N(eglChooseConfig), N(eglGetConfigs), N(eglGetConfigAttrib), N(eglCreateWindowSurface), N(eglCreatePbufferSurface), N(eglDestroySurface), N(eglCreateContext), N(eglDestroyContext), N(eglMakeCurrent), N(eglGetCurrentContext), N(eglGetCurrentSurface), N(eglGetCurrentDisplay), N(eglQuerySurface), N(eglQueryContext), N(eglSurfaceAttrib), N(eglSwapInterval), N(eglBindAPI), N(eglReleaseThread), N(eglSwapBuffers), N(eglGetProcAddress)};
    return t;
}
__eglMustCastToProperFunctionPointerType eglGetProcAddress(const char* name) {
    auto i = gltab().find(name); if (i != gltab().end()) return (__eglMustCastToProperFunctionPointerType)i->second;
    i = egltab().find(name); if (i != egltab().end()) return (__eglMustCastToProperFunctionPointerType)i->second;
    return nullptr;
}
uint32_t gl_sync_count() { return H.stats[0]; }
uint32_t gl_link_count() { return gli::g_links; }
int64_t gl_link_ns() { return gli::g_linkNs; }
void gl_register() { linker::load_library("libEGL.so", egltab()); linker::load_library("libGLESv2.so", gltab()); linker::load_library("libGLESv3.so", gltab()); }
