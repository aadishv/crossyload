// Java runtime pieces Unity relies on: native interface proxies (JNIBridge,
// ReflectionHelper), reflection lookups, Looper/Handler/Message, Thread.
#include "jni_common.h"

#include <chrono>
#include <algorithm>
#include <cstring>
#include <future>

static int64_t now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

void jextends(ENV* env, const char* cls, const char* base) {
    auto b = env->GetClass(base);
    env->GetClass(cls)->baseclasses = [b](ENV*) { return std::vector<std::shared_ptr<Class>>{b}; };
}

// ------------------------------------------------------------------ loopers

static thread_local std::shared_ptr<JLooper> t_looper;
static std::shared_ptr<JLooper> g_uiLooper;

void JLooper::post(std::function<void()> fn, int64_t delayMs, int what, Object* handler) {
    std::lock_guard<std::mutex> g(m);
    Item it{now_ms() + delayMs, seq++, std::move(fn), what, handler};
    auto pos = std::upper_bound(q.begin(), q.end(), it, [](const Item& a, const Item& b) { return a.due < b.due || (a.due == b.due && a.seq < b.seq); });
    q.insert(pos, std::move(it));
    cv.notify_all();
    looper_wake(alooper);
}

void JLooper::remove(int what, Object* handler) {
    std::lock_guard<std::mutex> g(m);
    for (auto it = q.begin(); it != q.end();) {
        if ((what < 0 || it->what == what) && (!handler || it->handler == handler)) it = q.erase(it);
        else ++it;
    }
}

void JLooper::run() {
    // Like android.os.Looper: Java messages and the thread's native ALooper (fds,
    // choreographer callbacks) are serviced by the same loop.
    if (!alooper) alooper = looper_prepare_current();
    for (;;) {
        LocalFrame frame;
        int timeout;
        {
            std::lock_guard<std::mutex> g(m);
            if (quit) return;
            timeout = q.empty() ? 100 : (int)std::max<int64_t>(0, q.front().due - now_ms());
        }
        if (timeout > 0) looper_poll(std::min(timeout, 100));
        run_pending();
    }
}

bool JLooper::run_pending() {
    bool any = false;
    for (int i = 0; i < 64; i++) {
        std::function<void()> fn;
        {
            std::lock_guard<std::mutex> g(m);
            if (q.empty() || q.front().due > now_ms()) break;
            fn = std::move(q.front().fn);
            q.pop_front();
        }
        fn();
        any = true;
    }
    return any;
}

std::shared_ptr<JLooper> start_looper_thread(ENV* env, const std::string& name) {
    auto l = mk<JLooper>(env, "android/os/Looper");
    l->name = name;
    // A promise, not a mutex/condvar on this stack: the thread could still be inside
    // notify_all() after we've returned, scribbling over whatever reused the memory
    // (crashed ~0.5% of launches).
    std::promise<void> ready;
    auto started = ready.get_future();
    std::thread([l, name, ready = std::move(ready)]() mutable {
        pthread_setname_np(name.substr(0, 63).c_str());
        jni_env();
        t_looper = l;
        l->tid = std::this_thread::get_id();
        ready.set_value();
        l->run();
    }).detach();
    started.wait();
    return l;
}

std::shared_ptr<JLooper> ui_looper() { return g_uiLooper; }
std::shared_ptr<JLooper> current_looper() { return t_looper; }

void jni_attach_game_looper() {
    auto env = ENV::FromJNIEnv(jni_env());
    t_looper = mk<JLooper>(env, "android/os/Looper");
    t_looper->name = "UnityMain";
    t_looper->tid = std::this_thread::get_id();
    t_looper->alooper = looper_prepare_current();
}
void jni_pump_game_looper() {
    if (t_looper) t_looper->run_pending();
}

// ------------------------------------------------------------------ proxies

struct JProxy : Object {
    enum Kind { Bridge, Reflection } kind;
    jlong ptr;
    std::vector<std::shared_ptr<Class>> ifaces;
};

