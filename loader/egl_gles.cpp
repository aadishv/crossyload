// libEGL.so / libGLESv2.so / libGLESv3.so backed by ANGLE (Metal).
#include "common.h"
#include "angle_symbols.h"

#include <mcpelauncher/linker.h>
#include <dlfcn.h>
#include <cstring>
#include <vector>
#include <sys/stat.h>
#include <chrono>

typedef void* EGLDisplay;
typedef void* EGLConfig;
typedef void* EGLSurface;
typedef void* EGLContext;
typedef int32_t EGLint;
typedef unsigned int EGLBoolean;
typedef unsigned int EGLenum;
typedef intptr_t EGLAttrib;

#define EGL_NONE 0x3038
#define EGL_RECORDABLE_ANDROID 0x3142
#define EGL_FRAMEBUFFER_TARGET_ANDROID 0x3147
#define EGL_PLATFORM_ANGLE_ANGLE 0x3202
#define EGL_PLATFORM_ANGLE_TYPE_ANGLE 0x3203
#define EGL_PLATFORM_ANGLE_TYPE_METAL_ANGLE 0x3489

static void* g_egl;
static void* g_gles;
static void* (*r_eglGetProcAddress)(const char*);
static EGLDisplay (*r_eglGetPlatformDisplay)(EGLenum, void*, const EGLAttrib*);
static EGLDisplay (*r_eglGetPlatformDisplayEXT)(EGLenum, void*, const EGLint*);
static EGLSurface (*r_eglCreateWindowSurface)(EGLDisplay, EGLConfig, void*, const EGLint*);
static EGLBoolean (*r_eglChooseConfig)(EGLDisplay, const EGLint*, EGLConfig*, EGLint, EGLint*);
static EGLContext (*r_eglCreateContext)(EGLDisplay, EGLConfig, EGLContext, const EGLint*);
static EGLint (*r_eglGetError)();
static EGLBoolean (*r_eglSwapInterval)(EGLDisplay, EGLint);

static EGLDisplay g_display;

// Persistent shader cache: ANGLE translates GLSL -> MSL and builds Metal
// pipelines on first use, which stutters the first time each effect appears.
// EGL_ANDROID_blob_cache lets it persist those across runs.
static std::string g_blobDir;
static uint64_t fnv(const void* p, size_t n) {
    uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; i < n; i++) { h ^= ((const uint8_t*)p)[i]; h *= 1099511628211ull; }
    return h;
}
static std::string blob_path(const void* key, intptr_t keySize) {
    char name[32];
    snprintf(name, sizeof name, "%016llx", (unsigned long long)fnv(key, keySize));
    return g_blobDir + "/" + name;
}
static void blob_set(const void* key, intptr_t keySize, const void* value, intptr_t valueSize) {
    std::string p = blob_path(key, keySize), tmp = p + ".tmp";
    FILE* f = fopen(tmp.c_str(), "wb");
    if (!f) return;
    uint64_t ks = keySize;
    fwrite(&ks, 8, 1, f);
    fwrite(key, 1, keySize, f);
    fwrite(value, 1, valueSize, f);
    fclose(f);
    rename(tmp.c_str(), p.c_str());
}
static intptr_t blob_get(const void* key, intptr_t keySize, void* value, intptr_t valueSize) {
    FILE* f = fopen(blob_path(key, keySize).c_str(), "rb");
    if (!f) return 0;
    uint64_t ks = 0;
    std::vector<uint8_t> k;
    intptr_t result = 0;
    if (fread(&ks, 8, 1, f) == 1 && ks == (uint64_t)keySize) {
        k.resize(ks);
        if (fread(k.data(), 1, ks, f) == ks && memcmp(k.data(), key, ks) == 0) {
            fseek(f, 0, SEEK_END);
            intptr_t size = ftell(f) - 8 - (intptr_t)ks;
            if (size <= valueSize) {
                fseek(f, 8 + ks, SEEK_SET);
                result = fread(value, 1, size, f);
            } else {
                result = size;
            }
        }
    }
    fclose(f);
    return result;
}

static EGLDisplay w_eglGetDisplay(void* native) {
    if (g_display) return g_display;
    const EGLAttrib attrs[] = {EGL_PLATFORM_ANGLE_TYPE_ANGLE, EGL_PLATFORM_ANGLE_TYPE_METAL_ANGLE, EGL_NONE};
    g_display = r_eglGetPlatformDisplay(EGL_PLATFORM_ANGLE_ANGLE, native, attrs);
    LOGI("eglGetDisplay -> %p (ANGLE Metal)", g_display);
    auto setBlob = (void (*)(EGLDisplay, void*, void*))r_eglGetProcAddress("eglSetBlobCacheFuncsANDROID");
    if (setBlob) {
        g_blobDir = paths::dataDir + "/cache/angle_blobs";
        mkdir((paths::dataDir + "/cache").c_str(), 0755);
        mkdir(g_blobDir.c_str(), 0755);
        setBlob(g_display, (void*)blob_set, (void*)blob_get);
        LOGI("ANGLE blob cache at %s", g_blobDir.c_str());
    }
    return g_display;
}

