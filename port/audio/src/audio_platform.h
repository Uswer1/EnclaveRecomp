/* audio_platform.h -- the only OS/CRT-shaped layer of the audio subsystem.
 *
 * Two builds are supported from the same sources:
 *
 *   __ANDROID__  (default for the APK)
 *       bionic: pthreads, clock_gettime, open/pread, vsnprintf, malloc, log.
 *
 *   ENCLAVE_AUDIO_HOST_BUILD  (x86-64 Windows, freestanding, no CRT)
 *       kernel32 imports only (CreateFileA/ReadFile/SetFilePointerEx/
 *       CreateThread/Sleep/GetTickCount64).  malloc/memcpy/memset and the
 *       printf formatter come from test/host_crt.c, exactly like the
 *       port/win32 shim does for its own host test.
 *
 * Nothing else in the audio subsystem talks to the OS.
 */
#ifndef ENCLAVE_AUDIO_PLATFORM_H
#define ENCLAVE_AUDIO_PLATFORM_H

#include <stdint.h>
#include <stddef.h>
#include <stdarg.h>

#if defined(ENCLAVE_AUDIO_HOST_BUILD)

/* ====================================================================== */
/* Windows host build: freestanding, kernel32 + the test's mini CRT        */
/* ====================================================================== */
#define APICALL __declspec(dllimport)

APICALL unsigned long long __stdcall GetTickCount64(void);
APICALL unsigned long __stdcall GetEnvironmentVariableA(const char *, char *,
                                                        unsigned long);
APICALL void *__stdcall CreateFileA(const char *, unsigned, unsigned, void *,
                                    unsigned, unsigned, void *);
APICALL int    __stdcall ReadFile(void *, void *, unsigned, unsigned *, void *);
APICALL int    __stdcall WriteFile(void *, const void *, unsigned, unsigned *,
                                   void *);
APICALL int    __stdcall SetFilePointerEx(void *, long long, long long *,
                                          unsigned);
APICALL unsigned __stdcall SetFilePointer(void *, int, int *, unsigned);
APICALL unsigned __stdcall GetFileSize(void *, unsigned *);
APICALL int    __stdcall CloseHandle(void *);
APICALL void  __stdcall Sleep(unsigned);
APICALL unsigned long long __stdcall GetTickCount64(void);
APICALL void *__stdcall CreateThread(void *, unsigned,
                                     unsigned (__stdcall *)(void *), void *,
                                     unsigned, unsigned *);
APICALL unsigned __stdcall WaitForSingleObject(void *, unsigned);
APICALL int    __stdcall CloseHandle(void *);
APICALL void   __stdcall ExitProcess(unsigned);

#define AP_INVALID_HANDLE ((void *)(intptr_t)-1)

/* no CRT headers on this build: declare the handful of libc entry points that
 * libucrt/ucrtbase.dll exports (linked from test/build) */
void *malloc(size_t);
void *calloc(size_t, size_t);
void *realloc(void *, size_t);
void  free(void *);

/* provided by test/host_crt.c */
void *memcpy(void *, const void *, size_t);
void *memmove(void *, const void *, size_t);
void *memset(void *, int, size_t);
int   memcmp(const void *, const void *, size_t);
size_t strlen(const char *);
int   strcmp(const char *, const char *);
int   strncmp(const char *, const char *, size_t);
char *strcpy(char *, const char *);
char *strncpy(char *, const char *, size_t);
char *strchr(const char *, int);

/* math: imported from ucrtbase.dll (ucrt.lib) on this build */
double sqrt(double);
double cos(double);
double sin(double);
double pow(double, double);
double floor(double);
double ceil(double);
double fabs(double);
double ldexp(double, int);
double log(double);
double exp(double);
double log10(double);

typedef struct audio_mutex { void *h; } audio_mutex;
typedef struct audio_thread { void *h; } audio_thread;

