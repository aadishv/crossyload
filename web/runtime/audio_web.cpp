#include "crw.h"
#include <SDL3/SDL.h>
#include <pthread.h>
#include <atomic>
#include <thread>
// interleaved stereo float ring: [0] write, [1] read, [2] sample rate, [3] running, then samples
static constexpr uint32_t N = 16384; // frames
static struct { volatile uint32_t w, r, rate, run; float s[N * 2]; } g_ring;
uint32_t* audio_ring_info() { return (uint32_t*)&g_ring; }
struct SDL_AudioStream { SDL_AudioSpec spec; SDL_AudioStreamCallback cb; void* user; std::atomic<uint32_t> on{0}; std::atomic<bool> dead{false}; };
static void loop(SDL_AudioStream* s) {
    pthread_setname_np(pthread_self(), "AudioFeed");
    int bpf = s->spec.channels * (s->spec.format == SDL_AUDIO_F32 ? 4 : 2);
    while (!s->dead) {
        if (!s->on) { crw_futex_wait((uint32_t*)&s->on, 0, 100000000); continue; }
        uint32_t fill = g_ring.w - __atomic_load_n(&g_ring.r, __ATOMIC_ACQUIRE), target = g_ring.rate / 20; // 50 ms
        if (fill < target) { s->cb(s->user, s, (int)(target - fill) * bpf, 0); continue; }
        timespec t{0, 4000000}; nanosleep(&t, nullptr);
    }
    delete s;
}
SDL_AudioStream* SDL_OpenAudioDeviceStream(int, const SDL_AudioSpec* sp, SDL_AudioStreamCallback cb, void* u) {
    auto s = new SDL_AudioStream{*sp, cb, u}; g_ring.rate = sp->freq;
    std::thread(loop, s).detach();
    return s;
}
void SDL_ResumeAudioStreamDevice(SDL_AudioStream* s) { s->on = 1; g_ring.run = 1; crw_futex_wake((uint32_t*)&s->on, 1); }
void SDL_PauseAudioStreamDevice(SDL_AudioStream* s) { s->on = 0; g_ring.run = 0; }
void SDL_ClearAudioStream(SDL_AudioStream*) {}
void SDL_DestroyAudioStream(SDL_AudioStream* s) { s->on = 1; s->dead = true; }
void SDL_PutAudioStreamData(SDL_AudioStream* s, const void* d, int bytes) {
    int ch = s->spec.channels; bool f = s->spec.format == SDL_AUDIO_F32; int n = bytes / (ch * (f ? 4 : 2)); uint32_t w = g_ring.w;
    if (n > (int)(N - (w - g_ring.r))) n = N - (w - g_ring.r);
    for (int i = 0; i < n; i++) for (int c = 0; c < 2; c++) { int k = i * ch + (ch > 1 ? c : 0); g_ring.s[((w + i) % N) * 2 + c] = f ? ((const float*)d)[k] : ((const int16_t*)d)[k] / 32768.f; }
    __atomic_store_n(&g_ring.w, w + n, __ATOMIC_RELEASE);
}
