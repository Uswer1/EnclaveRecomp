/* host_compat/malloc.h -- alloca for the freestanding MSVC-target build.
 *
 * stb_vorbis.c includes <malloc.h> when _MSC_VER is defined (which clang
 * defines for --target=x86_64-pc-windows-msvc) to find alloca().  MSVC's
 * malloc.h maps alloca to _alloca; here it maps to the compiler builtin.
 */
#ifndef ENCLAVE_HOST_COMPAT_MALLOC_H
#define ENCLAVE_HOST_COMPAT_MALLOC_H

#include <stdlib.h>

#ifndef alloca
#define alloca(size) __builtin_alloca(size)
#endif

#endif
