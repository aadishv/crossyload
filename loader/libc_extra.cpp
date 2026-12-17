// bionic libc pieces libc-shim lacks: real signal translation (needed for Boehm GC
// stop-the-world), semaphores with sem_getvalue, statfs, getpwuid, misc.
#include "common.h"
#include "../deps/libc-shim/src/errno.h" // libc-shim internal

#include <os/os_sync_wait_on_address.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <pwd.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <time.h>
#include <climits>
#include <cmath>
#include <algorithm>
#include <deque>
#include <vector>
#include <CoreFoundation/CoreFoundation.h>
#include <unistd.h>
#include <mutex>
#include <atomic>
#include <sched.h>

using shim::bionic::update_errno;
static void set_berrno(int hostErr) { errno = hostErr; update_errno(); }

// ------------------------------------------------------------------ signals

// Linux signal number -> Darwin signal number (0 = no equivalent).
static const int kL2D[65] = {
    0, SIGHUP, SIGINT, SIGQUIT, SIGILL, SIGTRAP, SIGABRT, SIGBUS, SIGFPE, SIGKILL, SIGUSR1,
    SIGSEGV, SIGUSR2, SIGPIPE, SIGALRM, SIGTERM, 0 /*STKFLT*/, SIGCHLD, SIGCONT, SIGSTOP, SIGTSTP,
    SIGTTIN, SIGTTOU, SIGURG, SIGXCPU, SIGXFSZ, SIGVTALRM, SIGPROF, SIGWINCH, SIGIO, SIGINFO /*PWR*/,
    SIGSYS,
};
static int l2d(int s) { return (s > 0 && s < 65) ? kL2D[s] : 0; }
static int d2l(int d) {
    for (int i = 1; i < 32; i++) if (kL2D[i] == d) return i;
    return 0;
}

typedef uint64_t bsigset_t;
struct bsigaction {
    int sa_flags;
    void* handler;
    bsigset_t sa_mask;
    void* sa_restorer;
};
enum : uint32_t { L_SA_SIGINFO = 4, L_SA_ONSTACK = 0x08000000, L_SA_RESTART = 0x10000000, L_SA_NODEFER = 0x40000000, L_SA_RESETHAND = 0x80000000 };
enum { L_SIG_BLOCK = 0, L_SIG_UNBLOCK = 1, L_SIG_SETMASK = 2 };

static sigset_t to_host_set(const bsigset_t* s) {
    sigset_t h;
    sigemptyset(&h);
    if (!s) return h;
    for (int i = 1; i < 64; i++)
        if ((*s >> (i - 1)) & 1)
            if (int d = l2d(i)) sigaddset(&h, d);
    return h;
}
static bsigset_t from_host_set(const sigset_t* h) {
    bsigset_t s = 0;
    for (int d = 1; d < 32; d++)
        if (sigismember(h, d))
            if (int l = d2l(d)) s |= 1ULL << (l - 1);
    return s;
}

static bsigaction g_actions[65];
static std::mutex g_sigMutex;
static bool is_crash_signal(int l) { return l == 4 || l == 5 || l == 6 || l == 7 || l == 8 || l == 11 || l == 31; }

static void host_trampoline(int dsig, siginfo_t* info, void* uc) {
    int l = d2l(dsig);
    static std::atomic<int> seen[65];
    if (l > 0 && l < 65 && seen[l]++ == 0) LOGI("first delivery of signal %d (darwin %d) to game handler", l, dsig);
    bsigaction a = g_actions[l];
    if (a.handler == SIG_DFL || a.handler == SIG_IGN || !a.handler) return;
    if (a.sa_flags & L_SA_SIGINFO) {
        // Linux siginfo_t is 128 bytes: signo, errno, code first.
        int32_t linfo[32] = {l, 0, info ? info->si_code : 0};
        if (info) {
            linfo[4] = info->si_pid;
            linfo[5] = info->si_uid;
        }
        char fakeUc[2048] = {};
        ((void (*)(int, void*, void*))a.handler)(l, linfo, fakeUc);
    } else {
        ((void (*)(int))a.handler)(l);
    }
}

