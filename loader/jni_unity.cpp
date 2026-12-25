// Unity player lifecycle on top of the fake Java world.
#include "jni_common.h"
#include "zip.h"

#include <mcpelauncher/linker.h>
#include <unistd.h>
#include <chrono>
#include <set>
#include <SDL3/SDL_timer.h>
#include <atomic>

VM* g_vm;
std::shared_ptr<Object> g_activity, g_player, g_appInfo;
static std::shared_ptr<Object> g_surface;
extern ZipFile g_apk;
const char* kPkg = "com.yodo1.crossyroad";

_JavaVM* jni_vm() { return g_vm->GetJavaVM(); }
_JNIEnv* jni_env() {
    JNIEnv* env = nullptr;
    g_vm->GetJavaVM()->AttachCurrentThread(&env, nullptr);
    return env;
}

template <class T> static jobject to_ref(JNIEnv* env, const std::shared_ptr<T>& o) {
    auto ref = JNITypes<std::shared_ptr<T>>::ToJNIReturnType(ENV::FromJNIEnv(env), o);
    return env->NewGlobalRef((jobject)ref);
}

static void* native_of(ENV* env, const char* cls, const char* name) {
    auto c = env->GetClass(cls);
    std::lock_guard<std::mutex> g(c->mtx);
    auto it = c->natives.find(name);
    if (it == c->natives.end()) {
        LOGE("missing native %s.%s", cls, name);
        return nullptr;
    }
    return it->second;
}

static const bool g_latency = getenv("CR_LATENCY") != nullptr;
void jni_attach_game_looper();
void il2cpp_preload();
void il2cpp_tick();
bool game_waiting_for_tap();
void define_input(ENV* env);
static void drain_input(JNIEnv* jenv);
static void handle_resize(JNIEnv* jenv);
static jobject r_player, r_activity, r_surface;
void jni_pump_game_looper();

static void define_unity(ENV* env) {
    auto up = env->GetClass("com/unity3d/player/UnityPlayer");
    up->HookInstanceFunction(env, "executeMainThreadJobs", [](ENV*, Object*) {});
    up->HookInstanceFunction(env, "initializeGoogleAr", [](ENV*, Object*) -> jboolean { return false; });
    up->HookInstanceFunction(env, "shouldSetGameState", [](ENV*, Object*) -> jboolean { return false; });
    up->HookInstanceFunction(env, "getSplashEnabled", [](ENV*, Object*) -> jboolean { return false; });
    up->HookInstanceFunction(env, "getHaveAndroidWindowSupport", [](ENV*, Object*) -> jboolean { return false; });
    up->HookInstanceFunction(env, "isFinishing", [](ENV*, Object*) -> jboolean { return false; });
    up->HookInstanceFunction(env, "getContext", [](ENV*, Object*) { return g_activity; });
    up->HookInstanceFunction(env, "getActivity", [](ENV*, Object*) { return g_activity; });
    up->HookGetterFunction(env, "currentActivity", [](ENV*) { return g_activity; });
    up->HookGetterFunction(env, "currentContext", [](ENV*) { return g_activity; });
    // Application.internetReachability: 2 = ReachableViaLocalAreaNetwork
    up->HookInstanceFunction(env, "getNetworkConnectivity", [](ENV*, Object*) -> jint { return 2; });
    up->HookInstanceFunction(env, "getNetworkProxySettings", [](ENV*, Object*, std::shared_ptr<String>) -> std::shared_ptr<String> { return nullptr; });
    up->HookInstanceFunction(env, "loadLibrary", [](ENV*, Object*, std::shared_ptr<String> name) -> jboolean {
        if (sstr(name).rfind("Firebase", 0) == 0) {
            LOGI("UnityPlayer.loadLibrary(%s) refused (Firebase needs its Java side)", sstr(name).c_str());
            return false;
        }
        std::string lib = paths::libDir + "/lib" + sstr(name) + ".so";
        void* h = linker::dlopen(lib.c_str(), 0);
        LOGI("UnityPlayer.loadLibrary(%s) -> %p %s", sstr(name).c_str(), h, h ? "" : linker::dlerror());
        if (h) {
            auto onLoad = (jint (*)(JavaVM*, void*))linker::dlsym(h, "JNI_OnLoad");
            if (onLoad) onLoad(g_vm->GetJavaVM(), nullptr);
        }
        return h != nullptr;
    });
    up->HookInstanceFunction(env, "supportsWindowInsetController", [](ENV*, Object*) -> jboolean { return false; });
    up->HookInstanceFunction(env, "applyWindowUIChanges", [](ENV*, Object*, jboolean) {});
}

