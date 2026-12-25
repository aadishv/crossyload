// Fake Android framework / java.* classes used by Unity and the game.
#include "jni_common.h"
#include "zip.h"

#include <chrono>
#include <fstream>
#include <map>
#include <thread>
#include <atomic>
#include <mutex>
#ifdef __APPLE__
#include <Security/Security.h>
#endif
#include <algorithm>
#include <cstring>
#include <cctype>
#include <sys/stat.h>
#include <unistd.h>

ZipFile g_apk;

static void mkdirs(const std::string& p) {
    std::string cur;
    for (size_t i = 0; i <= p.size(); i++) {
        if ((i == p.size() || p[i] == '/') && !cur.empty()) mkdir(cur.c_str(), 0755);
        if (i < p.size()) cur += p[i];
    }
}

// ------------------------------------------------------------------ java objects

struct JFile : Object { std::string path; };
struct JStream : Object { std::vector<uint8_t> data; size_t pos = 0; };
struct JScanner : Object { std::shared_ptr<JStream> in; };
struct JStringBuilder : Object { std::string s; };

struct JPrefs : Object {
    std::string file;
    std::mutex m;
    std::map<std::string, std::pair<char, std::string>> vals;
    static std::string esc(const std::string& s) {
        std::string o;
        for (char c : s) {
            if (c == '\\') o += "\\\\";
            else if (c == '\t') o += "\\t";
            else if (c == '\n') o += "\\n";
            else o += c;
        }
        return o;
    }
    static std::string unesc(const std::string& s) {
        std::string o;
        for (size_t i = 0; i < s.size(); i++) {
            if (s[i] == '\\' && i + 1 < s.size()) {
                char n = s[++i];
                o += n == 't' ? '\t' : n == 'n' ? '\n' : n;
            } else o += s[i];
        }
        return o;
    }
    void load() {
        std::ifstream in(file);
        std::string line;
        while (std::getline(in, line)) {
            auto a = line.find('\t'), b = line.find('\t', a + 1);
            if (a == std::string::npos || b == std::string::npos || a != 1) continue;
            vals[unesc(line.substr(2, b - 2))] = {line[0], unesc(line.substr(b + 1))};
        }
    }
    // Android's apply() is asynchronous; do the same so saving never blocks a frame.
    std::atomic<bool> savePending{false};
    void save_async() {
        if (savePending.exchange(true)) return;
        auto self = std::static_pointer_cast<JPrefs>(shared_from_this());
        std::thread([self] {
            std::this_thread::sleep_for(std::chrono::milliseconds(50)); // coalesce bursts
            std::lock_guard<std::mutex> g(self->m);
            self->savePending = false;
            self->save();
        }).detach();
    }
    void save() {
        std::string tmp = file + ".tmp";
        std::ofstream out(tmp);
        for (auto& v : vals) out << v.second.first << '\t' << esc(v.first) << '\t' << esc(v.second.second) << '\n';
        out.close();
        if (!out) { LOGW("could not save %s", file.c_str()); remove(tmp.c_str()); return; } // disk full: keep the last good save
        rename(tmp.c_str(), file.c_str());
    }
};
struct JEditor : Object { std::shared_ptr<JPrefs> prefs; };
struct JIter : Object { std::vector<std::shared_ptr<Object>> items; size_t pos = 0; };
struct JEntry : Object { std::shared_ptr<Object> key, value; };
struct JCollection : Object { std::vector<std::shared_ptr<Object>> items; };

static std::shared_ptr<Object> box(ENV* env, char t, const std::string& v) {
    if (t == 's') return std::make_shared<String>(v);
    auto b = mk<JBoxed>(env, t == 'i' ? "java/lang/Integer" : t == 'l' ? "java/lang/Long" : t == 'f' ? "java/lang/Float" : "java/lang/Boolean");
    b->t = t;
    if (t == 'i') b->v.i = (jint)std::stol(v);
    else if (t == 'l') b->v.j = (jlong)std::stoll(v);
    else if (t == 'f') b->v.f = std::stof(v);
    else if (t == 'd') b->v.d = std::stod(v);
    else b->v.z = v == "1";
    return b;
}

static std::map<std::string, std::shared_ptr<JPrefs>> g_prefs;
static std::mutex g_prefsMutex;

static std::shared_ptr<JPrefs> get_prefs(ENV* env, const std::string& name) {
    std::lock_guard<std::mutex> g(g_prefsMutex);
    auto& p = g_prefs[name];
    if (!p) {
        p = mk<JPrefs>(env, "android/content/SharedPreferences");
        mkdirs(paths::dataDir + "/shared_prefs");
        p->file = paths::dataDir + "/shared_prefs/" + name + ".prefs";
        p->load();
        LOGI("SharedPreferences(%s): %zu values", name.c_str(), p->vals.size());
    }
    return p;
}

// Called when the game goes away: write what the game set since its last apply(), as Unity does when Android pauses it.
void jni_save_prefs() {
    std::lock_guard<std::mutex> g(g_prefsMutex);
    for (auto& p : g_prefs) { std::lock_guard<std::mutex> l(p.second->m); p.second->save(); }
}

static std::shared_ptr<JFile> file_obj(ENV* env, const std::string& path) {
    auto f = mk<JFile>(env, "java/io/File");
    f->path = path;
    return f;
}

// ------------------------------------------------------------------ class setup

