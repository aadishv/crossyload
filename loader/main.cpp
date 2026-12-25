#include "common.h"

#include <mcpelauncher/linker.h>
#include <libc_shim.h>
#include <minecraft/imported/libm_symbols.h>
#include <minecraft/imported/libz_symbols.h>

#include <dlfcn.h>
#include <math.h>
#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>
#include <cstring>
#include <thread>
#include <mach-o/dyld.h>
#include <limits.h>
#include <algorithm>
#include <pthread/qos.h>
#include <chrono>
#include <condition_variable>
#include <dispatch/dispatch.h>
#include <mutex>
#include <vector>
#include <set>

namespace paths {
    std::string root, support, libDir, apkDir, dataDir, extDir;
}

static const char* kPackage = "com.yodo1.crossyroad";

// Symbols bionic code imports that libc-shim lacks or that need different behaviour.
static int stub_ptrace(long, long, void*, void*) { errno = EPERM; return -1; }
static ssize_t stub_process_vm_readv(int, const void*, unsigned long, const void*, unsigned long, unsigned long) { errno = ENOSYS; return -1; }
static int stub_pthread_setname_np(pthread_t, const char* name) {
    // bionic signature (thread, name); Darwin can only name the current thread.
    if (name) pthread_setname_np(name);
    return 0;
}

void libc_extra_add(SymbolMap& m);

static void add_libc_overrides(SymbolMap& syms) {
    libc_extra_add(syms);
    syms["ptrace"] = (void*)stub_ptrace;
    syms["process_vm_readv"] = (void*)stub_process_vm_readv;
    syms["pthread_setname_np"] = (void*)stub_pthread_setname_np;
}

static void load_host_library(const char* name, const char* hostPath, const char** names, SymbolMap extra = {}) {
    void* h = dlopen(hostPath, RTLD_LAZY);
    if (!h) { LOGE("dlopen %s failed: %s", hostPath, dlerror()); abort(); }
    std::set<std::string> all;
    for (int i = 0; names[i]; i++) all.insert(names[i]);
    for (auto& n : all) {
        // Skip long-double variants: Android arm64 long double is binary128, Darwin's is double.
        if (n.size() > 1 && n.back() == 'l' && all.count(n.substr(0, n.size() - 1))) continue;
        if (void* p = dlsym(h, n.c_str())) extra.emplace(n, p);
    }
    linker::load_library(name, extra);
}

static void load_libraries() {
    linker::init();

    SymbolMap libc;
    for (auto const& s : shim::get_shimmed_symbols()) libc[s.name] = s.value;
    add_libc_overrides(libc);
    if (getenv("DUMP_LIBC_SYMS")) {
        FILE* f = fopen(getenv("DUMP_LIBC_SYMS"), "w");
        for (auto& e : libc) fprintf(f, "%s\n", e.first.c_str());
        for (int i = 0; libm_symbols[i]; i++) fprintf(f, "%s\n", libm_symbols[i]);
        for (int i = 0; libz_symbols[i]; i++) fprintf(f, "%s\n", libz_symbols[i]);
        fclose(f);
    }

    load_host_library("libm.so", "/usr/lib/libm.dylib", libm_symbols,
                      SymbolMap{{"sincos", (void*)__sincos}, {"sincosf", (void*)__sincosf}});
    std::vector<mcpelauncher_hook_t> hooks;
    for (auto& e : libc) hooks.push_back({e.first.c_str(), e.second});
    hooks.push_back({nullptr, nullptr});
    android_dlextinfo ext{};
    ext.flags = ANDROID_DLEXT_MCPELAUNCHER_HOOKS;
    ext.mcpelauncher_hooks = hooks.data();
    std::string compat = paths::root + "/compat/";
    if (!linker::dlopen_ext((compat + "libc.so").c_str(), 0, &ext)) {
        LOGE("compat libc.so: %s", linker::dlerror());
        abort();
    }
    if (!linker::dlopen((compat + "liblog.so").c_str(), 0)) {
        LOGE("compat liblog.so: %s", linker::dlerror());
        abort();
    }
    load_host_library("libz.so", "/usr/lib/libz.dylib", libz_symbols);

    android_libs_register();
    egl_gles_register(paths::root + "/angle");
    audio_register();
    linker::update_LD_LIBRARY_PATH(paths::libDir.c_str());
}

