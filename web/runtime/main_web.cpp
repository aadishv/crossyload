// Entry point of the translated program: replaces loader/main.cpp + window.mm.
#include "crw.h"
#include "../../loader/common.h"
#include <mcpelauncher/linker.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <algorithm>
#include <string>
#include <thread>

namespace paths { std::string root, support, libDir, apkDir, dataDir, extDir; }
HostWindow g_window;
bool window_create(int, int) { return true; }
void window_run_event_loop() {}
void window_request_quit() {}
void window_share(const std::string& path, const std::string&, const std::string& text) { // the page opens the browser's share sheet
    std::string data; if (FILE* f = fopen(path.c_str(), "rb")) { char b[65536]; size_t n; while ((n = fread(b, 1, sizeof b, f)) > 0) data.append(b, n); fclose(f); }
    if (!crw_native) h_share(data.data(), data.size(), text.data(), text.size());
}
void choreographer_tick(int64_t vsyncNs);
void frame_pacer_wake() {}
void il2cpp_set_target_fps(int fps);
bool game_waiting_for_tap(); bool game_loading_or_in_run();
void remote_config_start();
void gl_register();
void gl_native_stub();
uint32_t gl_sync_count(); uint32_t gl_link_count(); int64_t gl_link_ns();
extern "C" long crw_thread_entry(void*);
extern "C" long crw_poll(long, long, long, long);
extern uint32_t* gl_ring_info();
extern uint32_t* audio_ring_info();
static const char* kPackage = "com.yodo1.crossyroad";

static void w(const std::string& p, const std::string& s) { crw_write_file(p.c_str(), s.data(), s.size()); }
static void make_fake_fs(const std::string& root) {
    std::string ci;
    for (int i = 0; i < 4; i++) ci += "processor\t: " + std::to_string(i) + "\nBogoMIPS\t: 48.00\nFeatures\t: fp asimd\nCPU implementer\t: 0x41\nCPU architecture: 8\nCPU variant\t: 0x1\nCPU part\t: 0xd44\nCPU revision\t: 0\n\n";
    w(root + "/proc/cpuinfo", ci + "Hardware\t: wasm\n");
    w(root + "/proc/meminfo", "MemTotal:        4194304 kB\nMemFree:         3145728 kB\nMemAvailable:    3145728 kB\n");
    char b[512]; // main stack bounds, read by pthread_getattr_np (GC root scanning)
    snprintf(b, sizeof b, "1000 (crossyload) R 1 1000 1000 0 -1 0 0 0 0 0 0 0 0 0 20 0 1 0 100 0 0 18446744073709551615 0 0 %lu 0 0 0 0 0 0 0 0 0 17 0 0 0 0 0 0 0 0 0 0 0 0 0 0\n", 0x0a7ff000ul);
    w(root + "/proc/self/stat", b);
    w(root + "/proc/self/maps", "0a000000-0a800000 rw-p 00000000 00:00 0                                  [stack]\n");
    w(root + "/proc/self/status", "Name:\tcrossyload\nVmRSS:\t 500000 kB\nThreads:\t10\n");
    w(root + "/proc/self/cmdline", kPackage);
    std::string cpu = root + "/sys/devices/system/cpu/";
    w(cpu + "possible", "0-3\n"); w(cpu + "present", "0-3\n"); w(cpu + "online", "0-3\n"); w(cpu + "kernel_max", "3\n");
    for (int i = 0; i < 4; i++) {
        std::string d = cpu + "cpu" + std::to_string(i) + "/";
        for (auto n : {"cpuinfo_max_freq", "scaling_max_freq"}) w(d + "cpufreq/" + n, i < 2 ? "2400000\n" : "3200000\n");
        w(d + "cpufreq/cpuinfo_min_freq", "600000\n"); w(d + "online", "1\n"); w(d + "topology/physical_package_id", "0\n"); w(d + "topology/core_id", std::to_string(i) + "\n");
    }
}