// ------------------------------------------------------------------ lifecycle

void jni_init() {
    if (!g_apk.open(paths::apkDir + "/base.apk")) { LOGE("cannot open base.apk"); abort(); }
    g_vm = new VM(true);
#ifndef CROSSY_WEB // the web runtime is real bionic code, no varargs ABI bridge needed
    void* support = linker::dlopen((paths::root + "/compat/libjnivmsupport.so").c_str(), 0);
    if (!support) { LOGE("libjnivmsupport.so: %s", linker::dlerror()); abort(); }
    *(void**)linker::dlsym(support, "GetJMethodIDSignature") = (void*)&jnivm::GetJMethodIDSignature;
    auto patch = (void (*)(JNINativeInterface&))linker::dlsym(support, "PatchJNINativeInterface");
    g_vm->AddHook([patch](JNINativeInterface& ni) { patch(ni); });
#endif
    g_vm->initialize();

    auto env = g_vm->GetEnv().get();
    define_android(env);
    define_runtime(env);
    define_unity(env);
    define_input(env);
    g_activity = mk(env, "com/hipsterwhale/hwutils/OverrideUnityActivity");
    g_player = mk(env, "com/unity3d/player/UnityPlayerForActivityOrService");
    g_surface = mk(env, "android/view/Surface");
    g_appInfo = mk(env, "android/content/pm/ApplicationInfo");
}

static const char* PA = "com/unity3d/player/UnityPlayerForActivityOrService";

void jni_start_unity() {
    JNIEnv* jenv = jni_env();
    ENV* env = ENV::FromJNIEnv(jenv);
    looper_prepare_current();
    jni_attach_game_looper();

    std::string libmain = paths::libDir + "/libmain.so";
    void* h = linker::dlopen(libmain.c_str(), 0);
    if (!h) { LOGE("dlopen libmain: %s", linker::dlerror()); abort(); }
    auto onLoad = (jint (*)(JavaVM*, void*))linker::dlsym(h, "JNI_OnLoad");
    LOGI("libmain JNI_OnLoad -> %x", onLoad(g_vm->GetJavaVM(), nullptr));

    il2cpp_preload();
    auto load = (jboolean (*)(JNIEnv*, jclass, jstring))native_of(env, "com/unity3d/player/NativeLoader", "load");
    jboolean ok = load(jenv, jenv->FindClass("com/unity3d/player/NativeLoader"), jenv->NewStringUTF(paths::libDir.c_str()));
    LOGI("NativeLoader.load -> %d", ok);
    if (!ok) abort();

    r_player = to_ref(jenv, g_player);
    r_activity = to_ref(jenv, g_activity);
    r_surface = to_ref(jenv, g_surface);

    auto initJni = (void (*)(JNIEnv*, jobject, jobject, jint, jstring))native_of(env, "com/unity3d/player/UnityPlayer", "initJni");
    initJni(jenv, r_player, r_activity, 0, jenv->NewStringUTF(""));
    LOGI("initJni done");

    auto recreate = (void (*)(JNIEnv*, jobject, jint, jobject))native_of(env, PA, "nativeRecreateGfxState");
    recreate(jenv, r_player, 0, r_surface);
    LOGI("nativeRecreateGfxState done");
    auto resume = (void (*)(JNIEnv*, jobject))native_of(env, PA, "nativeResume");
    resume(jenv, r_player);
    auto focus = (void (*)(JNIEnv*, jobject, jboolean))native_of(env, PA, "nativeFocusChanged");
    focus(jenv, r_player, true);
    LOGI("resumed");
}

void jni_set_paused(bool paused) {
    JNIEnv* jenv = jni_env();
    LocalFrame frame;
    ENV* env = ENV::FromJNIEnv(jenv);
    auto focus = (void (*)(JNIEnv*, jobject, jboolean))native_of(env, PA, "nativeFocusChanged");
    if (paused) {
        focus(jenv, r_player, false);
        ((jboolean (*)(JNIEnv*, jobject))native_of(env, PA, "nativePause"))(jenv, r_player);
    } else {
        ((void (*)(JNIEnv*, jobject))native_of(env, PA, "nativeResume"))(jenv, r_player);
        focus(jenv, r_player, true);
    }
}

