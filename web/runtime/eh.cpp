// C++ exceptions without a stack unwinder. The translator turns raise/resume into a wasm exception that
// carries the _Unwind_Exception; every translated function with landing pads catches it and asks here,
// using its own compiler-generated LSDA, whether this call site has a cleanup or a matching handler.
#include "crw.h"
#include <typeinfo>
namespace {
struct Rd {
    const uint8_t* p;
    uint64_t uleb() { uint64_t r = 0; int s = 0; uint8_t b; do { b = *p++; r |= (uint64_t)(b & 127) << s; s += 7; } while (b & 128); return r; }
    int64_t sleb() { uint64_t r = 0; int s = 0; uint8_t b; do { b = *p++; r |= (uint64_t)(b & 127) << s; s += 7; } while (b & 128); if (s < 64 && (b & 64)) r |= ~0ull << s; return r; }
    template <class T> T raw() { T v; __builtin_memcpy(&v, p, sizeof v); p += sizeof v; return v; }
    uintptr_t enc(uint8_t e) {
        if (e == 0xff) return 0;
        auto at = (uintptr_t)p; uintptr_t v;
        switch (e & 15) { case 0: case 4: case 12: v = raw<uint64_t>(); break; case 1: v = uleb(); break; case 9: v = sleb(); break; case 2: v = raw<uint16_t>(); break; case 10: v = (int64_t)raw<int16_t>(); break; case 3: v = raw<uint32_t>(); break; default: v = (int64_t)raw<int32_t>(); }
        if (!v) return 0;
        if ((e & 0x70) == 0x10) v += at;
        return e & 0x80 ? *(uintptr_t*)v : v;
    }
};
struct Header { void* reserve; size_t refs; void* type; void* dtor; void* unexpected; void* terminate; void* next; int handlerCount, handlerSwitchValue; const uint8_t* actionRecord; const uint8_t* lsda; void* catchTemp; void* adjustedPtr; };
static_assert(sizeof(Header) == 96, "__cxa_exception layout");
bool can_catch(void* handler, void* thrown, void*& ptr) { // __shim_type_info::can_catch, 5th virtual
    auto f = (bool (*)(void*, void*, void**))(*(void***)handler)[4]; return f(handler, thrown, &ptr);
}
}
// returns landing pad | selector << 32, or 0 to keep unwinding
extern "C" int64_t crw_eh_find(char* exc, const uint8_t* lsda, uintptr_t start, uintptr_t off) {
    Rd r{lsda};
    uint8_t le = r.raw<uint8_t>(); uintptr_t lp = le == 0xff ? start : r.enc(le);
    uint8_t te = r.raw<uint8_t>(); const uint8_t* types = nullptr; if (te != 0xff) { uint64_t o = r.uleb(); types = r.p + o; }
    uint8_t ce = r.raw<uint8_t>(); uint64_t cl = r.uleb(); const uint8_t* actions = r.p + cl;
    while (r.p < actions) {
        uintptr_t s = r.enc(ce), n = r.enc(ce), pad = r.enc(ce); uint64_t act = r.uleb();
        if (off < s || off >= s + n) continue;
        if (!pad) return 0;
        pad += lp;
        if (!act) return pad;
        auto h = (Header*)(exc - sizeof(Header)); bool cleanup = false; unsigned sz = (te & 7) == 0 ? 8 : (te & 7) == 2 ? 2 : (te & 7) == 3 ? 4 : 8;
        for (Rd a{actions + act - 1};;) {
            const uint8_t* rec = a.p; int64_t ix = a.sleb(); const uint8_t* np = a.p; int64_t next = a.sleb();
            void* adj = exc + 32; bool hit = false;
            if (ix > 0) { Rd t{types - ix * sz}; void* ty = (void*)t.enc(te); hit = !ty || can_catch(ty, h->type, adj); }
            else if (ix == 0) cleanup = true;
            else { hit = true; Rd l{types - ix - 1}; while (uint64_t k = l.uleb()) { Rd t{types - k * sz}; void* ty = (void*)t.enc(te), *x = exc + 32; if (!ty || can_catch(ty, h->type, x)) hit = false; } }
            if (hit) { h->handlerSwitchValue = ix; h->actionRecord = rec; h->lsda = lsda; h->catchTemp = (void*)pad; h->adjustedPtr = adj; return (int64_t)((uint64_t)(uint32_t)pad | (uint64_t)ix << 32); }
            if (!next) break;
            a.p = np + next;
        }
        return cleanup ? pad : 0;
    }
    return 0; // no entry: the original would call std::terminate
}
