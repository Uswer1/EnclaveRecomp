/* host_compat/assert.h -- assert() for the freestanding host build. */
#ifndef ENCLAVE_HOST_COMPAT_ASSERT_H
#define ENCLAVE_HOST_COMPAT_ASSERT_H

#ifdef __cplusplus
extern "C" {
#endif
/* implemented in test/host_crt.c: prints and terminates the process */
void host_panic(const char *expr, const char *file, int line);
#ifdef __cplusplus
}
#endif

#ifndef NDEBUG
#define assert(expr) \
  ((expr) ? (void)0 : host_panic(#expr, __FILE__, __LINE__))
#else
#define assert(expr) ((void)0)
#endif

#endif