static jobject local(ENV* env, const std::shared_ptr<Object>& o) {
    return o ? (jobject)JNITypes<std::shared_ptr<Object>>::ToJNIReturnType(env, o) : nullptr;
}

std::shared_ptr<Object> java_invoke(ENV* env, const std::shared_ptr<Object>& obj, const char* iface, const char* name,
                                    const char* sig, std::vector<std::shared_ptr<Object>> args) {
    if (!obj) return nullptr;
    JNIEnv* jenv = env->GetJNIEnv();
    auto arr = std::make_shared<Array<Object>>((jsize)args.size());
    for (size_t i = 0; i < args.size(); i++) (*arr)[(jint)i] = args[i];

    if (auto p = as<JProxy>(obj.get())) {
        jobject result = nullptr;
        if (p->kind == JProxy::Bridge) {
            static auto fn = (jobject (*)(JNIEnv*, jclass, jlong, jclass, jobject, jobjectArray))nullptr;
            if (!fn) {
                auto c = env->GetClass("bitter/jnibridge/JNIBridge");
                std::lock_guard<std::mutex> g(c->mtx);
                fn = (decltype(fn))c->natives["invoke"];
            }
            jclass ic = jenv->FindClass(iface);
            jmethodID mid = jenv->GetMethodID(ic, name, sig);
            jobject mobj = jenv->ToReflectedMethod(ic, mid, false);
            result = fn(jenv, jenv->FindClass("bitter/jnibridge/JNIBridge"), p->ptr, ic, mobj, (jobjectArray)local(env, arr));
        } else {
            static auto fn = (jobject (*)(JNIEnv*, jclass, jlong, jstring, jobjectArray))nullptr;
            if (!fn) {
                auto c = env->GetClass("com/unity3d/player/ReflectionHelper");
                std::lock_guard<std::mutex> g(c->mtx);
                fn = (decltype(fn))c->natives["nativeProxyInvoke"];
            }
            result = fn(jenv, jenv->FindClass("com/unity3d/player/ReflectionHelper"), p->ptr, jenv->NewStringUTF(name), (jobjectArray)local(env, arr));
        }
        if (jenv->ExceptionCheck()) {
            LOGW("exception in proxy %s.%s", iface, name);
            jenv->ExceptionClear();
        }
        const char* ret = strchr(sig, ')');
        bool objectReturn = ret && (ret[1] == 'L' || ret[1] == '[');
        return objectReturn && result ? JNITypes<std::shared_ptr<Object>>::JNICast(env, result) : nullptr;
    }
    // Plain fake object: dispatch through jnivm hooks (void methods only).
    jobject o = local(env, obj);
    jmethodID mid = jenv->GetMethodID(jenv->GetObjectClass(o), name, sig);
    if (mid) {
        std::vector<jvalue> jv(args.size());
        for (size_t i = 0; i < args.size(); i++) jv[i].l = local(env, args[i]);
        jenv->CallVoidMethodA(o, mid, jv.data());
    }
    return nullptr;
}

static void run_runnable(const std::shared_ptr<Object>& r) {
    java_invoke(ENV::FromJNIEnv(jni_env()), r, "java/lang/Runnable", "run", "()V", {});
}

// ------------------------------------------------------------------ handler / message

struct JHandler : Object {
    std::shared_ptr<JLooper> looper;
    std::shared_ptr<Object> callback;
};
struct JMessage : Object {
    jint what = 0, arg1 = 0, arg2 = 0;
    std::shared_ptr<Object> obj, callback;
    std::shared_ptr<JHandler> target;
};
struct JHandlerThread : Object {
    std::string name;
    std::shared_ptr<JLooper> looper;
};
struct JThread : Object {
    std::shared_ptr<Object> runnable;
    std::string name = "Thread";
};

