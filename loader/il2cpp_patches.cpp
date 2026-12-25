// IL2CPP method patching: once il2cpp_init has run we look up managed methods by
// name through the il2cpp C API and overwrite their compiled bodies.
// This is the hook point for mods; it's also how we stub out services that can't
// work without a real Android runtime (Firebase's Java side).
#include "common.h"

#include <mcpelauncher/linker.h>
#ifdef CROSSY_WEB
// Code cannot be modified at run time in wasm. A native debugging run logs every patch it applies
// ("PATCH kind addr target"); the translator applies the same list ahead of time.
extern "C" int crw_native;
extern "C" void* crw_hook_orig[64][2]; // {target, address of the original}, filled in by the translator
#define pthread_jit_write_protect_np(x)
#define sys_icache_invalidate(p, n) __builtin___clear_cache((char*)(p), (char*)(p) + (n))
#ifndef MAP_JIT
#define MAP_JIT 0
#endif
#else
#include <libkern/OSCacheControl.h>
#endif
#include <pthread.h>
#include <cstring>
#include <vector>
#include <map>
#include <string>
#include <sys/mman.h>
#include <cstdlib>

struct Il2CppDomain;
struct Il2CppAssembly;
struct Il2CppImage;
struct Il2CppClass;
struct MethodInfo { void* methodPointer; };

static Il2CppDomain* (*il2cpp_domain_get)();
static const Il2CppAssembly** (*il2cpp_domain_get_assemblies)(const Il2CppDomain*, size_t*);
static const Il2CppImage* (*il2cpp_assembly_get_image)(const Il2CppAssembly*);
static const char* (*il2cpp_image_get_name)(const Il2CppImage*);
static Il2CppClass* (*il2cpp_class_from_name)(const Il2CppImage*, const char*, const char*);
static const MethodInfo* (*il2cpp_class_get_method_from_name)(Il2CppClass*, const char*, int);
static void* (*il2cpp_resolve_icall)(const char*);
static const MethodInfo* (*il2cpp_class_get_methods)(Il2CppClass*, void**);
static Il2CppClass* (*il2cpp_class_get_nested_types)(Il2CppClass*, void**);
static const char* (*il2cpp_class_get_name)(Il2CppClass*);
struct Il2CppObject;
struct Il2CppString;
static Il2CppString* (*il2cpp_string_new)(const char*);
static const char16_t* (*il2cpp_string_chars)(Il2CppString*);
static int32_t (*il2cpp_string_length)(Il2CppString*);
static Il2CppObject* (*il2cpp_array_new)(Il2CppClass*, uintptr_t);
static Il2CppClass* (*il2cpp_object_get_class)(Il2CppObject*);
static Il2CppObject* (*il2cpp_runtime_invoke)(const MethodInfo*, void*, void**, Il2CppObject**);
static const char* (*il2cpp_method_get_name)(const MethodInfo*);

enum class PatchKind { Ret, Ret0, Ret1 };
struct ManagedPatch {
    const char* image;  // e.g. "Firebase.Crashlytics.dll"
    const char* ns;
    const char* klass;
    const char* method;
    int argc;
    PatchKind kind;
    const char* why;
};

// Firebase's C++ SDK needs its embedded Java/dex helpers, which we can't run. Its C#
// wrappers then throw TypeInitializationException, which kills BootController's
// startup coroutine (it logs boot stages to Crashlytics). Turn Crashlytics into no-ops.
static const ManagedPatch kPatches[] = {
    {"Firebase.Crashlytics.dll", "Firebase.Crashlytics", "Crashlytics", "SetCustomKey", 2, PatchKind::Ret, "firebase"},
    {"Firebase.Crashlytics.dll", "Firebase.Crashlytics", "Crashlytics", "LogException", 1, PatchKind::Ret, "firebase"},
    {"Firebase.Crashlytics.dll", "Firebase.Crashlytics", "Crashlytics", "LogExceptionAsFatal", 1, PatchKind::Ret, "firebase"},
    {"Firebase.Crashlytics.dll", "Firebase.Crashlytics", "Crashlytics", "Log", 1, PatchKind::Ret, "firebase"},
    {"Firebase.Crashlytics.dll", "Firebase.Crashlytics", "Crashlytics", "SetUserId", 1, PatchKind::Ret, "firebase"},
    {"Firebase.Crashlytics.dll", "Firebase.Crashlytics", "Crashlytics", "set_IsCrashlyticsCollectionEnabled", 1, PatchKind::Ret, "firebase"},
    {"Firebase.Crashlytics.dll", "Firebase.Crashlytics", "Crashlytics", "Initialize", 0, PatchKind::Ret, "firebase"},
    // Every character counts as unlocked and purchased (incl. the IAP-only modes
    // like Slippy Penguin's Slip & Slide, which can't be bought without Play billing).
    {"Assembly-CSharp.dll", "", "Character", "IsUnlocked", 0, PatchKind::Ret1, "unlock all"},
    {"Assembly-CSharp.dll", "", "Character", "IsPurchased", 0, PatchKind::Ret1, "unlock all"},
    // Android-only services without a Java side throw or spam logs during boot:
    // ~600x "PurchaseType not available until store data has loaded", Tenjin NRE,
    // UnityNotificationManager JNI storm + exception, and Play Billing NRE.
    {"Assembly-CSharp.dll", "", "Character", "GetConfiguredPurchaseType", 0, PatchKind::Ret0, "no play billing"},
    {"Assembly-CSharp.dll", "", "Metrics", "Tenjin_Connect", 0, PatchKind::Ret, "no tenjin"},
    {"Assembly-CSharp.dll", "", "Metrics", "Tenjin_LogEvent", 2, PatchKind::Ret, "no tenjin"},
    {"Assembly-CSharp.dll", "", "Metrics", "Tenjin_LogPurchase", 1, PatchKind::Ret, "no tenjin"},
    {"Assembly-CSharp.dll", "", "DeviceNotifications", "Startup", 0, PatchKind::Ret, "no android notifications"},
    {"Assembly-CSharp.dll", "", "DeviceNotifications", "ClearLocalNotifications", 0, PatchKind::Ret, "no android notifications"},
    {"Assembly-CSharp.dll", "", "DeviceNotifications", "SetLocalNotifications", 0, PatchKind::Ret, "no android notifications"},
    {"Assembly-CSharp.dll", "", "DeviceNotifications", "OnApplicationPause", 1, PatchKind::Ret, "no android notifications"},
    {"Assembly-CSharp.dll", "", "GenericBiller", "Init", 0, PatchKind::Ret, "no play billing"},
#ifdef CROSSY_WEB
    // No UDP in a browser: the lookup fails at once and is tried again in a new thread every frame. The clock's
    // retries and its last resort over HTTP go on without it.
    {"Assembly-CSharp.dll", "", "CloudTime", "UpdateNetworkTimeOffset", 0, PatchKind::Ret, "no ntp"},
#endif
};