static void mkdirs(const std::string& p) {
    std::string cur;
    for (size_t i = 0; i <= p.size(); i++) {
        if (i == p.size() || p[i] == '/') {
            if (!cur.empty()) mkdir(cur.c_str(), 0755);
        }
        if (i < p.size()) cur += p[i];
    }
}

void il2cpp_set_target_fps(int fps);
static double g_startSecs = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
void hitch_profiler_start();
void hitch_frame_begin();
void hitch_frame_end();
void choreographer_tick(int64_t vsyncNs);

// Input wakes the pacer early. A dispatch semaphore rather than
// std::condition_variable: libc++ throws (and aborts the game thread) on any
// unexpected pthread_cond_timedwait error, which was seen in the wild.
static dispatch_semaphore_t g_paceSem = dispatch_semaphore_create(0);
static std::atomic<bool> g_inputWake{false};
static thread_local bool t_isGameThread = false;

void frame_pacer_wake() {
    if (t_isGameThread) return;
    if (!g_inputWake.exchange(true, std::memory_order_acq_rel)) dispatch_semaphore_signal(g_paceSem);
}

// We drive frames ourselves (swap interval 0) so input is sampled immediately
// before each frame instead of waiting behind a blocking vsync in eglSwapBuffers.
static void game_thread() {
    t_isGameThread = true;
    pthread_setname_np("UnityMain");
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    const char* fixedFps = getenv("CR_FPS");
    auto wantedFps = [&] { return fixedFps ? atoi(fixedFps) : (int)(g_window.refreshHz + 0.5f); };
    int fps = wantedFps();
    il2cpp_set_target_fps(fps);
    LOGI("frame pacing: %d fps", fps);
    jni_start_unity();
    hitch_profiler_start();
    using clock = std::chrono::steady_clock;
    auto period = std::chrono::nanoseconds(1000000000LL / std::max(fps, 1));
    auto minGap = std::chrono::microseconds(1500);
    auto spinTail = std::chrono::microseconds(300);
    auto next = clock::now();
    auto lastStart = next - period;
    for (;;) {
        if (int f = wantedFps(); f != fps) { // the window moved to another display
            fps = f;
            period = std::chrono::nanoseconds(1000000000LL / std::max(fps, 1));
            il2cpp_set_target_fps(fps);
            LOGI("frame pacing: %d fps", fps);
        }
        // Sleep on a condition variable until shortly before the next frame, or
        // wake immediately when fresh key/touch input arrives (after minGap).
        auto earliest = lastStart + minGap;
        auto now = clock::now();
        bool wokeEarly = false;
        if (now < next) {
            auto wakeAt = next - spinTail;
            // Stale signals (already-consumed wakes) just cost one extra loop.
            while (!(wokeEarly = g_inputWake.load(std::memory_order_acquire)) && (now = clock::now()) < wakeAt) {
                int64_t ns = std::chrono::duration_cast<std::chrono::nanoseconds>(wakeAt - now).count();
                dispatch_semaphore_wait(g_paceSem, dispatch_time(DISPATCH_TIME_NOW, ns));
            }
            if (wokeEarly) {
                while (clock::now() < earliest) {
                    std::this_thread::sleep_until(earliest);
                }
            } else {
                while (clock::now() < next) {
                    if (g_inputWake.load(std::memory_order_acquire) && clock::now() >= earliest) {
                        wokeEarly = true;
                        break;
                    }
                }
            }
        }
        g_inputWake.store(false, std::memory_order_relaxed);
        auto t0 = clock::now();
        lastStart = t0;
        // Unity's clock follows this frame's slot on the display grid, not its actual
        // start (which input wakes move around), so motion advances evenly.
        auto slot = t0 > next + period / 2 ? t0 : next;
        choreographer_tick(std::chrono::duration_cast<std::chrono::nanoseconds>(slot.time_since_epoch()).count());
        if (t0 > next + period / 2) next = t0 + period; // fell behind: don't flood back-to-back frames
        else next += period;
        auto maxNext = t0 + period + period / 2;
        if (next > maxNext) next = maxNext; // don't accumulate multi-frame gaps on rapid consecutive wakes
        hitch_frame_begin();
        bool ok = jni_render_frame();
        hitch_frame_end();
        if (!ok) break;
        auto dt = std::chrono::duration<double, std::milli>(clock::now() - t0).count();
        if (dt > 3.0 * 1000.0 / fps) LOGW("hitch: frame took %.1f ms (t=%.1fs)", dt, std::chrono::duration<double>(clock::now().time_since_epoch()).count() - g_startSecs);
    }
    LOGI("nativeRender returned false, quitting");
    window_request_quit();
}

