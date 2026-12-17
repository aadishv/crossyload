// Fake libandroid.so / libmediandk.so: ALooper, AChoreographer, ANativeWindow, ASensor.
#include "common.h"

#include <mcpelauncher/linker.h>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>
#include <time.h>
#include <mutex>
#include <vector>
#include <algorithm>

// ---------------------------------------------------------------- ALooper

typedef int (*ALooper_callbackFunc)(int fd, int events, void* data);
typedef void (*AChoreographer_frameCallback)(long frameTimeNanos, void* data);
typedef void (*AChoreographer_frameCallback64)(int64_t frameTimeNanos, void* data);

enum { ALOOPER_POLL_WAKE = -1, ALOOPER_POLL_CALLBACK = -2, ALOOPER_POLL_TIMEOUT = -3, ALOOPER_POLL_ERROR = -4 };
enum { ALOOPER_EVENT_INPUT = 1, ALOOPER_EVENT_OUTPUT = 2, ALOOPER_EVENT_ERROR = 4, ALOOPER_EVENT_HANGUP = 8 };

static int64_t now_ns() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

struct AChoreographer;

struct ALooper {
    struct FdEntry { int fd, ident, events; ALooper_callbackFunc cb; void* data; };
    std::mutex mtx;
    std::vector<FdEntry> fds;
    int wakePipe[2];
    std::atomic<int> refs{1};
    AChoreographer* choreographer = nullptr;
    ALooper() {
        pipe(wakePipe);
        fcntl(wakePipe[0], F_SETFL, O_NONBLOCK);
        fcntl(wakePipe[1], F_SETFL, O_NONBLOCK);
    }
};

struct AChoreographer {
    struct Cb { AChoreographer_frameCallback cb; AChoreographer_frameCallback64 cb64; void* data; int64_t due; };
    std::mutex mtx;
    std::vector<Cb> pending;
    ALooper* looper;
};

static int64_t frame_ns() { return (int64_t)(1e9 / std::max(30.0f, g_window.refreshHz.load())); }
static thread_local ALooper* t_looper = nullptr;

static ALooper* ALooper_forThread() { return t_looper; }
static ALooper* ALooper_prepare(int) {
    if (!t_looper) t_looper = new ALooper();
    return t_looper;
}
static void ALooper_acquire(ALooper* l) { l->refs++; }
static void ALooper_release(ALooper* l) { l->refs--; }
static void ALooper_wake(ALooper* l) { char c = 1; write(l->wakePipe[1], &c, 1); }

static int ALooper_addFd(ALooper* l, int fd, int ident, int events, ALooper_callbackFunc cb, void* data) {
    std::lock_guard<std::mutex> g(l->mtx);
    for (auto& e : l->fds)
        if (e.fd == fd) { e = {fd, cb ? ALOOPER_POLL_CALLBACK : ident, events, cb, data}; return 1; }
    l->fds.push_back({fd, cb ? ALOOPER_POLL_CALLBACK : ident, events, cb, data});
    ALooper_wake(l);
    return 1;
}
static int ALooper_removeFd(ALooper* l, int fd) {
    std::lock_guard<std::mutex> g(l->mtx);
    auto it = std::remove_if(l->fds.begin(), l->fds.end(), [&](auto& e) { return e.fd == fd; });
    int removed = it != l->fds.end();
    l->fds.erase(it, l->fds.end());
    return removed;
}

static bool run_choreographer(ALooper* l) {
    AChoreographer* c = l->choreographer;
    if (!c) return false;
    int64_t t = now_ns();
    std::vector<AChoreographer::Cb> due;
    {
        std::lock_guard<std::mutex> g(c->mtx);
        for (auto it = c->pending.begin(); it != c->pending.end();) {
            if (it->due <= t) { due.push_back(*it); it = c->pending.erase(it); }
            else ++it;
        }
    }
    int64_t vsync = t - (t % frame_ns());
    for (auto& cb : due) {
        if (cb.cb64) cb.cb64(vsync, cb.data);
        else cb.cb((long)vsync, cb.data);
    }
    return !due.empty();
}