static const Il2CppImage* find_image(const char* name) {
    size_t n = 0;
    auto assemblies = il2cpp_domain_get_assemblies(il2cpp_domain_get(), &n);
    for (size_t i = 0; i < n; i++) {
        auto img = il2cpp_assembly_get_image(assemblies[i]);
        if (img && strcmp(il2cpp_image_get_name(img), name) == 0) return img;
    }
    return nullptr;
}

static bool write_code(void* at, const uint32_t* insns, size_t count) {
#ifdef CROSSY_WEB
    if (!crw_native) return true;
    if (count == 2) LOGI("PATCH ret %p %d", at, insns[0] == 0xD2800020);
    if (count == 1) LOGI("PATCH insn %p %08x", at, insns[0]);
#endif
    pthread_jit_write_protect_np(0);
    memcpy(at, insns, count * 4);
    pthread_jit_write_protect_np(1);
    sys_icache_invalidate(at, count * 4);
    return true;
}

void* il2cpp_find_method(const char* image, const char* ns, const char* klass, const char* method, int argc) {
    auto img = find_image(image);
    if (!img) return nullptr;
    auto k = il2cpp_class_from_name(img, ns, klass);
    if (!k) return nullptr;
    auto m = il2cpp_class_get_method_from_name(k, method, argc);
    return m ? m->methodPointer : nullptr;
}

// ---------------------------------------------------------------- inline hooks
// Overwrites the first 4 instructions of `target` with an absolute jump to
// `replacement`; returns a trampoline that runs the displaced instructions and
// jumps back (call it to invoke the original). adrp/ldr-literal are relocated;
// other PC-relative instructions in the prologue make the hook fail.
static uint32_t* g_trampPool;
static size_t g_trampUsed;

void* hook_function(void* target, void* replacement) {
#ifdef CROSSY_WEB
    if (!crw_native) {
        for (auto& h : crw_hook_orig) if (h[0] == target) return h[1];
        return nullptr;
    }
    LOGI("PATCH hook %p %p", target, replacement);
#endif
    if (!g_trampPool) {
        g_trampPool = (uint32_t*)mmap(nullptr, 1 << 16, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS | MAP_JIT, -1, 0);
        if (g_trampPool == MAP_FAILED) { g_trampPool = nullptr; return nullptr; }
    }
    uint32_t* src = (uint32_t*)target;
    uint32_t code[32];
    uint64_t lits[8];
    int n = 0, nl = 0;
    int litFix[8];  // code index of ldr-literal needing patch to lits[i]
    for (int i = 0; i < 4; i++) {
        uint32_t w = src[i];
        uint64_t pc = (uint64_t)&src[i];
        if ((w & 0x9F000000) == 0x90000000) { // adrp
            int64_t imm = ((int64_t)(((w >> 5) & 0x7FFFF) << 2 | ((w >> 29) & 3)) << 43) >> 31;
            lits[nl] = (pc & ~0xFFFull) + imm;
            litFix[nl++] = n;
            code[n++] = 0x58000000 | (w & 31); // ldr xd, =lit
        } else if ((w & 0xFF000000) == 0x58000000) { // ldr x, literal
            int64_t off = ((int64_t)((w >> 5) & 0x7FFFF) << 45) >> 43;
            lits[nl] = *(uint64_t*)(pc + off);
            litFix[nl++] = n;
            code[n++] = 0x58000000 | (w & 31);
        } else if ((w & 0x1F000000) == 0x10000000 || (w & 0x7C000000) == 0x14000000 || (w & 0xFF000010) == 0x54000000 ||
                   (w & 0x7E000000) == 0x34000000 || (w & 0x7E000000) == 0x36000000 || (w & 0x3B000000) == 0x18000000) {
            LOGW("hook_function: unsupported pc-relative instruction %08x at %p", w, (void*)pc);
            return nullptr;
        } else {
            code[n++] = w;
        }
    }
    code[n++] = 0x58000050; // ldr x16, #8
    code[n++] = 0xD61F0200; // br x16
    uint64_t back = (uint64_t)target + 16;
    memcpy(&code[n], &back, 8); n += 2;
    for (int i = 0; i < nl; i++) {
        if (n & 1) code[n++] = 0xD503201F; // align literal
        code[litFix[i]] |= ((n - litFix[i]) & 0x7FFFF) << 5;
        memcpy(&code[n], &lits[i], 8); n += 2;
    }
    uint32_t* tramp = g_trampPool + g_trampUsed;
    g_trampUsed += (n + 3) & ~3;
    uint32_t jump[4] = {0x58000050, 0xD61F0200, 0, 0};
    uint64_t rep = (uint64_t)replacement;
    memcpy(&jump[2], &rep, 8);
    pthread_jit_write_protect_np(0);
    memcpy(tramp, code, n * 4);
    memcpy(target, jump, 16);
    pthread_jit_write_protect_np(1);
    sys_icache_invalidate(tramp, n * 4);
    sys_icache_invalidate(target, 16);
    return tramp;
}