bool jni_render_frame() {
    static JNIEnv* jenv = jni_env();
    static auto render = (jboolean (*)(JNIEnv*, jobject))native_of(ENV::FromJNIEnv(jenv), PA, "nativeRender");
    LocalFrame frame;
    looper_pump();
    jni_pump_game_looper();
    il2cpp_tick();
    drain_input(jenv);
    handle_resize(jenv);
    uint64_t t0 = g_latency ? SDL_GetTicksNS() : 0;
    bool ok = render(jenv, r_player);
    if (g_latency) {
        static uint64_t acc = 0, frames = 0, last = 0;
        acc += SDL_GetTicksNS() - t0;
        frames++;
        if (SDL_GetTicksNS() - last > 2000000000ull) {
            LOGI("frames: %.1f fps, nativeRender avg %.2f ms", frames * 1e9 / (SDL_GetTicksNS() - last), acc / 1e6 / frames);
            acc = frames = 0;
            last = SDL_GetTicksNS();
        }
    }
    return ok;
}

// ------------------------------------------------------------------ input

struct JMotionEvent : Object {
    jint action;
    jfloat x, y;
    jlong downTime, eventTime;
    uint64_t hostNs = 0;
};
struct JKeyEvent : Object {
    jint action, keyCode;
    jlong downTime, eventTime;
    uint64_t hostNs = 0;
};

// CR_LATENCY=1: report how long input waits between the OS event and Unity
// consuming it (first accessor call inside nativeInjectEvent) and the end of
// the frame that processed it.

static void note_consumed(uint64_t hostNs, const char* what) {
    if (!g_latency || !hostNs) return;
    LOGI("latency: %s consumed %.2f ms after OS event", what, (SDL_GetTicksNS() - hostNs) / 1e6);
}

static jlong uptime_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

static std::mutex g_inputMutex;
static std::deque<std::shared_ptr<Object>> g_input;
static jlong g_downTime;