static std::vector<EGLint> filter_attribs(const EGLint* attribs, const char* what) {
    std::vector<EGLint> out;
    if (attribs) {
        for (int i = 0; attribs[i] != EGL_NONE; i += 2) {
            if (attribs[i] == EGL_RECORDABLE_ANDROID || attribs[i] == EGL_FRAMEBUFFER_TARGET_ANDROID) continue;
            out.push_back(attribs[i]);
            out.push_back(attribs[i + 1]);
        }
    }
    out.push_back(EGL_NONE);
    std::string s;
    for (size_t i = 0; i + 1 < out.size(); i += 2) {
        char b[32];
        snprintf(b, sizeof b, "%x=%d ", out[i], out[i + 1]);
        s += b;
    }
    LOGI("%s attribs: %s", what, s.c_str());
    return out;
}

static EGLBoolean w_eglChooseConfig(EGLDisplay d, const EGLint* attribs, EGLConfig* configs, EGLint size, EGLint* num) {
    auto a = filter_attribs(attribs, "eglChooseConfig");
    EGLBoolean r = r_eglChooseConfig(d, a.data(), configs, size, num);
    LOGI("eglChooseConfig -> %u, %d configs", r, num ? *num : -1);
    return r;
}

static EGLSurface w_eglCreateWindowSurface(EGLDisplay d, EGLConfig c, void* win, const EGLint* attribs) {
    auto a = filter_attribs(attribs, "eglCreateWindowSurface");
    EGLSurface s = r_eglCreateWindowSurface(d, c, g_window.metalLayer, a.data());
    LOGI("eglCreateWindowSurface(%p) -> %p err=%x", win, s, r_eglGetError());
    if (s) r_eglSwapInterval(d, 0);
    return s;
}

static EGLContext w_eglCreateContext(EGLDisplay d, EGLConfig c, EGLContext share, const EGLint* attribs) {
    auto a = filter_attribs(attribs, "eglCreateContext");
    EGLContext ctx = r_eglCreateContext(d, c, share, a.data());
    LOGI("eglCreateContext -> %p err=%x", ctx, ctx ? 0x3000 : r_eglGetError());
    return ctx;
}

// ---- AAPCS64 vs Darwin stack-argument packing fixes. On Android each stack
// argument takes an 8-byte slot; Darwin packs them by natural size. Declaring the
// stack-passed parameters as 64-bit makes the Darwin wrapper read AAPCS slots.
typedef int64_t S; // stack slot
#define GLFN(name, ...) static void (*r_##name)(__VA_ARGS__);
GLFN(glBlitFramebuffer, int, int, int, int, int, int, int, int, unsigned, unsigned)
GLFN(glBlitFramebufferANGLE, int, int, int, int, int, int, int, int, unsigned, unsigned)
GLFN(glBlitFramebufferNV, int, int, int, int, int, int, int, int, unsigned, unsigned)
GLFN(glTexSubImage3D, unsigned, int, int, int, int, int, int, int, unsigned, unsigned, const void*)
GLFN(glTexSubImage3DOES, unsigned, int, int, int, int, int, int, int, unsigned, unsigned, const void*)
GLFN(glCompressedTexSubImage3D, unsigned, int, int, int, int, int, int, int, unsigned, int, const void*)
GLFN(glCompressedTexSubImage3DOES, unsigned, int, int, int, int, int, int, int, unsigned, int, const void*)
GLFN(glClearTexSubImageEXT, unsigned, int, int, int, int, int, int, int, unsigned, unsigned, const void*)
GLFN(glCopyImageSubData, unsigned, unsigned, int, int, int, int, unsigned, unsigned, int, int, int, int, int, int, int)
GLFN(glCopyImageSubDataEXT, unsigned, unsigned, int, int, int, int, unsigned, unsigned, int, int, int, int, int, int, int)
GLFN(glCopyImageSubDataOES, unsigned, unsigned, int, int, int, int, unsigned, unsigned, int, int, int, int, int, int, int)

