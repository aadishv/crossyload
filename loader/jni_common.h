#pragma once
#include "common.h"
#include <jnivm.h>
#include <chrono>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>

using namespace jnivm;

extern VM* g_vm;
extern std::shared_ptr<Object> g_activity, g_appInfo;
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
inline jobject local(ENV* env, const std::shared_ptr<Object>& o) { return o ? (jobject)JNITypes<std::shared_ptr<Object>>::ToJNIReturnType(env, o) : nullptr; }
inline int64_t now_ms() { return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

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
    std::mutex m;
    struct Item { int64_t due; std::function<void()> fn; };
    std::deque<Item> q;
    void* alooper = nullptr; // native ALooper of the thread, woken on post()
    void post(std::function<void()> fn, int64_t delayMs = 0);
    void run(); // loop on the current thread
    void run_pending(); // non-blocking drain (for loopers on externally-driven threads)
};

void* native_of(ENV* env, const char* cls, const char* name); // jni_unity.cpp: a method registered with RegisterNatives
void define_runtime(ENV* env);   // jni_runtime.cpp
void define_android(ENV* env);   // jni_android.cpp