void define_input(ENV* env) {
    env->GetClass<JMotionEvent>("android/view/MotionEvent");
    env->GetClass<JKeyEvent>("android/view/KeyEvent");
    jextends(env, "android/view/MotionEvent", "android/view/InputEvent");
    jextends(env, "android/view/KeyEvent", "android/view/InputEvent");
    auto me = env->GetClass("android/view/MotionEvent");
    auto M = [](Object* o) { return as<JMotionEvent>(o); };
    me->HookInstanceFunction(env, "getAction", [M](ENV*, Object* o) -> jint {
        auto m = M(o);
        if (m->hostNs) { note_consumed(m->hostNs, "touch"); m->hostNs = 0; }
        return m->action;
    });
    me->HookInstanceFunction(env, "getActionMasked", [M](ENV*, Object* o) -> jint { return M(o)->action & 0xff; });
    me->HookInstanceFunction(env, "getActionIndex", [](ENV*, Object*) -> jint { return 0; });
    me->HookInstanceFunction(env, "getPointerCount", [](ENV*, Object*) -> jint { return 1; });
    me->HookInstanceFunction(env, "getPointerId", [](ENV*, Object*, jint) -> jint { return 0; });
    me->HookInstanceFunction(env, "findPointerIndex", [](ENV*, Object*, jint id) -> jint { return id == 0 ? 0 : -1; });
    me->HookInstanceFunction(env, "getX", [M](ENV*, Object* o) -> jfloat { return M(o)->x; });
    me->HookInstanceFunction(env, "getY", [M](ENV*, Object* o) -> jfloat { return M(o)->y; });
    me->HookInstanceFunction(env, "getX", [M](ENV*, Object* o, jint) -> jfloat { return M(o)->x; });
    me->HookInstanceFunction(env, "getY", [M](ENV*, Object* o, jint) -> jfloat { return M(o)->y; });
    me->HookInstanceFunction(env, "getRawX", [M](ENV*, Object* o) -> jfloat { return M(o)->x; });
    me->HookInstanceFunction(env, "getRawY", [M](ENV*, Object* o) -> jfloat { return M(o)->y; });
    me->HookInstanceFunction(env, "getRawX", [M](ENV*, Object* o, jint) -> jfloat { return M(o)->x; });
    me->HookInstanceFunction(env, "getRawY", [M](ENV*, Object* o, jint) -> jfloat { return M(o)->y; });
    me->HookInstanceFunction(env, "getAxisValue", [M](ENV*, Object* o, jint axis) -> jfloat { return axis == 0 ? M(o)->x : axis == 1 ? M(o)->y : axis == 2 ? 1.0f : 0.0f; });
    me->HookInstanceFunction(env, "getAxisValue", [M](ENV*, Object* o, jint axis, jint) -> jfloat { return axis == 0 ? M(o)->x : axis == 1 ? M(o)->y : axis == 2 ? 1.0f : 0.0f; });
    me->HookInstanceFunction(env, "getPressure", [](ENV*, Object*) -> jfloat { return 1.0f; });
    me->HookInstanceFunction(env, "getPressure", [](ENV*, Object*, jint) -> jfloat { return 1.0f; });
    me->HookInstanceFunction(env, "getSize", [](ENV*, Object*, jint) -> jfloat { return 0.1f; });
    me->HookInstanceFunction(env, "getTouchMajor", [](ENV*, Object*) -> jfloat { return 10.0f; });
    me->HookInstanceFunction(env, "getTouchMinor", [](ENV*, Object*) -> jfloat { return 10.0f; });
    me->HookInstanceFunction(env, "getOrientation", [](ENV*, Object*, jint) -> jfloat { return 0.0f; });
    me->HookInstanceFunction(env, "getToolType", [](ENV*, Object*, jint) -> jint { return 1; }); // TOOL_TYPE_FINGER
    me->HookInstanceFunction(env, "getHistorySize", [](ENV*, Object*) -> jint { return 0; });
    me->HookInstanceFunction(env, "getEventTime", [M](ENV*, Object* o) -> jlong { return M(o)->eventTime; });
    me->HookInstanceFunction(env, "getEventTimeNano", [M](ENV*, Object* o) -> jlong { return M(o)->eventTime * 1000000; });
    me->HookInstanceFunction(env, "getDownTime", [M](ENV*, Object* o) -> jlong { return M(o)->downTime; });
    me->HookInstanceFunction(env, "getSource", [](ENV*, Object*) -> jint { return 0x1002; }); // SOURCE_TOUCHSCREEN
    me->HookInstanceFunction(env, "isFromSource", [](ENV*, Object*, jint s) -> jboolean { return (0x1002 & s) == s; });
    me->HookInstanceFunction(env, "getDeviceId", [](ENV*, Object*) -> jint { return 1; });
    me->HookInstanceFunction(env, "getDisplayId", [](ENV*, Object*) -> jint { return 0; });
    me->HookInstanceFunction(env, "getMetaState", [](ENV*, Object*) -> jint { return 0; });
    me->HookInstanceFunction(env, "getButtonState", [](ENV*, Object*) -> jint { return 0; });
    me->HookInstanceFunction(env, "getFlags", [](ENV*, Object*) -> jint { return 0; });
    me->HookInstanceFunction(env, "getEdgeFlags", [](ENV*, Object*) -> jint { return 0; });
    me->HookInstanceFunction(env, "getXPrecision", [](ENV*, Object*) -> jfloat { return 1.0f; });
    me->HookInstanceFunction(env, "getYPrecision", [](ENV*, Object*) -> jfloat { return 1.0f; });

    me->Hook(env, "obtain", [](ENV* env, Class*, std::shared_ptr<JMotionEvent> src) -> std::shared_ptr<Object> {
        if (!src) return nullptr;
        auto e = mk<JMotionEvent>(env, "android/view/MotionEvent");
        e->action = src->action; e->x = src->x; e->y = src->y; e->downTime = src->downTime; e->eventTime = src->eventTime;
        return e;
    });
    me->HookInstanceFunction(env, "recycle", [](ENV*, Object*) {});

    struct JInputDevice : Object { jint id; };
    env->GetClass<JInputDevice>("android/view/InputDevice");
    auto idev = env->GetClass("android/view/InputDevice");
    idev->Hook(env, "getDeviceIds", [](ENV*, Class*) {
        auto a = std::make_shared<Array<jint>>(2);
        (*a)[0] = 1;
        (*a)[1] = 2;
        return a;
    });
    idev->Hook(env, "getDevice", [](ENV* env, Class*, jint id) -> std::shared_ptr<Object> {
        if (id != 1 && id != 2) return nullptr;
        auto d = mk<JInputDevice>(env, "android/view/InputDevice");
        d->id = id;
        return d;
    });
    auto D = [](Object* o) { auto d = dynamic_cast<JInputDevice*>(o); return d ? d->id : 0; };
    idev->HookInstanceFunction(env, "getId", [D](ENV*, Object* o) -> jint { return D(o); });
    idev->HookInstanceFunction(env, "getSources", [D](ENV*, Object* o) -> jint { return D(o) == 1 ? 0x1002 : 0x101; });
    idev->HookInstanceFunction(env, "supportsSource", [D](ENV*, Object* o, jint s) -> jboolean { return ((D(o) == 1 ? 0x1002 : 0x101) & s) == s; });
    idev->HookInstanceFunction(env, "getName", [D](ENV*, Object* o) { return jstr(D(o) == 1 ? "touchscreen" : "keyboard"); });
    idev->HookInstanceFunction(env, "getDescriptor", [D](ENV*, Object* o) { return jstr(D(o) == 1 ? "touchscreen-1" : "keyboard-2"); });
    idev->HookInstanceFunction(env, "isVirtual", [](ENV*, Object*) -> jboolean { return false; });
    idev->HookInstanceFunction(env, "isExternal", [](ENV*, Object*) -> jboolean { return false; });
    idev->HookInstanceFunction(env, "isEnabled", [](ENV*, Object*) -> jboolean { return true; });
    idev->HookInstanceFunction(env, "getKeyboardType", [D](ENV*, Object* o) -> jint { return D(o) == 2 ? 2 : 0; });
    idev->HookInstanceFunction(env, "getVendorId", [](ENV*, Object*) -> jint { return 0; });
    idev->HookInstanceFunction(env, "getProductId", [](ENV*, Object*) -> jint { return 0; });
    idev->HookInstanceFunction(env, "getControllerNumber", [](ENV*, Object*) -> jint { return 0; });

    auto ke = env->GetClass("android/view/KeyEvent");
    ke->Hook(env, "<init>", [](ENV* env, Class*, std::shared_ptr<JKeyEvent> src) -> std::shared_ptr<Object> {
        auto e = mk<JKeyEvent>(env, "android/view/KeyEvent");
        if (src) { e->action = src->action; e->keyCode = src->keyCode; e->downTime = src->downTime; e->eventTime = src->eventTime; }
        return e;
    });
    auto K = [](Object* o) { return as<JKeyEvent>(o); };
    ke->HookInstanceFunction(env, "getAction", [K](ENV*, Object* o) -> jint { return K(o)->action; });
    ke->HookInstanceFunction(env, "getKeyCode", [K](ENV*, Object* o) -> jint {
        auto k = K(o);
        if (k->hostNs) { note_consumed(k->hostNs, "key"); k->hostNs = 0; }
        return k->keyCode;
    });
    ke->HookInstanceFunction(env, "getScanCode", [](ENV*, Object*) -> jint { return 0; });
    ke->HookInstanceFunction(env, "getRepeatCount", [](ENV*, Object*) -> jint { return 0; });
    ke->HookInstanceFunction(env, "getMetaState", [](ENV*, Object*) -> jint { return 0; });
    ke->HookInstanceFunction(env, "getModifiers", [](ENV*, Object*) -> jint { return 0; });
    auto uni = [](JKeyEvent* k) -> jint {
        int c = k->keyCode;
        if (c >= 29 && c <= 54) return 'a' + (c - 29);
        if (c >= 7 && c <= 16) return '0' + (c - 7);
        if (c == 62) return ' ';
        return 0;
    };
    ke->HookInstanceFunction(env, "getUnicodeChar", [K, uni](ENV*, Object* o) -> jint { return uni(K(o)); });
    ke->HookInstanceFunction(env, "getUnicodeChar", [K, uni](ENV*, Object* o, jint) -> jint { return uni(K(o)); });
    ke->HookInstanceFunction(env, "getSource", [](ENV*, Object*) -> jint { return 0x101; }); // SOURCE_KEYBOARD
    ke->HookInstanceFunction(env, "getDeviceId", [](ENV*, Object*) -> jint { return 2; });
    ke->HookInstanceFunction(env, "getEventTime", [K](ENV*, Object* o) -> jlong { return K(o)->eventTime; });
    ke->HookInstanceFunction(env, "getDownTime", [K](ENV*, Object* o) -> jlong { return K(o)->downTime; });
    ke->HookInstanceFunction(env, "getFlags", [](ENV*, Object*) -> jint { return 0; });
    ke->HookInstanceFunction(env, "isSystem", [](ENV*, Object*) -> jboolean { return false; });
    ke->HookInstanceFunction(env, "getCharacters", [](ENV*, Object*) -> std::shared_ptr<String> { return nullptr; });
}