// Point a managed method at a native replacement (absolute jump, no trampoline).
static bool replace_function(void* target, void* fn) {
    if (!target) return false;
#ifdef CROSSY_WEB
    if (crw_native) LOGI("PATCH jump %p %p", target, fn);
#endif
    uint32_t jump[4] = {0x58000050, 0xD61F0200, 0, 0};
    uint64_t f = (uint64_t)fn;
    memcpy(&jump[2], &f, 8);
    return write_code(target, jump, 4);
}

static const MethodInfo* find_method_info(const char* image, const char* ns, const char* klass, const char* method, int argc) {
    auto img = find_image(image);
    auto k = img ? il2cpp_class_from_name(img, ns, klass) : nullptr;
    return k ? il2cpp_class_get_method_from_name(k, method, argc) : nullptr;
}

static Il2CppObject* invoke(const MethodInfo* m, void* self, void** args) {
    if (!m) return nullptr;
    Il2CppObject* exc = nullptr;
    Il2CppObject* r = il2cpp_runtime_invoke(m, self, args, &exc);
    if (exc) LOGW("managed exception invoking method %p", (void*)m);
    return r;
}

static std::string utf8(Il2CppString* s) {
    std::string out;
    if (!s) return out;
    const char16_t* c = il2cpp_string_chars(s);
    for (int i = 0, n = il2cpp_string_length(s); i < n; i++) out += c[i] < 0x80 ? (char)c[i] : '?';
    return out;
}

// ---------------------------------------------------------------- remote config
// Replaces HipsterWhale's FirebaseRemoteConfigProvider so it is fed from
// remote_config.cpp (REST fetch) instead of the Firebase SDK.
std::map<std::string, std::string> remote_config_entries(int waitMs);
bool remote_config_get(const std::string& key, std::string& out);

static Il2CppObject* completed_task() {
    static const MethodInfo* m = find_method_info("mscorlib.dll", "System.Threading.Tasks", "Task", "get_CompletedTask", 0);
    return m ? invoke(m, nullptr, nullptr) : nullptr;
}

static Il2CppObject* hk_rc_InitialiseAsync(char* self, const void*) {
    auto entries = remote_config_entries(4000);
    static const MethodInfo* isForEnv = find_method_info("HWRemoteConfig.Firebase.dll", "HipsterWhale.RemoteConfig.Firebase", "FirebaseRemoteConfigUtils", "IsEntryForEnvironment", 2);
    static const MethodInfo* parseAddr = find_method_info("HWRemoteConfig.Firebase.dll", "HipsterWhale.RemoteConfig.Firebase", "FirebaseRemoteConfigUtils", "ParseAddress", 2);
    static const MethodInfo* getEnv = find_method_info("HWRemoteConfig.dll", "HipsterWhale.RemoteConfig", "RemoteConfigManager", "get_Environment", 0);
    static const MethodInfo* onInit = find_method_info("HWRemoteConfig.dll", "HipsterWhale.RemoteConfig", "RemoteConfigManager", "OnProviderInitialised", 1);
    static const MethodInfo* onData = find_method_info("HWRemoteConfig.dll", "HipsterWhale.RemoteConfig", "RemoteConfigManager", "OnDataAvailable", 2);
    static const MethodInfo* onUnchanged = find_method_info("HWRemoteConfig.dll", "HipsterWhale.RemoteConfig", "RemoteConfigManager", "OnDataUnchangedAfterUpdateAttempt", 2);
    if (!isForEnv || !parseAddr || !getEnv) LOGW("remote config: helpers missing (%p %p %p)", (void*)isForEnv, (void*)parseAddr, (void*)getEnv);
    Il2CppObject* list = *(Il2CppObject**)(self + 0x50); // m_Addresses
    const MethodInfo* add = list ? il2cpp_class_get_method_from_name(il2cpp_object_get_class(list), "Add", 1) : nullptr;
    int env = 0;
    if (getEnv) if (auto boxed = invoke(getEnv, nullptr, nullptr)) env = *(int*)((char*)boxed + 0x10);
    int added = 0;
    for (auto& e : entries) {
        Il2CppString* key = il2cpp_string_new(e.first.c_str());
        void* a1[] = {key, &env};
        auto ok = isForEnv ? invoke(isForEnv, nullptr, a1) : nullptr;
        if (!isForEnv) continue;
        if (!ok || !*(bool*)((char*)ok + 0x10)) continue;
        Il2CppString* addr = nullptr;
        void* a2[] = {key, &addr};
        auto parsed = parseAddr ? invoke(parseAddr, nullptr, a2) : nullptr;
        if (!parsed || !*(bool*)((char*)parsed + 0x10) || !addr) continue;
        if (add) { void* a3[] = {addr}; invoke(add, list, a3); added++; }
    }
    *(bool*)(self + 0x27) = false;          // m_Initialising
    *(bool*)(self + 0x28) = true;           // m_Initialised
    *(int*)(self + 0x2C) = 1;               // m_CompletedFetchCount
    *(Il2CppObject**)(self + 0x38) = (Il2CppObject*)self; // m_Firebase: any non-null receiver for GetValue
    LOGI("remote config provider: %d addresses for env %d (%zu entries)", added, env, entries.size());
    void* p1[] = {self};
    if (onInit) invoke(onInit, nullptr, p1);
    int source = 2; // DataSource.Remote
    void* p2[] = {self, &source};
    if (onData) invoke(onData, nullptr, p2);
    // Boot waits (up to 5 s) for every online provider to finish a remote update
    // attempt; nothing else reports that for us.
    if (onUnchanged) invoke(onUnchanged, nullptr, p2);
    else LOGW("remote config: OnDataUnchangedAfterUpdateAttempt missing, boot will wait 5 s");
    return completed_task();
}

