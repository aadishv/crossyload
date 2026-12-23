// Page allocator over the free guest memory + a thread-caching malloc replacing bionic's scudo
// (whose multi-gigabyte reservations do not fit a 32-bit address space).
#include "crw.h"
#include <string.h>
#include <errno.h>
#include <sys/mman.h>
#include <sys/auxv.h>

#define PG 4096ul
#define NPG (1u << 20)
static uint8_t st[NPG]; // 0 free+zero, 1 used, 2 free+dirty, 3 reserved (PROT_NONE) never touched, 5 reserved+dirty
static uint32_t lo, hi, rover;
static volatile int lk;
static inline void lock(volatile int* l) { int n = 0; while (__atomic_exchange_n(l, 1, __ATOMIC_ACQUIRE)) { if (++n > 64) crw_futex_wait((volatile uint32_t*)l, 1, 200000); } }
static inline void unlock(volatile int* l) { __atomic_store_n(l, 0, __ATOMIC_RELEASE); }

static void init(void) {
    if (getauxval(33 /*AT_SYSINFO_EHDR*/)) crw_native = 1; // a real kernel
    if (crw_native) {
        lo = 0x0a000000 / PG; hi = 0x60000000 / PG;
        register long x8 __asm__("x8") = 222; register long x0 __asm__("x0") = lo * PG; register long x1 __asm__("x1") = (hi - lo) * PG;
        register long x2 __asm__("x2") = 3; register long x3 __asm__("x3") = 0x4032 /*NORESERVE|FIXED|ANON|PRIVATE*/; register long x4 __asm__("x4") = -1; register long x5 __asm__("x5") = 0;
        __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5) : "memory");
    } else { lo = (CRW_BOOT->heapStart + PG - 1) / PG; hi = CRW_BOOT->heapEnd / PG; }
    rover = lo;
}
static uint32_t find(uint32_t from, uint32_t to, uint32_t n, uint32_t al) {
    uint32_t p = (from + al - 1) & ~(al - 1);
    while (p + n <= to) {
        uint32_t k = 0;
        while (k < n && !(st[p + k] & 1)) k++;
        if (k == n) return p;
        p = (p + k + 1 + al - 1) & ~(al - 1);
    }
    return 0;
}
// Unity (patched to 64 MB heap regions, see ../patch_lib.py) reserves 128 MB - 1 page to carve out one aligned region and unmaps the rest right away.
// Hand out an aligned slot from the top instead and ignore the unmap of the part that was never reserved.
#define SLOT (64u << 20)
static uint32_t phantom[32][2]; // {first page, pages} still to be unmapped by the caller
static void* slot(size_t bytes) {
    uint32_t n = SLOT / PG;
    for (uint32_t p = (hi & ~(n - 1)) - n; p >= lo && p < hi; p -= n) {
        uint32_t k = 0; while (k < n && !(st[p + k] & 1)) k++;
        if (k < n) continue;
        for (k = 0; k < n; k++) st[p + k] = st[p + k] == 2 ? 5 : 3;
        for (int i = 0; i < 32; i++) if (!phantom[i][1]) { phantom[i][0] = p + n; phantom[i][1] = bytes / PG - n; break; }
        return (void*)((uintptr_t)p * PG);
    }
    return 0;
}
static void* pages(size_t bytes, size_t align, int reserve) {
    uint32_t n = (bytes + PG - 1) / PG, al = align > PG ? align / PG : 1;
    lock(&lk);
    if (!hi) init();
    if (reserve && bytes > SLOT && bytes < 2ul * SLOT) { void* q = slot(bytes); if (q) { unlock(&lk); return q; } }
    uint32_t p = find(rover, hi, n, al);
    if (!p) p = find(lo, hi, n, al);
    if (!p) { unlock(&lk); crw_log("[mem] out of guest memory: %zu bytes", bytes); return 0; }
    rover = p + n;
    uint32_t i = 0;
    if (reserve) { for (; i < n; i++) st[p + i] = st[p + i] == 2 ? 5 : 3; }
    while (i < n) { // zero dirty runs
        if (st[p + i] == 2) { uint32_t j = i; while (j < n && st[p + j] == 2) st[p + j++] = 1; memset((void*)((uintptr_t)(p + i) * PG), 0, (j - i) * PG); i = j; }
        else st[p + i++] = 1;
    }
    unlock(&lk);
    return (void*)((uintptr_t)p * PG);
}
void* crw_pages(size_t bytes, size_t align) { return pages(bytes, align, 0); }
void* crw_pages_reserve(size_t bytes) { return pages(bytes, PG, 1); }
// mprotect() making reserved pages usable
void crw_pages_commit(void* a, size_t bytes) {
    uint32_t p = (uintptr_t)a / PG, e = p + (bytes + PG - 1) / PG;
    lock(&lk);
    if (p >= lo && e <= hi) for (uint32_t i = p; i < e; i++) { if (st[i] == 5) memset((void*)((uintptr_t)i * PG), 0, PG); if (st[i] & 1) st[i] = 1; }
    unlock(&lk);
}
static int all_zero(const uint64_t* p) { uint64_t v = 0; for (int i = 0; i < 512; i += 8) { v |= p[i] | p[i + 1] | p[i + 2] | p[i + 3] | p[i + 4] | p[i + 5] | p[i + 6] | p[i + 7]; if (v) return 0; } return 1; }
void crw_pages_free(void* a, size_t bytes) {
    uint32_t p = (uintptr_t)a / PG, n = (bytes + PG - 1) / PG;
    int big = bytes >= 4u << 20; // large regions are often untouched: keep them clean so reuse does not commit them
    lock(&lk);
    for (int i = 0; i < 32; i++) if (phantom[i][1] == n && phantom[i][0] == p) { phantom[i][1] = 0; unlock(&lk); return; }
    if (p >= lo && p + n <= hi) {
        for (uint32_t i = p; i < p + n; i++) st[i] = st[i] == 3 || st[i] == 0 ? 0 : st[i] == 1 && big && all_zero((void*)((uintptr_t)i * PG)) ? 0 : 2;
        if (p < rover) rover = p;
    }
    unlock(&lk);
}