static void write_file(const std::string& path, const std::string& content) {
    auto slash = path.rfind('/');
    mkdirs(path.substr(0, slash));
    FILE* f = fopen(path.c_str(), "w");
    if (f) { fwrite(content.data(), 1, content.size(), f); fclose(f); }
}

// Android code reads CPU/memory topology from procfs/sysfs; give it a plausible 8-core phone.
static void make_fake_fs(const std::string& root) {
    std::string cpuinfo;
    for (int i = 0; i < 8; i++) {
        cpuinfo += "processor\t: " + std::to_string(i) + "\nBogoMIPS\t: 48.00\n"
                   "Features\t: fp asimd evtstrm aes pmull sha1 sha2 crc32 atomics fphp asimdhp cpuid asimdrdm lrcpc dcpop asimddp\n"
                   "CPU implementer\t: 0x41\nCPU architecture: 8\nCPU variant\t: 0x1\nCPU part\t: 0xd44\nCPU revision\t: 0\n\n";
    }
    cpuinfo += "Hardware\t: Apple M\n";
    write_file(root + "/proc/cpuinfo", cpuinfo);
    write_file(root + "/proc/meminfo", "MemTotal:       16777216 kB\nMemFree:         8388608 kB\nMemAvailable:    8388608 kB\n");
    std::string cpu = root + "/sys/devices/system/cpu/";
    write_file(cpu + "possible", "0-7\n");
    write_file(cpu + "present", "0-7\n");
    write_file(cpu + "online", "0-7\n");
    write_file(cpu + "kernel_max", "7\n");
    for (int i = 0; i < 8; i++) {
        std::string d = cpu + "cpu" + std::to_string(i) + "/";
        std::string freq = i < 4 ? "2400000\n" : "3200000\n";
        write_file(d + "cpufreq/cpuinfo_max_freq", freq);
        write_file(d + "cpufreq/scaling_max_freq", freq);
        write_file(d + "cpufreq/cpuinfo_min_freq", "600000\n");
        write_file(d + "online", "1\n");
        write_file(d + "topology/physical_package_id", "0\n");
        write_file(d + "topology/core_id", std::to_string(i) + "\n");
    }
}

void crash_install();
void shader_cache_seed();
void remote_config_start();

