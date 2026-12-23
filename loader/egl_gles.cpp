// libEGL.so / libGLESv2.so / libGLESv3.so backed by ANGLE (Metal).
#include "common.h"
#include "angle_symbols.h"

#include <mcpelauncher/linker.h>
#include <dlfcn.h>
#include <dirent.h>
#include <cstring>
#include <vector>
#include <algorithm>
#include <atomic>
#include <mutex>
#include <thread>
#include <pthread.h>
#include <pthread/qos.h>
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
static EGLBoolean (*r_eglMakeCurrent)(EGLDisplay, EGLSurface, EGLSurface, EGLContext);
static EGLBoolean (*r_eglDestroyContext)(EGLDisplay, EGLContext);
static EGLBoolean (*r_eglReleaseThread)();
static EGLint (*r_eglGetError)();
static EGLBoolean (*r_eglSwapInterval)(EGLDisplay, EGLint);
static unsigned (*r_glCreateProgram)();
static void (*r_glDeleteProgram)(unsigned);
static void (*r_glProgramBinary)(unsigned, unsigned, const void*, int);
static void (*r_glGetProgramiv)(unsigned, unsigned, int*);

static EGLDisplay g_display;
static EGLConfig g_contextConfig;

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
    if (ctx && !g_contextConfig) g_contextConfig = c;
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

// Background prewarm of Unity's cached ANGLE program binaries (UnityShaderCache):
// Unity loads them lazily on first render, where ANGLE compiles MSL -> Metal AIR
// synchronously on UnityGfxDeviceWorker (~40-115 ms per program when Metal's disk
// cache misses). Loading them in parallel on surfaceless EGL contexts during the
// splash screen populates both ANGLE's display-wide MTLLibrary cache and macOS's
// Metal compiler cache before the title screen renders.
static void start_shader_prewarm() {
    if (getenv("CR_NO_SHADER_PREWARM")) return;
    if (!g_display || !g_contextConfig || !r_eglCreateContext || !r_eglMakeCurrent || !r_eglDestroyContext ||
        !r_glCreateProgram || !r_glDeleteProgram || !r_glProgramBinary || !r_glGetProgramiv) return;
    std::thread([] {
        pthread_setname_np("shader-prewarm");
        pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0);
        auto t0 = std::chrono::steady_clock::now();
        std::string dir = paths::extDir + "/cache/UnityShaderCache";
        DIR* d = opendir(dir.c_str());
        if (!d) return;
        struct CacheFile { time_t mtime; off_t size; std::string path; };
        std::vector<CacheFile> files;
        while (auto* ent = readdir(d)) {
            if (ent->d_name[0] == '.' || strcmp(ent->d_name, "version") == 0) continue;
            std::string p = dir + "/" + ent->d_name;
            struct stat st{};
            if (stat(p.c_str(), &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 12 && st.st_size < 16 * 1024 * 1024)
                files.push_back({st.st_mtime, st.st_size, std::move(p)});
        }
        closedir(d);
        if (files.empty()) return;
        // Compile oldest/smallest first so the most recently used & largest URP
        // shaders finish last and stay hot at the MRU head of ANGLE's MTLLibrary cache.
        std::sort(files.begin(), files.end(), [](const CacheFile& a, const CacheFile& b) {
            if (a.mtime != b.mtime) return a.mtime < b.mtime;
            return a.size < b.size;
        });
        size_t nthreads = std::min<size_t>(4, files.size());
        std::atomic<size_t> nextIdx{0};
        std::atomic<int> okCount{0};
        std::vector<std::thread> workers;
        workers.reserve(nthreads);
        for (size_t w = 0; w < nthreads; w++) {
            workers.emplace_back([&, w] {
                char nm[32];
                snprintf(nm, sizeof nm, "shader-prewarm-%zu", w);
                pthread_setname_np(nm);
                pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0);
                const EGLint attribs[] = {0x3098 /*EGL_CONTEXT_CLIENT_VERSION*/, 3, EGL_NONE};
                EGLContext ctx = r_eglCreateContext(g_display, g_contextConfig, nullptr, attribs);
                if (!ctx) return;
                if (!r_eglMakeCurrent(g_display, nullptr, nullptr, ctx)) {
                    r_eglDestroyContext(g_display, ctx);
                    return;
                }
                std::vector<uint8_t> buf;
                for (;;) {
                    size_t idx = nextIdx.fetch_add(1, std::memory_order_relaxed);
                    if (idx >= files.size()) break;
                    FILE* f = fopen(files[idx].path.c_str(), "rb");
                    if (!f) continue;
                    size_t sz = (size_t)files[idx].size;
                    buf.resize(sz);
                    size_t got = fread(buf.data(), 1, sz, f);
                    fclose(f);
                    if (got <= 12) continue;
                    uint32_t fmt = 0;
                    memcpy(&fmt, buf.data(), 4);
                    unsigned prog = r_glCreateProgram();
                    if (!prog) continue;
                    r_glProgramBinary(prog, fmt, buf.data() + 12, (int)(got - 12));
                    int linked = 0;
                    r_glGetProgramiv(prog, 0x8B82 /*GL_LINK_STATUS*/, &linked);
                    if (linked) okCount.fetch_add(1, std::memory_order_relaxed);
                    r_glDeleteProgram(prog);
                }
                r_eglMakeCurrent(g_display, nullptr, nullptr, nullptr);
                r_eglDestroyContext(g_display, ctx);
                if (r_eglReleaseThread) r_eglReleaseThread();
            });
        }
        for (auto& t : workers) t.join();
        double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        LOGI("shader prewarm: %d/%zu cached programs in %.1f ms (%zu threads)", okCount.load(), files.size(), ms, nthreads);
    }).detach();
}