static void dispatch(const std::shared_ptr<JMessage>& msg) {
    ENV* env = ENV::FromJNIEnv(jni_env());
    if (msg->callback) { run_runnable(msg->callback); return; }
    auto h = msg->target;
    if (h && h->callback)
        java_invoke(env, h->callback, "android/os/Handler$Callback", "handleMessage", "(Landroid/os/Message;)Z", {msg});
}

static void send(const std::shared_ptr<JMessage>& msg, int64_t delay) {
    auto h = msg->target;
    if (!h || !h->looper) { LOGW("message without looper"); return; }
    h->looper->post([msg] { dispatch(msg); }, delay, msg->what, h.get());
}

static std::shared_ptr<JMessage> obtain(ENV* env, Object* handler, jint what, jint a1, jint a2, std::shared_ptr<Object> obj) {
    auto m = mk<JMessage>(env, "android/os/Message");
    m->what = what;
    m->arg1 = a1;
    m->arg2 = a2;
    m->obj = obj;
    if (handler) m->target = std::dynamic_pointer_cast<JHandler>(handler->shared_from_this());
    return m;
}

static std::shared_ptr<JLooper> looper_of(Object* o) {
    return o ? std::dynamic_pointer_cast<JLooper>(o->shared_from_this()) : nullptr;
}

// ------------------------------------------------------------------ choreographer

struct FrameCb { uint64_t id; std::shared_ptr<Object> cb; };
static std::mutex g_frameCbMutex;
static std::vector<FrameCb> g_frameCbs;
static uint64_t g_frameCbId = 0;

// Runs pending doFrame callbacks with the given vsync time; onlyId != 0 limits it
// to that one, if it hasn't run yet.
static void fire_frame_callbacks(int64_t vsyncNs, uint64_t onlyId) {
    std::vector<FrameCb> due;
    {
        std::lock_guard<std::mutex> g(g_frameCbMutex);
        for (auto it = g_frameCbs.begin(); it != g_frameCbs.end();) {
            if (!onlyId || it->id == onlyId) { due.push_back(std::move(*it)); it = g_frameCbs.erase(it); }
            else ++it;
        }
    }
    if (due.empty()) return;
    LocalFrame frame;
    auto env = ENV::FromJNIEnv(jni_env());
    for (auto& f : due)
        java_invoke(env, f.cb, "android/view/Choreographer$FrameCallback", "doFrame", "(J)V", {box_value(env, 'l', jvalue{.j = (jlong)vsyncNs})});
}

void choreographer_tick(int64_t vsyncNs) { fire_frame_callbacks(vsyncNs, 0); }

