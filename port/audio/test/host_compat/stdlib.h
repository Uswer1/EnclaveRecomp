/* host_compat/stdlib.h -- minimal stdlib for the freestanding Windows host
 * build of the audio subsystem (used only by the host tests).
 *
 * The Windows SDK's ucrt headers cannot be used with the NDK's clang targeting
 * x86_64-pc-windows-msvc (they need MSVC's vcruntime.h), so the host build
 * declares the handful of libc entry points it imports from ucrtbase.dll
 * (via ucrt.lib) itself.  This mirrors what port/win32/src/os_port.c does for
 * the Win32 shim.
 */
#ifndef ENCLAVE_HOST_COMPAT_STDLIB_H
#define ENCLAVE_HOST_COMPAT_STDLIB_H

#include <stddef.h>

void *malloc(size_t);
void *calloc(size_t, size_t);
void *realloc(void *, size_t);
void  free(void *);

int   atoi(const char *);
long  atol(const char *);
int   abs(int);
char *getenv(const char *);
void  exit(int);
void  abort(void);
void  qsort(void *, size_t, size_t, int (*)(const void *, const void *));

#define EXIT_SUCCESS 0
#define EXIT_FAILURE 1

#endif