static Il2CppObject* hk_rc_TryRefreshAsync(char*, const void*) { return completed_task(); }

struct ConfigValueRet { Il2CppObject* data; int64_t source; };
static ConfigValueRet hk_rc_GetValue(void*, Il2CppString* key, const void*) {
    static Il2CppClass* byteClass = [] {
        auto img = find_image("mscorlib.dll");
        return img ? il2cpp_class_from_name(img, "System", "Byte") : nullptr;
    }();
    std::string v;
    bool found = remote_config_get(utf8(key), v);
    Il2CppObject* arr = il2cpp_array_new(byteClass, v.size());
    memcpy((char*)arr + 0x20, v.data(), v.size());
    return {arr, found ? 2 : 0}; // ValueSource.RemoteValue / StaticValue
}

static void install_remote_config() {
    bool ok = replace_function(il2cpp_find_method("HWRemoteConfig.Firebase.dll", "HipsterWhale.RemoteConfig.Firebase", "FirebaseRemoteConfigProvider", "InitialiseAsync", 0), (void*)hk_rc_InitialiseAsync)
           && replace_function(il2cpp_find_method("HWRemoteConfig.Firebase.dll", "HipsterWhale.RemoteConfig.Firebase", "FirebaseRemoteConfigProvider", "TryRefreshAsync", 0), (void*)hk_rc_TryRefreshAsync)
           && replace_function(il2cpp_find_method("Firebase.RemoteConfig.dll", "Firebase.RemoteConfig", "FirebaseRemoteConfig", "GetValue", 1), (void*)hk_rc_GetValue);
    LOGI("remote config provider replaced: %s", ok ? "ok" : "FAILED");
}

// ---------------------------------------------------------------- desktop tweaks

// UI scale: uGUI canvases scale with screen size, which on a large landscape
// window makes every button enormous. Multiply CanvasScaler's computed factor.
static void (*orig_SetScaleFactor)(void* self, float f, const void* mi);
static float g_uiScale = 1.0f;
static void hook_SetScaleFactor(void* self, float f, const void* mi) {
    orig_SetScaleFactor(self, f * g_uiScale, mi);
}

// Keyboard arrows drive the game's controller navigation, which marks a button
// "selected" and draws a red selection border around it. Render every button
// as unselected (the selection itself, and Enter/Space on it, still work).
static void (*orig_VisualsController_UpdateVisuals)(char*, const void*);
static void hook_VisualsController_UpdateVisuals(char* self, const void* mi) {
    bool& selected = *(bool*)(self + 0x51); // UIVisualsController.m_IsSelected
    bool was = selected;
    selected = false;
    orig_VisualsController_UpdateVisuals(self, mi);
    selected = was;
}

static void install_no_selection_highlights() {
    void* m = il2cpp_find_method("Assembly-CSharp.dll", "HipsterWhale.CrossyRoad.UI", "UIVisualsController", "UpdateVisuals", 0);
    if (m && (*(void**)&orig_VisualsController_UpdateVisuals = hook_function(m, (void*)hook_VisualsController_UpdateVisuals)))
        LOGI("button selection highlights disabled");
    else
        LOGW("could not hook UIVisualsController.UpdateVisuals (%p)", m);
}

// The boot scene shows the logos for a fixed minimum time even when the game has
// finished loading. Drop the minimum; the boot sequence still waits for loading.
static void (*orig_BootController_Awake)(char*, const void*);
static float g_splashSecs = 0;
static void hook_BootController_Awake(char* self, const void* mi) {
    float& minimum = *(float*)(self + 0x30); // BootController.minimumSplashDuration
    LOGI("boot: minimum splash %.2f s -> %.2f s", minimum, g_splashSecs);
    minimum = g_splashSecs;
    orig_BootController_Awake(self, mi);
}

static void install_short_splash() {
    const char* secs = getenv("CR_SPLASH_SECS"); // negative keeps the game's own duration
    if (secs) g_splashSecs = (float)atof(secs);
    if (g_splashSecs < 0) return;
    void* m = il2cpp_find_method("Assembly-CSharp.dll", "", "BootController", "Awake", 0);
    if (!m || !(*(void**)&orig_BootController_Awake = hook_function(m, (void*)hook_BootController_Awake)))
        LOGW("could not hook BootController.Awake (%p)", m);
}

static void (*icall_set_targetFrameRate)(int);
static int (*icall_get_targetFrameRate)();
static void (*icall_set_vSyncCount)(int);
static int g_targetFps;