void jni_post_touch(int action, int pointerId, float x, float y, uint64_t eventNs) {
    auto env = ENV::FromJNIEnv(jni_env());
    auto e = mk<JMotionEvent>(env, "android/view/MotionEvent");
    jlong now = uptime_ms();
    if (action == 0) g_downTime = now;
    e->action = action;
    e->x = x;
    e->y = y;
    e->downTime = g_downTime;
    e->eventTime = now;
    e->hostNs = eventNs;
    {
        std::lock_guard<std::mutex> g(g_inputMutex);
        g_input.push_back(e);
    }
    if (action == 0 || action == 1) frame_pacer_wake();
}

void jni_post_key(int action, int keycode, uint64_t eventNs) {
    if (getenv("CR_KEYLOG")) LOGI("key %s %d", action ? "up" : "down", keycode);
    auto env = ENV::FromJNIEnv(jni_env());
    auto e = mk<JKeyEvent>(env, "android/view/KeyEvent");
    e->action = action;
    e->keyCode = keycode;
    e->downTime = e->eventTime = uptime_ms();
    e->hostNs = eventNs;
    {
        std::lock_guard<std::mutex> g(g_inputMutex);
        g_input.push_back(e);
    }
    frame_pacer_wake();
}

// Synthetic touch gestures, spread over frames so the game sees a real tap/swipe.
struct PendingTouch { int frames; int action; float x, y; };
static std::deque<PendingTouch> g_synth;
static void synth_gesture(int dir) {
    float cx = g_window.widthPx * 0.5f, cy = g_window.heightPx * 0.55f;
    float len = std::min(g_window.widthPx.load(), g_window.heightPx.load()) * 0.15f;
    float dx = dir == 3 ? -1 : dir == 4 ? 1 : 0, dy = dir == 2 ? 1 : 0;
    g_synth.push_back({0, 0, cx, cy});
    if (dx || dy) {
        for (int i = 1; i <= 3; i++) g_synth.push_back({1, 2, cx + dx * len * i / 3, cy + dy * len * i / 3});
        g_synth.push_back({1, 1, cx + dx * len, cy + dy * len});
    } else {
        g_synth.push_back({2, 1, cx, cy});
    }
}

