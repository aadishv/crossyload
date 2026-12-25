// Shared definitions of the web runtime (arm64 code that is translated to wasm together with the game).
#pragma once
#include <stdint.h>
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif

// Written by the page before start; lives at a fixed guest address.
struct CrwFile { uint32_t name, nameLen, data, size; };
struct CrwInput { int32_t type, a; float x, y; }; // type: touch 0 down, 1 up, 2 move, 5 cancel; key 3 down, 4 up (a = key)
struct CrwBoot {
    uint32_t heapStart, heapEnd;      // free guest memory
    uint32_t files, nfiles;           // CrwFile[]
    volatile int32_t width, height;
    volatile float scale, hz;
    volatile uint32_t vsync;          // incremented per display refresh
    volatile uint32_t inHead, inTail; // input queue
    uint32_t threadEntry;             // filled in by the runtime
    uint32_t glRing, audioRing;       // filled in by the runtime
    int32_t tzOffsetMin;
    uint32_t flags;                   // 1 = log GL errors, 2 = muted
    volatile uint32_t hidden;
    uint32_t pad[13];
    struct CrwInput in[256];
};
#define CRW_BOOT_ADDR 0x10000
#define CRW_BOOT ((struct CrwBoot*)CRW_BOOT_ADDR)
#define CRW_PENDING ((volatile uint32_t*)0x18000)
// 0x19000..0x1a000: locks of translated list pops (POP_LOCKS in xlate)

extern int crw_native; // running directly on Linux (debugging) instead of as wasm

// host calls (svc #n, n != 0)
#define HC(n) static inline long hc_##n(long a, long b, long c, long d) { \
    register long x0 __asm__("x0") = a; register long x1 __asm__("x1") = b; register long x2 __asm__("x2") = c; register long x3 __asm__("x3") = d; \
    __asm__ volatile("svc #" #n : "+r"(x0) : "r"(x1), "r"(x2), "r"(x3) : "memory", "cc"); return x0; }
HC(1) HC(2) HC(3) HC(4) HC(5) HC(6) HC(7) HC(8) HC(9) HC(10) HC(11)
#undef HC
#define h_log(p, n) hc_1((long)(p), (long)(n), 0, 0)
#define h_futex_wait(p, v, ns) hc_2((long)(p), (long)(v), (long)(ns), 0) // 0 woken, 1 value changed, 2 timeout
#define h_futex_wake(p, n) hc_3((long)(p), (long)(n), 0, 0)
#define h_clock(realtime) hc_4(realtime, 0, 0, 0)
#define h_spawn(rec) hc_5((long)(rec), 0, 0, 0)
#define h_exit_thread() hc_6(0, 0, 0, 0)
#define h_exit(code) hc_7(code, 0, 0, 0)
#define h_random(p, n) hc_8((long)(p), (long)(n), 0, 0)
#define h_persist(name, nlen, p, n) hc_9((long)(name), (long)(nlen), (long)(p), (long)(n)) // p == 0: delete
#define h_fetch(req, cap, out, reqlen) hc_10((long)(req), (long)(cap), (long)(out), (long)(reqlen))

#define h_share(p, n, t, tn) hc_11((long)(p), (long)(n), (long)(t), (long)(tn))

void* crw_pages(size_t bytes, size_t align);
void crw_pages_free(void* p, size_t bytes);
void* crw_pages_reserve(size_t bytes);
void crw_pages_commit(void* p, size_t bytes);
void crw_log(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
long crw_futex_wait(volatile uint32_t* a, uint32_t v, int64_t ns);
long crw_futex_wake(volatile uint32_t* a, int n);
void crw_thread_cache_release(void);
void crw_mkdirs(const char* path);
int crw_write_file(const char* path, const void* data, size_t n);
#ifdef __cplusplus
}
#endif