#define BLIT(name) static void w_##name(int a, int b, int c, int d, int e, int f, int g, int h, S mask, S filter) { r_##name(a, b, c, d, e, f, g, h, (unsigned)mask, (unsigned)filter); }
BLIT(glBlitFramebuffer) BLIT(glBlitFramebufferANGLE) BLIT(glBlitFramebufferNV)
#define TSI3(name) static void w_##name(unsigned t, int l, int x, int y, int z, int w, int h, int dd, S fmt, S type, const void* p) { r_##name(t, l, x, y, z, w, h, dd, (unsigned)fmt, (unsigned)type, p); }
TSI3(glTexSubImage3D) TSI3(glTexSubImage3DOES) TSI3(glClearTexSubImageEXT)
#define CTSI3(name) static void w_##name(unsigned t, int l, int x, int y, int z, int w, int h, int dd, S fmt, S size, const void* p) { r_##name(t, l, x, y, z, w, h, dd, (unsigned)fmt, (int)size, p); }
CTSI3(glCompressedTexSubImage3D) CTSI3(glCompressedTexSubImage3DOES)
#define CISD(name) static void w_##name(unsigned sn, unsigned st, int sl, int sx, int sy, int sz, unsigned dn, unsigned dt, S dl, S dx, S dy, S dz, S w, S h, S d) { r_##name(sn, st, sl, sx, sy, sz, dn, dt, (int)dl, (int)dx, (int)dy, (int)dz, (int)w, (int)h, (int)d); }
CISD(glCopyImageSubData) CISD(glCopyImageSubDataEXT) CISD(glCopyImageSubDataOES)

// ---- debug screenshots: CR_SHOT=<path.bmp> writes the back buffer every CR_SHOT_SECS seconds
static EGLBoolean (*r_eglSwapBuffers)(EGLDisplay, EGLSurface);
static void (*r_glReadPixels)(int, int, int, int, unsigned, unsigned, void*);
static void (*r_glGetIntegerv)(unsigned, int*);
static void (*r_glBindFramebuffer)(unsigned, unsigned);
static EGLBoolean (*r_eglQuerySurface)(EGLDisplay, EGLSurface, EGLint, EGLint*);

static void write_bmp(const char* path, int w, int h, const uint8_t* rgba) {
    FILE* f = fopen(path, "wb");
    if (!f) return;
    uint32_t rowSize = w * 3, pad = (4 - rowSize % 4) % 4, dataSize = (rowSize + pad) * h;
    uint8_t hdr[54] = {'B', 'M'};
    auto put32 = [&](int off, uint32_t v) { memcpy(hdr + off, &v, 4); };
    put32(2, 54 + dataSize); put32(10, 54); put32(14, 40); put32(18, w); put32(22, h);
    hdr[26] = 1; hdr[28] = 24; put32(34, dataSize);
    fwrite(hdr, 1, 54, f);
    std::vector<uint8_t> row(rowSize + pad);
    for (int y = 0; y < h; y++) { // GL rows are bottom-up, same as BMP
        const uint8_t* src = rgba + (size_t)y * w * 4;
        for (int x = 0; x < w; x++) { row[x * 3] = src[x * 4 + 2]; row[x * 3 + 1] = src[x * 4 + 1]; row[x * 3 + 2] = src[x * 4]; }
        fwrite(row.data(), 1, row.size(), f);
    }
    fclose(f);
}

static EGLBoolean w_eglSwapBuffers(EGLDisplay d, EGLSurface s) {
    static const char* shot = getenv("CR_SHOT");
    static double every = getenv("CR_SHOT_SECS") ? atof(getenv("CR_SHOT_SECS")) : 3.0;
    static auto last = std::chrono::steady_clock::now();
    static uint64_t frames = 0;
    frames++;
    if (shot && std::chrono::duration<double>(std::chrono::steady_clock::now() - last).count() > every) {
        last = std::chrono::steady_clock::now();
        EGLint w = 0, h = 0;
        r_eglQuerySurface(d, s, 0x3057 /*EGL_WIDTH*/, &w);
        r_eglQuerySurface(d, s, 0x3056 /*EGL_HEIGHT*/, &h);
        int prev = 0;
        r_glGetIntegerv(0x8CAA /*GL_READ_FRAMEBUFFER_BINDING*/, &prev);
        r_glBindFramebuffer(0x8CA8 /*GL_READ_FRAMEBUFFER*/, 0);
        std::vector<uint8_t> px((size_t)w * h * 4);
        r_glReadPixels(0, 0, w, h, 0x1908 /*GL_RGBA*/, 0x1401 /*GL_UNSIGNED_BYTE*/, px.data());
        r_glBindFramebuffer(0x8CA8, prev);
        static int shotIndex = 0;
        char path[512];
        snprintf(path, sizeof path, shot, shotIndex++); // CR_SHOT may contain %d
        write_bmp(path, w, h, px.data());
        LOGI("screenshot %dx%d -> %s (frame %llu)", w, h, path, (unsigned long long)frames);
    }
    return r_eglSwapBuffers(d, s);
}