static void drain_input(JNIEnv* jenv) {
    // feed one step of any synthetic gesture per frame
    if (!g_synth.empty()) {
        if (g_synth.front().frames > 0) g_synth.front().frames--;
        else {
            auto t = g_synth.front();
            g_synth.pop_front();
            jni_post_touch(t.action, 0, t.x, t.y);
        }
    }
    static auto inject = (jboolean (*)(JNIEnv*, jobject, jobject, jint))native_of(ENV::FromJNIEnv(jenv), "com/unity3d/player/UnityPlayer", "nativeInjectEvent");
    std::deque<std::shared_ptr<Object>> events;
    {
        std::lock_guard<std::mutex> g(g_inputMutex);
        events.swap(g_input);
    }
    for (auto& e : events) {
        if (auto k = dynamic_cast<JKeyEvent*>(e.get())) {
            if (k->keyCode == 66) k->keyCode = 62; // the game reads enter as space and escape at once: it would pause a run
            // TouchController actions: Up=1 Down=2 Left=3 Right=4
            int a = 0;
            switch (k->keyCode) {
            case 19: case 51: case 62: a = 1; break;          // up, W, space
            case 20: case 47: a = 2; break;                   // down, S
            case 21: case 29: a = 3; break;                   // left, A
            case 22: case 32: a = 4; break;                   // right, D
            }
            static std::set<int> swallowedUp;
            if (k->action == 0 && a && game_waiting_for_tap()) {
                synth_gesture(a);
                swallowedUp.insert(k->keyCode);
                continue;
            }
            if (k->action == 1 && swallowedUp.erase(k->keyCode)) continue;
        }
        jobject ref = (jobject)JNITypes<std::shared_ptr<Object>>::ToJNIReturnType(ENV::FromJNIEnv(jenv), e);
        inject(jenv, r_player, ref, 0);
    }
}

static std::atomic<bool> g_resized{false};
void jni_on_resize() { g_resized = true; }

static void handle_resize(JNIEnv* jenv) {
    if (!g_resized.exchange(false)) return;
    ENV* env = ENV::FromJNIEnv(jenv);
    static auto recreate = (void (*)(JNIEnv*, jobject, jint, jobject))native_of(env, PA, "nativeRecreateGfxState");
    static auto changed = (void (*)(JNIEnv*, jobject))native_of(env, PA, "nativeSendSurfaceChangedEvent");
    LOGI("surface resized to %dx%d", g_window.widthPx.load(), g_window.heightPx.load());
    recreate(jenv, r_player, 0, r_surface);
    if (changed) changed(jenv, r_player);
}
