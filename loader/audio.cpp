// libaaudio.so implemented on SDL3 audio streams (FMOD inside libunity uses AAudio).
#include "common.h"

#include <mcpelauncher/linker.h>
#include <SDL3/SDL.h>
#include <atomic>
#include <mutex>
#include <vector>
#include <cmath>
#include <algorithm>

enum { AAUDIO_OK = 0, AAUDIO_ERROR_UNAVAILABLE = -889, AAUDIO_ERROR_INVALID_STATE = -895, AAUDIO_ERROR_UNIMPLEMENTED = -890 };
enum { AAUDIO_DIRECTION_OUTPUT = 0, AAUDIO_DIRECTION_INPUT = 1 };
enum { AAUDIO_FORMAT_UNSPECIFIED = 0, AAUDIO_FORMAT_PCM_I16 = 1, AAUDIO_FORMAT_PCM_FLOAT = 2 };
enum {
    AAUDIO_STREAM_STATE_OPEN = 2, AAUDIO_STREAM_STATE_STARTING = 3, AAUDIO_STREAM_STATE_STARTED = 4,
    AAUDIO_STREAM_STATE_PAUSED = 6, AAUDIO_STREAM_STATE_FLUSHED = 8, AAUDIO_STREAM_STATE_STOPPED = 10,
    AAUDIO_STREAM_STATE_CLOSED = 12,
};
enum { AAUDIO_CALLBACK_RESULT_CONTINUE = 0, AAUDIO_CALLBACK_RESULT_STOP = 1 };

struct AAudioStream;
typedef int32_t (*AAudioDataCallback)(AAudioStream*, void* user, void* data, int32_t frames);
typedef void (*AAudioErrorCallback)(AAudioStream*, void* user, int32_t error);

struct AAudioStreamBuilder {
    int32_t direction = AAUDIO_DIRECTION_OUTPUT;
    int32_t sampleRate = 0, channels = 0, format = AAUDIO_FORMAT_UNSPECIFIED;
    int32_t framesPerCallback = 0, bufferCapacity = 0, perfMode = 10, sharing = 1, sessionId = -1;
    AAudioDataCallback dataCb = nullptr;
    void* dataUser = nullptr;
    AAudioErrorCallback errCb = nullptr;
    void* errUser = nullptr;
};

struct AAudioStream {
    AAudioStreamBuilder cfg;
    SDL_AudioStream* sdl = nullptr;
    std::atomic<int32_t> state{AAUDIO_STREAM_STATE_OPEN};
    std::atomic<int64_t> framesWritten{0};
    int32_t burst = 256;
    int32_t bytesPerFrame() const { return cfg.channels * (cfg.format == AAUDIO_FORMAT_PCM_FLOAT ? 4 : 2); }
    std::vector<uint8_t> scratch;
};

static void SDLCALL feed(void* user, SDL_AudioStream* stream, int additional, int) {
    auto s = (AAudioStream*)user;
    if (!s->cfg.dataCb || s->state != AAUDIO_STREAM_STATE_STARTED) return;
    int bpf = s->bytesPerFrame();
    int frames = (additional + bpf - 1) / bpf;
    while (frames > 0) {
        int n = s->cfg.framesPerCallback > 0 ? s->cfg.framesPerCallback : std::min(frames, s->burst);
        s->scratch.resize((size_t)n * bpf);
        int32_t r = s->cfg.dataCb(s, s->cfg.dataUser, s->scratch.data(), n);
        static const bool dbg = getenv("CR_AUDIO_DEBUG") != nullptr;
        if (dbg && s->cfg.format == AAUDIO_FORMAT_PCM_FLOAT) {
            static int64_t acc = 0;
            static double peak = 0;
            const float* f = (const float*)s->scratch.data();
            for (int i = 0; i < n * s->cfg.channels; i++) peak = std::max(peak, (double)std::abs(f[i]));
            acc += n;
            if (acc >= s->cfg.sampleRate) { LOGI("audio: 1s rendered, peak %.3f", peak); acc = 0; peak = 0; }
        }
        SDL_PutAudioStreamData(stream, s->scratch.data(), n * bpf);
        s->framesWritten += n;
        frames -= n;
        if (r == AAUDIO_CALLBACK_RESULT_STOP) { s->state = AAUDIO_STREAM_STATE_STOPPED; break; }
    }
}