// Boot measures which frame rates "work" by setting Application.targetFrameRate and
// watching ~20 frames of each (0.8 s in total). game_thread() paces every frame at
// the display rate whatever the game asks for, so that is the only rate that ever
// passes: say so without measuring.
// Returns Nullable<bool>: byte 0 = has value, byte 1 = value.
static uint16_t hook_IsFrameRateSupported(void*, int fps, const void*) { return fps >= g_targetFps ? 0x0101 : 0x0001; }

static void install_skip_fps_test() {
    if (getenv("CR_FPSTEST")) return;
    if (!replace_function(il2cpp_find_method("Assembly-CSharp.dll", "HipsterWhale.CrossyRoad.Performance", "PerformanceTest", "IsFrameRateSupported", 1), (void*)hook_IsFrameRateSupported))
        LOGW("could not replace PerformanceTest.IsFrameRateSupported");
}

static bool (*il2cpp_gc_is_incremental)();
static int64_t (*il2cpp_gc_get_heap_size)();
static int64_t (*il2cpp_gc_get_used_size)();
static int64_t (*il2cpp_gc_get_max_time_slice_ns)();

// Called on the Unity main thread every frame; the game sets 60 fps itself.
void il2cpp_tick() {
    static const bool diag = getenv("CR_DIAG") != nullptr;
    if (diag) {
        static int n = 0;
        if (n++ % 600 == 300) {
            static auto reach = (int (*)())il2cpp_resolve_icall("UnityEngine.Application::get_internetReachability()");
            static auto inet = (bool (*)(const void*))il2cpp_find_method("Assembly-CSharp.dll", "", "CrossyDeviceInfo", "IsInternetAvailable", 0);
            LOGI("diag: internetReachability=%d IsInternetAvailable=%d", reach ? reach() : -1, inet ? inet(nullptr) : -1);
        }
    }
    static const bool gcLog = getenv("CR_GCLOG") != nullptr;
    if (gcLog && il2cpp_gc_get_heap_size) {
        static int n = 0;
        if (n++ % 240 == 0)
            LOGI("gc: incremental=%d slice=%lldus heap=%lldMB used=%lldMB", il2cpp_gc_is_incremental(), (long long)il2cpp_gc_get_max_time_slice_ns() / 1000,
                 (long long)il2cpp_gc_get_heap_size() >> 20, (long long)il2cpp_gc_get_used_size() >> 20);
    }
    if (!g_targetFps || !icall_set_targetFrameRate) return;
    // Let game_thread() do all frame pacing: when targetFrameRate == refreshHz,
    // Unity's Android Choreographer pacer computes round(refreshHz/target)=1 and
    // blocks UnityMain in pthread_cond_wait on a separate, unsynchronized timer.
    // Setting targetFrameRate > 2*refreshHz makes Unity's vsync divider round to 0.
    int unityTarget = std::max(g_targetFps * 4, 1000);
    if (!icall_get_targetFrameRate || icall_get_targetFrameRate() != unityTarget) {
        icall_set_targetFrameRate(unityTarget);
        if (icall_set_vSyncCount) icall_set_vSyncCount(0);
        LOGI("targetFrameRate -> %d (host pacing %d fps)", unityTarget, g_targetFps);
    }
}

void il2cpp_set_target_fps(int fps) { g_targetFps = fps; }

// Asks the GameController a yes/no question; -1 while the game is not up yet.
static int ask_game_controller(void*& is, const char* method) {
    if (!icall_set_targetFrameRate) return -1; // il2cpp is not up before the first frame
    static auto getInstance = (void* (*)(const void*))il2cpp_find_method("Assembly-CSharp.dll", "", "GameController", "get_instance", 0);
    if (!is) is = il2cpp_find_method("Assembly-CSharp.dll", "", "GameController", method, 0);
    void* gc = getInstance && is ? getInstance(nullptr) : nullptr;
    return gc ? ((bool (*)(void*, const void*))is)(gc, nullptr) : -1;
}
// True while the game is waiting for the tap that starts a run (title screen).
// There keyboard input only drives UI navigation, so the loader turns the key
// into a touch gesture instead. Main thread only.
bool game_waiting_for_tap() {
    static void* is;
    return ask_game_controller(is, "IsReadyToStartGameWithTap") == 1;
}
// Still loading, or in a run that is not over; also while paused, where any touch
// resumes. Main thread only.
bool game_loading_or_in_run() {
    static void *started, *over;
    return ask_game_controller(started, "get_IsGameStarted") != 0 && ask_game_controller(over, "get_IsGameOver") != 1;
}