static EGLBoolean w_eglSwapInterval(EGLDisplay d, EGLint) { return r_eglSwapInterval(d, 0); }

static SymbolMap g_glWrappers;
static SymbolMap g_eglWrappers;

static void* w_eglGetProcAddress(const char* name) {
    auto it = g_glWrappers.find(name);
    if (it != g_glWrappers.end()) return it->second;
    auto it2 = g_eglWrappers.find(name);
    if (it2 != g_eglWrappers.end()) return it2->second;
    return r_eglGetProcAddress(name);
}

void egl_gles_register(const std::string& angleDir) {
    g_egl = dlopen((angleDir + "/libEGL.dylib").c_str(), RTLD_NOW | RTLD_GLOBAL);
    g_gles = dlopen((angleDir + "/libGLESv2.dylib").c_str(), RTLD_NOW | RTLD_GLOBAL);
    if (!g_egl || !g_gles) { LOGE("ANGLE load failed: %s", dlerror()); abort(); }

#define R(lib, name) *(void**)&r_##name = dlsym(lib, #name)
    R(g_egl, eglGetProcAddress); R(g_egl, eglGetPlatformDisplay); R(g_egl, eglGetPlatformDisplayEXT);
    R(g_egl, eglCreateWindowSurface); R(g_egl, eglChooseConfig); R(g_egl, eglCreateContext); R(g_egl, eglGetError);
    R(g_egl, eglSwapBuffers); R(g_egl, eglQuerySurface); R(g_egl, eglSwapInterval);
    R(g_gles, glReadPixels); R(g_gles, glGetIntegerv); R(g_gles, glBindFramebuffer);
    R(g_gles, glBlitFramebuffer); R(g_gles, glBlitFramebufferANGLE); R(g_gles, glBlitFramebufferNV);
    R(g_gles, glTexSubImage3D); R(g_gles, glTexSubImage3DOES); R(g_gles, glClearTexSubImageEXT);
    R(g_gles, glCompressedTexSubImage3D); R(g_gles, glCompressedTexSubImage3DOES);
    R(g_gles, glCopyImageSubData); R(g_gles, glCopyImageSubDataEXT); R(g_gles, glCopyImageSubDataOES);
#undef R

#define W(name) if (r_##name) g_glWrappers[#name] = (void*)w_##name
    W(glBlitFramebuffer); W(glBlitFramebufferANGLE); W(glBlitFramebufferNV);
    W(glTexSubImage3D); W(glTexSubImage3DOES); W(glClearTexSubImageEXT);
    W(glCompressedTexSubImage3D); W(glCompressedTexSubImage3DOES);
    W(glCopyImageSubData); W(glCopyImageSubDataEXT); W(glCopyImageSubDataOES);
#undef W

    g_eglWrappers = {
        {"eglGetDisplay", (void*)w_eglGetDisplay},
        {"eglChooseConfig", (void*)w_eglChooseConfig},
        {"eglCreateWindowSurface", (void*)w_eglCreateWindowSurface},
        {"eglCreateContext", (void*)w_eglCreateContext},
        {"eglGetProcAddress", (void*)w_eglGetProcAddress},
        {"eglSwapBuffers", (void*)w_eglSwapBuffers},
        {"eglSwapInterval", (void*)w_eglSwapInterval},
    };

    SymbolMap egl;
    for (int i = 0; angle_egl_symbols[i]; i++)
        if (void* p = dlsym(g_egl, angle_egl_symbols[i])) egl[angle_egl_symbols[i]] = p;
    for (auto& w : g_eglWrappers) egl[w.first] = w.second;
    linker::load_library("libEGL.so", egl);

    SymbolMap gl;
    for (int i = 0; angle_gl_symbols[i]; i++)
        if (void* p = dlsym(g_gles, angle_gl_symbols[i])) gl[angle_gl_symbols[i]] = p;
    for (auto& w : g_glWrappers) gl[w.first] = w.second;
    linker::load_library("libGLESv2.so", gl);
    linker::load_library("libGLESv3.so", gl);
    linker::load_library("libGLESv1_CM.so", SymbolMap{});
    LOGI("ANGLE: %zu EGL, %zu GL symbols", egl.size(), gl.size());
}