// Merges the bundled compiled programs (game/shadercache, one entry per program the
// game can use) into Unity's cache, so worlds seen for the first time don't stall
// 100-400 ms compiling shaders mid-run. Applied once per seed; Unity discards the
// whole cache itself if "version" doesn't match this ANGLE/GPU.
void shader_cache_seed() {
    std::string seed = paths::root + "/shadercache", dst = paths::extDir + "/cache/UnityShaderCache", marker = dst + ".seed";
    auto slurp = [](const std::string& p) {
        std::string s;
        if (FILE* f = fopen(p.c_str(), "rb")) {
            char buf[65536];
            size_t n;
            while ((n = fread(buf, 1, sizeof buf, f)) > 0) s.append(buf, n);
            fclose(f);
        }
        return s;
    };
    auto spit = [](const std::string& p, const std::string& s) {
        std::string tmp = p + ".tmp";
        FILE* f = fopen(tmp.c_str(), "wb");
        if (!f) return false;
        bool ok = fwrite(s.data(), 1, s.size(), f) == s.size();
        ok = fclose(f) == 0 && ok;
        return ok && rename(tmp.c_str(), p.c_str()) == 0;
    };
    std::string version = slurp(seed + "/version");
    DIR* d = version.empty() ? nullptr : opendir(seed.c_str());
    if (!d) return;
    std::vector<std::string> names;
    while (auto* ent = readdir(d))
        if (ent->d_name[0] != '.' && strcmp(ent->d_name, "version") != 0) names.push_back(ent->d_name);
    closedir(d);
    std::string id = version + std::to_string(names.size());
    if (slurp(marker) == id) return;
    mkdir((paths::extDir + "/cache").c_str(), 0755);
    mkdir(dst.c_str(), 0755);
    int added = 0;
    struct stat st{};
    for (auto& n : names)
        if (stat((dst + "/" + n).c_str(), &st) != 0 && spit(dst + "/" + n, slurp(seed + "/" + n))) added++;
    if (spit(dst + "/version", version)) spit(marker, id);
    LOGI("shader cache: added %d of %zu bundled programs", added, names.size());
}

static EGLBoolean w_eglSwapBuffers(EGLDisplay d, EGLSurface s) {
    static std::once_flag prewarmOnce;
    std::call_once(prewarmOnce, start_shader_prewarm);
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
    R(g_egl, eglMakeCurrent); R(g_egl, eglDestroyContext); R(g_egl, eglReleaseThread);
    R(g_egl, eglSwapBuffers); R(g_egl, eglQuerySurface); R(g_egl, eglSwapInterval);
    R(g_gles, glCreateProgram); R(g_gles, glDeleteProgram);
    R(g_gles, glProgramBinary); R(g_gles, glGetProgramiv);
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
