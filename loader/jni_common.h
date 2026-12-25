#pragma once
#include "common.h"
#include <jnivm.h>
#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>

using namespace jnivm;

extern VM* g_vm;
extern std::shared_ptr<Object> g_activity, g_player, g_appInfo;
extern const char* kPkg;

template <class T = Object> inline std::shared_ptr<T> mk(ENV* env, const char* cls) {
    auto o = std::make_shared<T>();
    o->clazz = env->GetClass(cls);
    return o;
}
inline std::shared_ptr<String> jstr(const std::string& s) { return std::make_shared<String>(s); }
inline std::string sstr(const std::shared_ptr<String>& s) { return s ? std::string(*s) : std::string(); }
inline std::string sstr(Object* o) { auto s = dynamic_cast<String*>(o); return s ? std::string(*s) : std::string(); }
template <class T> inline T* as(Object* o) { return dynamic_cast<T*>(o); }
inline std::shared_ptr<Object> self_ptr(Object* o) { return o ? o->shared_from_this() : nullptr; }
inline std::string class_name(Object* o) {
    auto c = o ? o->clazz.lock() : nullptr;
    return c ? c->getName() : "?";
}

void jextends(ENV* env, const char* cls, const char* base);

// Drops the local references made in its scope, as Java does when a native method returns.
struct LocalFrame {
    JNIEnv* e = jni_env();
    LocalFrame() { e->PushLocalFrame(0); }
    ~LocalFrame() { e->PopLocalFrame(nullptr); }
};

// Boxed primitive (java.lang.Integer etc.). t: i l f d b
struct JBoxed : Object { char t; jvalue v; };
inline std::shared_ptr<Object> box_value(ENV* env, char t, jvalue v) {
    const char* cls = t == 'i' ? "java/lang/Integer" : t == 'l' ? "java/lang/Long" : t == 'f' ? "java/lang/Float" : t == 'd' ? "java/lang/Double" : "java/lang/Boolean";
    auto b = mk<JBoxed>(env, cls);
    b->t = t;
    b->v = v;
    return b;
}

// A Java thread with a message queue (Looper equivalent).
struct JLooper : Object {
    std::string name;
    std::mutex m;
    std::condition_variable cv;
    struct Item { int64_t due; uint64_t seq; std::function<void()> fn; int what; Object* handler; };
    std::deque<Item> q;
    uint64_t seq = 0;
    std::thread::id tid;
    bool quit = false;
    void* alooper = nullptr; // native ALooper of the thread, woken on post()
    void post(std::function<void()> fn, int64_t delayMs = 0, int what = -1, Object* handler = nullptr);
    void remove(int what, Object* handler);
    void run(); // loop on the current thread
    bool run_pending(); // non-blocking drain (for loopers on externally-driven threads)
};
std::shared_ptr<JLooper> start_looper_thread(ENV* env, const std::string& name);
std::shared_ptr<JLooper> ui_looper();
std::shared_ptr<JLooper> current_looper();

// Invoke an interface method on a Java object; handles native proxies.
std::shared_ptr<Object> java_invoke(ENV* env, const std::shared_ptr<Object>& obj, const char* iface, const char* name,
                                    const char* sig, std::vector<std::shared_ptr<Object>> args);

void define_runtime(ENV* env);   // jni_runtime.cpp
void define_android(ENV* env);   // jni_android.cpp