static void define_lang(ENV* env) {
    env->GetClass<JFile>("java/io/File");
    env->GetClass<JStream>("java/io/InputStream");
    env->GetClass<JScanner>("java/util/Scanner");
    env->GetClass<JStringBuilder>("java/lang/StringBuilder");
    env->GetClass<JPrefs>("android/content/SharedPreferences");
    env->GetClass<JEditor>("android/content/SharedPreferences$Editor");
    env->GetClass<JIter>("java/util/Iterator");
    env->GetClass<JEntry>("java/util/Map$Entry");
    env->GetClass<JCollection>("java/util/Set");
    for (auto n : {"java/lang/Integer", "java/lang/Long", "java/lang/Float", "java/lang/Boolean", "java/lang/Double", "java/lang/Short", "java/lang/Byte"}) jextends(env, n, "java/lang/Number");
    auto boxer = [env](const char* cls, char t) {
        auto c = env->GetClass(cls);
        std::string name = cls;
        switch (t) {
        case 'i':
            c->Hook(env, "<init>", [name](ENV* env, Class*, jint v) { return box_value(env, 'i', jvalue{.i = v}); });
            c->Hook(env, "valueOf", [name](ENV* env, Class*, jint v) { return box_value(env, 'i', jvalue{.i = v}); });
            break;
        case 'l':
            c->Hook(env, "<init>", [name](ENV* env, Class*, jlong v) { return box_value(env, 'l', jvalue{.j = v}); });
            c->Hook(env, "valueOf", [name](ENV* env, Class*, jlong v) { return box_value(env, 'l', jvalue{.j = v}); });
            break;
        case 'f':
            c->Hook(env, "<init>", [name](ENV* env, Class*, jfloat v) { return box_value(env, 'f', jvalue{.f = v}); });
            c->Hook(env, "valueOf", [name](ENV* env, Class*, jfloat v) { return box_value(env, 'f', jvalue{.f = v}); });
            break;
        case 'd':
            c->Hook(env, "<init>", [name](ENV* env, Class*, jdouble v) { return box_value(env, 'd', jvalue{.d = v}); });
            c->Hook(env, "valueOf", [name](ENV* env, Class*, jdouble v) { return box_value(env, 'd', jvalue{.d = v}); });
            break;
        case 'b':
            c->Hook(env, "<init>", [name](ENV* env, Class*, jboolean v) { return box_value(env, 'b', jvalue{.z = v}); });
            c->Hook(env, "valueOf", [name](ENV* env, Class*, jboolean v) { return box_value(env, 'b', jvalue{.z = v}); });
            break;
        }
    };
    boxer("java/lang/Integer", 'i');
    boxer("java/lang/Long", 'l');
    boxer("java/lang/Float", 'f');
    boxer("java/lang/Double", 'd');
    boxer("java/lang/Boolean", 'b');
    auto num = env->GetClass("java/lang/Number");
    num->HookInstanceFunction(env, "intValue", [](ENV*, Object* o) -> jint { auto b = as<JBoxed>(o); return !b ? 0 : b->t == 'i' ? b->v.i : b->t == 'l' ? (jint)b->v.j : b->t == 'f' ? (jint)b->v.f : b->v.z; });
    num->HookInstanceFunction(env, "longValue", [](ENV*, Object* o) -> jlong { auto b = as<JBoxed>(o); return !b ? 0 : b->t == 'l' ? b->v.j : b->t == 'i' ? b->v.i : b->t == 'f' ? (jlong)b->v.f : b->v.z; });
    num->HookInstanceFunction(env, "floatValue", [](ENV*, Object* o) -> jfloat { auto b = as<JBoxed>(o); return !b ? 0 : b->t == 'f' ? b->v.f : b->t == 'i' ? (jfloat)b->v.i : b->t == 'l' ? (jfloat)b->v.j : b->v.z; });
    num->HookInstanceFunction(env, "doubleValue", [](ENV*, Object* o) -> jdouble { auto b = as<JBoxed>(o); return !b ? 0 : b->t == 'd' ? b->v.d : b->t == 'f' ? b->v.f : b->t == 'i' ? b->v.i : b->t == 'l' ? (jdouble)b->v.j : b->v.z; });
    num->HookInstanceFunction(env, "booleanValue", [](ENV*, Object* o) -> jboolean { auto b = as<JBoxed>(o); return b && b->v.z; });
    auto coll = env->GetClass("java/util/Set");
    coll->HookInstanceFunction(env, "iterator", [](ENV* env, Object* o) {
        auto it = mk<JIter>(env, "java/util/Iterator");
        if (auto c = as<JCollection>(o)) it->items = c->items;
        return it;
    });
    coll->HookInstanceFunction(env, "size", [](ENV*, Object* o) -> jint { auto c = as<JCollection>(o); return c ? (jint)c->items.size() : 0; });
    auto iter = env->GetClass("java/util/Iterator");
    iter->HookInstanceFunction(env, "hasNext", [](ENV*, Object* o) -> jboolean { auto i = as<JIter>(o); return i && i->pos < i->items.size(); });
    iter->HookInstanceFunction(env, "next", [](ENV*, Object* o) -> std::shared_ptr<Object> { auto i = as<JIter>(o); return i && i->pos < i->items.size() ? i->items[i->pos++] : nullptr; });
    auto entry = env->GetClass("java/util/Map$Entry");
    entry->HookInstanceFunction(env, "getKey", [](ENV*, Object* o) { auto e = as<JEntry>(o); return e ? e->key : nullptr; });
    entry->HookInstanceFunction(env, "getValue", [](ENV*, Object* o) { auto e = as<JEntry>(o); return e ? e->value : nullptr; });
    auto jlc = env->GetClass("java/lang/Class");
    jlc->HookInstanceFunction(env, "getClassLoader", [](ENV* env, Object*) { return mk(env, "java/lang/ClassLoader"); });
    auto forName = [](ENV* env, const std::string& dotted) {
        std::string n = dotted;
        for (auto& c : n) if (c == '.') c = '/';
        return env->GetClass(n.c_str());
    };
    jlc->Hook(env, "forName", [forName](ENV* env, Class*, std::shared_ptr<String> name, jboolean, std::shared_ptr<Object>) { return forName(env, sstr(name)); });
    jlc->Hook(env, "forName", [forName](ENV* env, Class*, std::shared_ptr<String> name) { return forName(env, sstr(name)); });
    jlc->HookInstanceFunction(env, "getName", [](ENV*, Object* o) {
        auto c = as<Class>(o);
        std::string n = c ? c->getName() : "java.lang.Object";
        for (auto& ch : n) if (ch == '/') ch = '.';
        return jstr(n);
    });
    env->GetClass("java/lang/ClassLoader")->HookInstanceFunction(env, "findLibrary", [](ENV*, Object*, std::shared_ptr<String> name) {
        if (sstr(name).rfind("Firebase", 0) == 0) return std::shared_ptr<String>(); // can't work without its Java side
        std::string p = paths::libDir + "/lib" + sstr(name) + ".so";
        LOGI("findLibrary(%s) -> %s", sstr(name).c_str(), p.c_str());
        return jstr(p);
    });
    env->GetClass("java/lang/ClassLoader")->HookInstanceFunction(env, "loadClass", [forName](ENV* env, Object*, std::shared_ptr<String> name) { return forName(env, sstr(name)); });

    auto str = env->GetClass("java/lang/String");
    str->HookInstanceFunction(env, "equals", [](ENV*, Object* self, std::shared_ptr<Object> other) -> jboolean {
        auto a = as<String>(self);
        auto b = as<String>(other.get());
        return a && b && std::string(*a) == std::string(*b);
    });
    auto fromBytes = [](std::shared_ptr<Array<jbyte>> b) {
        return jstr(b ? std::string((const char*)b->getArray(), b->getSize()) : std::string());
    };
    str->Hook(env, "<init>", [fromBytes](ENV*, Class*, std::shared_ptr<Array<jbyte>> b, std::shared_ptr<String>) { return fromBytes(b); });
    str->Hook(env, "<init>", [fromBytes](ENV*, Class*, std::shared_ptr<Array<jbyte>> b) { return fromBytes(b); });
    str->Hook(env, "<init>", [](ENV*, Class*) { return jstr(""); });
    auto toBytes = [](Object* self) {
        auto a = as<String>(self);
        std::string v = a ? std::string(*a) : std::string();
        return std::make_shared<Array<jbyte>>((jbyte*)v.data(), (jsize)v.size());
    };
    str->HookInstanceFunction(env, "getBytes", [toBytes](ENV*, Object* self, std::shared_ptr<String>) { return toBytes(self); });
    str->HookInstanceFunction(env, "getBytes", [toBytes](ENV*, Object* self) { return toBytes(self); });
    str->HookInstanceFunction(env, "length", [](ENV*, Object* self) -> jint { auto a = as<String>(self); return a ? (jint)a->size() : 0; });
    str->HookInstanceFunction(env, "toString", [](ENV*, Object* self) { auto a = as<String>(self); return jstr(a ? std::string(*a) : ""); });

    auto sb = env->GetClass("java/lang/StringBuilder");
    sb->Hook(env, "<init>", [](ENV* env, Class*) { return mk<JStringBuilder>(env, "java/lang/StringBuilder"); });
    sb->HookInstanceFunction(env, "append", [](ENV*, Object* self, std::shared_ptr<String> s) {
        auto b = as<JStringBuilder>(self);
        if (b) b->s += sstr(s);
        return std::static_pointer_cast<Object>(self->shared_from_this());
    });
    sb->HookInstanceFunction(env, "toString", [](ENV*, Object* self) { auto b = as<JStringBuilder>(self); return jstr(b ? b->s : ""); });

    auto obj = env->GetClass("java/lang/Object");
    obj->HookInstanceFunction(env, "toString", [](ENV*, Object* self) {
        if (auto s = as<String>(self)) return jstr(*s);
        return jstr("java.lang.Object");
    });
    obj->HookInstanceFunction(env, "getClass", [](ENV* env, Object* self) {
        auto c = self ? self->clazz.lock() : nullptr;
        return c ? c : env->GetClass("java/lang/Object");
    });
    obj->HookInstanceFunction(env, "hashCode", [](ENV*, Object* self) -> jint { return (jint)(uintptr_t)self; });

    env->GetClass("java/lang/System")->Hook(env, "currentTimeMillis", [](ENV*, Class*) -> jlong {
        return (jlong)(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count());
    });
    
    auto file = env->GetClass("java/io/File");
    file->Hook(env, "<init>", [](ENV* env, Class*, std::shared_ptr<String> p) { return file_obj(env, sstr(p)); });
    file->HookInstanceFunction(env, "getPath", [](ENV*, Object* s) { auto f = as<JFile>(s); return jstr(f ? f->path : ""); });
    file->HookInstanceFunction(env, "getAbsolutePath", [](ENV*, Object* s) { auto f = as<JFile>(s); return jstr(f ? f->path : ""); });
    file->HookInstanceFunction(env, "getCanonicalPath", [](ENV*, Object* s) { auto f = as<JFile>(s); return jstr(f ? f->path : ""); });
    file->HookInstanceFunction(env, "toString", [](ENV*, Object* s) { auto f = as<JFile>(s); return jstr(f ? f->path : ""); });
    file->HookInstanceFunction(env, "exists", [](ENV*, Object* s) -> jboolean { auto f = as<JFile>(s); return f && access(f->path.c_str(), F_OK) == 0; });
    file->HookInstanceFunction(env, "mkdirs", [](ENV*, Object* s) -> jboolean { auto f = as<JFile>(s); if (f) mkdirs(f->path); return true; });
    file->HookInstanceFunction(env, "getParent", [](ENV*, Object* s) {
        auto f = as<JFile>(s);
        std::string p = f ? f->path : "";
        auto i = p.rfind('/');
        return jstr(i == std::string::npos ? "" : p.substr(0, i));
    });
    file->HookInstanceFunction(env, "getName", [](ENV*, Object* s) {
        auto f = as<JFile>(s);
        std::string p = f ? f->path : "";
        auto i = p.rfind('/');
        return jstr(i == std::string::npos ? p : p.substr(i + 1));
    });
    file->HookInstanceFunction(env, "length", [](ENV*, Object* s) -> jlong {
        auto f = as<JFile>(s);
        struct stat st;
        return f && stat(f->path.c_str(), &st) == 0 ? (jlong)st.st_size : 0;
    });
    file->HookInstanceFunction(env, "delete", [](ENV*, Object* s) -> jboolean { auto f = as<JFile>(s); return f && remove(f->path.c_str()) == 0; });
    file->HookInstanceFunction(env, "canWrite", [](ENV*, Object* s) -> jboolean { auto f = as<JFile>(s); return f && access(f->path.c_str(), W_OK) == 0; });
    file->HookInstanceFunction(env, "isDirectory", [](ENV*, Object* s) -> jboolean {
        auto f = as<JFile>(s);
        struct stat st;
        return f && stat(f->path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
    });

    auto is = env->GetClass("java/io/InputStream");
    is->HookInstanceFunction(env, "read", [](ENV*, Object* s, std::shared_ptr<Array<jbyte>> buf, jint off, jint len) -> jint {
        auto st = as<JStream>(s);
        if (!st || !buf) return -1;
        if (st->pos >= st->data.size()) return -1;
        size_t n = std::min<size_t>(len, st->data.size() - st->pos);
        memcpy(buf->getArray() + off, st->data.data() + st->pos, n);
        st->pos += n;
        return (jint)n;
    });
    is->HookInstanceFunction(env, "read", [](ENV*, Object* s, std::shared_ptr<Array<jbyte>> buf) -> jint {
        auto st = as<JStream>(s);
        if (!st || !buf) return -1;
        if (st->pos >= st->data.size()) return -1;
        size_t n = std::min<size_t>(buf->getSize(), st->data.size() - st->pos);
        memcpy(buf->getArray(), st->data.data() + st->pos, n);
        st->pos += n;
        return (jint)n;
    });
    is->HookInstanceFunction(env, "available", [](ENV*, Object* s) -> jint { auto st = as<JStream>(s); return st ? (jint)(st->data.size() - st->pos) : 0; });
    is->HookInstanceFunction(env, "skip", [](ENV*, Object* s, jlong n) -> jlong {
        auto st = as<JStream>(s);
        if (!st) return 0;
        size_t k = std::min<size_t>(n, st->data.size() - st->pos);
        st->pos += k;
        return (jlong)k;
    });
    is->HookInstanceFunction(env, "close", [](ENV*, Object*) {});

    auto sc = env->GetClass("java/util/Scanner");
    sc->Hook(env, "<init>", [](ENV* env, Class*, std::shared_ptr<Object> in, std::shared_ptr<String>) {
        auto s = mk<JScanner>(env, "java/util/Scanner");
        s->in = std::dynamic_pointer_cast<JStream>(in);
        return s;
    });
    sc->HookInstanceFunction(env, "useDelimiter", [](ENV*, Object* self, std::shared_ptr<String>) {
        return std::static_pointer_cast<Object>(self->shared_from_this());
    });
    sc->HookInstanceFunction(env, "hasNext", [](ENV*, Object* self) -> jboolean {
        auto s = as<JScanner>(self);
        return s && s->in && s->in->pos < s->in->data.size();
    });
    sc->HookInstanceFunction(env, "next", [](ENV*, Object* self) {
        auto s = as<JScanner>(self);
        if (!s || !s->in) return jstr("");
        std::string out(s->in->data.begin() + s->in->pos, s->in->data.end());
        s->in->pos = s->in->data.size();
        return jstr(out);
    });
    sc->HookInstanceFunction(env, "close", [](ENV*, Object*) {});
}

static void define_android_core(ENV* env) {
    jextends(env, "com/hipsterwhale/hwutils/OverrideUnityActivity", "com/unity3d/player/UnityPlayerActivity");
    jextends(env, "com/unity3d/player/UnityPlayerActivity", "android/app/Activity");
    jextends(env, "android/app/Activity", "android/view/ContextThemeWrapper");
    jextends(env, "android/view/ContextThemeWrapper", "android/content/ContextWrapper");
    jextends(env, "android/content/ContextWrapper", "android/content/Context");
    jextends(env, "com/unity3d/player/UnityPlayerForActivityOrService", "com/unity3d/player/UnityPlayer");

    auto ctx = env->GetClass("android/content/Context");
    ctx->HookInstanceFunction(env, "getPackageName", [](ENV*, Object*) { return jstr(kPkg); });
    ctx->HookInstanceFunction(env, "getPackageCodePath", [](ENV*, Object*) { return jstr(paths::apkDir + "/base.apk"); });
    ctx->HookInstanceFunction(env, "getApplicationInfo", [](ENV*, Object*) { return g_appInfo; });
    ctx->HookInstanceFunction(env, "getApplicationContext", [](ENV*, Object*) { return g_activity; });
    ctx->HookInstanceFunction(env, "getFilesDir", [](ENV* env, Object*) { return file_obj(env, paths::dataDir + "/files"); });
    ctx->HookInstanceFunction(env, "getCacheDir", [](ENV* env, Object*) { return file_obj(env, paths::dataDir + "/cache"); });
    ctx->HookInstanceFunction(env, "getNoBackupFilesDir", [](ENV* env, Object*) { return file_obj(env, paths::dataDir + "/no_backup"); });
    ctx->HookInstanceFunction(env, "getExternalFilesDir", [](ENV* env, Object*, std::shared_ptr<String>) { return file_obj(env, paths::extDir + "/files"); });
    ctx->HookInstanceFunction(env, "getExternalCacheDir", [](ENV* env, Object*) { return file_obj(env, paths::extDir + "/cache"); });
    ctx->HookInstanceFunction(env, "getObbDir", [](ENV* env, Object*) { return file_obj(env, paths::support + "/obb"); });
    ctx->HookInstanceFunction(env, "getObbDirs", [](ENV* env, Object*) {
        auto a = std::make_shared<Array<Object>>(1);
        (*a)[0] = file_obj(env, paths::support + "/obb");
        return a;
    });
    ctx->HookInstanceFunction(env, "getSharedPreferences", [](ENV* env, Object*, std::shared_ptr<String> name, jint) { return get_prefs(env, sstr(name)); });
    ctx->HookInstanceFunction(env, "getAssets", [](ENV* env, Object*) { return mk(env, "android/content/res/AssetManager"); });
    ctx->HookGetterFunction(env, "MODE_PRIVATE", [](ENV*) -> jint { return 0; });

    auto ai = env->GetClass("android/content/pm/ApplicationInfo");
    ai->HookInstanceGetterFunction(env, "sourceDir", [](Object*) { return jstr(paths::apkDir + "/base.apk"); });
    ai->HookInstanceGetterFunction(env, "publicSourceDir", [](Object*) { return jstr(paths::apkDir + "/base.apk"); });
    auto splits = [](Object*) {
        const char* names[] = {"split_config.arm64_v8a.apk", "split_gpdeku.apk", "split_gpdeku.config.arm64_v8a.apk"};
        auto a = std::make_shared<Array<String>>(3);
        for (int i = 0; i < 3; i++) (*a)[i] = jstr(paths::apkDir + "/" + names[i]);
        return a;
    };
    ai->HookInstanceGetterFunction(env, "splitSourceDirs", decltype(splits)(splits));
    ai->HookInstanceGetterFunction(env, "splitPublicSourceDirs", decltype(splits)(splits));
    ai->HookInstanceGetterFunction(env, "nativeLibraryDir", [](Object*) { return jstr(paths::libDir); });
    ai->HookInstanceGetterFunction(env, "dataDir", [](Object*) { return jstr(paths::dataDir); });
    ai->HookInstanceGetterFunction(env, "packageName", [](Object*) { return jstr(kPkg); });
    ai->HookInstanceGetterFunction(env, "targetSdkVersion", [](Object*) -> jint { return 36; });
    ai->HookInstanceGetterFunction(env, "flags", [](Object*) -> jint { return 0; });

    auto uri = env->GetClass("android/net/Uri");
    uri->Hook(env, "encode", [](ENV*, Class*, std::shared_ptr<String> in) -> std::shared_ptr<String> {
        if (!in) return nullptr;
        static const char* hex = "0123456789ABCDEF";
        std::string out;
        for (unsigned char c : std::string(*in)) {
            if (isalnum(c) || strchr("_-!.~'()*", c)) out += (char)c;
            else { out += '%'; out += hex[c >> 4]; out += hex[c & 15]; }
        }
        return jstr(out);
    });
    uri->Hook(env, "decode", [](ENV*, Class*, std::shared_ptr<String> in) -> std::shared_ptr<String> {
        if (!in) return nullptr;
        std::string s = *in, out;
        for (size_t i = 0; i < s.size(); i++) {
            if (s[i] == '%' && i + 2 < s.size() + 0 && isxdigit((unsigned char)s[i + 1]) && isxdigit((unsigned char)s[i + 2])) {
                out += (char)std::stoi(s.substr(i + 1, 2), nullptr, 16);
                i += 2;
            } else out += s[i];
        }
        return jstr(out);
    });

    auto env_ = env->GetClass("android/os/Environment");
    env_->Hook(env, "getExternalStorageState", [](ENV*, Class*) { return jstr("mounted"); });
    env_->HookGetterFunction(env, "MEDIA_MOUNTED", [](ENV*) { return jstr("mounted"); });
    env_->Hook(env, "getExternalStorageDirectory", [](ENV* env, Class*) { return file_obj(env, paths::support + "/sdcard"); });

    auto am = env->GetClass("android/content/res/AssetManager");
    am->HookInstanceFunction(env, "open", [](ENV* env, Object*, std::shared_ptr<String> name) -> std::shared_ptr<Object> {
        auto s = mk<JStream>(env, "java/io/InputStream");
        if (!g_apk.read("assets/" + sstr(name), s->data)) {
            LOGW("AssetManager.open(%s): not found", sstr(name).c_str());
            env->GetJNIEnv()->ThrowNew(env->GetJNIEnv()->FindClass("java/io/IOException"), "not found");
            return nullptr;
        }
        LOGI("AssetManager.open(%s): %zu bytes", sstr(name).c_str(), s->data.size());
        return s;
    });
    am->HookInstanceFunction(env, "open", [](ENV* env, Object*, std::shared_ptr<String> name, jint) -> std::shared_ptr<Object> {
        auto s = mk<JStream>(env, "java/io/InputStream");
        if (!g_apk.read("assets/" + sstr(name), s->data)) {
            env->GetJNIEnv()->ThrowNew(env->GetJNIEnv()->FindClass("java/io/IOException"), "not found");
            return nullptr;
        }
        return s;
    });
    am->HookInstanceFunction(env, "list", [](ENV*, Object*, std::shared_ptr<String> dir) {
        auto names = g_apk.list("assets/" + sstr(dir));
        auto a = std::make_shared<Array<String>>((jsize)names.size());
        for (size_t i = 0; i < names.size(); i++) (*a)[(jint)i] = jstr(names[i]);
        return a;
    });

    auto sp = env->GetClass("android/content/SharedPreferences");
    sp->HookInstanceFunction(env, "edit", [](ENV* env, Object* self) {
        auto e = mk<JEditor>(env, "android/content/SharedPreferences$Editor");
        e->prefs = std::dynamic_pointer_cast<JPrefs>(self->shared_from_this());
        return e;
    });
    auto getv = [](Object* self, const std::string& k, std::string* out) {
        auto p = as<JPrefs>(self);
        if (!p) return false;
        std::lock_guard<std::mutex> g(p->m);
        auto it = p->vals.find(k);
        if (it == p->vals.end()) return false;
        *out = it->second.second;
        return true;
    };
    sp->HookInstanceFunction(env, "getInt", [getv](ENV*, Object* s, std::shared_ptr<String> k, jint def) -> jint { std::string v; return getv(s, sstr(k), &v) ? (jint)std::stol(v) : def; });
    sp->HookInstanceFunction(env, "getLong", [getv](ENV*, Object* s, std::shared_ptr<String> k, jlong def) -> jlong { std::string v; return getv(s, sstr(k), &v) ? (jlong)std::stoll(v) : def; });
    sp->HookInstanceFunction(env, "getFloat", [getv](ENV*, Object* s, std::shared_ptr<String> k, jfloat def) -> jfloat { std::string v; return getv(s, sstr(k), &v) ? std::stof(v) : def; });
    sp->HookInstanceFunction(env, "getBoolean", [getv](ENV*, Object* s, std::shared_ptr<String> k, jboolean def) -> jboolean { std::string v; return getv(s, sstr(k), &v) ? v == "1" : def; });
    sp->HookInstanceFunction(env, "getString", [getv](ENV*, Object* s, std::shared_ptr<String> k, std::shared_ptr<String> def) { std::string v; return getv(s, sstr(k), &v) ? jstr(v) : def; });
    sp->HookInstanceFunction(env, "getAll", [](ENV* env, Object* self) {
        auto m = mk<JCollection>(env, "java/util/Map");
        if (auto p = as<JPrefs>(self)) {
            std::lock_guard<std::mutex> g(p->m);
            for (auto& v : p->vals) {
                auto e = mk<JEntry>(env, "java/util/Map$Entry");
                e->key = jstr(v.first);
                e->value = box(env, v.second.first, v.second.second);
                m->items.push_back(e);
            }
        }
        return m;
    });
    sp->HookInstanceFunction(env, "contains", [getv](ENV*, Object* s, std::shared_ptr<String> k) -> jboolean { std::string v; return getv(s, sstr(k), &v); });

    auto ed = env->GetClass("android/content/SharedPreferences$Editor");
    auto put = [](Object* self, const std::string& k, char t, const std::string& v) {
        auto e = as<JEditor>(self);
        if (e && e->prefs) {
            std::lock_guard<std::mutex> g(e->prefs->m);
            e->prefs->vals[k] = {t, v};
        }
        return std::static_pointer_cast<Object>(self->shared_from_this());
    };
    ed->HookInstanceFunction(env, "putInt", [put](ENV*, Object* s, std::shared_ptr<String> k, jint v) { return put(s, sstr(k), 'i', std::to_string(v)); });
    ed->HookInstanceFunction(env, "putLong", [put](ENV*, Object* s, std::shared_ptr<String> k, jlong v) { return put(s, sstr(k), 'l', std::to_string(v)); });
    ed->HookInstanceFunction(env, "putFloat", [put](ENV*, Object* s, std::shared_ptr<String> k, jfloat v) {
        char b[64];
        snprintf(b, sizeof b, "%.9g", v);
        return put(s, sstr(k), 'f', b);
    });
    ed->HookInstanceFunction(env, "putBoolean", [put](ENV*, Object* s, std::shared_ptr<String> k, jboolean v) { return put(s, sstr(k), 'b', v ? "1" : "0"); });
    ed->HookInstanceFunction(env, "putString", [put](ENV*, Object* s, std::shared_ptr<String> k, std::shared_ptr<String> v) { return put(s, sstr(k), 's', sstr(v)); });
    ed->HookInstanceFunction(env, "remove", [](ENV*, Object* self, std::shared_ptr<String> k) {
        auto e = as<JEditor>(self);
        if (e && e->prefs) {
            std::lock_guard<std::mutex> g(e->prefs->m);
            e->prefs->vals.erase(sstr(k));
        }
        return std::static_pointer_cast<Object>(self->shared_from_this());
    });
    ed->HookInstanceFunction(env, "clear", [](ENV*, Object* self) {
        auto e = as<JEditor>(self);
        if (e && e->prefs) {
            std::lock_guard<std::mutex> g(e->prefs->m);
            e->prefs->vals.clear();
        }
        return std::static_pointer_cast<Object>(self->shared_from_this());
    });
    auto commit = [](Object* self) {
        auto e = as<JEditor>(self);
        if (e && e->prefs) e->prefs->save_async();
    };
    ed->HookInstanceFunction(env, "commit", [commit](ENV*, Object* s) -> jboolean { commit(s); return true; });
    ed->HookInstanceFunction(env, "apply", [commit](ENV*, Object* s) { commit(s); });

    env->GetClass("android/os/Process")->Hook(env, "setThreadPriority", [](ENV*, Class*, jint, jint) {});
    env->GetClass("android/os/Process")->Hook(env, "myPid", [](ENV*, Class*) -> jint { return getpid(); });
}

static void define_system(ENV* env) {
    auto build = env->GetClass("android/os/Build");
    std::map<std::string, std::string> fields = {
        {"MANUFACTURER", "Google"}, {"MODEL", "Pixel 8"}, {"BRAND", "google"}, {"DEVICE", "shiba"},
        {"PRODUCT", "shiba"}, {"HARDWARE", "shiba"}, {"BOARD", "shiba"}, {"ID", "AP4A.250105.002"},
        {"FINGERPRINT", "google/shiba/shiba:15/AP4A.250105.002/12701944:user/release-keys"},
        {"TAGS", "release-keys"}, {"TYPE", "user"}, {"SERIAL", "unknown"}, {"HOST", "abfarm"}, {"USER", "android-build"},
        {"DISPLAY", "AP4A.250105.002"}, {"BOOTLOADER", "unknown"}, {"SOC_MANUFACTURER", "Google"}, {"SOC_MODEL", "Tensor G3"},
    };
    for (auto& f : fields) {
        std::string v = f.second;
        build->HookGetterFunction(env, f.first, [v](ENV*) { return jstr(v); });
    }
    build->HookGetterFunction(env, "SUPPORTED_ABIS", [](ENV*) {
        auto a = std::make_shared<Array<String>>(1);
        (*a)[0] = jstr("arm64-v8a");
        return a;
    });
    auto ver = env->GetClass("android/os/Build$VERSION");
    ver->HookGetterFunction(env, "SDK_INT", [](ENV*) -> jint { return 35; });
    ver->HookGetterFunction(env, "RELEASE", [](ENV*) { return jstr("15"); });
    ver->HookGetterFunction(env, "INCREMENTAL", [](ENV*) { return jstr("12701944"); });
    ver->HookGetterFunction(env, "CODENAME", [](ENV*) { return jstr("REL"); });
    ver->HookGetterFunction(env, "SECURITY_PATCH", [](ENV*) { return jstr("2025-01-05"); });

    auto ctx = env->GetClass("android/content/Context");
    ctx->HookInstanceFunction(env, "getPackageManager", [](ENV* env, Object*) { return mk(env, "android/content/pm/PackageManager"); });
    auto pm = env->GetClass("android/content/pm/PackageManager");
    pm->HookInstanceFunction(env, "getPackageInfo", [](ENV* env, Object*, std::shared_ptr<String>, jint) { return mk(env, "android/content/pm/PackageInfo"); });
    pm->HookInstanceFunction(env, "hasSystemFeature", [](ENV*, Object*, std::shared_ptr<String> f) -> jboolean {
        std::string n = sstr(f);
        return n == "android.hardware.touchscreen" || n == "android.hardware.touchscreen.multitouch" || n == "android.hardware.opengles.aep";
    });
    auto pi = env->GetClass("android/content/pm/PackageInfo");
    pi->HookInstanceGetterFunction(env, "versionCode", [](Object*) -> jint { return 267560; });
    pi->HookInstanceGetterFunction(env, "versionName", [](Object*) { return jstr("7.16.0"); });
    pi->HookInstanceGetterFunction(env, "packageName", [](Object*) { return jstr(kPkg); });
    pi->HookInstanceGetterFunction(env, "firstInstallTime", [](Object*) -> jlong { return 1700000000000LL; });
    pi->HookInstanceGetterFunction(env, "lastUpdateTime", [](Object*) -> jlong { return 1700000000000LL; });

    auto adb = env->GetClass("android/app/AlertDialog$Builder");
    adb->Hook(env, "<init>", [](ENV* env, Class*, std::shared_ptr<Object>) { return mk(env, "android/app/AlertDialog$Builder"); });
    adb->HookInstanceFunction(env, "setTitle", [](ENV*, Object* self, std::shared_ptr<String> t) {
        LOGE("AlertDialog title: %s", sstr(t).c_str());
        return std::static_pointer_cast<Object>(self->shared_from_this());
    });
    adb->HookInstanceFunction(env, "setMessage", [](ENV*, Object* self, std::shared_ptr<String> t) {
        LOGE("AlertDialog message: %s", sstr(t).c_str());
        return std::static_pointer_cast<Object>(self->shared_from_this());
    });
}


static void define_services(ENV* env) {
    auto ctx = env->GetClass("android/content/Context");
    std::map<std::string, std::string> svc = {
        {"AUDIO_SERVICE", "audio"}, {"WINDOW_SERVICE", "window"}, {"DISPLAY_SERVICE", "display"}, {"POWER_SERVICE", "power"},
        {"UI_MODE_SERVICE", "uimode"}, {"SENSOR_SERVICE", "sensor"}, {"VIBRATOR_SERVICE", "vibrator"}, {"CONNECTIVITY_SERVICE", "connectivity"},
        {"TELEPHONY_SERVICE", "phone"}, {"MEDIA_ROUTER_SERVICE", "media_router"}, {"INPUT_METHOD_SERVICE", "input_method"},
        {"CLIPBOARD_SERVICE", "clipboard"}, {"ACTIVITY_SERVICE", "activity"}, {"BATTERY_SERVICE", "batterymanager"},
        {"INPUT_SERVICE", "input"}, {"GAME_SERVICE", "game"},
    };
    for (auto& e : svc) {
        std::string v = e.second;
        ctx->HookGetterFunction(env, e.first, [v](ENV*) { return jstr(v); });
    }
    ctx->HookInstanceFunction(env, "getSystemService", [](ENV* env, Object*, std::shared_ptr<String> name) -> std::shared_ptr<Object> {
        static const std::map<std::string, const char*> classes = {
            {"audio", "android/media/AudioManager"}, {"window", "android/view/WindowManager"}, {"display", "android/hardware/display/DisplayManager"},
            {"power", "android/os/PowerManager"}, {"uimode", "android/app/UiModeManager"}, {"sensor", "android/hardware/SensorManager"},
            {"vibrator", "android/os/Vibrator"}, {"connectivity", "android/net/ConnectivityManager"}, {"phone", "android/telephony/TelephonyManager"},
            {"media_router", "android/media/MediaRouter"}, {"input_method", "android/view/inputmethod/InputMethodManager"},
            {"clipboard", "android/content/ClipboardManager"}, {"activity", "android/app/ActivityManager"}, {"batterymanager", "android/os/BatteryManager"},
            {"input", "android/hardware/input/InputManager"},
        };
        auto it = classes.find(sstr(name));
        if (it == classes.end()) return nullptr;
        return mk(env, it->second);
    });
    ctx->HookInstanceFunction(env, "getResources", [](ENV* env, Object*) { return mk(env, "android/content/res/Resources"); });
    ctx->HookInstanceFunction(env, "checkCallingOrSelfPermission", [](ENV*, Object*, std::shared_ptr<String>) -> jint { return -1; });
    ctx->HookInstanceFunction(env, "checkSelfPermission", [](ENV*, Object*, std::shared_ptr<String>) -> jint { return -1; });
    ctx->HookInstanceFunction(env, "getContentResolver", [](ENV* env, Object*) { return mk(env, "android/content/ContentResolver"); });

    auto am = env->GetClass("android/media/AudioManager");
    am->HookInstanceFunction(env, "getProperty", [](ENV*, Object*, std::shared_ptr<String> k) -> std::shared_ptr<String> {
        std::string key = sstr(k);
        if (key == "android.media.property.OUTPUT_SAMPLE_RATE") return jstr("48000");
        if (key == "android.media.property.OUTPUT_FRAMES_PER_BUFFER") return jstr("256");
        return nullptr;
    });
    am->HookGetterFunction(env, "PROPERTY_OUTPUT_SAMPLE_RATE", [](ENV*) { return jstr("android.media.property.OUTPUT_SAMPLE_RATE"); });
    am->HookGetterFunction(env, "PROPERTY_OUTPUT_FRAMES_PER_BUFFER", [](ENV*) { return jstr("android.media.property.OUTPUT_FRAMES_PER_BUFFER"); });
    am->HookGetterFunction(env, "STREAM_MUSIC", [](ENV*) -> jint { return 3; });
    am->HookInstanceFunction(env, "getStreamVolume", [](ENV*, Object*, jint) -> jint { return 10; });
    am->HookInstanceFunction(env, "getStreamMaxVolume", [](ENV*, Object*, jint) -> jint { return 15; });
    am->HookInstanceFunction(env, "getRingerMode", [](ENV*, Object*) -> jint { return 2; });
    am->HookInstanceFunction(env, "isMusicActive", [](ENV*, Object*) -> jboolean { return false; });
    am->HookInstanceFunction(env, "isWiredHeadsetOn", [](ENV*, Object*) -> jboolean { return false; });
    am->HookInstanceFunction(env, "isBluetoothA2dpOn", [](ENV*, Object*) -> jboolean { return false; });
    am->HookInstanceFunction(env, "requestAudioFocus", [](ENV*, Object*, std::shared_ptr<Object>, jint, jint) -> jint { return 1; });
    am->HookInstanceFunction(env, "abandonAudioFocus", [](ENV*, Object*, std::shared_ptr<Object>) -> jint { return 1; });

    auto pw = env->GetClass("android/os/PowerManager");
    pw->HookInstanceFunction(env, "isPowerSaveMode", [](ENV*, Object*) -> jboolean { return false; });
    pw->HookInstanceFunction(env, "isInteractive", [](ENV*, Object*) -> jboolean { return true; });
    pw->HookInstanceFunction(env, "isScreenOn", [](ENV*, Object*) -> jboolean { return true; });
    pw->HookInstanceFunction(env, "getCurrentThermalStatus", [](ENV*, Object*) -> jint { return 0; });
    pw->HookInstanceFunction(env, "isSustainedPerformanceModeSupported", [](ENV*, Object*) -> jboolean { return false; });
    env->GetClass("android/app/UiModeManager")->HookInstanceFunction(env, "getCurrentModeType", [](ENV*, Object*) -> jint { return 1; });
    env->GetClass("android/os/Vibrator")->HookInstanceFunction(env, "hasVibrator", [](ENV*, Object*) -> jboolean { return false; });
    env->GetClass("android/os/BatteryManager")->HookInstanceFunction(env, "getIntProperty", [](ENV*, Object*, jint id) -> jint { return id == 4 ? 100 : 0; });

    // Resources / Configuration / DisplayMetrics
    auto res = env->GetClass("android/content/res/Resources");
    res->HookInstanceFunction(env, "getConfiguration", [](ENV* env, Object*) { return mk(env, "android/content/res/Configuration"); });
    res->HookInstanceFunction(env, "getDisplayMetrics", [](ENV* env, Object*) { return mk(env, "android/util/DisplayMetrics"); });
    res->HookInstanceFunction(env, "getIdentifier", [](ENV*, Object*, std::shared_ptr<String>, std::shared_ptr<String>, std::shared_ptr<String>) -> jint { return 0; });
    res->HookInstanceFunction(env, "getDimensionPixelSize", [](ENV*, Object*, jint) -> jint { return 0; });
    res->HookInstanceFunction(env, "getBoolean", [](ENV*, Object*, jint) -> jboolean { return false; });
    res->HookInstanceFunction(env, "getInteger", [](ENV*, Object*, jint) -> jint { return 0; });
    res->HookInstanceFunction(env, "getString", [](ENV*, Object*, jint) { return jstr(""); });
    res->Hook(env, "getSystem", [](ENV* env, Class*) { return mk(env, "android/content/res/Resources"); });
    auto cfg = env->GetClass("android/content/res/Configuration");
    auto dpi = []() { return (jint)(160 * g_window.scale.load() * 1.5f); };
    cfg->HookInstanceGetterFunction(env, "orientation", [](Object*) -> jint { return g_window.heightPx >= g_window.widthPx ? 1 : 2; });
    cfg->HookInstanceGetterFunction(env, "densityDpi", [dpi](Object*) -> jint { return dpi(); });
    cfg->HookInstanceGetterFunction(env, "screenLayout", [](Object*) -> jint { return 0x12; });
    cfg->HookInstanceGetterFunction(env, "uiMode", [](Object*) -> jint { return 0x11; });
    cfg->HookInstanceGetterFunction(env, "touchscreen", [](Object*) -> jint { return 3; });
    cfg->HookInstanceGetterFunction(env, "keyboard", [](Object*) -> jint { return 2; }); // KEYBOARD_QWERTY
    cfg->HookInstanceGetterFunction(env, "keyboardHidden", [](Object*) -> jint { return 1; });
    cfg->HookInstanceGetterFunction(env, "hardKeyboardHidden", [](Object*) -> jint { return 1; });
    cfg->HookInstanceGetterFunction(env, "navigation", [](Object*) -> jint { return 1; });
    cfg->HookInstanceGetterFunction(env, "fontScale", [](Object*) -> jfloat { return 1.0f; });
    cfg->HookInstanceGetterFunction(env, "screenWidthDp", [dpi](Object*) -> jint { return g_window.widthPx * 160 / dpi(); });
    cfg->HookInstanceGetterFunction(env, "screenHeightDp", [dpi](Object*) -> jint { return g_window.heightPx * 160 / dpi(); });
    cfg->HookInstanceGetterFunction(env, "smallestScreenWidthDp", [dpi](Object*) -> jint { return std::min(g_window.widthPx.load(), g_window.heightPx.load()) * 160 / dpi(); });
    cfg->HookInstanceFunction(env, "getLocales", [](ENV* env, Object*) { return mk(env, "android/os/LocaleList"); });
    auto dm = env->GetClass("android/util/DisplayMetrics");
    dm->HookInstanceGetterFunction(env, "density", [dpi](Object*) -> jfloat { return dpi() / 160.0f; });
    dm->HookInstanceGetterFunction(env, "scaledDensity", [dpi](Object*) -> jfloat { return dpi() / 160.0f; });
    dm->HookInstanceGetterFunction(env, "densityDpi", [dpi](Object*) -> jint { return dpi(); });
    dm->HookInstanceGetterFunction(env, "xdpi", [dpi](Object*) -> jfloat { return (jfloat)dpi(); });
    dm->HookInstanceGetterFunction(env, "ydpi", [dpi](Object*) -> jfloat { return (jfloat)dpi(); });
    dm->HookInstanceGetterFunction(env, "widthPixels", [](Object*) -> jint { return g_window.widthPx; });
    dm->HookInstanceGetterFunction(env, "heightPixels", [](Object*) -> jint { return g_window.heightPx; });

    // Locale
    static const std::string locale = [] { const char* l = getenv("CR_LANG"); return std::string(l && strchr(l, '_') ? l : "en_US"); }(); // as Locale.toString()
    static const std::string lang = locale.substr(0, locale.find('_')), country = locale.substr(lang.size() + 1);
    auto loc = env->GetClass("java/util/Locale");
    loc->Hook(env, "getDefault", [](ENV* env, Class*) { return mk(env, "java/util/Locale"); });
    loc->HookInstanceFunction(env, "getLanguage", [](ENV*, Object*) { return jstr(lang); });
    loc->HookInstanceFunction(env, "getCountry", [](ENV*, Object*) { return jstr(country); });
    loc->HookInstanceFunction(env, "toLanguageTag", [](ENV*, Object*) { return jstr("en-US"); }); // .NET's culture: the game saves numbers as text in it, so it must never change
    loc->HookInstanceFunction(env, "toString", [](ENV*, Object*) { return jstr(locale); });
    loc->HookInstanceFunction(env, "getDisplayLanguage", [](ENV*, Object*) { return jstr("English"); });
    loc->HookInstanceFunction(env, "getISO3Language", [](ENV*, Object*) { return jstr("eng"); });
    loc->HookInstanceFunction(env, "getISO3Country", [](ENV*, Object*) { return jstr("USA"); });
    auto ll = env->GetClass("android/os/LocaleList");
    ll->Hook(env, "getDefault", [](ENV* env, Class*) { return mk(env, "android/os/LocaleList"); });
    ll->HookInstanceFunction(env, "get", [](ENV* env, Object*, jint) { return mk(env, "java/util/Locale"); });
    ll->HookInstanceFunction(env, "size", [](ENV*, Object*) -> jint { return 1; });

    // Settings
    auto sec = env->GetClass("android/provider/Settings$Secure");
    sec->HookGetterFunction(env, "ANDROID_ID", [](ENV*) { return jstr("android_id"); });
    sec->Hook(env, "getString", [](ENV*, Class*, std::shared_ptr<Object>, std::shared_ptr<String> k) -> std::shared_ptr<String> {
        if (sstr(k) == "android_id") return jstr("c0ffee0123456789");
        return nullptr;
    });
    auto glob = env->GetClass("android/provider/Settings$Global");
    glob->HookGetterFunction(env, "DEVICE_NAME", [](ENV*) { return jstr("device_name"); });
    glob->Hook(env, "getString", [](ENV*, Class*, std::shared_ptr<Object>, std::shared_ptr<String> k) -> std::shared_ptr<String> {
        if (sstr(k) == "device_name") return jstr("Mac");
        return nullptr;
    });
}

// ---- TLS trust: Unity's TLS stack asks Java for the system CA roots
struct JCert : Object { std::vector<uint8_t> der; };

static std::vector<std::shared_ptr<JCert>> system_roots(ENV* env) {
    static std::vector<std::vector<uint8_t>> ders;
    static std::once_flag once;
    std::call_once(once, [] {
#ifdef __APPLE__
        CFArrayRef anchors = nullptr;
        if (SecTrustCopyAnchorCertificates(&anchors) == errSecSuccess && anchors) {
            for (CFIndex i = 0; i < CFArrayGetCount(anchors); i++) {
                CFDataRef d = SecCertificateCopyData((SecCertificateRef)CFArrayGetValueAtIndex(anchors, i));
                ders.emplace_back(CFDataGetBytePtr(d), CFDataGetBytePtr(d) + CFDataGetLength(d));
                CFRelease(d);
            }
            CFRelease(anchors);
        }
#endif
        LOGI("loaded %zu system root certificates", ders.size());
    });
    std::vector<std::shared_ptr<JCert>> out;
    for (auto& d : ders) {
        auto c = mk<JCert>(env, "java/security/cert/X509Certificate");
        c->der = d;
        out.push_back(c);
    }
    return out;
}

static void define_network(ENV* env) {
    env->GetClass<JCert>("java/security/cert/X509Certificate");
    auto tmf = env->GetClass("javax/net/ssl/TrustManagerFactory");
    tmf->Hook(env, "getDefaultAlgorithm", [](ENV*, Class*) { return jstr("PKIX"); });
    tmf->Hook(env, "getInstance", [](ENV* env, Class*, std::shared_ptr<String>) { return mk(env, "javax/net/ssl/TrustManagerFactory"); });
    tmf->HookInstanceFunction(env, "init", [](ENV*, Object*, std::shared_ptr<Object>) {});
    tmf->HookInstanceFunction(env, "getTrustManagers", [](ENV* env, Object*) {
        auto a = std::make_shared<Array<Object>>(1);
        (*a)[0] = mk(env, "javax/net/ssl/X509TrustManager");
        return a;
    });
    jextends(env, "javax/net/ssl/X509TrustManager", "javax/net/ssl/TrustManager");
    auto issuers = [](ENV* env, Object*) {
        auto roots = system_roots(env);
        auto a = std::make_shared<Array<Object>>((jsize)roots.size());
        for (size_t i = 0; i < roots.size(); i++) (*a)[(jint)i] = std::static_pointer_cast<Object>(roots[i]);
        return a;
    };
    env->GetClass("javax/net/ssl/X509TrustManager")->HookInstanceFunction(env, "getAcceptedIssuers", decltype(issuers)(issuers));
    env->GetClass("javax/net/ssl/TrustManager")->HookInstanceFunction(env, "getAcceptedIssuers", decltype(issuers)(issuers));
    jextends(env, "java/security/cert/X509Certificate", "java/security/cert/Certificate");
    env->GetClass("java/security/cert/Certificate")->HookInstanceFunction(env, "getEncoded", [](ENV*, Object* o) {
        auto c = as<JCert>(o);
        return c ? std::make_shared<Array<jbyte>>((jbyte*)c->der.data(), (jsize)c->der.size()) : std::make_shared<Array<jbyte>>(0);
    });

    // reachability: report a working Wi-Fi connection
    auto cm = env->GetClass("android/net/ConnectivityManager");
    cm->HookInstanceFunction(env, "getActiveNetworkInfo", [](ENV* env, Object*) { return mk(env, "android/net/NetworkInfo"); });
    cm->HookInstanceFunction(env, "getActiveNetwork", [](ENV* env, Object*) { return mk(env, "android/net/Network"); });
    cm->HookInstanceFunction(env, "getNetworkCapabilities", [](ENV* env, Object*, std::shared_ptr<Object>) { return mk(env, "android/net/NetworkCapabilities"); });
    cm->HookInstanceFunction(env, "isActiveNetworkMetered", [](ENV*, Object*) -> jboolean { return false; });
    auto ni = env->GetClass("android/net/NetworkInfo");
    ni->HookInstanceFunction(env, "isConnected", [](ENV*, Object*) -> jboolean { return true; });
    ni->HookInstanceFunction(env, "isConnectedOrConnecting", [](ENV*, Object*) -> jboolean { return true; });
    ni->HookInstanceFunction(env, "isAvailable", [](ENV*, Object*) -> jboolean { return true; });
    ni->HookInstanceFunction(env, "getType", [](ENV*, Object*) -> jint { return 1; }); // TYPE_WIFI
    ni->HookInstanceFunction(env, "getTypeName", [](ENV*, Object*) { return jstr("WIFI"); });
    auto nc = env->GetClass("android/net/NetworkCapabilities");
    nc->HookInstanceFunction(env, "hasTransport", [](ENV*, Object*, jint t) -> jboolean { return t == 1; });
    nc->HookInstanceFunction(env, "hasCapability", [](ENV*, Object*, jint) -> jboolean { return true; });
}

// ---- display: report the real refresh rate so Unity paces at it
static void define_display(ENV* env) {
    auto disp = env->GetClass("android/view/Display");
    disp->HookInstanceFunction(env, "getDisplayId", [](ENV*, Object*) -> jint { return 0; });
    disp->HookInstanceFunction(env, "getRotation", [](ENV*, Object*) -> jint { return 0; });
    disp->HookInstanceFunction(env, "getWidth", [](ENV*, Object*) -> jint { return g_window.widthPx; });
    disp->HookInstanceFunction(env, "getHeight", [](ENV*, Object*) -> jint { return g_window.heightPx; });
    disp->HookInstanceFunction(env, "getRefreshRate", [](ENV*, Object*) -> jfloat { return g_window.refreshHz; });
    disp->HookInstanceFunction(env, "isHdr", [](ENV*, Object*) -> jboolean { return false; });
    disp->HookInstanceFunction(env, "isWideColorGamut", [](ENV*, Object*) -> jboolean { return false; });
    disp->HookInstanceFunction(env, "getAppVsyncOffsetNanos", [](ENV*, Object*) -> jlong { return 0; });
    disp->HookInstanceFunction(env, "getPresentationDeadlineNanos", [](ENV*, Object*) -> jlong { return (jlong)(1e9 / g_window.refreshHz); });
    disp->HookInstanceFunction(env, "getMode", [](ENV* env, Object*) { return mk(env, "android/view/Display$Mode"); });
    disp->HookInstanceFunction(env, "getSupportedModes", [](ENV* env, Object*) {
        auto a = std::make_shared<Array<Object>>(1);
        (*a)[0] = mk(env, "android/view/Display$Mode");
        return a;
    });
    auto mode = env->GetClass("android/view/Display$Mode");
    mode->HookInstanceFunction(env, "getModeId", [](ENV*, Object*) -> jint { return 1; });
    mode->HookInstanceFunction(env, "getRefreshRate", [](ENV*, Object*) -> jfloat { return g_window.refreshHz; });
    mode->HookInstanceFunction(env, "getPhysicalWidth", [](ENV*, Object*) -> jint { return g_window.widthPx; });
    mode->HookInstanceFunction(env, "getPhysicalHeight", [](ENV*, Object*) -> jint { return g_window.heightPx; });
    env->GetClass("android/hardware/display/DisplayManager")->HookInstanceFunction(env, "getDisplay", [](ENV* env, Object*, jint) { return mk(env, "android/view/Display"); });
    auto wm = env->GetClass("android/view/WindowManager");
    wm->HookInstanceFunction(env, "getDefaultDisplay", [](ENV* env, Object*) { return mk(env, "android/view/Display"); });
    auto metrics = [](ENV* env, Object*) { return mk(env, "android/view/WindowMetrics"); };
    wm->HookInstanceFunction(env, "getMaximumWindowMetrics", decltype(metrics)(metrics));
    wm->HookInstanceFunction(env, "getCurrentWindowMetrics", decltype(metrics)(metrics));
    env->GetClass("android/view/WindowMetrics")->HookInstanceFunction(env, "getBounds", [](ENV* env, Object*) { return mk(env, "android/graphics/Rect"); });
    auto rect = env->GetClass("android/graphics/Rect");
    rect->HookInstanceFunction(env, "width", [](ENV*, Object*) -> jint { return g_window.widthPx; });
    rect->HookInstanceFunction(env, "height", [](ENV*, Object*) -> jint { return g_window.heightPx; });
    rect->HookInstanceGetterFunction(env, "right", [](Object*) -> jint { return g_window.widthPx; });
    rect->HookInstanceGetterFunction(env, "bottom", [](Object*) -> jint { return g_window.heightPx; });
    rect->HookInstanceGetterFunction(env, "left", [](Object*) -> jint { return 0; });
    rect->HookInstanceGetterFunction(env, "top", [](Object*) -> jint { return 0; });
}

// ---- sharing: the NativeShare plugin's Android share sheet -> macOS share menu
static void define_share(ENV* env) {
    // Share(context, mediaPath, subject, text, fileProviderAuthority, isImage)
    env->GetClass("com/yasirkula/unity/NativeShare")->Hook(env, "Share", [](ENV*, Class*, std::shared_ptr<Object>, std::shared_ptr<String> path,
            std::shared_ptr<String> subject, std::shared_ptr<String> text, std::shared_ptr<String>, jboolean) {
        LOGI("share: file '%s', subject '%s', text '%s'", sstr(path).c_str(), sstr(subject).c_str(), sstr(text).c_str());
        window_share(sstr(path), sstr(subject), sstr(text));
    });
}

void define_android(ENV* env) {
    define_share(env);
    define_services(env);
    define_network(env);
    define_display(env);
    define_lang(env);
    define_android_core(env);
    define_system(env);
}
