// Crash reporter that understands both Mach-O and our ELF libraries.
#include "common.h"

#include <mcpelauncher/linker.h>
#include <dlfcn.h>
#include <signal.h>
#include <string.h>
#include <unistd.h>
#include <sys/ucontext.h>
#include <pthread.h>
#include <string>

static void describe(uintptr_t addr, char* out, size_t n) {
    Dl_info info{};
    if (linker::dladdr((void*)addr, &info) && info.dli_fname) {
        const char* base = strrchr(info.dli_fname, '/');
        snprintf(out, n, "%s+0x%lx%s%s", base ? base + 1 : info.dli_fname, (unsigned long)(addr - (uintptr_t)info.dli_fbase),
                 info.dli_sname ? " " : "", info.dli_sname ? info.dli_sname : "");
        return;
    }
    if (dladdr((void*)addr, &info) && info.dli_fname) {
        const char* base = strrchr(info.dli_fname, '/');
        snprintf(out, n, "%s+0x%lx %s", base ? base + 1 : info.dli_fname, (unsigned long)(addr - (uintptr_t)info.dli_fbase),
                 info.dli_sname ? info.dli_sname : "");
        return;
    }
    snprintf(out, n, "?");
}

static void on_crash(int sig, siginfo_t* si, void* ucv) {
    ucontext_t* uc0 = (ucontext_t*)ucv;
    {
        // tools/patch_x18.py: `br x18` trampolines stash the target at [sp-112] and a
        // marker at [sp-104]; if the kernel zeroed x18 right before the branch we land
        // at pc 0 and can recover.
        auto& ss = uc0->uc_mcontext->__ss;
        uint64_t* sp = (uint64_t*)ss.__sp;
        if (ss.__pc == 0 && (sig == SIGSEGV || sig == SIGBUS) && sp[-13] == 0x5847) {
            sp[-13] = 0;
            ss.__pc = sp[-14];
            return;
        }
    }
    static std::atomic<int> once{0};
    if (once.exchange(1)) _exit(128 + sig);
    ucontext_t* uc = (ucontext_t*)ucv;
    auto& ss = uc->uc_mcontext->__ss;
    char name[64] = {};
    pthread_getname_np(pthread_self(), name, sizeof name);
    char buf[512];
    fprintf(stderr, "\n=== CRASH signal %d at fault addr %p, thread '%s'\n", sig, si->si_addr, name);
    describe(ss.__pc, buf, sizeof buf);
    fprintf(stderr, "  pc  %016llx %s\n", ss.__pc, buf);
    describe(ss.__lr, buf, sizeof buf);
    fprintf(stderr, "  lr  %016llx %s\n", ss.__lr, buf);
    for (int i = 0; i < 29; i++) fprintf(stderr, "  x%-2d %016llx%s", i, ss.__x[i], i % 4 == 3 ? "\n" : "");
    fprintf(stderr, "\n  sp  %016llx fp %016llx\n", ss.__sp, ss.__fp);
    uintptr_t fp = ss.__fp;
    for (int i = 0; i < 40 && fp && !(fp & 7); i++) {
        uintptr_t ret = ((uintptr_t*)fp)[1];
        if (!ret) break;
        describe(ret, buf, sizeof buf);
        fprintf(stderr, "  #%-2d %016lx %s\n", i, ret, buf);
        uintptr_t next = ((uintptr_t*)fp)[0];
        if (next <= fp) break;
        fp = next;
    }
    fflush(stderr);
    _exit(128 + sig);
}

void crash_install() {
    static char altstack[1 << 16];
    stack_t st{};
    st.ss_sp = altstack;
    st.ss_size = sizeof altstack;
    sigaltstack(&st, nullptr);
    struct sigaction sa{};
    sa.sa_sigaction = on_crash;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    for (int s : {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT, SIGTRAP})
        sigaction(s, &sa, nullptr);
}

// ---- hitch profiler (CR_HITCH=1): a watchdog samples the UnityMain stack when a
// frame runs longer than 20 ms, so we can see where the time goes.
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <thread>
#include <chrono>
static std::atomic<uint64_t> g_frameStartNs{0};
static mach_port_t g_mainThread;