static void apply_desktop_tweaks() {
    *(void**)&icall_set_targetFrameRate = il2cpp_resolve_icall("UnityEngine.Application::set_targetFrameRate(System.Int32)");
    *(void**)&icall_get_targetFrameRate = il2cpp_resolve_icall("UnityEngine.Application::get_targetFrameRate()");
    *(void**)&icall_set_vSyncCount = il2cpp_resolve_icall("UnityEngine.QualitySettings::set_vSyncCount(System.Int32)");
    LOGI("icalls: set_targetFrameRate %p get %p vSync %p", (void*)icall_set_targetFrameRate, (void*)icall_get_targetFrameRate, (void*)icall_set_vSyncCount);

    // The game logs hundreds of errors (e.g. "PurchaseType not available until store
    // data has loaded", since there's no Play billing); Unity captures a managed stack
    // trace for each, which was a big source of frame hitches. Turn traces off.
    if (auto setTrace = (void (*)(int, int))il2cpp_resolve_icall("UnityEngine.Application::SetStackTraceLogType(UnityEngine.LogType,UnityEngine.StackTraceLogType)")) {
        const char* traces = getenv("CR_STACKTRACES"); // 1: script-only traces for everything
        for (int type = 0; type <= 4; type++) setTrace(type, traces ? 1 : 0);
        LOGI("log stack traces %s", traces ? "enabled" : "disabled");
    }

    const char* ui = getenv("CR_UI_SCALE");
    g_uiScale = ui ? (float)atof(ui) : 0.7f;
    { // also at 1: the web translation always jumps to the hook
        void* m = il2cpp_find_method("UnityEngine.UI.dll", "UnityEngine.UI", "CanvasScaler", "SetScaleFactor", 1);
        if (m && (*(void**)&orig_SetScaleFactor = hook_function(m, (void*)hook_SetScaleFactor)))
            LOGI("CanvasScaler.SetScaleFactor hooked, UI scale %.2f", g_uiScale);
        else
            LOGW("could not hook CanvasScaler.SetScaleFactor");
    }
}

// Patch every method of a class whose name starts with one of the prefixes.
static void patch_all_named(const char* image, const char* ns, const char* klass, std::initializer_list<const char*> prefixes) {
    auto img = find_image(image);
    auto k = img ? il2cpp_class_from_name(img, ns, klass) : nullptr;
    if (!k) { LOGW("il2cpp patch: class %s.%s not found", ns, klass); return; }
    void* iter = nullptr;
    int count = 0;
    while (auto m = il2cpp_class_get_methods(k, &iter)) {
        const char* name = il2cpp_method_get_name(m);
        for (auto p : prefixes) {
            if (strncmp(name, p, strlen(p)) == 0 && m->methodPointer) {
                uint32_t ret[] = {0xD2800000, 0xD65F03C0};
                write_code(m->methodPointer, ret, 2);
                count++;
                break;
            }
        }
    }
    LOGI("il2cpp patch: %s.%s: %d methods stubbed", ns, klass, count);
}

#ifdef CROSSY_WEB
// Debugging aid: write "address Namespace.Class::Method" for all compiled managed methods.
static void dump_methods(const char* path) {
    void* h = linker::dlopen("libil2cpp.so", 0);
    auto count = (size_t (*)(const Il2CppImage*))linker::dlsym(h, "il2cpp_image_get_class_count");
    auto get = (Il2CppClass* (*)(const Il2CppImage*, size_t))linker::dlsym(h, "il2cpp_image_get_class");
    auto cname = (const char* (*)(Il2CppClass*))linker::dlsym(h, "il2cpp_class_get_name");
    auto ns = (const char* (*)(Il2CppClass*))linker::dlsym(h, "il2cpp_class_get_namespace");
    FILE* f = fopen(path, "w");
    if (!f || !count || !get) return;
    size_t n = 0, total = 0;
    auto assemblies = il2cpp_domain_get_assemblies(il2cpp_domain_get(), &n);
    for (size_t i = 0; i < n; i++) {
        auto img = il2cpp_assembly_get_image(assemblies[i]);
        for (size_t c = 0, m = count(img); c < m; c++) {
            Il2CppClass* k = get(img, c); void* it = nullptr;
            while (auto me = il2cpp_class_get_methods(k, &it)) if (me->methodPointer) { fprintf(f, "%lx %s.%s::%s\n", (unsigned long)me->methodPointer, ns(k), cname(k), il2cpp_method_get_name(me)); total++; }
        }
    }
    fclose(f);
    LOGI("dumped %zu managed methods to %s", total, path);
}
#endif

// ---- redundant memory cleanups
// Replaces direct calls (or, for `insn` == ret, the tail call) to `callee` within the
// first `bytes` of `code`. Returns how many were patched.
static int patch_calls(void* code, size_t bytes, void* callee, bool tail, uint32_t insn) {
    if (!code || !callee) return 0;
    uint32_t* p = (uint32_t*)code;
    int count = 0;
    for (size_t i = 0; i < bytes / 4; i++) {
        if ((p[i] & 0xFC000000) != (tail ? 0x14000000u : 0x94000000u)) continue;
        int64_t off = ((int64_t)(p[i] & 0x03FFFFFF) << 38) >> 36;
        if ((char*)&p[i] + off != (char*)callee) continue;
        write_code(&p[i], &insn, 1);
        count++;
    }
    return count;
}

// Bodies of `method` in every nested class whose name starts with `prefix` (coroutine
// and async state machines; overloads each get their own).
static std::vector<void*> find_nested_methods(const char* image, const char* ns, const char* klass, const char* prefix, const char* method, int argc) {
    std::vector<void*> out;
    auto img = find_image(image);
    auto k = img ? il2cpp_class_from_name(img, ns, klass) : nullptr;
    void* iter = nullptr;
    while (auto n = k ? il2cpp_class_get_nested_types(k, &iter) : nullptr) {
        if (strncmp(il2cpp_class_get_name(n), prefix, strlen(prefix)) != 0) continue;
        if (auto m = il2cpp_class_get_method_from_name(n, method, argc)) out.push_back(m->methodPointer);
    }
    return out;
}

