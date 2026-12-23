// dlopen/dlsym/dl_iterate_phdr over modules that the translator already linked at fixed addresses.
#include "crw.h"
#include <mcpelauncher/linker.h>
#include <dlfcn.h>
#include <elf.h>
#include <link.h>
#include <string.h>
#include <map>
#include <mutex>
#include <vector>

struct CrwModule { char name[48]; uint64_t base, size, dynamic, inited; };
// both tables are filled in at link time; volatile-ish initialisers keep them out of .bss
extern "C" { CrwModule crw_modules[8] = {{"?", 0, 0, 0, 0}}; void* crw_hook_orig[64][2] = {{(void*)1, nullptr}}; }

namespace {
struct Host { std::string name; std::unordered_map<std::string, void*> syms; };
struct Mod { CrwModule* m = nullptr; Host* h = nullptr; std::map<std::string, void*> hooks; Elf64_Sym* sym = nullptr; const char* str = nullptr; uint32_t* gnuhash = nullptr; };
std::recursive_mutex g_m;
std::map<std::string, Mod*>& mods() { static auto* m = new std::map<std::string, Mod*>; return *m; }
thread_local std::string t_err;

uint32_t gnu_hash(const char* s) { uint32_t h = 5381; for (; *s; s++) h = h * 33 + (uint8_t)*s; return h; }
Elf64_Sym* lookup(Mod* m, const char* name) {
    uint32_t* t = m->gnuhash; if (!t) return nullptr;
    uint32_t nb = t[0], off = t[1], bloom = t[2]; uint32_t* buckets = t + 4 + bloom * 2; uint32_t* chain = buckets + nb;
    uint32_t h = gnu_hash(name), i = buckets[h % nb];
    if (i < off) return nullptr;
    for (;; i++) { uint32_t c = chain[i - off]; if ((c | 1) == (h | 1) && !strcmp(m->str + m->sym[i].st_name, name) && m->sym[i].st_shndx) return &m->sym[i]; if (c & 1) return nullptr; }
}
std::string leaf(const char* p) { const char* s = strrchr(p, '/'); return s ? s + 1 : p; }
Mod* find(const std::string& n) {
    auto it = mods().find(n);
    if (it != mods().end()) return it->second;
    for (auto& c : crw_modules) if (c.base && n == c.name) {
        Mod* m = new Mod; m->m = &c;
        for (auto d = (Elf64_Dyn*)c.dynamic; d->d_tag; d++) switch (d->d_tag) {
            case DT_SYMTAB: m->sym = (Elf64_Sym*)(c.base + d->d_un.d_ptr); break;
            case DT_STRTAB: m->str = (char*)(c.base + d->d_un.d_ptr); break;
            case DT_GNU_HASH: m->gnuhash = (uint32_t*)(c.base + d->d_un.d_ptr); break;
        }
        return mods()[n] = m;
    }
    return nullptr;
}
void init_module(Mod* m) {
    if (!m->m || m->m->inited) return;
    m->m->inited = 1;
    void (*ini)() = nullptr; void (**arr)() = nullptr; size_t n = 0;
    for (auto d = (Elf64_Dyn*)m->m->dynamic; d->d_tag; d++) {
        if (d->d_tag == DT_NEEDED) { if (Mod* x = find(m->str + d->d_un.d_val)) init_module(x); }
        if (d->d_tag == DT_INIT) ini = (void (*)())(m->m->base + d->d_un.d_ptr);
        if (d->d_tag == DT_INIT_ARRAY) arr = (void (**)())(m->m->base + d->d_un.d_ptr);
        if (d->d_tag == DT_INIT_ARRAYSZ) n = d->d_un.d_val / 8;
    }
    crw_log("[linker] init %s: %zu constructors", m->m->name, n);
    if (ini) ini();
    for (size_t i = 0; i < n; i++) if (arr[i] && arr[i] != (void (*)())-1) arr[i]();
}
}
namespace linker {
void* dlopen_ext(const char* path, int, const android_dlextinfo* ext) {
    std::lock_guard<std::recursive_mutex> g(g_m);
    std::string n = leaf(path ? path : "libunity.so");
    Mod* m = find(n);
    if (!m) { t_err = "library \"" + n + "\" not found"; return nullptr; }
    init_module(m);
    if (ext && ext->mcpelauncher_hooks) for (auto h = ext->mcpelauncher_hooks; h->name; h++) { void* o = nullptr; if (Elf64_Sym* s = lookup(m, h->name)) o = (void*)(m->m->base + s->st_value); m->hooks[h->name] = h->value; h->value = o; }
    return m;
}
void* dlopen(const char* p, int f) { return dlopen_ext(p, f, nullptr); }
void* dlsym(void* h, const char* name) {
    std::lock_guard<std::recursive_mutex> g(g_m);
    if (!h || h == (void*)-1l) { for (auto& m : mods()) if (void* p = dlsym(m.second, name)) return p; t_err = std::string("undefined symbol: ") + name; return nullptr; }
    Mod* m = (Mod*)h;
    auto it = m->hooks.find(name);
    if (it != m->hooks.end()) return it->second;
    if (m->h) { auto s = m->h->syms.find(name); if (s != m->h->syms.end()) return s->second; }
    else if (Elf64_Sym* s = lookup(m, name)) return (void*)(m->m->base + s->st_value);
    t_err = std::string("undefined symbol: ") + name;
    return nullptr;
}
const char* dlerror() { return t_err.c_str(); }
void load_library(const char* name, const std::unordered_map<std::string, void*>& syms) {
    std::lock_guard<std::recursive_mutex> g(g_m);
    Mod* m = mods()[name]; if (!m) m = mods()[name] = new Mod;
    if (!m->h) m->h = new Host{name, {}};
    for (auto& s : syms) m->h->syms[s.first] = s.second;
}
}
extern "C" {
void* dlopen(const char* p, int f) { void* h = linker::dlopen(p, f); if (!h) crw_log("[linker] dlopen(%s) failed", p); return h; }
void* android_dlopen_ext(const char* p, int f, const void*) { return dlopen(p, f); }
int dlclose(void*) { return 0; }
char* dlerror(void) { static thread_local std::string s; if (t_err.empty()) return nullptr; s = t_err; t_err.clear(); return (char*)s.c_str(); }
void* dlsym(void* h, const char* n) { return linker::dlsym(h, n); }
void* dlvsym(void* h, const char* n, const char*) { return linker::dlsym(h, n); }
int dladdr(const void* a, Dl_info* i) {
    for (auto& c : crw_modules) if (c.base && (uint64_t)a >= c.base && (uint64_t)a < c.base + c.size) { i->dli_fname = c.name; i->dli_fbase = (void*)c.base; i->dli_sname = nullptr; i->dli_saddr = nullptr; return 1; }
    return 0;
}
extern const Elf64_Ehdr __ehdr_start __attribute__((weak, visibility("hidden")));
int dl_iterate_phdr(int (*cb)(struct dl_phdr_info*, size_t, void*), void* data) {
    auto one = [&](uint64_t base, const char* name, uint64_t bias) {
        auto e = (Elf64_Ehdr*)base; dl_phdr_info i; memset(&i, 0, sizeof i);
        i.dlpi_addr = bias; i.dlpi_name = name; i.dlpi_phdr = (Elf64_Phdr*)(base + e->e_phoff); i.dlpi_phnum = e->e_phnum; i.dlpi_adds = 8;
        return cb(&i, sizeof i, data);
    };
    if (int r = one((uint64_t)&__ehdr_start, "runtime", 0)) return r;
    for (auto& c : crw_modules) if (c.base) if (int r = one(c.base, c.name, c.base)) return r;
    return 0;
}
}
