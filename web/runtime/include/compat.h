#pragma once
#ifdef __cplusplus
#include <pthread.h>
#include <string.h>
static inline int pthread_setname_np(const char* n) { char b[16]; strlcpy(b, n, 16); return pthread_setname_np(pthread_self(), b); }
#endif