// Aimed at low-memory phones: the game unloads unused assets on the first hop of
// every run (~30 ms stall) although it did so when the run was set up, and restarts
// do two blocking GCs on top of the one inside that unload.
static void remove_redundant_cleanups() {
    if (getenv("CR_KEEP_CLEANUPS")) return;
#ifdef CROSSY_WEB
    if (!crw_native) return; // already applied by the translator
#endif
    void* unload = il2cpp_find_method("UnityEngine.CoreModule.dll", "UnityEngine", "Resources", "UnloadUnusedAssets", 0);
    void* collect = il2cpp_find_method("mscorlib.dll", "System", "GC", "Collect", 0);
    void* start = il2cpp_find_method("Assembly-CSharp.dll", "", "GameController", "DoStartGame", 0);
    int a = patch_calls(start, 0x150, unload, true, 0xD65F03C0 /* ret */);
    int b = 0;
    for (void* restart : find_nested_methods("Assembly-CSharp.dll", "HipsterWhale.CrossyRoad", "GameState", "<RestartGameRoutine>", "MoveNext", 0))
        b += patch_calls(restart, 0x800, collect, false, 0xD503201F /* nop */);
    LOGI("redundant cleanups removed: %d at run start, %d at restart", a, b);
    if (a != 1 || b != 2) LOGW("redundant cleanups: expected 1 and 2");
}

// ---- RectTransform setters
// Twice a frame every canvas sets its unchanged anchors and pivot again. libunity's setters flush
// the pending changes of the whole hierarchy below before they compare; whoever reads a rect flushes too.
static unsigned (*orig_set_rect[3])(char*, const uint64_t*);
template <int I, int OFF> static unsigned hook_set_rect(char* self, const uint64_t* v) { // v: Vector2
    return *(uint64_t*)(self + OFF) == *v ? 0 : orig_set_rect[I](self, v);
}

static void install_rect_early_return() {
    // not exported, so at the offsets of one libunity.so (sha256 e3cc7e30...)
    char* base = (char*)linker::dlsym(linker::dlopen("libunity.so", 0), "JNI_OnLoad") - 0x8bc3d8;
    struct { int at; void* hook; } setters[] = {{0x585cd0, (void*)hook_set_rect<0, 0xc8>}, {0x585d7c, (void*)hook_set_rect<1, 0xd0>}, {0x585fc0, (void*)hook_set_rect<2, 0xe8>}};
    static const uint32_t expected[] = {0xa9bd5ffe, 0xa90157f6, 0xa9024ff4, 0xf0008b16};
#ifdef CROSSY_WEB
    if (crw_native) // in wasm a function's first word is its table index
#endif
    for (auto& s : setters) if (memcmp(base + s.at, expected, sizeof expected)) { LOGW("RectTransform setters: not the libunity.so we know"); return; }
    for (int i = 0; i < 3; i++)
        if (!(*(void**)&orig_set_rect[i] = hook_function(base + setters[i].at, setters[i].hook))) LOGW("could not hook the RectTransform setter at %x", setters[i].at);
}

// While timeScale is 0 (pause menu, "Revive?") UIManager broadcasts "Update" through its
// whole hierarchy every frame, on top of the Update calls Unity makes anyway. Looking
// for receivers in thousands of objects costs more than the rest of the frame.
static void remove_pause_update_broadcast() {
    if (getenv("CR_PAUSE_BROADCAST")) return;
#ifdef CROSSY_WEB
    if (!crw_native) return; // already applied by the translator
#endif
    void* broadcast = il2cpp_find_method("UnityEngine.CoreModule.dll", "UnityEngine", "Component", "BroadcastMessage", 3);
    int n = 0;
    for (void* f : find_nested_methods("Assembly-CSharp.dll", "HipsterWhale.CrossyRoad", "UIManager", "<PauseUpdateHack>", "MoveNext", 0))
        n += patch_calls(f, 0xE4, broadcast, false, 0xD503201F /* nop */);
    if (n != 1) LOGW("pause update broadcast: patched %d calls, expected 1", n);
}

// Every restart ends with Resources.UnloadUnusedAssets, which walks all loaded objects
// in one go just as the new run appears. The game has already unloaded what it tracks,
// so little is left to find: do it every few restarts, or sooner if memory really grew.
// None of the callers use the returned AsyncOperation.
static void* (*icall_unloadUnusedAssets)();
static int64_t (*icall_allocatedMemory)();
static int g_unloadEvery = 10;
static void* hook_UnloadUnusedAssets(const void*) {
    static int skipped = -1; // the first call cleans up after booting
    static int64_t base = 0;
    int64_t mem = icall_allocatedMemory ? icall_allocatedMemory() : 0;
    if (!base || mem < base) base = mem;
    bool run = skipped < 0 || skipped + 1 >= g_unloadEvery || mem - base > 96 << 20;
    LOGI("unload unused assets: %s, %lld MB allocated", run ? "run" : "skip", (long long)mem >> 20);
    if (!run) { skipped++; return nullptr; }
    skipped = 0; base = 0;
    icall_unloadUnusedAssets();
    return nullptr;
}
static void install_unload_policy() {
    if (const char* n = getenv("CR_UNLOAD_EVERY")) g_unloadEvery = atoi(n);
    *(void**)&icall_allocatedMemory = il2cpp_resolve_icall("UnityEngine.Profiling.Profiler::GetTotalAllocatedMemoryLong()");
    *(void**)&icall_unloadUnusedAssets = il2cpp_resolve_icall("UnityEngine.Resources::UnloadUnusedAssets_Injected()");
    void* m = il2cpp_find_method("UnityEngine.CoreModule.dll", "UnityEngine", "Resources", "UnloadUnusedAssets", 0);
    if (!icall_unloadUnusedAssets || !replace_function(m, (void*)hook_UnloadUnusedAssets))
        LOGW("could not replace Resources.UnloadUnusedAssets (%p, %p)", m, (void*)icall_unloadUnusedAssets);
}