static void load_native_image(const char* path) { // debugging on Linux: map the prelinked game image
    struct Seg { uint64_t addr, off, size, mem; } s[64]; uint64_t n;
    int fd = open(path, O_RDONLY);
    if (fd < 0 || read(fd, &n, 8) != 8 || read(fd, s, n * sizeof(Seg)) < 0) { crw_log("cannot load %s", path); exit(1); }
    for (uint64_t i = 0; i < n; i++) {
        uint64_t a = s[i].addr & ~4095ull, e = (s[i].addr + s[i].mem + 4095) & ~4095ull;
        if (mmap((void*)a, e - a, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0) == MAP_FAILED) mprotect((void*)a, e - a, PROT_READ | PROT_WRITE | PROT_EXEC);
        for (uint64_t o = 0; o < s[i].size;) { long r = pread(fd, (void*)(s[i].addr + o), s[i].size - o, s[i].off + o); if (r <= 0) break; o += r; }
        __builtin___clear_cache((char*)s[i].addr, (char*)s[i].addr + s[i].size);
    }
    close(fd);
}

static void post_input(int type, int key, float x, float y) {
    if (type == 5) jni_post_touch(3, 0, x, y); // ACTION_CANCEL
    else if (type < 3) jni_post_touch(type, 0, x, y);
    else jni_post_key(type - 3, key);
}
static void pump_input() {
    CrwBoot* b = CRW_BOOT;
    static bool drop = true; // a wheel turn (a > 0) scrolls lists, but must not start a run or hop in one; true at first as a full queue can lose the down
    uint32_t h = __atomic_load_n(&b->inHead, __ATOMIC_ACQUIRE); if (h - b->inTail > 256) b->inTail = h - 256; // the page overwrote the oldest
    while (b->inTail != __atomic_load_n(&b->inHead, __ATOMIC_ACQUIRE)) {
        CrwInput e = b->in[b->inTail & 255];
        __atomic_store_n(&b->inTail, b->inTail + 1, __ATOMIC_RELEASE);
        bool touch = e.type < 3 || e.type == 5;
        if (e.type == 0) drop = e.a && (game_waiting_for_tap() || game_loading_or_in_run());
        if (touch && drop) continue;
        post_input(e.type, e.a, e.x, e.y);
        if (touch && e.a == 1) break; // needs a frame of its own: Unity merges the moves of a frame
    }
    float S = b->scale; int W = b->width, H = b->height;
    // Unity caches Screen.dpi (swipe distance) until a resize, so a new scale alone sends one too
    if (W != g_window.widthPx || H != g_window.heightPx || S != g_window.scale) { g_window.widthPx = W; g_window.heightPx = H; g_window.scale = S; jni_on_resize(); }
}