// ---------------------------------------------------------------- malloc
#define NC 56
#define MAXSMALL 32768u
#define GR 65536ul
typedef struct Cache { void* head[NC]; uint32_t cnt[NC]; struct Cache* next; } Cache;
static struct { volatile int lk; void* head; } central[NC];
static uint8_t gcls[65536], goff[65536]; // per 64K granule: class+1 (255 = large), granule offset inside its span
static uint32_t gsize[65536];            // large: bytes
static Cache* pool; static volatile int poolLk;
static __thread Cache* tc;
static Cache early; // before TLS is up
extern int crw_tls_ready;

static inline uint32_t csize(uint32_t c) { if (c < 32) return (c + 1) * 16; uint32_t k = c - 32; return (512u << (k / 4)) + ((128u << (k / 4)) * (k % 4 + 1)); }
static inline uint32_t cls(size_t n) {
    if (n <= 512) return n ? (uint32_t)(n - 1) / 16 : 0;
    uint32_t e = 31 - __builtin_clz((uint32_t)n - 1); // 2^e < n <= 2^(e+1), e >= 9
    return 32 + (e - 9) * 4 + (((uint32_t)n - 1 - (1u << e)) >> (e - 2));
}
static inline uint32_t batch(uint32_t sz) { uint32_t b = 8192 / sz; return b < 2 ? 2 : b > 64 ? 64 : b; }
static Cache* getc_(void) {
    if (!crw_tls_ready) return &early;
    Cache* c = tc;
    if (c) return c;
    lock(&poolLk);
    c = pool; if (c) pool = c->next;
    unlock(&poolLk);
    if (!c) c = (Cache*)crw_pages(sizeof(Cache), PG);
    return tc = c;
}
void crw_thread_cache_release(void) {
    if (!crw_tls_ready || !tc) return;
    lock(&poolLk); tc->next = pool; pool = tc; tc = 0; unlock(&poolLk);
}
static void* refill(Cache* c, uint32_t k) {
    uint32_t sz = csize(k), n = batch(sz);
    lock(&central[k].lk);
    if (!central[k].head) {
        size_t span = sz <= 4096 ? GR : 4 * GR;
        char* s = (char*)crw_pages(span, GR);
        if (!s) { unlock(&central[k].lk); return 0; }
        for (size_t g = 0; g < span / GR; g++) { gcls[((uintptr_t)s >> 16) + g] = k + 1; goff[((uintptr_t)s >> 16) + g] = g; }
        void* h = 0;
        for (size_t o = span / sz; o-- > 0;) { *(void**)(s + o * sz) = h; h = s + o * sz; }
        central[k].head = h;
    }
    void* first = central[k].head; void* p = first; uint32_t i = 1;
    while (i < n && *(void**)p) { p = *(void**)p; i++; }
    central[k].head = *(void**)p;
    unlock(&central[k].lk);
    *(void**)p = 0;
    c->head[k] = *(void**)first; c->cnt[k] = i - 1;
    return first;
}
static void* large(size_t n, size_t al) {
    size_t b = (n + PG - 1) & ~(PG - 1);
    char* p = (char*)crw_pages((b + GR - 1) & ~(GR - 1), al > GR ? al : GR);
    if (!p) return 0;
    gcls[(uintptr_t)p >> 16] = 255; gsize[(uintptr_t)p >> 16] = b;
    return p;
}
void* malloc(size_t n) {
    if (n > MAXSMALL) { void* p = n > 0xf0000000ul ? 0 : large(n, GR); if (!p) errno = ENOMEM; return p; }
    uint32_t k = cls(n); Cache* c = getc_();
    void* p = c->head[k];
    if (p) { c->head[k] = *(void**)p; c->cnt[k]--; return p; }
    return refill(c, k);
}
static inline void* base_of(void* p, uint32_t g, uint32_t* k) {
    *k = gcls[g] - 1; uintptr_t s = ((uintptr_t)(g - goff[g])) << 16; uint32_t sz = csize(*k);
    return (void*)(s + ((uint32_t)((uintptr_t)p - s) / sz) * sz);
}
void free(void* p) {
    if (!p) return;
    uint32_t g = (uintptr_t)p >> 16;
    if (g > 65535 || !gcls[g]) { crw_log("free(%p): not a heap pointer", p); return; }
    if (gcls[g] == 255) { size_t b = gsize[g]; gcls[g] = 0; crw_pages_free(p, (b + GR - 1) & ~(GR - 1)); return; }
    uint32_t k; p = base_of(p, g, &k);
    Cache* c = getc_();
    *(void**)p = c->head[k]; c->head[k] = p;
    uint32_t n = batch(csize(k));
    if (++c->cnt[k] >= 2 * n) {
        void* f = c->head[k]; void* l = f;
        for (uint32_t i = 1; i < n; i++) l = *(void**)l;
        c->head[k] = *(void**)l; c->cnt[k] -= n;
        lock(&central[k].lk); *(void**)l = central[k].head; central[k].head = f; unlock(&central[k].lk);
    }
}
size_t malloc_usable_size(const void* p) {
    if (!p) return 0;
    uint32_t g = (uintptr_t)p >> 16;
    if (gcls[g] == 255) return gsize[g];
    uint32_t k; void* b = base_of((void*)p, g, &k);
    return csize(k) - ((char*)p - (char*)b);
}
void* calloc(size_t a, size_t b) {
    size_t n;
    if (__builtin_mul_overflow(a, b, &n)) { errno = ENOMEM; return 0; }
    void* p = malloc(n);
    if (p && n <= MAXSMALL) memset(p, 0, n);
    return p;
}
void* realloc(void* p, size_t n) {
    if (!p) return malloc(n);
    if (!n) { free(p); return 0; }
    size_t u = malloc_usable_size(p);
    if (n <= u && (n >= u / 2 || u < 128)) return p;
    void* q = malloc(n);
    if (!q) return 0;
    memcpy(q, p, n < u ? n : u); free(p);
    return q;
}
void* memalign(size_t al, size_t n) {
    if (al <= 16) return malloc(n);
    if (n + al > MAXSMALL) return large(n, al);
    char* p = (char*)malloc(n + al - 1);
    return p ? (void*)(((uintptr_t)p + al - 1) & ~(al - 1)) : 0;
}
int posix_memalign(void** o, size_t al, size_t n) { void* p = memalign(al, n); if (!p) return ENOMEM; *o = p; return 0; }
void* aligned_alloc(size_t al, size_t n) { return memalign(al, n); }
void* valloc(size_t n) { return memalign(4096, n); }
void* pvalloc(size_t n) { return memalign(4096, (n + 4095) & ~4095ul); }
void* reallocarray(void* p, size_t a, size_t b) { size_t n; if (__builtin_mul_overflow(a, b, &n)) { errno = ENOMEM; return 0; } return realloc(p, n); }
struct mi { size_t v[10]; };
struct mi mallinfo(void) { struct mi m = {{0}}; return m; }
int mallopt(int a, int b) { (void)a; (void)b; return 1; }
int malloc_info(int o, void* f) { (void)o; (void)f; return -1; }
