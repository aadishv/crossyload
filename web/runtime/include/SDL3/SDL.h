#pragma once
// The few SDL audio calls loader/audio.cpp needs, implemented over a ring shared with an AudioWorklet.
#include "SDL_timer.h"
#define SDLCALL
enum { SDL_AUDIO_F32 = 1, SDL_AUDIO_S16 = 2 };
#define SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK 0
struct SDL_AudioSpec { int format, channels, freq; };
struct SDL_AudioStream;
typedef void (*SDL_AudioStreamCallback)(void*, SDL_AudioStream*, int, int);
SDL_AudioStream* SDL_OpenAudioDeviceStream(int, const SDL_AudioSpec*, SDL_AudioStreamCallback, void*);
void SDL_ResumeAudioStreamDevice(SDL_AudioStream*);
void SDL_PauseAudioStreamDevice(SDL_AudioStream*);
void SDL_ClearAudioStream(SDL_AudioStream*);
void SDL_DestroyAudioStream(SDL_AudioStream*);
void SDL_PutAudioStreamData(SDL_AudioStream*, const void*, int);
static inline const char* SDL_GetError() { return "?"; }
