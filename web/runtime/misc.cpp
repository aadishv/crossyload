// Small pieces the game imports that static bionic lacks.
#include "crw.h"
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
extern "C" {
int __android_log_write(int prio, const char* tag, const char* msg) { crw_log("%c/%s: %s", "??VDIWEFS"[prio & 7], tag ? tag : "", msg); return 1; }
int __android_log_vprint(int prio, const char* tag, const char* fmt, va_list ap) { char b[1900]; vsnprintf(b, sizeof b, fmt, ap); return __android_log_write(prio, tag, b); }
int __android_log_print(int prio, const char* tag, const char* fmt, ...) { va_list ap; va_start(ap, fmt); int r = __android_log_vprint(prio, tag, fmt, ap); va_end(ap); return r; }
long ptrace(int, ...) { errno = EPERM; return -1; }
}
// --- keep scudo out: pages.c is the allocator
#include <stdlib.h>
#include <malloc.h>
void __libc_init_scudo() {}
extern "C" {
void* scudo_malloc(size_t n) { return malloc(n); }
void scudo_free(void* p) { free(p); }
void* scudo_calloc(size_t a, size_t b) { return calloc(a, b); }
void* scudo_realloc(void* p, size_t n) { return realloc(p, n); }
void* scudo_memalign(size_t a, size_t n) { return memalign(a, n); }
void* scudo_aligned_alloc(size_t a, size_t n) { return memalign(a, n); }
int scudo_posix_memalign(void** o, size_t a, size_t n) { return posix_memalign(o, a, n); }
void* scudo_valloc(size_t n) { return memalign(4096, n); }
void* scudo_pvalloc(size_t n) { return memalign(4096, n); }
size_t scudo_malloc_usable_size(const void* p) { return malloc_usable_size(p); }
struct mallinfo scudo_mallinfo() { return mallinfo(); }
struct mallinfo2 scudo_mallinfo2() { struct mallinfo2 m = {}; return m; }
int scudo_mallopt(int, int) { return 1; }
int scudo_malloc_info(int, FILE*) { return -1; }
int scudo_malloc_iterate(uintptr_t, size_t, void (*)(uintptr_t, size_t, void*), void*) { return 0; }
void scudo_malloc_disable() {}
void scudo_malloc_enable() {}
void scudo_malloc_disable_memory_tagging() {}
void scudo_malloc_set_track_allocation_stacks(int) {}
void scudo_malloc_set_zero_contents(int) {}
void scudo_malloc_set_pattern_fill_contents(int) {}
void scudo_malloc_set_add_large_allocation_slack(int) {}
const char* __scudo_get_stack_depot_addr() { return 0; }
size_t __scudo_get_stack_depot_size() { return 0; }
const char* __scudo_get_ring_buffer_addr() { return 0; }
size_t __scudo_get_ring_buffer_size() { return 0; }
const char* __scudo_get_region_info_addr() { return 0; }
size_t __scudo_get_region_info_size() { return 0; }
void __scudo_get_error_info(void*, uintptr_t, const char*, size_t, const char*, const char*, size_t, uintptr_t, const char*, const char*, size_t) {}
}
