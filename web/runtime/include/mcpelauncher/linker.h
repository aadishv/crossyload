#pragma once
#include <string>
#include <unordered_map>
struct mcpelauncher_hook_t { const char* name; void* value; };
#define ANDROID_DLEXT_MCPELAUNCHER_HOOKS 0x80000000ull
struct android_dlextinfo { uint64_t flags; mcpelauncher_hook_t* mcpelauncher_hooks; };
namespace linker {
    void* dlopen(const char* path, int flags);
    void* dlopen_ext(const char* path, int flags, const android_dlextinfo* ext);
    void* dlsym(void* h, const char* name);
    const char* dlerror();
    void load_library(const char* name, const std::unordered_map<std::string, void*>& syms);
}
