// Linux/arm64 syscalls for the translated program. In wasm every `svc #0` lands in crw_syscall();
// when the same ELF runs natively (debugging) the kernel serves them instead.
#include "crw.h"
#include <asm/unistd.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/futex.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/utsname.h>
#include <sys/vfs.h>
#include <time.h>
#include <unistd.h>
#include <algorithm>
#include <map>
#include <new>
#include <string>
#include <vector>

extern "C" {
int crw_perf = 0; int64_t crw_main_wait = 0; // main thread time spent blocked (CR_PERF=1)
int crw_native = 0;
int crw_tls_ready = 0;
}
static bool is_native() { return crw_native; }

extern "C" void crw_log(const char* fmt, ...) {
    char b[2048];
    va_list ap; va_start(ap, fmt);
    int n = vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if (n >= (int)sizeof b) n = sizeof b - 1;
    if (is_native()) { b[n < (int)sizeof b - 1 ? n++ : n - 1] = '\n'; write(2, b, n); }
    else h_log(b, n);
}

// ------------------------------------------------------------------ threads
struct Rec {
    volatile uint32_t tid;          // 0 = free slot
    volatile uint32_t pending;      // signal bits (signal n -> bit n-1), only 1..32
    uint64_t mask;
    volatile uint32_t waitAddr;     // address this thread is (about to be) blocked on
    volatile uint32_t sleepWord;
    int* clearTid;
    void* stack; void* tls; int (*fn)(void*); void* arg;
    uint32_t inHandler;
    char name[16];
};
static Rec g_recs[512];
static volatile uint32_t g_nextTid = 1001;
static __thread Rec* t_rec;
static inline Rec* me() {
    if (!crw_tls_ready) return &g_recs[0];
    Rec* r = t_rec;
    return r ? r : &g_recs[0];
}
struct KSigaction { void* handler; unsigned long flags; void* restorer; uint64_t mask; };
static KSigaction g_act[65];

static inline void aincr(volatile uint32_t* p, int d) { __atomic_fetch_add(p, d, __ATOMIC_SEQ_CST); }

// The interrupted thread's callee-saved registers may hold the only reference to a GC object:
// spill them into this frame, which the collector scans.
static __attribute__((noinline)) void run_handler(Rec* r, int sig) {
    uint64_t regs[12];
    __asm__ volatile("stp x19,x20,[%0]\n stp x21,x22,[%0,#16]\n stp x23,x24,[%0,#32]\n stp x25,x26,[%0,#48]\n stp x27,x28,[%0,#64]\n str x29,[%0,#80]" : : "r"(regs) : "memory");
    KSigaction a = g_act[sig];
    if (a.handler == SIG_DFL || a.handler == SIG_IGN || a.handler == SIG_ERR) return;
    uint64_t old = r->mask;
    r->mask |= a.mask | (1ull << (sig - 1));
    siginfo_t si; memset(&si, 0, sizeof si); si.si_signo = sig; si.si_code = SI_TKILL;
    static __thread uint8_t uc[4560] __attribute__((aligned(16)));
    if (a.flags & SA_SIGINFO) ((void (*)(int, siginfo_t*, void*))a.handler)(sig, &si, uc);
    else ((void (*)(int))a.handler)(sig);
    r->mask = old;
    __asm__ volatile("" : : "r"(regs) : "memory");
}
static bool deliver() {
    Rec* r = me();
    bool any = false;
    for (;;) {
        uint32_t p = __atomic_load_n(&r->pending, __ATOMIC_SEQ_CST) & ~(uint32_t)r->mask;
        if (!p) return any;
        int b = __builtin_ctz(p);
        __atomic_fetch_and(&r->pending, ~(1u << b), __ATOMIC_SEQ_CST);
        aincr(CRW_PENDING, -1);
        any = true;
        run_handler(r, b + 1);
    }
}
extern "C" long crw_poll(long, long, long, long) {
    int e = errno;
    // argument registers of the interrupted function that live in globals must survive the handler
    uint64_t x[5]; __uint128_t v[8];
    __asm__ volatile("stp x4,x5,[%0]\n stp x6,x7,[%0,#16]\n str x8,[%0,#32]\n stp q0,q1,[%1]\n stp q2,q3,[%1,#32]\n stp q4,q5,[%1,#64]\n stp q6,q7,[%1,#96]" : : "r"(x), "r"(v) : "memory");
    deliver();
    errno = e;
    __asm__ volatile("ldp x4,x5,[%0]\n ldp x6,x7,[%0,#16]\n ldr x8,[%0,#32]\n ldp q0,q1,[%1]\n ldp q2,q3,[%1,#32]\n ldp q4,q5,[%1,#64]\n ldp q6,q7,[%1,#96]" : : "r"(x), "r"(v) : "memory", "x4", "x5", "x6", "x7", "x8", "v0", "v1", "v2", "v3", "v4", "v5", "v6", "v7");
    return 0;
}

