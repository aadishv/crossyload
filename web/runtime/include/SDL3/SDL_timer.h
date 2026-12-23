#pragma once
#include <time.h>
#include <stdint.h>
static inline uint64_t SDL_GetTicksNS() { timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000000ull + t.tv_nsec; }