int main(int argc, char** argv) {
    if (!getenv("CR_NO_CRASH_HANDLER")) crash_install();
    // Resources: inside the .app bundle if present, else the dev tree.
    {
        char exe[PATH_MAX];
        uint32_t sz = sizeof exe;
        std::string bundled;
        if (_NSGetExecutablePath(exe, &sz) == 0) {
            char real[PATH_MAX];
            if (realpath(exe, real)) {
                std::string d = real;
                d = d.substr(0, d.rfind('/'));
                bundled = d + "/../Resources/game";
            }
        }
        struct stat st;
        if (getenv("CR_GAME_ROOT")) paths::root = getenv("CR_GAME_ROOT");
        else if (!bundled.empty() && stat((bundled + "/lib").c_str(), &st) == 0) paths::root = bundled;
        else paths::root = GAME_ROOT;
    }
    paths::support = getenv("CR_DATA") ? getenv("CR_DATA") : std::string(getenv("HOME")) + "/Library/Application Support/Crossyload";
    // When launched from Finder there is no terminal: log to ~/Library/Logs.
    if (!isatty(2) && !getenv("CR_LOG_STDERR")) {
        std::string log = std::string(getenv("HOME")) + "/Library/Logs/Crossyload.log";
        freopen(log.c_str(), "w", stderr);
        setvbuf(stderr, nullptr, _IOLBF, 0);
    }
    paths::libDir = paths::root + "/lib/arm64-v8a";
    paths::apkDir = paths::root + "/apk";
    paths::dataDir = paths::support + "/data/" + kPackage;
    paths::extDir = paths::support + "/sdcard/Android/data/" + kPackage;
    mkdirs(paths::dataDir + "/files");
    mkdirs(paths::dataDir + "/cache");
    mkdirs(paths::extDir + "/files");
    mkdirs(paths::extDir + "/cache");

    std::string fake = paths::support + "/fakefs";
    make_fake_fs(fake);
    shim::rewrite_filesystem_access = {
        {"/proc/cpuinfo", fake + "/proc/cpuinfo"},
        {"/proc/meminfo", fake + "/proc/meminfo"},
        {"/sys/devices/system/cpu", fake + "/sys/devices/system/cpu"},
        {std::string("/data/data/") + kPackage, paths::dataDir},
        {std::string("/data/user/0/") + kPackage, paths::dataDir},
        {std::string("/storage/emulated/0/Android/data/") + kPackage, paths::extDir},
    };

    shader_cache_seed();

    int ww = 1280, wh = 800;
    if (const char* w = getenv("CR_WINDOW")) sscanf(w, "%dx%d", &ww, &wh);
    if (!window_create(ww, wh)) return 1;
    load_libraries();
    jni_init();
    remote_config_start();

    std::thread(game_thread).detach();

    // CR_KEYS="sec:+19;sec:-19" scripted key down(+)/up(-) with android keycodes (testing)
    if (const char* keys = getenv("CR_KEYS")) {
        std::string spec = keys;
        std::thread([spec] {
            auto start = std::chrono::steady_clock::now();
            size_t pos = 0;
            while (pos < spec.size()) {
                size_t end = spec.find(';', pos);
                std::string item = spec.substr(pos, end == std::string::npos ? std::string::npos : end - pos);
                pos = end == std::string::npos ? spec.size() : end + 1;
                double t; char sign; int code;
                if (sscanf(item.c_str(), "%lf:%c%d", &t, &sign, &code) != 3) continue;
                std::this_thread::sleep_until(start + std::chrono::milliseconds((int64_t)(t * 1000)));
                jni_post_key(sign == '+' ? 0 : 1, code);
            }
        }).detach();
    }
    // CR_TAPS="sec:x,y;sec:x,y;sec:x,y>x2,y2" scripted touches (pixels) for automated testing
    if (const char* taps = getenv("CR_TAPS")) {
        std::string spec = taps;
        std::thread([spec] {
            auto start = std::chrono::steady_clock::now();
            size_t pos = 0;
            while (pos < spec.size()) {
                size_t end = spec.find(';', pos);
                std::string item = spec.substr(pos, end == std::string::npos ? std::string::npos : end - pos);
                pos = end == std::string::npos ? spec.size() : end + 1;
                double t; float x, y, x2 = -1, y2 = -1;
                if (sscanf(item.c_str(), "%lf:%f,%f>%f,%f", &t, &x, &y, &x2, &y2) < 3) continue;
                std::this_thread::sleep_until(start + std::chrono::milliseconds((int64_t)(t * 1000)));
                LOGI("scripted touch %.1f,%.1f", x, y);
                jni_post_touch(0, 0, x, y);
                if (x2 >= 0) {
                    for (int i = 1; i <= 5; i++) {
                        std::this_thread::sleep_for(std::chrono::milliseconds(16));
                        jni_post_touch(2, 0, x + (x2 - x) * i / 5, y + (y2 - y) * i / 5);
                    }
                    x = x2; y = y2;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(80));
                jni_post_touch(1, 0, x, y);
            }
        }).detach();
    }
    window_run_event_loop();
    return 0;
}