// interruptible wait: 0 woken (maybe spuriously), 1 changed, 2 timeout, 3 interrupted by a handler
static long wait_int(volatile uint32_t* a, uint32_t v, int64_t ns) {
    Rec* r = me();
    __atomic_store_n(&r->waitAddr, (uint32_t)(uintptr_t)a, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&r->pending, __ATOMIC_SEQ_CST) & ~(uint32_t)r->mask) { r->waitAddr = 0; deliver(); return 3; }
    bool mainT = r == &g_recs[0] && crw_perf; int64_t t0 = mainT ? h_clock(0) : 0;
    long k = h_futex_wait(a, v, ns);
    if (mainT) crw_main_wait += h_clock(0) - t0;
    __atomic_store_n(&r->waitAddr, 0, __ATOMIC_SEQ_CST);
    if (r->pending && deliver()) return 3;
    return k;
}
extern "C" long crw_futex_wait(volatile uint32_t* a, uint32_t v, int64_t ns) {
    if (is_native()) {
        timespec ts{ns / 1000000000, ns % 1000000000};
        long k = syscall(__NR_futex, a, FUTEX_WAIT, v, ns < 0 ? nullptr : &ts, 0, 0);
        return k == 0 ? 0 : errno == ETIMEDOUT ? 2 : 1;
    }
    return wait_int(a, v, ns);
}
extern "C" long crw_futex_wake(volatile uint32_t* a, int n) {
    if (is_native()) return syscall(__NR_futex, a, FUTEX_WAKE, n, 0, 0, 0);
    return h_futex_wake(a, n);
}