static int b_sigaction(int l, const bsigaction* act, bsigaction* old) {
    int d = l2d(l);
    std::lock_guard<std::mutex> g(g_sigMutex);
    if (old) *old = g_actions[l > 0 && l < 65 ? l : 0];
    if (!act) return 0;
    if (l <= 0 || l >= 65) { set_berrno(EINVAL); return -1; }
    g_actions[l] = *act;
    LOGI("sigaction(%d -> darwin %d, handler=%p flags=%x)", l, d, act->handler, act->sa_flags);
    if (!d || is_crash_signal(l)) return 0; // keep host crash handling so we get usable crash reports
    struct sigaction h{};
    if (act->handler == SIG_DFL || act->handler == SIG_IGN) {
        h.sa_handler = (void (*)(int))act->handler;
    } else {
        h.sa_sigaction = host_trampoline;
        h.sa_flags |= SA_SIGINFO;
    }
    h.sa_mask = to_host_set(&act->sa_mask);
    if (act->sa_flags & L_SA_RESTART) h.sa_flags |= SA_RESTART;
    if (act->sa_flags & L_SA_NODEFER) h.sa_flags |= SA_NODEFER;
    if (act->sa_flags & L_SA_RESETHAND) h.sa_flags |= SA_RESETHAND;
    if (::sigaction(d, &h, nullptr)) { update_errno(); return -1; }
    return 0;
}
static void* b_signal(int l, void* handler) {
    bsigaction a{}, old{};
    a.handler = handler;
    a.sa_flags = L_SA_RESTART;
    if (b_sigaction(l, &a, &old)) return (void*)-1;
    return old.handler;
}
static int b_sigemptyset(bsigset_t* s) { *s = 0; return 0; }
static int b_sigfillset(bsigset_t* s) { *s = ~0ULL; return 0; }
static int b_sigaddset(bsigset_t* s, int l) { if (l < 1 || l > 64) { set_berrno(EINVAL); return -1; } *s |= 1ULL << (l - 1); return 0; }
static int b_sigdelset(bsigset_t* s, int l) { if (l < 1 || l > 64) { set_berrno(EINVAL); return -1; } *s &= ~(1ULL << (l - 1)); return 0; }
static int b_sigismember(const bsigset_t* s, int l) { if (l < 1 || l > 64) return 0; return (*s >> (l - 1)) & 1; }
static int map_how(int how) { return how == L_SIG_BLOCK ? SIG_BLOCK : how == L_SIG_UNBLOCK ? SIG_UNBLOCK : SIG_SETMASK; }
static int b_pthread_sigmask(int how, const bsigset_t* set, bsigset_t* old) {
    sigset_t h = to_host_set(set), ho;
    int r = pthread_sigmask(map_how(how), set ? &h : nullptr, &ho);
    if (old) *old = from_host_set(&ho);
    return r;
}
static int b_sigprocmask(int how, const bsigset_t* set, bsigset_t* old) {
    int r = b_pthread_sigmask(how, set, old);
    if (r) { set_berrno(r); return -1; }
    return 0;
}
static int b_sigsuspend(const bsigset_t* s) {
    sigset_t h = to_host_set(s);
    int r = ::sigsuspend(&h);
    update_errno();
    return r;
}
static int b_pthread_kill(pthread_t t, int l) {
    if (l == 0) return pthread_kill(t, 0);
    int d = l2d(l);
    if (!d) return EINVAL;
    return pthread_kill(t, d);
}
static int b_raise(int l) {
    int d = l2d(l);
    if (!d) { set_berrno(EINVAL); return -1; }
    return raise(d);
}
static int b_kill(pid_t pid, int l) {
    if (pid != getpid() && pid != 0) return 0;
    if (l == 0) return 0;
    int d = l2d(l);
    if (!d) { set_berrno(EINVAL); return -1; }
    return kill(getpid(), d);
}
static int b_sigaltstack(const void*, void* old) {
    if (old) memset(old, 0, 24);
    return 0;
}

// ------------------------------------------------------------------ semaphores
// bionic sem_t is 16 bytes on LP64; we keep a futex-like counter in the first word.

struct bsem { std::atomic<uint32_t> count; uint32_t pad[3]; };