static uint64_t mono_now() { return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

void hitch_frame_begin() { g_frameStartNs = mono_now(); }
void hitch_frame_end() { g_frameStartNs = 0; }

static std::string sample_thread(mach_port_t th) {
    if (thread_suspend(th) != KERN_SUCCESS) return "?";
    arm_thread_state64_t st;
    mach_msg_type_number_t cnt = ARM_THREAD_STATE64_COUNT;
    thread_get_state(th, ARM_THREAD_STATE64, (thread_state_t)&st, &cnt);
    char buf[256];
    std::string line;
    describe(arm_thread_state64_get_pc(st), buf, sizeof buf);
    line += buf;
    describe(arm_thread_state64_get_lr(st), buf, sizeof buf);
    line += " <- "; line += buf;
    uintptr_t fp = arm_thread_state64_get_fp(st);
    for (int i = 0; i < 10 && fp && !(fp & 7); i++) {
        uintptr_t frame[2];
        mach_vm_size_t got = 0;
        if (mach_vm_read_overwrite(mach_task_self(), fp, 16, (mach_vm_address_t)frame, &got) != KERN_SUCCESS) break;
        if (!frame[1]) break;
        describe(frame[1], buf, sizeof buf);
        line += " <- "; line += buf;
        if (frame[0] <= fp) break;
        fp = frame[0];
    }
    thread_resume(th);
    return line;
}

static mach_port_t find_thread(const char* name) {
    thread_act_array_t threads;
    mach_msg_type_number_t n;
    mach_port_t found = MACH_PORT_NULL;
    if (task_threads(mach_task_self(), &threads, &n) != KERN_SUCCESS) return found;
    for (mach_msg_type_number_t i = 0; i < n; i++) {
        pthread_t pt = pthread_from_mach_thread_np(threads[i]);
        char nm[64] = {};
        if (pt) pthread_getname_np(pt, nm, sizeof nm);
        if (!found && strcmp(nm, name) == 0) found = threads[i];
        else mach_port_deallocate(mach_task_self(), threads[i]);
    }
    vm_deallocate(mach_task_self(), (vm_address_t)threads, n * sizeof(thread_act_t));
    return found;
}

void hitch_profiler_start() {
    if (!getenv("CR_HITCH")) return;
    g_mainThread = mach_thread_self();
    std::thread([] {
        pthread_setname_np("hitch-watchdog");
        uint64_t lastFrame = 0;
        int samples = 0;
        for (;;) {
            std::this_thread::sleep_for(std::chrono::milliseconds(4));
            uint64_t start = g_frameStartNs;
            if (!start) continue;
            uint64_t dt = mono_now() - start;
            if (dt < 20000000ull) continue;
            if (start != lastFrame) { lastFrame = start; samples = 0; }
            if (samples++ >= 6) continue;
            if (thread_suspend(g_mainThread) != KERN_SUCCESS) continue;
            arm_thread_state64_t st;
            mach_msg_type_number_t cnt = ARM_THREAD_STATE64_COUNT;
            thread_get_state(g_mainThread, ARM_THREAD_STATE64, (thread_state_t)&st, &cnt);
            char buf[256];
            std::string line;
            describe(arm_thread_state64_get_pc(st), buf, sizeof buf);
            line += buf;
            uintptr_t fp = arm_thread_state64_get_fp(st);
            describe(arm_thread_state64_get_lr(st), buf, sizeof buf);
            line += " <- "; line += buf;
            for (int i = 0; i < 14 && fp && !(fp & 7); i++) {
                uintptr_t frame[2];
                mach_vm_size_t got = 0;
                if (mach_vm_read_overwrite(mach_task_self(), fp, 16, (mach_vm_address_t)frame, &got) != KERN_SUCCESS) break;
                uintptr_t ret = frame[1];
                if (!ret) break;
                describe(ret, buf, sizeof buf);
                line += " <- "; line += buf;
                uintptr_t next = frame[0];
                if (next <= fp) break;
                fp = next;
            }
            thread_resume(g_mainThread);
            fprintf(stderr, "[hitch %.0fms] %s\n", dt / 1e6, line.c_str());
            static mach_port_t gfx = MACH_PORT_NULL;
            if (!gfx) gfx = find_thread("UnityGfxDeviceWorker");
            if (gfx && line.find("futex_wait") != std::string::npos)
                fprintf(stderr, "    [gfx] %s\n", sample_thread(gfx).c_str());
        }
    }).detach();
}