extern "C" long crw_thread_entry(Rec* r) {
    t_rec = r;
    r->fn(r->arg);
    return 0;
}
// replaces bionic's assembly clone(): the child starts in a fresh worker
extern "C" pid_t __real_bionic_clone(uint32_t, void*, int*, void*, int*, int (*)(void*), void*);
extern "C" long crw_clone(uint32_t flags, void* stack, int* ptid, void* tls, int* ctid, int (*fn)(void*), void* arg) {
    Rec* r = nullptr;
    for (int i = 1; i < 512; i++) {
        uint32_t z = 0;
        if (g_recs[i].tid == 0 && __atomic_compare_exchange_n(&g_recs[i].tid, &z, ~0u, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) { r = &g_recs[i]; break; }
    }
    if (!r) return -EAGAIN;
    uint32_t tid = __atomic_fetch_add(&g_nextTid, 1, __ATOMIC_SEQ_CST);
    r->pending = 0; r->mask = me()->mask; r->waitAddr = 0; r->inHandler = 0;
    r->clearTid = flags & CLONE_CHILD_CLEARTID ? ctid : nullptr;
    r->stack = stack; r->tls = tls; r->fn = fn; r->arg = arg;
    if (flags & CLONE_PARENT_SETTID) *ptid = tid;
    if (flags & CLONE_CHILD_SETTID) *ctid = tid;
    __atomic_store_n(&r->tid, tid, __ATOMIC_SEQ_CST);
    h_spawn(r);
    return tid;
}
static long thread_exit(void* stack, size_t size) {
    Rec* r = me();
    crw_thread_cache_release();
    uint32_t p = __atomic_exchange_n(&r->pending, 0, __ATOMIC_SEQ_CST);
    while (p) { p &= p - 1; aincr(CRW_PENDING, -1); }
    int* c = r->clearTid;
    if (stack) crw_pages_free(stack, size);
    __atomic_store_n(&r->tid, 0, __ATOMIC_SEQ_CST);
    if (c) { __atomic_store_n(c, 0, __ATOMIC_SEQ_CST); h_futex_wake(c, 0x7fffffff); }
    h_exit_thread();
    return 0;
}
static long send_signal(uint32_t tid, int sig) {
    Rec* r = nullptr;
    if (tid == 1000) r = &g_recs[0];
    else for (int i = 1; i < 512; i++) if (g_recs[i].tid == tid) { r = &g_recs[i]; break; }
    if (!r) return -ESRCH;
    if (sig == 0) return 0;
    if (sig > 32) return 0;
    if (r == me()) { if (sig == SIGABRT && g_act[sig].handler == SIG_DFL) { crw_log("abort()"); h_exit(134); } }
    uint32_t old = __atomic_fetch_or(&r->pending, 1u << (sig - 1), __ATOMIC_SEQ_CST);
    if (!(old & (1u << (sig - 1)))) aincr(CRW_PENDING, 1);
    if (r == me()) { deliver(); return 0; }
    // wake it if it is blocked; retry closes the race with a thread that is just about to block
    for (int i = 0; i < 100000; i++) {
        uint32_t a = __atomic_load_n(&r->waitAddr, __ATOMIC_SEQ_CST);
        if (!a || !(__atomic_load_n(&r->pending, __ATOMIC_SEQ_CST) & (1u << (sig - 1))) || (r->mask >> (sig - 1) & 1)) break;
        if (h_futex_wake(a, 0x7fffffff) > 0) break;
    }
    return 0;
}

// ------------------------------------------------------------------ filesystem
namespace {
struct Node {
    std::string name; Node* parent = nullptr; bool dir = false;
    std::map<std::string, Node*> kids;
    uint8_t* data = nullptr; size_t size = 0, cap = 0; bool ro = false; // ro: data points into preloaded memory
    int nlink = 1, refs = 0; int64_t mtime = 0; uint64_t ino = 0; bool dirty = false;
    std::string link;
};
struct Pipe { uint8_t buf[65536]; volatile uint32_t r = 0, w = 0; volatile uint32_t seq = 0; };
struct Fd { int kind = 0; /*1 file 2 dir 3 pipe-r 4 pipe-w 5 console 6 urandom 7 null 8 eventfd*/ Node* n = nullptr; Pipe* p = nullptr; size_t pos = 0; int flags = 0; volatile uint32_t ev = 0; int refs = 0; };
struct Fs {
    Node* root; Fd* fds[1024] = {}; std::string cwd = "/"; uint64_t nextIno = 2;
};
alignas(Fs) char fsmem[sizeof(Fs)];
Fs* g_fs; volatile int g_fslk;
volatile uint32_t g_pollSeq; // bumped whenever a pipe/eventfd becomes readable
struct L { L() { int n = 0; while (__atomic_exchange_n(&g_fslk, 1, __ATOMIC_ACQUIRE)) if (++n > 100) h_futex_wait(&g_fslk, 1, 100000); } ~L() { __atomic_store_n(&g_fslk, 0, __ATOMIC_RELEASE); h_futex_wake(&g_fslk, 1); } };

int64_t now_ns(bool real) { return h_clock(real); }
Node* mk(Node* p, const std::string& name, bool dir) {
    Node* n = new Node; n->name = name; n->parent = p; n->dir = dir; n->ino = g_fs->nextIno++; n->mtime = now_ns(true);
    if (p) p->kids[name] = n;
    return n;
}
Fs& fs() {
    if (!g_fs) {
        g_fs = new (fsmem) Fs; g_fs->root = mk(nullptr, "", true); g_fs->root->parent = g_fs->root;
        for (int i = 0; i < 3; i++) { Fd* f = new Fd; f->kind = i ? 5 : 7; f->refs = 1; g_fs->fds[i] = f; }
        auto boot = CRW_BOOT; auto bf = (CrwFile*)(uintptr_t)boot->files;
        for (uint32_t i = 0; i < boot->nfiles; i++) {
            std::string path((char*)(uintptr_t)bf[i].name, bf[i].nameLen);
            Node* d = g_fs->root; size_t s = 0;
            for (;;) {
                while (s < path.size() && path[s] == '/') s++;
                size_t e = path.find('/', s);
                if (e == std::string::npos) break;
                auto c = path.substr(s, e - s); auto it = d->kids.find(c);
                d = it == d->kids.end() ? mk(d, c, true) : it->second; s = e;
            }
            Node* n = mk(d, path.substr(s), false);
            n->data = (uint8_t*)(uintptr_t)bf[i].data; n->size = bf[i].size; n->ro = true;
        }
    }
    return *g_fs;
}
// resolve path; *parent / *leaf set for creation
Node* walk(Node* base, const char* path, Node** parent = nullptr, std::string* leaf = nullptr, int depth = 0) {
    Fs& f = fs();
    Node* d = path[0] == '/' ? f.root : base;
    if (parent) *parent = nullptr;
    const char* s = path;
    for (;;) {
        while (*s == '/') s++;
        if (!*s) return d;
        const char* e = s; while (*e && *e != '/') e++;
        std::string c(s, e - s);
        const char* rest = e; while (*rest == '/') rest++;
        if (!d->dir) return nullptr;
        if (c == ".") { s = e; continue; }
        if (c == "..") { d = d->parent; s = e; continue; }
        auto it = d->kids.find(c);
        if (!*rest) { if (parent) { *parent = d; *leaf = c; } }
        if (it == d->kids.end()) return nullptr;
        Node* n = it->second;
        if (!n->link.empty() && depth < 8) { n = walk(d, n->link.c_str(), nullptr, nullptr, depth + 1); if (!n) return nullptr; }
        d = n; s = e;
    }
}
Node* base_of(int dfd) {
    Fs& f = fs();
    if (dfd == AT_FDCWD) { Node* n = walk(f.root, f.cwd.c_str()); return n ? n : f.root; }
    if (dfd >= 0 && dfd < 1024 && f.fds[dfd] && f.fds[dfd]->n) return f.fds[dfd]->n;
    return f.root;
}
int newfd(Fd* x, int from = 3) { Fs& f = fs(); for (int i = from; i < 1024; i++) if (!f.fds[i]) { f.fds[i] = x; x->refs++; return i; } return -EMFILE; }
Fd* getfd(int fd) { Fs& f = fs(); return fd >= 0 && fd < 1024 ? f.fds[fd] : nullptr; }
void reserve(Node* n, size_t c) {
    if (!n->ro && c <= n->cap) return;
    size_t nc = std::max<size_t>(c, n->ro ? n->size : n->cap * 3 / 2); nc = (nc + 63) & ~63ul;
    uint8_t* d = (uint8_t*)malloc(nc ? nc : 64);
    memcpy(d, n->data, std::min(n->size, nc));
    if (!n->ro) free(n->data);
    n->data = d; n->cap = nc; n->ro = false;
}
std::string path_of(Node* n) { if (n == fs().root) return ""; return path_of(n->parent) + "/" + n->name; }
void maybe_free(Node* n) { if (n->nlink == 0 && n->refs == 0) { if (!n->ro) free(n->data); delete n; } }
bool persistent(const std::string& p) { return p.compare(0, 6, "/save/") == 0 && p.find("/cache/") == std::string::npos && p.find("/fakefs/") == std::string::npos; }
void sync_node(Node* n) { if (!n->dirty || n->nlink == 0) return; n->dirty = false; std::string p = path_of(n); if (persistent(p)) h_persist(p.data(), p.size(), n->data ? (void*)n->data : (void*)1, n->size); }
void unpersist(const std::string& p) { if (persistent(p)) h_persist(p.data(), p.size(), 0, 0); }
void closefd(Fd* x) {
    if (--x->refs) return;
    if (x->n) { x->n->refs--; if (x->kind == 1) sync_node(x->n); maybe_free(x->n); }
    delete x; // pipes are leaked on purpose (rare, both ends share them)
}
void fill_stat(Node* n, int kind, struct stat64* s) {
    memset(s, 0, sizeof *s);
    s->st_dev = 1; s->st_nlink = 1; s->st_uid = 10123; s->st_gid = 10123; s->st_blksize = 4096;
    if (n) { s->st_ino = n->ino; s->st_mode = n->dir ? S_IFDIR | 0777 : S_IFREG | 0666; s->st_size = n->dir ? 4096 : n->size; s->st_blocks = (s->st_size + 511) / 512; int64_t t = n->mtime; s->st_mtim = s->st_atim = s->st_ctim = timespec{t / 1000000000, t % 1000000000}; }
    else s->st_mode = (kind == 3 || kind == 4 ? S_IFIFO : S_IFCHR) | 0666;
}
long do_open(int dfd, const char* path, int flags) {
    if (!strcmp(path, "/dev/urandom") || !strcmp(path, "/dev/random")) { Fd* x = new Fd; x->kind = 6; return newfd(x); }
    if (!strcmp(path, "/dev/null")) { Fd* x = new Fd; x->kind = 7; return newfd(x); }
    Node* par; std::string leaf;
    Node* n = walk(base_of(dfd), path, &par, &leaf);
    if (!n) { if (!(flags & O_CREAT)) return -ENOENT; if (!par) return -ENOENT; n = mk(par, leaf, false); n->dirty = true; }
    else if ((flags & O_CREAT) && (flags & O_EXCL)) return -EEXIST;
    if (n->dir && (flags & O_ACCMODE) != O_RDONLY) return -EISDIR;
    if (!n->dir && (flags & O_DIRECTORY)) return -ENOTDIR;
    if (!n->dir && (flags & O_TRUNC)) { if (n->ro) { n->data = nullptr; n->cap = 0; n->ro = false; } n->size = 0; n->dirty = true; }
    Fd* x = new Fd; x->kind = n->dir ? 2 : 1; x->n = n; x->flags = flags; n->refs++;
    return newfd(x);
}
long do_rw(Fd* x, bool wr, uint8_t* buf, size_t len, int64_t off) { // off < 0: use file position. fs lock held for files only
    switch (x->kind) {
    case 1: {
        Node* n = x->n; size_t p = off >= 0 ? off : (wr && (x->flags & O_APPEND)) ? n->size : x->pos;
        if (wr) {
            if (p + len > n->size) { reserve(n, p + len); if (p > n->size) memset(n->data + n->size, 0, p - n->size); n->size = p + len; } else reserve(n, n->size);
            memcpy(n->data + p, buf, len); n->mtime = now_ns(true); n->dirty = true;
        } else { if (p >= n->size) len = 0; else if (len > n->size - p) len = n->size - p; memcpy(buf, n->data + p, len); }
        if (off < 0) x->pos = p + len;
        return len;
    }
    case 2: return -EISDIR;
    case 5: if (wr) { h_log(buf, len); return len; } return 0;
    case 6: if (!wr) h_random(buf, len); return len;
    case 7: return wr ? len : 0;
    }
    return -EBADF;
}
uint32_t pavail(Pipe* p) { return __atomic_load_n(&p->w, __ATOMIC_SEQ_CST) - __atomic_load_n(&p->r, __ATOMIC_SEQ_CST); }
int revents(int fd, int ev) {
    Fd* x = getfd(fd); if (!x) return POLLNVAL;
    int r = 0;
    if (x->kind == 3) { if (pavail(x->p)) r |= POLLIN; }
    else if (x->kind == 8) { if (x->ev) r |= POLLIN; r |= POLLOUT; }
    else r |= POLLIN | POLLOUT;
    return r & (ev | POLLERR | POLLHUP);
}
long do_poll(pollfd* p, unsigned n, int64_t ns) {
    int64_t end = ns < 0 ? INT64_MAX : now_ns(false) + ns;
    for (;;) {
        uint32_t s = __atomic_load_n(&g_pollSeq, __ATOMIC_SEQ_CST);
        int c = 0;
        { L l; for (unsigned i = 0; i < n; i++) { p[i].revents = p[i].fd < 0 ? 0 : revents(p[i].fd, p[i].events); c += p[i].revents != 0; } }
        if (c) return c;
        int64_t left = end == INT64_MAX ? -1 : end - now_ns(false);
        if (end != INT64_MAX && left <= 0) return 0;
        if (wait_int(&g_pollSeq, s, left) == 3) return -EINTR;
    }
}
} // namespace

static long do_futex(volatile uint32_t* a, int op, uint32_t v, const timespec* ts, volatile uint32_t* a2, uint32_t v3) {
    switch (op & 127) {
    case FUTEX_WAIT: case FUTEX_WAIT_BITSET: {
        int64_t ns = -1;
        if (ts) { ns = (int64_t)ts->tv_sec * 1000000000 + ts->tv_nsec; if ((op & 127) == FUTEX_WAIT_BITSET) ns -= now_ns(op & FUTEX_CLOCK_REALTIME); if (ns < 0) ns = 0; }
        if (__atomic_load_n(a, __ATOMIC_SEQ_CST) != v) return -EAGAIN;
        long r = wait_int(a, v, ns);
        return r == 0 ? 0 : r == 1 ? -EAGAIN : r == 2 ? -ETIMEDOUT : -EINTR;
    }
    case FUTEX_WAKE: case FUTEX_WAKE_BITSET: return h_futex_wake(a, v);
    case FUTEX_REQUEUE: case FUTEX_CMP_REQUEUE:
        if ((op & 127) == FUTEX_CMP_REQUEUE && *a != v3) return -EAGAIN;
        return h_futex_wake(a, 0x7fffffff);
    }
    (void)a2;
    crw_log("futex op %d unsupported", op);
    return -ENOSYS;
}

struct linux_dirent64_ { uint64_t ino; int64_t off; uint16_t reclen; uint8_t type; char name[]; };

extern "C" long crw_syscall(long a, long b, long c, long d, long e, long f, long, long nr) {
    if (*CRW_PENDING) deliver();
    switch (nr) {
    case __NR_futex: return do_futex((uint32_t*)a, b, c, (timespec*)d, (uint32_t*)e, f);
    case __NR_clock_gettime: { int64_t t = now_ns(a == CLOCK_REALTIME || a == CLOCK_REALTIME_COARSE); *(timespec*)b = {t / 1000000000, t % 1000000000}; return 0; }
    case __NR_clock_getres: *(timespec*)b = {0, 1}; return 0;
    case __NR_gettimeofday: { int64_t t = now_ns(true); if (a) *(timeval*)a = {t / 1000000000, t % 1000000000 / 1000}; return 0; }
    case __NR_sched_yield: { static __thread uint32_t n; if ((++n & 15) == 0) h_futex_wait(&me()->sleepWord, 0, 50000); return 0; }
    case __NR_nanosleep: case __NR_clock_nanosleep: {
        auto t = (timespec*)(nr == __NR_nanosleep ? a : c); int64_t ns = (int64_t)t->tv_sec * 1000000000 + t->tv_nsec;
        int64_t end = nr == __NR_clock_nanosleep && (b & TIMER_ABSTIME) ? ns : now_ns(a == 0 && nr == __NR_clock_nanosleep) + ns; bool rt = nr == __NR_clock_nanosleep && a == 0;
        for (;;) { int64_t l = end - now_ns(rt); if (l <= 0) return 0; if (wait_int(&me()->sleepWord, 0, l) == 2) return 0; }
    }
    case __NR_getpid: return 1000;
    case __NR_getppid: return 1;
    case __NR_gettid: return me() == &g_recs[0] ? 1000 : me()->tid;
    case __NR_set_tid_address: me()->clearTid = (int*)a; return me() == &g_recs[0] ? 1000 : me()->tid;
    case __NR_getuid: case __NR_geteuid: case __NR_getgid: case __NR_getegid: return 10123;
    case __NR_mmap: {
        size_t len = (b + 4095) & ~4095ul; int prot = c, fl = d; int fd = e; int64_t off = f;
        if (!len) return -EINVAL;
        if (fl & MAP_FIXED) { if (fl & MAP_ANONYMOUS) { if (prot == PROT_NONE) { if (len >= 1u << 20) crw_log("[mem] fixed PROT_NONE %zu KB", len >> 10); return a; } crw_pages_commit((void*)a, len); memset((void*)a, 0, len); return a; } return -EINVAL; }
        if (!(fl & MAP_ANONYMOUS)) {
            L l; Fd* x = getfd(fd); if (!x || x->kind != 1) return -EBADF;
            void* p = crw_pages(len, 4096); if (!p) return -ENOMEM;
            if ((size_t)off < x->n->size) memcpy(p, x->n->data + off, std::min<size_t>(len, x->n->size - off));
            return (long)p;
        }
        void* p = prot == PROT_NONE ? crw_pages_reserve(len) : crw_pages(len, 4096);
        if (len > 64u << 20) crw_log("[mem] mmap %zu MB prot %d -> %p", len >> 20, prot, p);
        return p ? (long)p : -ENOMEM;
    }
    case __NR_munmap: crw_pages_free((void*)a, b); return 0;
    case __NR_mprotect: if (c & PROT_WRITE) crw_pages_commit((void*)a, b); return 0;
    case __NR_mlock: case __NR_munlock: case __NR_msync: return 0;
    case __NR_madvise: if (c == MADV_DONTNEED) memset((void*)a, 0, b); return 0;
    case __NR_mremap: { // (old, oldlen, newlen, flags)
        size_t o = (b + 4095) & ~4095ul, n = (c + 4095) & ~4095ul;
        if (n <= o) { if (n < o) crw_pages_free((void*)(a + n), o - n); return a; }
        if (!(d & MREMAP_MAYMOVE)) return -ENOMEM;
        void* p = crw_pages(n, 4096); if (!p) return -ENOMEM;
        memcpy(p, (void*)a, o); crw_pages_free((void*)a, o); return (long)p;
    }
    case __NR_exit: return thread_exit(nullptr, 0);
    case __NR_exit_group: crw_log("exit(%ld)", a); h_exit(a); return 0;
    case __NR_tgkill: return send_signal(b, c);
    case __NR_tkill: return send_signal(a, b);
    case __NR_kill: return a == 1000 || a == 0 ? send_signal(1000, b) : -ESRCH;
    case __NR_rt_tgsigqueueinfo: return send_signal(b, c);
    case __NR_rt_sigaction: if (a < 1 || a > 64) return -EINVAL; if (c) *(KSigaction*)c = g_act[a]; if (b) g_act[a] = *(KSigaction*)b; return 0;
    case __NR_rt_sigprocmask: { Rec* r = me(); if (c) *(uint64_t*)c = r->mask; if (b) { uint64_t s = *(uint64_t*)b; r->mask = a == SIG_BLOCK ? r->mask | s : a == SIG_UNBLOCK ? r->mask & ~s : s; } if (r->pending) deliver(); return 0; }
    case __NR_rt_sigsuspend: {
        Rec* r = me(); uint64_t old = r->mask; r->mask = *(uint64_t*)a;
        while (!deliver()) { uint32_t p = r->pending; if (p & ~(uint32_t)r->mask) continue; __atomic_store_n(&r->waitAddr, (uint32_t)(uintptr_t)&r->pending, __ATOMIC_SEQ_CST); h_futex_wait(&r->pending, p, 20000000); r->waitAddr = 0; }
        r->mask = old; return -EINTR;
    }
    case __NR_sigaltstack: if (b) { auto s = (stack_t*)b; memset(s, 0, sizeof *s); s->ss_flags = SS_DISABLE; } return 0;
    case __NR_prctl: if (a == 15) { strlcpy(me()->name, (char*)b, 16); } else if (a == 16) strcpy((char*)b, me()->name); return 0;
    case __NR_getrandom: h_random(a, b); return b;
    case __NR_uname: { auto u = (utsname*)a; memset(u, 0, sizeof *u); strcpy(u->sysname, "Linux"); strcpy(u->nodename, "localhost"); strcpy(u->release, "5.10.0"); strcpy(u->version, "#1"); strcpy(u->machine, "aarch64"); return 0; }
    case __NR_sched_getaffinity: memset((void*)c, 0, b); *(uint64_t*)c = 0xf; return 8;
    case __NR_sched_setaffinity: case __NR_sched_setscheduler: case __NR_setpriority: case __NR_membarrier: case __NR_flock: case __NR_fchmod: case __NR_fchmodat: case __NR_fchown: case __NR_utimensat: case __NR_setrlimit: case __NR_umask: return 0;
    case __NR_fsync: case __NR_fdatasync: return 0;
    case __NR_sched_getscheduler: case __NR_sched_getparam: return 0;
    case __NR_sched_get_priority_max: return 99;
    case __NR_sched_get_priority_min: return 1;
    case __NR_getpriority: return 20;
    case __NR_getrlimit: case __NR_prlimit64: { uint64_t* o = (uint64_t*)(nr == __NR_getrlimit ? b : d); int res = nr == __NR_getrlimit ? a : b; if (o) { o[0] = res == 3 ? 8 << 20 : res == 7 ? 1024 : ~0ull; o[1] = o[0]; } return 0; }
    case __NR_getrusage: memset((void*)b, 0, 144); { int64_t t = now_ns(false); *(timeval*)b = {t / 1000000000, t % 1000000000 / 1000}; } return 0;
    case __NR_sysinfo: memset((void*)a, 0, 112); { uint64_t* p = (uint64_t*)a; p[4] = 4ull << 30; p[5] = 3ull << 30; *(uint32_t*)((char*)a + 104) = 1; } return 0;

    // --- files
    case __NR_openat: { L l; return do_open(a, (char*)b, c); }
    case __NR_close: { L l; Fd* x = getfd(a); if (!x) return -EBADF; fs().fds[a] = nullptr; closefd(x); return 0; }
    case __NR_dup: { L l; Fd* x = getfd(a); return x ? newfd(x) : -EBADF; }
    case __NR_dup3: { L l; Fd* x = getfd(a); if (!x || b < 0 || b > 1023) return -EBADF; Fd* y = fs().fds[b]; fs().fds[b] = x; x->refs++; if (y) closefd(y); return b; }
    case __NR_read: case __NR_write: case __NR_pread64: case __NR_pwrite64: {
        bool wr = nr == __NR_write || nr == __NR_pwrite64; Fd* x; Pipe* p = nullptr;
        { L l; x = getfd(a); if (!x) return -EBADF; if (x->kind != 3 && x->kind != 4 && x->kind != 8) return do_rw(x, wr, (uint8_t*)b, c, nr == __NR_pread64 || nr == __NR_pwrite64 ? d : -1); p = x->p; }
        if (x->kind == 8) { if (wr) { aincr(&x->ev, *(uint64_t*)b); aincr(&g_pollSeq, 1); h_futex_wake(&g_pollSeq, 999); return 8; } uint32_t v = __atomic_exchange_n(&x->ev, 0, __ATOMIC_SEQ_CST); if (!v) return -EAGAIN; *(uint64_t*)b = v; return 8; }
        if (wr) { L l; size_t n = std::min<size_t>(c, 65536 - pavail(p)); if (!n && c) return -EAGAIN; for (size_t i = 0; i < n; i++) p->buf[(p->w + i) & 65535] = ((uint8_t*)b)[i]; __atomic_fetch_add(&p->w, n, __ATOMIC_SEQ_CST); aincr(&g_pollSeq, 1); h_futex_wake(&g_pollSeq, 999); return n; }
        for (;;) {
            uint32_t s = g_pollSeq;
            { L l; size_t n = std::min<size_t>(c, pavail(p)); if (n) { for (size_t i = 0; i < n; i++) ((uint8_t*)b)[i] = p->buf[(p->r + i) & 65535]; __atomic_fetch_add(&p->r, n, __ATOMIC_SEQ_CST); return n; } }
            if (x->flags & O_NONBLOCK) return -EAGAIN;
            if (wait_int(&g_pollSeq, s, -1) == 3) return -EINTR;
        }
    }
    case __NR_readv: case __NR_writev: { auto v = (iovec*)b; long t = 0; for (int i = 0; i < c; i++) { if (!v[i].iov_len) continue; long r = crw_syscall(a, (long)v[i].iov_base, v[i].iov_len, 0, 0, 0, 0, nr == __NR_readv ? __NR_read : __NR_write); if (r < 0) return t ? t : r; t += r; if ((size_t)r < v[i].iov_len) break; } return t; }
    case __NR_lseek: { L l; Fd* x = getfd(a); if (!x) return -EBADF; if (x->kind == 2) { x->pos = b; return b; } if (x->kind != 1) return -ESPIPE; int64_t p = c == SEEK_SET ? b : c == SEEK_CUR ? (int64_t)x->pos + b : (int64_t)x->n->size + b; if (p < 0) return -EINVAL; x->pos = p; return p; }
    case __NR_fstat: { L l; Fd* x = getfd(a); if (!x) return -EBADF; fill_stat(x->n, x->kind, (struct stat64*)b); return 0; }
    case __NR_newfstatat: { L l; if (!*(char*)b && (d & AT_EMPTY_PATH)) { Fd* x = getfd(a); if (!x) return -EBADF; fill_stat(x->n, x->kind, (struct stat64*)c); return 0; } Node* n = walk(base_of(a), (char*)b); if (!n) return -ENOENT; fill_stat(n, 1, (struct stat64*)c); return 0; }
    case __NR_statx: return -ENOSYS;
    case __NR_faccessat: { L l; return walk(base_of(a), (char*)b) ? 0 : -ENOENT; }
    case __NR_mkdirat: { L l; Node* p; std::string leaf; if (walk(base_of(a), (char*)b, &p, &leaf)) return -EEXIST; if (!p) return -ENOENT; mk(p, leaf, true); return 0; }
    case __NR_unlinkat: { L l; Node* p; std::string leaf; Node* n = walk(base_of(a), (char*)b, &p, &leaf); if (!n || !p) return -ENOENT; if (n->dir && !(c & AT_REMOVEDIR)) return -EISDIR; if (n->dir && !n->kids.empty()) return -ENOTEMPTY; if (!n->dir) unpersist(path_of(n)); p->kids.erase(leaf); n->nlink = 0; maybe_free(n); return 0; }
    case __NR_renameat: case __NR_renameat2: { L l; Node *p, *q; std::string x, y; Node* n = walk(base_of(a), (char*)b, &p, &x); if (!n || !p) return -ENOENT; Node* o = walk(base_of(c), (char*)d, &q, &y); if (!q) return -ENOENT; if (o == n) return 0; std::string oldp = path_of(n); if (o) { if (o->dir && !o->kids.empty()) return -ENOTEMPTY; o->nlink = 0; } p->kids.erase(x); q->kids[y] = n; n->name = y; n->parent = q; if (o) maybe_free(o); if (!n->dir) { unpersist(oldp); n->dirty = true; if (!n->refs) sync_node(n); } return 0; }
    case __NR_readlinkat: { L l; const char* p = (char*)b; if (!strncmp(p, "/proc/self/fd/", 14)) { Fd* x = getfd(atoi(p + 14)); if (!x || !x->n) return -ENOENT; std::string s = path_of(x->n); size_t n = std::min<size_t>(s.size(), d); memcpy((void*)c, s.data(), n); return n; } if (!strcmp(p, "/proc/self/exe")) { size_t n = std::min<size_t>(18, d); memcpy((void*)c, "/system/bin/app_pr", n); return n; } return -EINVAL; }
    case __NR_symlinkat: case __NR_linkat: return -EPERM;
    case __NR_ftruncate: { L l; Fd* x = getfd(a); if (!x || x->kind != 1) return -EBADF; Node* n = x->n; if ((size_t)b > n->size) { reserve(n, b); memset(n->data + n->size, 0, b - n->size); } else reserve(n, n->size); n->size = b; n->dirty = true; return 0; }
    case __NR_truncate: { L l; Node* n = walk(base_of(AT_FDCWD), (char*)a); if (!n || n->dir) return -ENOENT; reserve(n, std::max<size_t>(b, n->size)); if ((size_t)b > n->size) memset(n->data + n->size, 0, b - n->size); n->size = b; n->dirty = true; sync_node(n); return 0; }
    case __NR_fallocate: return 0;
    case __NR_getcwd: { L l; auto& s = fs().cwd; if (s.size() + 1 > (size_t)b) return -ERANGE; memcpy((void*)a, s.c_str(), s.size() + 1); return s.size() + 1; }
    case __NR_chdir: { L l; Node* n = walk(base_of(AT_FDCWD), (char*)a); if (!n || !n->dir) return -ENOENT; std::string p = path_of(n); fs().cwd = p.empty() ? "/" : p; return 0; }
    case __NR_getdents64: {
        L l; Fd* x = getfd(a); if (!x || x->kind != 2) return -ENOTDIR; char* o = (char*)b; size_t used = 0, i = 0;
        for (auto& k : x->n->kids) { if (i++ < x->pos) continue; size_t rl = (sizeof(linux_dirent64_) + k.first.size() + 1 + 7) & ~7ul; if (used + rl > (size_t)c) break; auto de = (linux_dirent64_*)(o + used); de->ino = k.second->ino; de->off = i; de->reclen = rl; de->type = k.second->dir ? DT_DIR : DT_REG; strcpy(de->name, k.first.c_str()); used += rl; x->pos = i; }
        return used;
    }
    case __NR_fcntl: { L l; Fd* x = getfd(a); if (!x) return -EBADF; switch (b) { case F_DUPFD: case F_DUPFD_CLOEXEC: return newfd(x, c); case F_GETFL: return x->flags; case F_SETFL: x->flags = (x->flags & O_ACCMODE) | c; return 0; case F_GETFD: return 1; } return 0; }
    case __NR_ioctl: return -ENOTTY;
    case __NR_pipe2: { L l; Pipe* p = new Pipe; Fd* r = new Fd; Fd* w = new Fd; r->kind = 3; w->kind = 4; r->p = w->p = p; r->flags = b; w->flags = b | O_WRONLY; ((int*)a)[0] = newfd(r); ((int*)a)[1] = newfd(w); return 0; }
    case __NR_eventfd2: { L l; Fd* x = new Fd; x->kind = 8; x->ev = a; x->flags = b; return newfd(x); }
    case __NR_ppoll: return do_poll((pollfd*)a, b, c ? ((timespec*)c)->tv_sec * 1000000000 + ((timespec*)c)->tv_nsec : -1);
    case __NR_pselect6: { auto ts = (timespec*)e; int64_t ns = ts ? ts->tv_sec * 1000000000 + ts->tv_nsec : 1000000000; wait_int(&me()->sleepWord, 0, std::min<int64_t>(ns, 1000000000)); for (long p : {b, c, d}) if (p) memset((void*)p, 0, (a + 7) / 8); return 0; }
    case __NR_statfs: case __NR_fstatfs: { auto s = (struct statfs64*)b; memset(s, 0, sizeof *s); s->f_type = 0xEF53; s->f_bsize = 4096; s->f_blocks = 4 << 20; s->f_bfree = s->f_bavail = 2 << 20; s->f_files = 1 << 20; s->f_ffree = 1 << 19; s->f_namelen = 255; s->f_frsize = 4096; return 0; }
    case __NR_socket: case __NR_socketpair: return -EACCES;
    case __NR_connect: case __NR_bind: case __NR_sendto: case __NR_recvfrom: case __NR_setsockopt: case __NR_getsockopt: case __NR_sendmsg: case __NR_recvmsg: case __NR_listen: case __NR_accept4: case __NR_accept: case __NR_shutdown: case __NR_getsockname: case __NR_getpeername: return -ENOTSOCK;
    case __NR_process_vm_readv: return -EPERM;
    case __NR_ptrace: return -EPERM;
    case __NR_inotify_init1: case __NR_epoll_create1: case __NR_timerfd_create: case __NR_memfd_create: case __NR_userfaultfd: case __NR_perf_event_open: case __NR_rseq: return -ENOSYS;
    }
    static volatile uint32_t warned[16];
    if (nr >= 0 && nr < 512 && !(__atomic_fetch_or(&warned[nr / 32], 1u << (nr & 31), __ATOMIC_RELAXED) >> (nr & 31) & 1)) crw_log("syscall %ld unsupported", nr);
    return -ENOSYS;
}

// ------------------------------------------------------------------ helpers shared with the loader
extern "C" void crw_mkdirs(const char* p) { std::string s(p); for (size_t i = 1; i <= s.size(); i++) if (i == s.size() || s[i] == '/') mkdir(s.substr(0, i).c_str(), 0755); }
extern "C" int crw_write_file(const char* path, const void* data, size_t n) {
    std::string p(path); auto s = p.rfind('/'); if (s != std::string::npos) crw_mkdirs(p.substr(0, s).c_str());
    FILE* f = fopen(path, "wb"); if (!f) return -1; fwrite(data, 1, n, f); fclose(f); return 0;
}
extern "C" void crw_exit_stack(void* stack, size_t size) { thread_exit(stack, size); }
extern "C" void crw_exit_plain(int) { thread_exit(nullptr, 0); }