static int32_t AAudio_createStreamBuilder(AAudioStreamBuilder** b) { *b = new AAudioStreamBuilder(); return AAUDIO_OK; }
static int32_t AAudioStreamBuilder_delete(AAudioStreamBuilder* b) { delete b; return AAUDIO_OK; }
static void AAudioStreamBuilder_setDeviceId(AAudioStreamBuilder*, int32_t) {}
static void AAudioStreamBuilder_setDirection(AAudioStreamBuilder* b, int32_t v) { b->direction = v; }
static void AAudioStreamBuilder_setSharingMode(AAudioStreamBuilder* b, int32_t v) { b->sharing = v; }
static void AAudioStreamBuilder_setSampleRate(AAudioStreamBuilder* b, int32_t v) { b->sampleRate = v; }
static void AAudioStreamBuilder_setChannelCount(AAudioStreamBuilder* b, int32_t v) { b->channels = v; }
static void AAudioStreamBuilder_setFormat(AAudioStreamBuilder* b, int32_t v) { b->format = v; }
static void AAudioStreamBuilder_setBufferCapacityInFrames(AAudioStreamBuilder* b, int32_t v) { b->bufferCapacity = v; }
static void AAudioStreamBuilder_setPerformanceMode(AAudioStreamBuilder* b, int32_t v) { b->perfMode = v; }
static void AAudioStreamBuilder_setFramesPerDataCallback(AAudioStreamBuilder* b, int32_t v) { b->framesPerCallback = v; }
static void AAudioStreamBuilder_setSessionId(AAudioStreamBuilder* b, int32_t v) { b->sessionId = v; }
static void AAudioStreamBuilder_setUsage(AAudioStreamBuilder*, int32_t) {}
static void AAudioStreamBuilder_setContentType(AAudioStreamBuilder*, int32_t) {}
static void AAudioStreamBuilder_setDataCallback(AAudioStreamBuilder* b, AAudioDataCallback cb, void* u) { b->dataCb = cb; b->dataUser = u; }
static void AAudioStreamBuilder_setErrorCallback(AAudioStreamBuilder* b, AAudioErrorCallback cb, void* u) { b->errCb = cb; b->errUser = u; }

static int32_t AAudioStreamBuilder_openStream(AAudioStreamBuilder* b, AAudioStream** out) {
    if (b->direction != AAUDIO_DIRECTION_OUTPUT) return AAUDIO_ERROR_UNAVAILABLE;
    auto s = new AAudioStream();
    s->cfg = *b;
    if (!s->cfg.sampleRate) s->cfg.sampleRate = 48000;
    if (!s->cfg.channels) s->cfg.channels = 2;
    if (s->cfg.format == AAUDIO_FORMAT_UNSPECIFIED) s->cfg.format = AAUDIO_FORMAT_PCM_FLOAT;
    SDL_AudioSpec spec{s->cfg.format == AAUDIO_FORMAT_PCM_FLOAT ? SDL_AUDIO_F32 : SDL_AUDIO_S16, s->cfg.channels, s->cfg.sampleRate};
    s->sdl = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, feed, s);
    if (!s->sdl) {
        LOGE("AAudio: SDL_OpenAudioDeviceStream failed: %s", SDL_GetError());
        delete s;
        return AAUDIO_ERROR_UNAVAILABLE;
    }
    LOGI("AAudio stream: %d Hz, %d ch, format %d, callback %p, frames/cb %d", s->cfg.sampleRate, s->cfg.channels, s->cfg.format, (void*)s->cfg.dataCb, s->cfg.framesPerCallback);
    *out = s;
    return AAUDIO_OK;
}