static int b_sem_init(bsem* s, int, unsigned v) { s->count.store(v); return 0; }
static int b_sem_destroy(bsem*) { return 0; }
static int b_sem_post(bsem* s) {
    s->count.fetch_add(1);
    os_sync_wake_by_address_any(&s->count, 4, OS_SYNC_WAKE_BY_ADDRESS_NONE);
    return 0;
}
static int b_sem_trywait(bsem* s) {
    uint32_t c = s->count.load();
    while (c > 0)
        if (s->count.compare_exchange_weak(c, c - 1)) return 0;
    set_berrno(EAGAIN);
    return -1;
}
static int sem_wait_until(bsem* s, int64_t deadlineNs /* CLOCK_REALTIME, <0 = forever */) {
    for (;;) {
        uint32_t c = s->count.load();
        while (c > 0)
            if (s->count.compare_exchange_weak(c, c - 1)) return 0;
        int r;
        if (deadlineNs < 0) {
            r = os_sync_wait_on_address(&s->count, 0, 4, OS_SYNC_WAIT_ON_ADDRESS_NONE);
        } else {
            timespec now;
            clock_gettime(CLOCK_REALTIME, &now);
            int64_t left = deadlineNs - ((int64_t)now.tv_sec * 1000000000 + now.tv_nsec);
            if (left <= 0) { set_berrno(ETIMEDOUT); return -1; }
            r = os_sync_wait_on_address_with_timeout(&s->count, 0, 4, OS_SYNC_WAIT_ON_ADDRESS_NONE, OS_CLOCK_MACH_ABSOLUTE_TIME, (uint64_t)left);
        }
        if (r < 0 && errno == EINTR) { set_berrno(EINTR); return -1; }
    }
}
static int b_sem_wait(bsem* s) { return sem_wait_until(s, -1); }
static int b_sem_timedwait(bsem* s, const timespec* ts) { return sem_wait_until(s, (int64_t)ts->tv_sec * 1000000000 + ts->tv_nsec); }
static int b_sem_getvalue(bsem* s, int* v) { *v = (int)s->count.load(); return 0; }

// ------------------------------------------------------------------ syscall (futex etc.)
// bionic syscall() is variadic; AAPCS64 passes the varargs in x1..x6, so a fixed
// 7-argument Darwin function sees them in the right registers.