// uGUI pushes the clip softness of every RectMask2D to all of its children every frame,
// and each push makes the canvas look at that child again. Renderers start out with
// hard edges, so there is nothing to push until the first mask asks for soft ones.
static void (*orig_UpdateClipSoftness)(char*, const void*);
static void hook_UpdateClipSoftness(char* self, const void* mi) {
    static bool used = false;
    if (!used) {
        if (!*(int64_t*)(self + 0x74)) return; // RectMask2D.m_Softness (Vector2Int)
        used = true;
        LOGI("RectMask2D: softness in use, updating every frame again");
    }
    orig_UpdateClipSoftness(self, mi);
}
static void install_clip_softness_skip() {
    if (getenv("CR_CLIP_SOFTNESS")) return;
    void* m = il2cpp_find_method("UnityEngine.UI.dll", "UnityEngine.UI", "RectMask2D", "UpdateClipSoftness", 0);
    if (!m || !(*(void**)&orig_UpdateClipSoftness = hook_function(m, (void*)hook_UpdateClipSoftness)))
        LOGW("could not hook RectMask2D.UpdateClipSoftness (%p)", m);
}

static void apply_patches() {
#ifdef CROSSY_WEB
    if (const char* p = getenv("CR_DUMP_METHODS")) dump_methods(p);
#endif
    apply_desktop_tweaks();
    install_remote_config();
    install_short_splash();
    install_skip_fps_test();
    remove_redundant_cleanups(); // looks for calls to UnloadUnusedAssets: before that is replaced
    remove_pause_update_broadcast();
    install_unload_policy();
    install_clip_softness_skip();
    install_rect_early_return();
    if (!getenv("CR_SELECTION_HIGHLIGHTS")) install_no_selection_highlights();
    // Every analytics event otherwise throws (and logs) a TypeInitializationException,
    // which costs milliseconds and caused visible hitches during play.
    patch_all_named("Firebase.Analytics.dll", "Firebase.Analytics", "FirebaseAnalytics", {"LogEvent", "SetUserProperty", "SetUserId", "SetAnalyticsCollectionEnabled", "SetSessionTimeoutDuration", "SetConsent", "SetDefaultEventParameters", "ResetAnalyticsData", "InitiateOnDeviceConversionMeasurement"});
    for (auto& p : kPatches) {
        void* code = il2cpp_find_method(p.image, p.ns, p.klass, p.method, p.argc);
        if (!code) {
            LOGW("il2cpp patch: %s.%s::%s/%d not found", p.ns, p.klass, p.method, p.argc);
            continue;
        }
        uint32_t ret[] = {0xD2800000 /* mov x0, #0 */, 0xD65F03C0 /* ret */};
        if (p.kind == PatchKind::Ret1) ret[0] = 0xD2800020;
        write_code(code, ret, 2);
        LOGI("il2cpp patch: %s.%s::%s -> %s (%s)", p.ns, p.klass, p.method, p.kind == PatchKind::Ret ? "ret" : "ret const", p.why);
    }
}

// ---- il2cpp_init interception
static mcpelauncher_hook_t g_hooks[3];

static int hook_il2cpp_init(const char* domain) {
    auto orig = (int (*)(const char*))g_hooks[0].value;
    int r = orig(domain);
    LOGI("il2cpp_init(%s) -> %d", domain, r);
    apply_patches();
    return r;
}
static int hook_il2cpp_init_utf16(const char16_t* domain) {
    auto orig = (int (*)(const char16_t*))g_hooks[1].value;
    int r = orig(domain);
    LOGI("il2cpp_init_utf16 -> %d", r);
    apply_patches();
    return r;
}

void il2cpp_preload() {
    g_hooks[0] = {"il2cpp_init", (void*)hook_il2cpp_init};
    g_hooks[1] = {"il2cpp_init_utf16", (void*)hook_il2cpp_init_utf16};
    g_hooks[2] = {nullptr, nullptr};
    android_dlextinfo ext{};
    ext.flags = ANDROID_DLEXT_MCPELAUNCHER_HOOKS;
    ext.mcpelauncher_hooks = g_hooks;
    void* h = linker::dlopen_ext((paths::libDir + "/libil2cpp.so").c_str(), 0, &ext);
    if (!h) { LOGE("preload libil2cpp: %s", linker::dlerror()); return; }
#define R(name) *(void**)&name = linker::dlsym(h, #name)
    R(il2cpp_domain_get); R(il2cpp_domain_get_assemblies); R(il2cpp_assembly_get_image);
    R(il2cpp_image_get_name); R(il2cpp_class_from_name); R(il2cpp_class_get_method_from_name); R(il2cpp_resolve_icall);
    R(il2cpp_class_get_nested_types); R(il2cpp_class_get_name);
    R(il2cpp_class_get_methods); R(il2cpp_method_get_name);
    R(il2cpp_string_new); R(il2cpp_string_chars); R(il2cpp_string_length); R(il2cpp_array_new);
    R(il2cpp_object_get_class); R(il2cpp_runtime_invoke);
    R(il2cpp_gc_is_incremental); R(il2cpp_gc_get_heap_size); R(il2cpp_gc_get_used_size); R(il2cpp_gc_get_max_time_slice_ns);
#undef R
    LOGI("libil2cpp preloaded, il2cpp_init hooked (orig %p)", g_hooks[0].value);
}