static int32_t AAudioStream_requestStart(AAudioStream* s) {
    s->state = AAUDIO_STREAM_STATE_STARTED;
    SDL_ResumeAudioStreamDevice(s->sdl);
    return AAUDIO_OK;
}
static int32_t AAudioStream_requestPause(AAudioStream* s) {
    SDL_PauseAudioStreamDevice(s->sdl);
    s->state = AAUDIO_STREAM_STATE_PAUSED;
    return AAUDIO_OK;
}
static int32_t AAudioStream_requestStop(AAudioStream* s) {
    SDL_PauseAudioStreamDevice(s->sdl);
    s->state = AAUDIO_STREAM_STATE_STOPPED;
    return AAUDIO_OK;
}
static int32_t AAudioStream_requestFlush(AAudioStream* s) {
    SDL_ClearAudioStream(s->sdl);
    s->state = AAUDIO_STREAM_STATE_FLUSHED;
    return AAUDIO_OK;
}
static int32_t AAudioStream_close(AAudioStream* s) {
    s->state = AAUDIO_STREAM_STATE_CLOSED;
    SDL_DestroyAudioStream(s->sdl);
    delete s;
    return AAUDIO_OK;
}
static int32_t AAudioStream_getState(AAudioStream* s) { return s->state; }
static int32_t AAudioStream_waitForStateChange(AAudioStream* s, int32_t, int32_t* next, int64_t) {
    if (next) *next = s->state;
    return AAUDIO_OK;
}
static int32_t AAudioStream_write(AAudioStream* s, const void* buf, int32_t frames, int64_t) {
    SDL_PutAudioStreamData(s->sdl, buf, frames * s->bytesPerFrame());
    s->framesWritten += frames;
    return frames;
}
static int32_t AAudioStream_getSampleRate(AAudioStream* s) { return s->cfg.sampleRate; }
static int32_t AAudioStream_getChannelCount(AAudioStream* s) { return s->cfg.channels; }
static int32_t AAudioStream_getSamplesPerFrame(AAudioStream* s) { return s->cfg.channels; }
static int32_t AAudioStream_getFormat(AAudioStream* s) { return s->cfg.format; }
static int32_t AAudioStream_getFramesPerBurst(AAudioStream* s) { return s->burst; }
static int32_t AAudioStream_getBufferSizeInFrames(AAudioStream* s) { return s->burst * 2; }
static int32_t AAudioStream_setBufferSizeInFrames(AAudioStream* s, int32_t) { return s->burst * 2; }
static int32_t AAudioStream_getBufferCapacityInFrames(AAudioStream* s) { return s->burst * 8; }
static int32_t AAudioStream_getFramesPerDataCallback(AAudioStream* s) { return s->cfg.framesPerCallback; }
static int32_t AAudioStream_getDeviceId(AAudioStream*) { return 1; }
static int32_t AAudioStream_getSessionId(AAudioStream*) { return -1; }
static int32_t AAudioStream_getXRunCount(AAudioStream*) { return 0; }
static bool AAudioStream_isMMapUsed(AAudioStream*) { return false; }
static int32_t AAudioStream_getPerformanceMode(AAudioStream* s) { return s->cfg.perfMode; }
static int32_t AAudioStream_getSharingMode(AAudioStream*) { return 1; }
static int32_t AAudioStream_getDirection(AAudioStream*) { return AAUDIO_DIRECTION_OUTPUT; }
static int64_t AAudioStream_getFramesWritten(AAudioStream* s) { return s->framesWritten; }
static int64_t AAudioStream_getFramesRead(AAudioStream* s) { return s->framesWritten; }
static int32_t AAudioStream_getTimestamp(AAudioStream* s, int32_t, int64_t* pos, int64_t* ns) {
    if (pos) *pos = s->framesWritten;
    if (ns) *ns = (int64_t)SDL_GetTicksNS();
    return AAUDIO_OK;
}
static const char* AAudio_convertResultToText(int32_t) { return "AAUDIO_RESULT"; }
static const char* AAudio_convertStreamStateToText(int32_t) { return "AAUDIO_STATE"; }

#define SYM(name) {#name, (void*)name}

void audio_register() {
    linker::load_library("libaaudio.so", SymbolMap{
        SYM(AAudio_createStreamBuilder), SYM(AAudioStreamBuilder_delete), SYM(AAudioStreamBuilder_setDeviceId),
        SYM(AAudioStreamBuilder_setDirection), SYM(AAudioStreamBuilder_setSharingMode), SYM(AAudioStreamBuilder_setSampleRate),
        SYM(AAudioStreamBuilder_setChannelCount), SYM(AAudioStreamBuilder_setFormat), SYM(AAudioStreamBuilder_setBufferCapacityInFrames),
        SYM(AAudioStreamBuilder_setPerformanceMode), SYM(AAudioStreamBuilder_setFramesPerDataCallback), SYM(AAudioStreamBuilder_setSessionId),
        SYM(AAudioStreamBuilder_setUsage), SYM(AAudioStreamBuilder_setContentType), SYM(AAudioStreamBuilder_setDataCallback),
        SYM(AAudioStreamBuilder_setErrorCallback), SYM(AAudioStreamBuilder_openStream),
        SYM(AAudioStream_requestStart), SYM(AAudioStream_requestPause), SYM(AAudioStream_requestStop), SYM(AAudioStream_requestFlush),
        SYM(AAudioStream_close), SYM(AAudioStream_getState), SYM(AAudioStream_waitForStateChange), SYM(AAudioStream_write),
        SYM(AAudioStream_getSampleRate), SYM(AAudioStream_getChannelCount), SYM(AAudioStream_getSamplesPerFrame), SYM(AAudioStream_getFormat),
        SYM(AAudioStream_getFramesPerBurst), SYM(AAudioStream_getBufferSizeInFrames), SYM(AAudioStream_setBufferSizeInFrames),
        SYM(AAudioStream_getBufferCapacityInFrames), SYM(AAudioStream_getFramesPerDataCallback), SYM(AAudioStream_getDeviceId),
        SYM(AAudioStream_getSessionId), SYM(AAudioStream_getXRunCount), SYM(AAudioStream_isMMapUsed), SYM(AAudioStream_getPerformanceMode),
        SYM(AAudioStream_getSharingMode), SYM(AAudioStream_getDirection), SYM(AAudioStream_getFramesWritten), SYM(AAudioStream_getFramesRead),
        SYM(AAudioStream_getTimestamp), SYM(AAudio_convertResultToText), SYM(AAudio_convertStreamStateToText),
    });
}