static int64_t mono_ns() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}
static int64_t real_ns() {
    timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

static long futex_wait(uint32_t* addr, uint32_t val, int64_t timeoutNs /* relative, <0 = none */) {
    if (__atomic_load_n(addr, __ATOMIC_SEQ_CST) != val) { set_berrno(EAGAIN); return -1; }
    int r;
    if (timeoutNs < 0) r = os_sync_wait_on_address(addr, val, 4, OS_SYNC_WAIT_ON_ADDRESS_NONE);
    else if (timeoutNs == 0) { set_berrno(ETIMEDOUT); return -1; }
    else r = os_sync_wait_on_address_with_timeout(addr, val, 4, OS_SYNC_WAIT_ON_ADDRESS_NONE, OS_CLOCK_MACH_ABSOLUTE_TIME, (uint64_t)timeoutNs);
    if (r < 0) {
        if (errno == ETIMEDOUT) { set_berrno(ETIMEDOUT); return -1; }
        if (errno == EINTR) { set_berrno(EINTR); return -1; }
        return 0;
    }
    return 0;
}
static long futex_wake(uint32_t* addr, int n) {
    if (n <= 0) return 0;
    if (n == 1) {
        os_sync_wake_by_address_any(addr, 4, OS_SYNC_WAKE_BY_ADDRESS_NONE);
        return 1;
    }
    os_sync_wake_by_address_all(addr, 4, OS_SYNC_WAKE_BY_ADDRESS_NONE);
    return n;
}

static long b_syscall(long n, long a1, long a2, long a3, long a4, long a5, long a6) {
    switch (n) {
    case 98: { // futex
        uint32_t* addr = (uint32_t*)a1;
        int op = (int)a2 & 127;
        bool realtime = a2 & 256;
        const timespec* ts = (const timespec*)a4;
        switch (op) {
        case 0: // FUTEX_WAIT (relative timeout)
            return futex_wait(addr, (uint32_t)a3, ts ? (int64_t)ts->tv_sec * 1000000000 + ts->tv_nsec : -1);
        case 9: { // FUTEX_WAIT_BITSET (absolute timeout)
            int64_t rel = -1;
            if (ts) {
                int64_t abs = (int64_t)ts->tv_sec * 1000000000 + ts->tv_nsec;
                rel = abs - (realtime ? real_ns() : mono_ns());
                if (rel < 0) rel = 0;
            }
            return futex_wait(addr, (uint32_t)a3, rel);
        }
        case 1:  // FUTEX_WAKE
        case 10: // FUTEX_WAKE_BITSET
            return futex_wake(addr, (int)a3);
        default:
            LOGW("futex op %d unsupported", op);
            set_berrno(ENOSYS);
            return -1;
        }
    }
    case 178: { // gettid
        uint64_t tid;
        pthread_threadid_np(nullptr, &tid);
        return (long)(tid & 0x7fffffff);
    }
    case 172: return getpid();
    case 124: sched_yield(); return 0;
    case 278: arc4random_buf((void*)a1, (size_t)a2); return a2; // getrandom
    case 283: return 0; // membarrier
    default: {
        static std::atomic<int> warned[512];
        if (n >= 0 && n < 512 && !warned[n].exchange(1)) LOGW("syscall(%ld) unsupported", n);
        set_berrno(ENOSYS);
        return -1;
    }
    }
}

// ------------------------------------------------------------------ misc

struct bstatfs {
    uint64_t f_type, f_bsize, f_blocks, f_bfree, f_bavail, f_files, f_ffree;
    int32_t f_fsid[2];
    uint64_t f_namelen, f_frsize, f_flags, f_spare[4];
};
static int b_statfs(const char* path, bstatfs* out) {
    struct statfs h;
    if (::statfs(path, &h)) { update_errno(); return -1; }
    memset(out, 0, sizeof *out);
    out->f_type = 0xEF53; // ext4
    out->f_bsize = h.f_bsize;
    out->f_blocks = h.f_blocks;
    out->f_bfree = h.f_bfree;
    out->f_bavail = h.f_bavail;
    out->f_files = h.f_files;
    out->f_ffree = h.f_ffree;
    out->f_namelen = 255;
    out->f_frsize = h.f_bsize;
    return 0;
}

struct bpasswd { const char *pw_name, *pw_passwd; uint32_t pw_uid, pw_gid; const char *pw_gecos, *pw_dir, *pw_shell; };
static bpasswd* b_getpwuid(uint32_t uid) {
    static bpasswd p;
    p = {"u0_a123", "", uid, uid, "", "/data", "/system/bin/sh"};
    return &p;
}

static void* b_memrchr(const void* s, int c, size_t n) {
    const unsigned char* p = (const unsigned char*)s + n;
    while (n--) if (*--p == (unsigned char)c) return (void*)p;
    return nullptr;
}

static int b_flock(int fd, int op) { int r = ::flock(fd, op); if (r) update_errno(); return r; }

// Linux socket option numbers -> Darwin. Unknown options are accepted silently
// (libc-shim throws C++ exceptions through game frames for them).
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
static bool map_sockopt(int level, int opt, int* dl, int* dopt) {
    *dl = level;
    if (level == 1) { // SOL_SOCKET
        *dl = SOL_SOCKET;
        switch (opt) {
        case 2: *dopt = SO_REUSEADDR; return true; case 6: *dopt = SO_BROADCAST; return true;
        case 7: *dopt = SO_SNDBUF; return true; case 8: *dopt = SO_RCVBUF; return true;
        case 9: *dopt = SO_KEEPALIVE; return true; case 13: *dopt = SO_LINGER; return true;
        case 15: *dopt = SO_REUSEPORT; return true; case 20: *dopt = SO_RCVTIMEO; return true;
        case 21: *dopt = SO_SNDTIMEO; return true; case 4: *dopt = SO_ERROR; return true;
        case 3: *dopt = SO_TYPE; return true;
        }
        return false;
    }
    if (level == 6) { // IPPROTO_TCP
        switch (opt) {
        case 1: *dopt = TCP_NODELAY; return true; case 4: *dopt = TCP_KEEPALIVE; return true;
        case 5: *dopt = TCP_KEEPINTVL; return true; case 6: *dopt = TCP_KEEPCNT; return true;
        }
        return false;
    }
    if (level == 0) { // IPPROTO_IP
        switch (opt) { case 1: *dopt = IP_TOS; return true; case 2: *dopt = IP_TTL; return true; }
        return false;
    }
    if (level == 41) { // IPPROTO_IPV6
        switch (opt) { case 26: *dopt = IPV6_V6ONLY; return true; case 16: *dopt = IPV6_UNICAST_HOPS; return true; }
        return false;
    }
    return false;
}
static int b_setsockopt(int fd, int level, int opt, const void* val, socklen_t len) {
    int dl, dopt;
    if (!map_sockopt(level, opt, &dl, &dopt)) return 0;
    int r = ::setsockopt(fd, dl, dopt, val, len);
    if (r) update_errno();
    return r;
}
static int b_getsockopt(int fd, int level, int opt, void* val, socklen_t* len) {
    int dl, dopt;
    if (!map_sockopt(level, opt, &dl, &dopt)) { if (len && *len >= 4) { memset(val, 0, 4); *len = 4; } return 0; }
    int r = ::getsockopt(fd, dl, dopt, val, len);
    if (r) { update_errno(); return r; }
    if (dl == SOL_SOCKET && dopt == SO_ERROR && val) *(int*)val = shim::bionic::translate_errno_from_host(*(int*)val);
    return 0;
}

// Darwin's mktime binary-searches with ~60 localtime calls; IL2CPP's timezone code
// calls it in loops, which cost 20-40 ms hitches. Use timegm + the local offset.
static int64_t days_from_civil(int64_t y, unsigned m, unsigned d) {
    y -= m <= 2;
    const int64_t era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = (unsigned)(y - era * 400);
    const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (int64_t)doe - 719468;
}
// UTC seconds for broken-down fields, normalizing out-of-range month/day/etc.
static int64_t fields_to_utc(const struct tm* tm) {
    int64_t mon = tm->tm_mon, year = tm->tm_year + 1900LL;
    year += mon / 12; mon %= 12;
    if (mon < 0) { mon += 12; year--; }
    int64_t days = days_from_civil(year, (unsigned)mon + 1, 1) + (tm->tm_mday - 1);
    return days * 86400 + tm->tm_hour * 3600LL + tm->tm_min * 60LL + tm->tm_sec;
}
// Pure-arithmetic civil breakdown (inverse of days_from_civil). Avoids Darwin's
// gmtime_r/gmtsub, which calls notify_check_tz/notify_monitor_file on every call.
static void utc_to_tm(int64_t t, struct tm* out) {
    int64_t days = t / 86400;
    int64_t rem = t % 86400;
    if (rem < 0) { rem += 86400; days--; }
    int64_t z = days + 719468;
    int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    unsigned doe = (unsigned)(z - era * 146097);
    unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int64_t y = (int64_t)yoe + era * 400;
    unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    unsigned mp = (5 * doy + 2) / 153;
    unsigned d = doy - (153 * mp + 2) / 5 + 1;
    unsigned m = mp < 10 ? mp + 3 : mp - 9;
    y += (m <= 2);
    bool leap = (y % 4 == 0) && (y % 100 != 0 || y % 400 == 0);
    unsigned yday = doy < 306 ? doy + (leap ? 60 : 59) : doy - 306;
    int wday = (int)((days + 4) % 7);
    if (wday < 0) wday += 7;
    out->tm_sec = (int)(rem % 60);
    rem /= 60;
    out->tm_min = (int)(rem % 60);
    out->tm_hour = (int)(rem / 60);
    out->tm_mday = (int)d;
    out->tm_mon = (int)m - 1;
    out->tm_year = (int)(y - 1900);
    out->tm_wday = wday;
    out->tm_yday = (int)yday;
    out->tm_isdst = 0;
    out->tm_gmtoff = 0;
    out->tm_zone = (char*)"UTC";
}

// Interval-cached local timezone lookup: a timezone's (utc_offset, isdst, abbrev)
// is constant between DST/offset transitions. Caching [start, end) intervals via
// CFTimeZoneGetNextDaylightSavingTimeTransition turns IL2CPP's 365-day year scans
// (~1,500+ localtime/mktime/gmtime calls) into ~3-5 CFTimeZone queries total
// instead of ~35 ms of ICU OlsonTimeZone::getHistoricalOffset + notify_check_tz.
struct TzInterval {
    int64_t start; // inclusive
    int64_t end;   // exclusive (INT64_MAX = no further transition)
    long off;
    int isdst;
    const char* zone;
};

static const char* tz_intern_abbrev(CFTimeZoneRef tz, CFAbsoluteTime at, std::deque<std::string>& pool) {
    char buf[32] = "?";
    if (CFStringRef abbrev = CFTimeZoneCopyAbbreviation(tz, at)) {
        if (!CFStringGetCString(abbrev, buf, sizeof buf, kCFStringEncodingUTF8) || !buf[0]) {
            buf[0] = '?'; buf[1] = 0;
        }
        CFRelease(abbrev);
    }
    for (auto& s : pool)
        if (s == buf) return s.c_str();
    pool.emplace_back(buf);
    return pool.back().c_str();
}

static bool tz_next_transition(CFTimeZoneRef tz, int64_t afterUnix, int64_t& outNext) {
    constexpr int64_t kMinUnix = -62135596800LL; // 0001-01-01
    constexpr int64_t kMaxUnix = 253402300800LL; // 9999-12-31
    if (afterUnix < kMinUnix || afterUnix >= kMaxUnix) return false;
    CFAbsoluteTime at = (CFAbsoluteTime)afterUnix - kCFAbsoluteTimeIntervalSince1970;
    CFAbsoluteTime next = CFTimeZoneGetNextDaylightSavingTimeTransition(tz, at);
    if (next == 0.0) {
        if (at >= 0.0) return false;
        if (CFTimeZoneGetSecondsFromGMT(tz, -1.0) == CFTimeZoneGetSecondsFromGMT(tz, 0.0) &&
            CFTimeZoneIsDaylightSavingTime(tz, -1.0) == CFTimeZoneIsDaylightSavingTime(tz, 0.0))
            return false;
    }
    int64_t nextUnix = (int64_t)llround(next) + (int64_t)kCFAbsoluteTimeIntervalSince1970;
    if (nextUnix <= afterUnix) return false;
    outNext = nextUnix;
    return true;
}

static TzInterval lookup_tz_slow(int64_t t) {
    static std::mutex mu;
    static std::vector<TzInterval> intervals;
    static std::deque<std::string> zones;
    static CFTimeZoneRef tz = CFTimeZoneCopyDefault();

    std::lock_guard<std::mutex> lock(mu);
    auto it = std::upper_bound(intervals.begin(), intervals.end(), t,
                               [](int64_t val, const TzInterval& iv) { return val < iv.end; });
    if (it != intervals.end() && it->start <= t) return *it;

    int64_t cur;
    if (it != intervals.begin() && t - (it - 1)->end <= 400LL * 86400) {
        cur = (it - 1)->end;
    } else {
        cur = (t > -62135596800LL + 200LL * 86400) ? (t - 200LL * 86400) : t;
        if (it != intervals.begin() && cur < (it - 1)->end) cur = (it - 1)->end;
    }

    int64_t ivEnd = INT64_MAX;
    for (int step = 0; step < 16; step++) {
        int64_t next = 0;
        if (!tz_next_transition(tz, cur, next)) { ivEnd = INT64_MAX; break; }
        if (next > t) { ivEnd = next; break; }
        cur = next;
    }
    if (ivEnd <= t) {
        cur = t;
        int64_t next = 0;
        ivEnd = tz_next_transition(tz, t, next) ? next : INT64_MAX;
    }
    if (it != intervals.end() && ivEnd > it->start) ivEnd = it->start;

    CFAbsoluteTime at = (CFAbsoluteTime)t - kCFAbsoluteTimeIntervalSince1970;
    long off = (long)CFTimeZoneGetSecondsFromGMT(tz, at);
    int isdst = CFTimeZoneIsDaylightSavingTime(tz, at) ? 1 : 0;
    const char* zone = tz_intern_abbrev(tz, at, zones);
    TzInterval iv{cur, ivEnd, off, isdst, zone};
    if (intervals.size() < 2048) intervals.insert(it, iv);
    return iv;
}

static TzInterval lookup_tz(int64_t t) {
    struct LocalCache {
        TzInterval slot[2] = {{1, 0, 0, 0, nullptr}, {1, 0, 0, 0, nullptr}};
    };
    static thread_local LocalCache lc;
    if (t >= lc.slot[0].start && t < lc.slot[0].end) return lc.slot[0];
    if (t >= lc.slot[1].start && t < lc.slot[1].end) {
        std::swap(lc.slot[0], lc.slot[1]);
        return lc.slot[0];
    }
    TzInterval iv = lookup_tz_slow(t);
    lc.slot[1] = lc.slot[0];
    lc.slot[0] = iv;
    return iv;
}

static void fast_localtime(time_t t, struct tm* out) {
    TzInterval iv = lookup_tz((int64_t)t);
    utc_to_tm((int64_t)t + iv.off, out);
    out->tm_gmtoff = iv.off;
    out->tm_isdst = iv.isdst;
    out->tm_zone = (char*)iv.zone;
}
// Darwin's mktime binary-searches with ~60 localtime calls and IL2CPP's timezone
// code calls it in loops (20-40 ms hitches). Pure arithmetic + cached offsets.
static time_t b_mktime(struct tm* tm) {
    static thread_local long lastOff = LONG_MIN;
    if (lastOff == LONG_MIN) lastOff = lookup_tz((int64_t)time(nullptr)).off;
    int wantDst = tm->tm_isdst;
    int64_t utc = fields_to_utc(tm);
    int64_t t = utc - lastOff;
    TzInterval iv = lookup_tz(t);
    if (iv.off != lastOff) { t = utc - iv.off; iv = lookup_tz(t); }
    if (wantDst >= 0 && iv.isdst != wantDst) { t += iv.isdst ? 3600 : -3600; iv = lookup_tz(t); }
    lastOff = iv.off;
    utc_to_tm(t + iv.off, tm);
    tm->tm_gmtoff = iv.off;
    tm->tm_isdst = iv.isdst;
    tm->tm_zone = (char*)iv.zone;
    return (time_t)t;
}
static time_t b_timegm(struct tm* tm) {
    int64_t t = fields_to_utc(tm);
    utc_to_tm(t, tm);
    return (time_t)t;
}
static struct tm* b_gmtime_r(const time_t* t, struct tm* out) { utc_to_tm((int64_t)*t, out); return out; }
static struct tm* b_gmtime(const time_t* t) { static thread_local struct tm r; utc_to_tm((int64_t)*t, &r); return &r; }
static struct tm* b_localtime_r(const time_t* t, struct tm* out) { fast_localtime(*t, out); return out; }
static struct tm* b_localtime(const time_t* t) { static thread_local struct tm r; fast_localtime(*t, &r); return &r; }

static mode_t b_umask_chk(mode_t m) { return umask(m); }
static int b_inotify_init() { set_berrno(ENOSYS); return -1; }
static int b_inotify_add_watch(int, const char*, uint32_t) { set_berrno(ENOSYS); return -1; }
static int b_pthread_attr_getguardsize(const void*, size_t* s) { *s = 4096; return 0; }

// Boehm GC's incremental GC_stop_func calls clock() every 4 mark steps. Darwin's
// clock() issues a getrusage() syscall (~375ns) and sums CPU across all threads;
// mach_absolute_time() in microseconds (CLOCKS_PER_SEC = 1e6 on both Android and
// Darwin) is a ~9ns userspace read and accurately bounds the 3ms wall slice.
static clock_t b_clock() {
    static const mach_timebase_info_data_t tb = [] {
        mach_timebase_info_data_t d{};
        mach_timebase_info(&d);
        return d;
    }();
    static const uint64_t t0 = mach_absolute_time();
    uint64_t dt = mach_absolute_time() - t0;
    return (clock_t)(((__uint128_t)dt * tb.numer / tb.denom) / 1000ULL);
}

// libc-shim stubs getauxval to 0, forcing libil2cpp/libunity outline atomics onto
// LL/SC loops instead of ARMv8.1 LSE (cas/swp/ldadd) and hiding AES/CRC32/DotProd.
static unsigned long compute_arm64_hwcap() {
    auto has = [](const char* name) -> bool {
        int v = 0;
        size_t sz = sizeof v;
        return sysctlbyname(name, &v, &sz, nullptr, 0) == 0 && v != 0;
    };
    unsigned long cap = (1UL << 0) | (1UL << 1); // HWCAP_FP | HWCAP_ASIMD
    if (has("hw.optional.arm.FEAT_AES"))     cap |= 1UL << 3;
    if (has("hw.optional.arm.FEAT_PMULL"))   cap |= 1UL << 4;
    if (has("hw.optional.arm.FEAT_SHA1"))    cap |= 1UL << 5;
    if (has("hw.optional.arm.FEAT_SHA256"))  cap |= 1UL << 6;
    if (has("hw.optional.arm.FEAT_CRC32") || has("hw.optional.armv8_crc32")) cap |= 1UL << 7;
    if (has("hw.optional.arm.FEAT_LSE"))     cap |= 1UL << 8;  // HWCAP_ATOMICS
    if (has("hw.optional.arm.FEAT_FP16"))    cap |= (1UL << 9) | (1UL << 10);
    if (has("hw.optional.arm.FEAT_RDM"))     cap |= 1UL << 12;
    if (has("hw.optional.arm.FEAT_JSCVT"))   cap |= 1UL << 13;
    if (has("hw.optional.arm.FEAT_FCMA"))    cap |= 1UL << 14;
    if (has("hw.optional.arm.FEAT_LRCPC"))   cap |= 1UL << 15;
    if (has("hw.optional.arm.FEAT_DPB"))     cap |= 1UL << 16; // HWCAP_DCPOP
    if (has("hw.optional.arm.FEAT_SHA3"))    cap |= 1UL << 17;
    if (has("hw.optional.arm.FEAT_DotProd")) cap |= 1UL << 20; // HWCAP_ASIMDDP
    if (has("hw.optional.arm.FEAT_SHA512"))  cap |= 1UL << 21;
    if (has("hw.optional.arm.FEAT_FHM"))     cap |= 1UL << 23; // HWCAP_ASIMDFHM
    if (has("hw.optional.arm.FEAT_LRCPC2"))  cap |= 1UL << 26; // HWCAP_ILRCPC
    if (has("hw.optional.arm.FEAT_FlagM"))   cap |= 1UL << 27;
    return cap;
}
static unsigned long b_getauxval(unsigned long type) {
    static const unsigned long hwcap = compute_arm64_hwcap();
    switch (type) {
    case 6:  return (unsigned long)getpagesize(); // AT_PAGESZ
    case 16: return hwcap;                        // AT_HWCAP
    case 26: return 0;                            // AT_HWCAP2
    default: set_berrno(ENOENT); return 0;
    }
}

void libc_extra_add(SymbolMap& m) {
    m["__umask_chk"] = (void*)b_umask_chk;
    m["mktime"] = (void*)b_mktime;
    m["timelocal"] = (void*)b_mktime;
    m["timegm"] = (void*)b_timegm;
    m["gmtime_r"] = (void*)b_gmtime_r;
    m["gmtime"] = (void*)b_gmtime;
    m["localtime_r"] = (void*)b_localtime_r;
    m["localtime"] = (void*)b_localtime;
    m["setsockopt"] = (void*)b_setsockopt;
    m["getsockopt"] = (void*)b_getsockopt;
    m["inotify_init"] = (void*)b_inotify_init;
    m["inotify_add_watch"] = (void*)b_inotify_add_watch;
    m["pthread_attr_getguardsize"] = (void*)b_pthread_attr_getguardsize;
    m["sigaction"] = (void*)b_sigaction;
    m["signal"] = (void*)b_signal;
    m["bsd_signal"] = (void*)b_signal;
    m["sigemptyset"] = (void*)b_sigemptyset;
    m["sigfillset"] = (void*)b_sigfillset;
    m["sigaddset"] = (void*)b_sigaddset;
    m["sigdelset"] = (void*)b_sigdelset;
    m["sigismember"] = (void*)b_sigismember;
    m["sigprocmask"] = (void*)b_sigprocmask;
    m["pthread_sigmask"] = (void*)b_pthread_sigmask;
    m["sigsuspend"] = (void*)b_sigsuspend;
    m["pthread_kill"] = (void*)b_pthread_kill;
    m["raise"] = (void*)b_raise;
    m["kill"] = (void*)b_kill;
    m["sigaltstack"] = (void*)b_sigaltstack;

    m["sem_init"] = (void*)b_sem_init;
    m["sem_destroy"] = (void*)b_sem_destroy;
    m["sem_post"] = (void*)b_sem_post;
    m["sem_wait"] = (void*)b_sem_wait;
    m["sem_trywait"] = (void*)b_sem_trywait;
    m["sem_timedwait"] = (void*)b_sem_timedwait;
    m["sem_getvalue"] = (void*)b_sem_getvalue;

    m["syscall"] = (void*)b_syscall;
    m["statfs"] = (void*)b_statfs;
    m["getpwuid"] = (void*)b_getpwuid;
    m["memrchr"] = (void*)b_memrchr;
    m["flock"] = (void*)b_flock;
    m["div"] = (void*)(div_t (*)(int, int))::div;
    m["futimens"] = (void*)::futimens;
    m["clock"] = (void*)b_clock;
    m["getauxval"] = (void*)b_getauxval;
    if (m.count("fseeko")) m["fseeko64"] = m["fseeko"];
    if (m.count("ftello")) m["ftello64"] = m["ftello"];
}