extern "C" { extern int crw_perf; extern int64_t crw_main_wait; }
static int64_t cpu_ns() { // time this thread was busy
    timespec t; clock_gettime(crw_native ? CLOCK_THREAD_CPUTIME_ID : CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec - (crw_native ? 0 : crw_main_wait);
}
// CR_INPUT="frame:type:x:y;..." scripted input (same types as CrwInput)
static void scripted_input(int frame) {
    static const char* s = getenv("CR_INPUT"); if (!s) return;
    for (const char* p = s; p && *p; p = strchr(p, ';') ? strchr(p, ';') + 1 : nullptr) { int f, t; float x, y; if (sscanf(p, "%d:%d:%f:%f", &f, &t, &x, &y) == 4 && f == frame) post_input(t, (int)x, x, y); }
}

int main(int argc, char** argv) {
    crw_native = argc > 1 && !strcmp(argv[1], "native");
    extern int crw_tls_ready_set(); crw_tls_ready_set();
    CrwBoot* b = CRW_BOOT;
    if (crw_native) {
        load_native_image(argv[2]);
        mmap(b, 65536, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
        b->width = 1280; b->height = 720; if (const char* z = getenv("CR_SIZE")) sscanf(z, "%dx%d", (int*)&b->width, (int*)&b->height); b->scale = 1; b->hz = 60;
        paths::root = argv[3]; paths::support = argv[4];
        gl_native_stub();
    } else {
        b->threadEntry = (uint32_t)(uintptr_t)&crw_thread_entry;
        paths::root = "/game"; paths::support = "/save";
        b->glRing = (uint32_t)(uintptr_t)gl_ring_info();
        b->audioRing = (uint32_t)(uintptr_t)audio_ring_info();
    }
    crw_perf = getenv("CR_PERF") != nullptr;
    LOGI("runtime up (%s), %dx%d", crw_native ? "native" : "wasm", b->width, b->height);
    paths::libDir = paths::root + "/lib/arm64-v8a";
    paths::apkDir = paths::root + "/apk";
    paths::dataDir = paths::support + "/data/" + kPackage;
    paths::extDir = paths::support + "/sdcard/Android/data/" + kPackage;
    for (auto d : {paths::dataDir + "/files", paths::dataDir + "/cache", paths::extDir + "/files", paths::extDir + "/cache", paths::libDir}) crw_mkdirs(d.c_str());
    if (!crw_native) make_fake_fs("");
    g_window.widthPx = b->width; g_window.heightPx = b->height; g_window.scale = b->scale; g_window.refreshHz = b->hz;

    android_libs_register(); gl_register(); audio_register();
    jni_init();
    remote_config_start();
    int fps = (int)(b->hz + 0.5f);
    il2cpp_set_target_fps(fps);
    pthread_setname_np(pthread_self(), "UnityMain");
    jni_start_unity();
    LOGI("unity started");
    int nframes = 0, maxFrames = getenv("CR_FRAMES") ? atoi(getenv("CR_FRAMES")) : 0;
    uint32_t seen = b->vsync; bool wasHidden = false;
    int64_t slot = 0; const int64_t period = 1000000000LL / std::max(fps, 1);
    for (;;) {
        int64_t ticks = 1;
        if (!crw_native) {
            while (b->vsync == seen) crw_futex_wait(&b->vsync, seen, 100000000);
            ticks = b->vsync - seen; seen = b->vsync;
        } else usleep(8000);
        // Unity's clock: steps of whole refresh periods, locked slowly to real time so that wake-up jitter
        // does not reach deltaTime. A stall resynchronises.
        timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); int64_t now = (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
        slot += ticks * period; int64_t err = now - slot;
        slot = err > 2 * period || err < -2 * period ? now : slot + err / 64;
        if (bool h = b->hidden; h != wasHidden) { wasHidden = h; jni_set_paused(h); if (h) jni_save_prefs(); } // the tab may never come back
        if (wasHidden) continue;
        choreographer_tick(slot);
        pump_input();
        scripted_input(nframes);
        if (crw_perf) {
            static float v[240]; static int n; int64_t c0 = cpu_ns(), w0 = crw_main_wait; uint32_t s0 = gl_sync_count(), l0 = gl_link_count(); int64_t m0 = gl_link_ns();
            if (!jni_render_frame()) break;
            v[n++] = (cpu_ns() - c0) / 1e6f; float waited = (crw_main_wait - w0) / 1e6f;
            if (v[n - 1] + waited > 30) LOGI("hitch: frame %d busy %.1f ms, waited %.1f ms, %u gl syncs, %u programs linked in %.1f ms", nframes, v[n - 1], waited, gl_sync_count() - s0, gl_link_count() - l0, (gl_link_ns() - m0) / 1e6);
            static float (*deltaTime)() = [] { // how evenly the game's clock advances
                auto resolve = (void* (*)(const char*))linker::dlsym(linker::dlopen("libil2cpp.so", 0), "il2cpp_resolve_icall");
                return resolve ? (float (*)())resolve("UnityEngine.Time::get_deltaTime") : nullptr; }();
            static int uneven; if (deltaTime && fabsf(deltaTime() * 1000 - period / 1e6f) > 3) uneven++;
            if (n == 240) { LOGI("perf: deltaTime off by more than 3 ms in %d of 240 frames", uneven); uneven = 0; }
            if (n == 240) { std::sort(v, v + n); float s = 0; for (float x : v) s += x; LOGI("perf: main thread busy ms/frame avg %.2f p50 %.2f p90 %.2f p99 %.2f max %.1f (frame %d)", s / n, v[120], v[216], v[237], v[239], nframes); n = 0; }
        } else if (!jni_render_frame()) break;
        if (++nframes == maxFrames) { LOGI("%d frames done", nframes); _exit(0); }
    }
    LOGI("nativeRender returned false");
    return 0;
}
extern "C" int crw_tls_ready;
int crw_tls_ready_set() { crw_tls_ready = 1; return 1; }