void define_runtime(ENV* env) {
    env->GetClass<JLooper>("android/os/Looper");
    env->GetClass<JHandler>("android/os/Handler");
    env->GetClass<JMessage>("android/os/Message");
    env->GetClass<JHandlerThread>("android/os/HandlerThread");
    env->GetClass<JThread>("java/lang/Thread");
    env->GetClass<JProxy>("java/lang/reflect/Proxy");
    jextends(env, "android/os/HandlerThread", "java/lang/Thread");

    g_uiLooper = start_looper_thread(env, "UI");

    // --- proxies
    env->GetClass("bitter/jnibridge/JNIBridge")->Hook(env, "newInterfaceProxy", [](ENV* env, Class*, jlong ptr, std::shared_ptr<Array<Class>> ifaces) {
        auto p = mk<JProxy>(env, "java/lang/reflect/Proxy");
        p->kind = JProxy::Bridge;
        p->ptr = ptr;
        if (ifaces)
            for (jint i = 0; i < ifaces->getSize(); i++) {
                std::shared_ptr<Class> c = (*ifaces)[i];
                p->ifaces.push_back(c);
            }
        if (!p->ifaces.empty() && p->ifaces[0]) p->clazz = p->ifaces[0];
        LOGI("JNIBridge proxy %llx for %s", (long long)ptr, p->ifaces.empty() || !p->ifaces[0] ? "?" : p->ifaces[0]->getName().c_str());
        return std::static_pointer_cast<Object>(p);
    });
    env->GetClass("bitter/jnibridge/JNIBridge")->Hook(env, "disableInterfaceProxy", [](ENV*, Class*, std::shared_ptr<Object> o) {
        if (auto p = as<JProxy>(o.get())) p->ptr = 0;
    });

    auto rh = env->GetClass("com/unity3d/player/ReflectionHelper");
    rh->Hook(env, "newProxyInstance", [](ENV* env, Class*, std::shared_ptr<Object>, jlong ptr, std::shared_ptr<Class> iface) {
        auto p = mk<JProxy>(env, "java/lang/reflect/Proxy");
        p->kind = JProxy::Reflection;
        p->ptr = ptr;
        p->ifaces.push_back(iface);
        if (iface) p->clazz = iface;
        LOGI("Reflection proxy %llx for %s", (long long)ptr, iface ? iface->getName().c_str() : "?");
        return std::static_pointer_cast<Object>(p);
    });
    rh->Hook(env, "getMethodID", [](ENV* env, Class*, std::shared_ptr<Class> cls, std::shared_ptr<String> name, std::shared_ptr<String> sig, jboolean isStatic) -> std::shared_ptr<Object> {
        JNIEnv* j = env->GetJNIEnv();
        jclass c = (jclass)local(env, cls);
        jmethodID id = isStatic ? j->GetStaticMethodID(c, sstr(name).c_str(), sstr(sig).c_str()) : j->GetMethodID(c, sstr(name).c_str(), sstr(sig).c_str());
        LOGI("C#->Java %s%s.%s%s", isStatic ? "static " : "", cls ? cls->getName().c_str() : "?", sstr(name).c_str(), sstr(sig).c_str());
        return id ? ((Method*)id)->shared_from_this() : nullptr;
    });
    rh->Hook(env, "getConstructorID", [](ENV* env, Class*, std::shared_ptr<Class> cls, std::shared_ptr<String> sig) -> std::shared_ptr<Object> {
        JNIEnv* j = env->GetJNIEnv();
        jmethodID id = j->GetMethodID((jclass)local(env, cls), "<init>", sstr(sig).c_str());
        LOGI("C#->Java new %s%s", cls ? cls->getName().c_str() : "?", sstr(sig).c_str());
        return id ? ((Method*)id)->shared_from_this() : nullptr;
    });
    rh->Hook(env, "getFieldID", [](ENV* env, Class*, std::shared_ptr<Class> cls, std::shared_ptr<String> name, std::shared_ptr<String> sig, jboolean isStatic) -> std::shared_ptr<Object> {
        JNIEnv* j = env->GetJNIEnv();
        jclass c = (jclass)local(env, cls);
        jfieldID id = isStatic ? j->GetStaticFieldID(c, sstr(name).c_str(), sstr(sig).c_str()) : j->GetFieldID(c, sstr(name).c_str(), sstr(sig).c_str());
        LOGI("C#->Java field %s.%s %s", cls ? cls->getName().c_str() : "?", sstr(name).c_str(), sstr(sig).c_str());
        return id ? ((Field*)id)->shared_from_this() : nullptr;
    });
    rh->Hook(env, "getFieldSignature", [](ENV*, Class*, std::shared_ptr<Object> f) {
        auto fld = as<Field>(f.get());
        return jstr(fld ? fld->type : "");
    });
    rh->Hook(env, "createInvocationError", [](ENV*, Class*, jlong, jboolean) -> std::shared_ptr<Object> { return nullptr; });
    rh->Hook(env, "setNativeExceptionOnProxy", [](ENV*, Class*, std::shared_ptr<Object>, jlong, jboolean) {});

    auto method = env->GetClass("java/lang/reflect/Method");
    method->HookInstanceFunction(env, "getName", [](ENV*, Object* o) { auto m = as<Method>(o); return jstr(m ? m->name : ""); });
    auto field = env->GetClass("java/lang/reflect/Field");
    field->HookInstanceFunction(env, "getName", [](ENV*, Object* o) { auto f = as<Field>(o); return jstr(f ? f->name : ""); });

    // --- Looper
    auto looper = env->GetClass("android/os/Looper");
    looper->Hook(env, "getMainLooper", [](ENV*, Class*) { return std::static_pointer_cast<Object>(g_uiLooper); });
    looper->Hook(env, "myLooper", [](ENV*, Class*) { return std::static_pointer_cast<Object>(t_looper); });
    looper->Hook(env, "prepare", [](ENV* env, Class*) {
        if (!t_looper) {
            t_looper = mk<JLooper>(env, "android/os/Looper");
            t_looper->tid = std::this_thread::get_id();
        }
    });
    looper->Hook(env, "loop", [](ENV*, Class*) { if (t_looper) t_looper->run(); });
    looper->HookInstanceFunction(env, "quit", [](ENV*, Object* o) {
        if (auto l = as<JLooper>(o)) { std::lock_guard<std::mutex> g(l->m); l->quit = true; l->cv.notify_all(); }
    });
    looper->HookInstanceFunction(env, "quitSafely", [](ENV*, Object* o) {
        if (auto l = as<JLooper>(o)) { std::lock_guard<std::mutex> g(l->m); l->quit = true; l->cv.notify_all(); }
    });
    looper->HookInstanceFunction(env, "getThread", [](ENV* env, Object*) { return mk<JThread>(env, "java/lang/Thread"); });
    looper->HookInstanceFunction(env, "isCurrentThread", [](ENV*, Object* o) -> jboolean { auto l = as<JLooper>(o); return l && l->tid == std::this_thread::get_id(); });

    // --- Handler
    auto handler = env->GetClass("android/os/Handler");
    auto newHandler = [](ENV* env, std::shared_ptr<JLooper> l, std::shared_ptr<Object> cb) {
        auto h = mk<JHandler>(env, "android/os/Handler");
        h->looper = l ? l : (t_looper ? t_looper : g_uiLooper);
        h->callback = cb;
        return h;
    };
    handler->Hook(env, "<init>", [newHandler](ENV* env, Class*) { return newHandler(env, nullptr, nullptr); });
    handler->Hook(env, "<init>", [newHandler](ENV* env, Class*, std::shared_ptr<JLooper> l) { return newHandler(env, l, nullptr); });
    handler->Hook(env, "<init>", [newHandler](ENV* env, Class*, std::shared_ptr<JLooper> l, std::shared_ptr<Object> cb) { return newHandler(env, l, cb); });
    handler->HookInstanceFunction(env, "getLooper", [](ENV*, Object* o) { auto h = as<JHandler>(o); return std::static_pointer_cast<Object>(h ? h->looper : nullptr); });
    handler->HookInstanceFunction(env, "post", [](ENV*, Object* o, std::shared_ptr<Object> r) -> jboolean {
        auto h = as<JHandler>(o);
        if (!h || !h->looper) return false;
        h->looper->post([r] { run_runnable(r); }, 0, -1, h);
        return true;
    });
    handler->HookInstanceFunction(env, "postDelayed", [](ENV*, Object* o, std::shared_ptr<Object> r, jlong ms) -> jboolean {
        auto h = as<JHandler>(o);
        if (!h || !h->looper) return false;
        h->looper->post([r] { run_runnable(r); }, ms, -1, h);
        return true;
    });
    handler->HookInstanceFunction(env, "obtainMessage", [](ENV* env, Object* o, jint what) { return obtain(env, o, what, 0, 0, nullptr); });
    handler->HookInstanceFunction(env, "obtainMessage", [](ENV* env, Object* o, jint what, std::shared_ptr<Object> obj) { return obtain(env, o, what, 0, 0, obj); });
    handler->HookInstanceFunction(env, "obtainMessage", [](ENV* env, Object* o, jint what, jint a1, jint a2) { return obtain(env, o, what, a1, a2, nullptr); });
    handler->HookInstanceFunction(env, "obtainMessage", [](ENV* env, Object* o, jint what, jint a1, jint a2, std::shared_ptr<Object> obj) { return obtain(env, o, what, a1, a2, obj); });
    handler->HookInstanceFunction(env, "sendMessage", [](ENV*, Object* o, std::shared_ptr<JMessage> m) -> jboolean {
        if (!m) return false;
        if (!m->target) m->target = std::dynamic_pointer_cast<JHandler>(o->shared_from_this());
        send(m, 0);
        return true;
    });
    handler->HookInstanceFunction(env, "sendMessageDelayed", [](ENV*, Object* o, std::shared_ptr<JMessage> m, jlong d) -> jboolean {
        if (!m) return false;
        if (!m->target) m->target = std::dynamic_pointer_cast<JHandler>(o->shared_from_this());
        send(m, d);
        return true;
    });
    handler->HookInstanceFunction(env, "sendEmptyMessage", [](ENV* env, Object* o, jint what) -> jboolean { send(obtain(env, o, what, 0, 0, nullptr), 0); return true; });
    handler->HookInstanceFunction(env, "sendEmptyMessageDelayed", [](ENV* env, Object* o, jint what, jlong d) -> jboolean { send(obtain(env, o, what, 0, 0, nullptr), d); return true; });
    handler->HookInstanceFunction(env, "hasMessages", [](ENV*, Object* o, jint what) -> jboolean {
        auto h = as<JHandler>(o);
        if (!h || !h->looper) return false;
        std::lock_guard<std::mutex> g(h->looper->m);
        for (auto& it : h->looper->q) if (it.what == what && it.handler == h) return true;
        return false;
    });
    handler->HookInstanceFunction(env, "removeMessages", [](ENV*, Object* o, jint what) {
        auto h = as<JHandler>(o);
        if (h && h->looper) h->looper->remove(what, h);
    });
    handler->HookInstanceFunction(env, "removeCallbacksAndMessages", [](ENV*, Object* o, std::shared_ptr<Object>) {
        auto h = as<JHandler>(o);
        if (h && h->looper) h->looper->remove(-1, h);
    });
    handler->HookInstanceFunction(env, "removeCallbacks", [](ENV*, Object*, std::shared_ptr<Object>) {});

    // --- Message
    auto msg = env->GetClass("android/os/Message");
    msg->Hook(env, "obtain", [](ENV* env, Class*) { return obtain(env, nullptr, 0, 0, 0, nullptr); });
    msg->Hook(env, "obtain", [](ENV* env, Class*, std::shared_ptr<JHandler> h, jint what) { return obtain(env, h.get(), what, 0, 0, nullptr); });
    msg->Hook(env, "obtain", [](ENV* env, Class*, std::shared_ptr<JHandler> h, jint what, std::shared_ptr<Object> obj) { return obtain(env, h.get(), what, 0, 0, obj); });
    msg->Hook(env, "obtain", [](ENV* env, Class*, std::shared_ptr<JHandler> h, std::shared_ptr<Object> cb) {
        auto m = obtain(env, h.get(), 0, 0, 0, nullptr);
        m->callback = cb;
        return m;
    });
    msg->HookInstanceFunction(env, "sendToTarget", [](ENV*, Object* o) {
        if (auto m = as<JMessage>(o)) send(std::dynamic_pointer_cast<JMessage>(o->shared_from_this()), 0);
    });
    msg->HookInstanceFunction(env, "getTarget", [](ENV*, Object* o) { auto m = as<JMessage>(o); return std::static_pointer_cast<Object>(m ? m->target : nullptr); });
    msg->HookInstanceFunction(env, "recycle", [](ENV*, Object*) {});
    msg->HookInstanceGetterFunction(env, "what", [](Object* o) -> jint { auto m = as<JMessage>(o); return m ? m->what : 0; });
    msg->HookInstanceGetterFunction(env, "arg1", [](Object* o) -> jint { auto m = as<JMessage>(o); return m ? m->arg1 : 0; });
    msg->HookInstanceGetterFunction(env, "arg2", [](Object* o) -> jint { auto m = as<JMessage>(o); return m ? m->arg2 : 0; });
    msg->HookInstanceGetterFunction(env, "obj", [](Object* o) { auto m = as<JMessage>(o); return m ? m->obj : nullptr; });
    msg->HookInstanceSetterFunction(env, "what", [](Object* o, jint v) { if (auto m = as<JMessage>(o)) m->what = v; });
    msg->HookInstanceSetterFunction(env, "arg1", [](Object* o, jint v) { if (auto m = as<JMessage>(o)) m->arg1 = v; });
    msg->HookInstanceSetterFunction(env, "arg2", [](Object* o, jint v) { if (auto m = as<JMessage>(o)) m->arg2 = v; });
    msg->HookInstanceSetterFunction(env, "obj", [](Object* o, std::shared_ptr<Object> v) { if (auto m = as<JMessage>(o)) m->obj = v; });

    // --- HandlerThread / Thread
    auto ht = env->GetClass("android/os/HandlerThread");
    ht->Hook(env, "<init>", [](ENV* env, Class*, std::shared_ptr<String> name) {
        auto t = mk<JHandlerThread>(env, "android/os/HandlerThread");
        t->name = sstr(name);
        return t;
    });
    ht->Hook(env, "<init>", [](ENV* env, Class*, std::shared_ptr<String> name, jint) {
        auto t = mk<JHandlerThread>(env, "android/os/HandlerThread");
        t->name = sstr(name);
        return t;
    });
    ht->HookInstanceFunction(env, "getLooper", [](ENV* env, Object* o) {
        auto t = as<JHandlerThread>(o);
        if (t && !t->looper) t->looper = start_looper_thread(env, t->name);
        return std::static_pointer_cast<Object>(t ? t->looper : nullptr);
    });
    ht->HookInstanceFunction(env, "quit", [](ENV*, Object* o) -> jboolean {
        auto t = as<JHandlerThread>(o);
        if (t && t->looper) { std::lock_guard<std::mutex> g(t->looper->m); t->looper->quit = true; t->looper->cv.notify_all(); }
        return true;
    });
    ht->HookInstanceFunction(env, "quitSafely", [](ENV*, Object* o) -> jboolean {
        auto t = as<JHandlerThread>(o);
        if (t && t->looper) { std::lock_guard<std::mutex> g(t->looper->m); t->looper->quit = true; t->looper->cv.notify_all(); }
        return true;
    });

    auto thread = env->GetClass("java/lang/Thread");
    thread->Hook(env, "<init>", [](ENV* env, Class*) { return mk<JThread>(env, "java/lang/Thread"); });
    thread->Hook(env, "<init>", [](ENV* env, Class*, std::shared_ptr<Object> r) {
        auto t = mk<JThread>(env, "java/lang/Thread");
        t->runnable = r;
        return t;
    });
    thread->Hook(env, "<init>", [](ENV* env, Class*, std::shared_ptr<Object> r, std::shared_ptr<String> name) {
        auto t = mk<JThread>(env, "java/lang/Thread");
        t->runnable = r;
        t->name = sstr(name);
        return t;
    });
    thread->HookInstanceFunction(env, "start", [](ENV* env, Object* o) {
        if (auto ht = as<JHandlerThread>(o)) {
            if (!ht->looper) ht->looper = start_looper_thread(env, ht->name);
            return;
        }
        auto t = as<JThread>(o);
        if (!t || !t->runnable) return;
        auto r = t->runnable;
        std::string name = t->name;
        std::thread([r, name] {
            pthread_setname_np(name.substr(0, 63).c_str());
            run_runnable(r);
            jni_vm()->DetachCurrentThread();
        }).detach();
    });
    thread->Hook(env, "currentThread", [](ENV* env, Class*) { return mk<JThread>(env, "java/lang/Thread"); });
    thread->HookInstanceFunction(env, "getName", [](ENV*, Object* o) { auto t = as<JThread>(o); return jstr(t ? t->name : "main"); });
    thread->HookInstanceFunction(env, "setName", [](ENV*, Object* o, std::shared_ptr<String> n) { if (auto t = as<JThread>(o)) t->name = sstr(n); });
    thread->HookInstanceFunction(env, "setPriority", [](ENV*, Object*, jint) {});
    thread->HookInstanceFunction(env, "getId", [](ENV*, Object* o) -> jlong { return (jlong)(uintptr_t)o; });
    thread->HookInstanceFunction(env, "interrupt", [](ENV*, Object*) {});
    thread->HookInstanceFunction(env, "join", [](ENV*, Object*) {});

    // --- Choreographer (Java). Unity derives Time.deltaTime from doFrame's timestamp,
    // so callbacks are driven by game_thread()'s frame grid (choreographer_tick). A
    // separate timer beats against the real frame rate: deltaTime then alternates
    // between 0, 1 and 2 periods and all motion judders at a "perfect" 120 fps.
    struct JChoreographer : Object { std::shared_ptr<JLooper> looper; };
    env->GetClass<JChoreographer>("android/view/Choreographer");
    auto ch = env->GetClass("android/view/Choreographer");
    ch->Hook(env, "getInstance", [](ENV* env, Class*) {
        auto c = mk<JChoreographer>(env, "android/view/Choreographer");
        c->looper = t_looper ? t_looper : g_uiLooper;
        return c;
    });
    auto postFrame = [](Object* o, std::shared_ptr<Object> cb) {
        auto c = as<JChoreographer>(o);
        if (!c || !c->looper) return;
        uint64_t id;
        {
            std::lock_guard<std::mutex> g(g_frameCbMutex);
            id = ++g_frameCbId;
            g_frameCbs.push_back({id, cb});
        }
        // Fallback for when no frames are being produced (startup, or Unity itself
        // blocking on a tick): deliver from the looper instead.
        c->looper->post([id] {
            fire_frame_callbacks(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(), id);
        }, 50);
    };
    ch->HookInstanceFunction(env, "postFrameCallback", [postFrame](ENV*, Object* o, std::shared_ptr<Object> cb) { postFrame(o, cb); });
    ch->HookInstanceFunction(env, "postFrameCallbackDelayed", [postFrame](ENV*, Object* o, std::shared_ptr<Object> cb, jlong) { postFrame(o, cb); });
    ch->HookInstanceFunction(env, "removeFrameCallback", [](ENV*, Object*, std::shared_ptr<Object> cb) {
        std::lock_guard<std::mutex> g(g_frameCbMutex);
        g_frameCbs.erase(std::remove_if(g_frameCbs.begin(), g_frameCbs.end(), [&](const FrameCb& f) { return f.cb == cb; }), g_frameCbs.end());
    });

    // --- running things on the UI thread
    auto act = env->GetClass("android/app/Activity");
    act->HookInstanceFunction(env, "runOnUiThread", [](ENV*, Object*, std::shared_ptr<Object> r) {
        g_uiLooper->post([r] { run_runnable(r); });
    });
    auto view = env->GetClass("android/view/View");
    view->HookInstanceFunction(env, "post", [](ENV*, Object*, std::shared_ptr<Object> r) -> jboolean {
        g_uiLooper->post([r] { run_runnable(r); });
        return true;
    });
    view->HookInstanceFunction(env, "postDelayed", [](ENV*, Object*, std::shared_ptr<Object> r, jlong ms) -> jboolean {
        g_uiLooper->post([r] { run_runnable(r); }, ms);
        return true;
    });
}