static int64_t next_choreographer_due(ALooper* l) {
    AChoreographer* c = l->choreographer;
    if (!c) return INT64_MAX;
    std::lock_guard<std::mutex> g(c->mtx);
    int64_t best = INT64_MAX;
    for (auto& cb : c->pending) best = std::min(best, cb.due);
    return best;
}

static int ALooper_pollOnce(int timeoutMillis, int* outFd, int* outEvents, void** outData) {
    ALooper* l = t_looper;
    if (!l) return ALOOPER_POLL_ERROR;
    int64_t deadline = timeoutMillis < 0 ? INT64_MAX : now_ns() + (int64_t)timeoutMillis * 1000000;
    for (;;) {
        if (run_choreographer(l)) return ALOOPER_POLL_CALLBACK;
        std::vector<ALooper::FdEntry> entries;
        {
            std::lock_guard<std::mutex> g(l->mtx);
            entries = l->fds;
        }
        std::vector<pollfd> pfds;
        pfds.push_back({l->wakePipe[0], POLLIN, 0});
        for (auto& e : entries) {
            short ev = 0;
            if (e.events & ALOOPER_EVENT_INPUT) ev |= POLLIN;
            if (e.events & ALOOPER_EVENT_OUTPUT) ev |= POLLOUT;
            pfds.push_back({e.fd, ev, 0});
        }
        int64_t now = now_ns();
        int64_t until = std::min(deadline, next_choreographer_due(l));
        int waitMs = until == INT64_MAX ? -1 : (int)std::max<int64_t>(0, (until - now + 999999) / 1000000);
        int r = poll(pfds.data(), pfds.size(), waitMs);
        if (r < 0) {
            if (errno == EINTR) continue;
            return ALOOPER_POLL_ERROR;
        }
        if (r == 0) {
            if (run_choreographer(l)) return ALOOPER_POLL_CALLBACK;
            if (now_ns() >= deadline) return ALOOPER_POLL_TIMEOUT;
            continue;
        }
        if (pfds[0].revents) {
            char buf[64];
            while (read(l->wakePipe[0], buf, sizeof(buf)) > 0) {}
            return ALOOPER_POLL_WAKE;
        }
        bool handledCallback = false;
        for (size_t i = 1; i < pfds.size(); i++) {
            if (!pfds[i].revents) continue;
            auto& e = entries[i - 1];
            int ev = 0;
            if (pfds[i].revents & POLLIN) ev |= ALOOPER_EVENT_INPUT;
            if (pfds[i].revents & POLLOUT) ev |= ALOOPER_EVENT_OUTPUT;
            if (pfds[i].revents & POLLERR) ev |= ALOOPER_EVENT_ERROR;
            if (pfds[i].revents & POLLHUP) ev |= ALOOPER_EVENT_HANGUP;
            if (e.cb) {
                if (!e.cb(e.fd, ev, e.data)) ALooper_removeFd(l, e.fd);
                handledCallback = true;
            } else {
                if (outFd) *outFd = e.fd;
                if (outEvents) *outEvents = ev;
                if (outData) *outData = e.data;
                return e.ident;
            }
        }
        if (handledCallback) return ALOOPER_POLL_CALLBACK;
    }
}

// ---------------------------------------------------------------- AChoreographer

static AChoreographer* AChoreographer_getInstance() {
    ALooper* l = t_looper;
    if (!l) return nullptr;
    if (!l->choreographer) {
        l->choreographer = new AChoreographer();
        l->choreographer->looper = l;
    }
    return l->choreographer;
}
static int64_t next_vsync() {
    int64_t t = now_ns();
    return t - (t % frame_ns()) + frame_ns();
}
static void AChoreographer_postFrameCallback(AChoreographer* c, AChoreographer_frameCallback cb, void* data) {
    std::lock_guard<std::mutex> g(c->mtx);
    c->pending.push_back({cb, nullptr, data, next_vsync()});
}
static void AChoreographer_postFrameCallback64(AChoreographer* c, AChoreographer_frameCallback64 cb, void* data) {
    std::lock_guard<std::mutex> g(c->mtx);
    c->pending.push_back({nullptr, cb, data, next_vsync()});
}