#else   /* ================================================================ */
/* POSIX / Android                                                         */
/* ====================================================================== */
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <math.h>
#include <pthread.h>
#include <time.h>
#include <fcntl.h>
#include <unistd.h>
#include <sched.h>
#include <sys/types.h>
#include <sys/resource.h>

#define APICALL
#define AP_INVALID_HANDLE (-1)

typedef struct audio_mutex { pthread_mutex_t m; } audio_mutex;
typedef struct audio_thread { pthread_t t; int valid; } audio_thread;

#endif

/* ====================================================================== */
/* Logging                                                                 */
/* ====================================================================== */
enum { AUDIO_LOG_ERROR = 0, AUDIO_LOG_WARN = 1, AUDIO_LOG_INFO = 2,
       AUDIO_LOG_DEBUG = 3 };

/* Global verbosity; 2 (info) by default, set from audio_init()/env. */
extern int audio_log_level;

void audio_logf(int level, const char *fmt, ...);
void audio_vlogf(int level, const char *fmt, va_list ap);

/* The formatter used by both the log and the host test's printf.  Supports
 * %s %c %d %i %u %x %X %p %f %g %% with optional width / zero pad /
 * left align and a '.' precision.  Returns the number of bytes that fit. */
int audio_vformat(char *buf, unsigned cap, const char *fmt, va_list ap);
int audio_format(char *buf, unsigned cap, const char *fmt, ...);

/* ====================================================================== */
/* Time / sleep / threads                                                  */
/* ====================================================================== */
uint64_t audio_time_ms(void);     /* monotonic milliseconds                 */
uint64_t audio_time_us(void);     /* monotonic microseconds                 */
void     audio_sleep_ms(unsigned ms);
void     audio_yield(void);

/* Start a thread.  Returns 0 on success and fills *out. */
int  audio_thread_start(audio_thread *out, void (*fn)(void *), void *arg,
                        const char *name);
/* Join (blocks until the thread returns).  Safe on an unused handle. */
void audio_thread_join(audio_thread *t);
/* Ask the thread's priority be raised to "audio" level (best effort). */
void audio_thread_set_audio_priority(void);

void audio_mutex_init(audio_mutex *m);
void audio_mutex_lock(audio_mutex *m);
void audio_mutex_unlock(audio_mutex *m);
void audio_mutex_destroy(audio_mutex *m);

/* ====================================================================== */
/* Read-only file access (bank payloads are read with explicit offsets)     */
/* ====================================================================== */
typedef struct audio_file {
#if defined(ENCLAVE_AUDIO_HOST_BUILD)
  void *h;
#else
  int fd;
#endif
  uint64_t size;
  int      ok;
} audio_file;

int      af_open(const char *path, audio_file *f);
/* Read up to n bytes at absolute offset; returns 1 and sets *got on success. */
int      af_read_at(audio_file *f, uint64_t off, void *dst, uint32_t n,
                    uint32_t *got);
void     af_close(audio_file *f);

/* ====================================================================== */
/* Atomics: single-producer / single-consumer rings, no libatomic needed    */
/* ====================================================================== */
#define A_LOAD_ACQ(p)        __atomic_load_n((p), __ATOMIC_ACQUIRE)
#define A_STORE_REL(p, v)    __atomic_store_n((p), (v), __ATOMIC_RELEASE)
#define A_LOAD_RLX(p)        __atomic_load_n((p), __ATOMIC_RELAXED)
#define A_STORE_RLX(p, v)    __atomic_store_n((p), (v), __ATOMIC_RELAXED)
#define A_CAS(p, expect, val) \
  __atomic_compare_exchange_n((p), (expect), (val), 0, __ATOMIC_ACQ_REL, \
                              __ATOMIC_ACQUIRE)
#define A_FENCE()            __atomic_thread_fence(__ATOMIC_SEQ_CST)

#endif /* ENCLAVE_AUDIO_PLATFORM_H */
