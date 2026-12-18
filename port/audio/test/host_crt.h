/* host_crt.h -- the mini CRT the freestanding Windows host tests link against.
 *
 * The host build uses the NDK's clang with --target=x86_64-pc-windows-msvc and
 * -ffreestanding, exactly like port/srec and port/win32 do, so there is no C
 * runtime: this header declares the pieces test/host_crt.c implements.  Math
 * (sqrt/pow/...) and malloc/qsort come from ucrtbase.dll via ucrt.lib.
 */
#ifndef ENCLAVE_TEST_HOST_CRT_H
#define ENCLAVE_TEST_HOST_CRT_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* console output (WriteFile on the std handle, always unbuffered) */
void host_console_write(const char *s, unsigned n);
int  host_printf(const char *fmt, ...);
int  host_vprintf(const char *fmt, __builtin_va_list ap);
void host_panic(const char *expr, const char *file, int line);

/* file helpers (kernel32; no CRT streams) */
int  host_write_file(const char *path, const void *data, unsigned size);
int  host_read_file(const char *path, void *buf, unsigned cap, unsigned *got);
int  host_file_exists(const char *path);
int  host_mkdir(const char *path);

/* monotonic milliseconds (GetTickCount64) */
uint64_t host_now_ms(void);
void     host_sleep_ms(unsigned ms);

/* first command-line argument (NULL when there is none) */
const char *host_argv1(void);

/* what the runtime entry point calls; each test executable defines it */
int  enclave_test_main(void);

#ifdef __cplusplus
}
#endif

#endif