void* looper_prepare_current() { return ALooper_prepare(0); }
void looper_wake(void* l) { if (l) ALooper_wake((ALooper*)l); }
void looper_poll(int timeoutMs) { ALooper_pollOnce(timeoutMs, nullptr, nullptr, nullptr); }
void looper_pump() {
    if (!t_looper) return;
    for (int i = 0; i < 64; i++) {
        int r = ALooper_pollOnce(0, nullptr, nullptr, nullptr);
        if (r == ALOOPER_POLL_TIMEOUT || r == ALOOPER_POLL_ERROR) break;
    }
}

// ---------------------------------------------------------------- ANativeWindow

struct ANativeWindow { int magic = 0x57494e44; };
static ANativeWindow g_nativeWindow;
ANativeWindow* android_native_window() { return &g_nativeWindow; }

static ANativeWindow* ANativeWindow_fromSurface(void* env, void* surface) {
    (void)env;
    return surface ? &g_nativeWindow : nullptr;
}
static void ANativeWindow_acquire(ANativeWindow*) {}
static void ANativeWindow_release(ANativeWindow*) {}
static int32_t ANativeWindow_getWidth(ANativeWindow*) { return g_window.widthPx; }
static int32_t ANativeWindow_getHeight(ANativeWindow*) { return g_window.heightPx; }
static int32_t ANativeWindow_setBuffersGeometry(ANativeWindow*, int32_t, int32_t, int32_t) { return 0; }

// ---------------------------------------------------------------- ASensor (no sensors)

static int g_sensorManager;
static int g_sensorQueue;
static void* ASensorManager_getInstance() { return &g_sensorManager; }
static int ASensorManager_getSensorList(void*, void** list) { if (list) *list = nullptr; return 0; }
static void* ASensorManager_getDefaultSensor(void*, int) { return nullptr; }
static void* ASensorManager_createEventQueue(void*, ALooper*, int, void*, void*) { return &g_sensorQueue; }
static int ASensorManager_destroyEventQueue(void*, void*) { return 0; }
static int ASensorEventQueue_enableSensor(void*, void*) { return -1; }
static int ASensorEventQueue_disableSensor(void*, void*) { return 0; }
static int ASensorEventQueue_setEventRate(void*, void*, int32_t) { return 0; }
static int ASensorEventQueue_hasEvents(void*) { return 0; }
static ssize_t ASensorEventQueue_getEvents(void*, void*, size_t) { return 0; }
static const char* ASensor_getName(void*) { return "none"; }
static const char* ASensor_getVendor(void*) { return "none"; }
static int ASensor_getType(void*) { return 0; }
static float ASensor_getResolution(void*) { return 0; }
static int ASensor_getMinDelay(void*) { return 0; }

#define SYM(name) {#name, (void*)name}

void android_libs_register() {
    linker::load_library("libandroid.so", SymbolMap{
        SYM(ALooper_forThread), SYM(ALooper_prepare), SYM(ALooper_acquire), SYM(ALooper_release),
        SYM(ALooper_wake), SYM(ALooper_addFd), SYM(ALooper_removeFd), SYM(ALooper_pollOnce),
        SYM(AChoreographer_getInstance), SYM(AChoreographer_postFrameCallback), SYM(AChoreographer_postFrameCallback64),
        SYM(ANativeWindow_fromSurface), SYM(ANativeWindow_acquire), SYM(ANativeWindow_release),
        SYM(ANativeWindow_getWidth), SYM(ANativeWindow_getHeight), SYM(ANativeWindow_setBuffersGeometry),
        SYM(ASensorManager_getInstance), SYM(ASensorManager_getSensorList), SYM(ASensorManager_getDefaultSensor),
        SYM(ASensorManager_createEventQueue), SYM(ASensorManager_destroyEventQueue),
        SYM(ASensorEventQueue_enableSensor), SYM(ASensorEventQueue_disableSensor), SYM(ASensorEventQueue_setEventRate),
        SYM(ASensorEventQueue_hasEvents), SYM(ASensorEventQueue_getEvents),
        SYM(ASensor_getName), SYM(ASensor_getVendor), SYM(ASensor_getType), SYM(ASensor_getResolution), SYM(ASensor_getMinDelay),
    });
    linker::load_library("libmediandk.so", SymbolMap{});
}
