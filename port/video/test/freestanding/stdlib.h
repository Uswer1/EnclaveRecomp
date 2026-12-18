/* stdlib.h -- freestanding shim for the Windows host test.
 *
 * The host test is linked without a CRT (see test/build_host.py), so the real
 * <stdlib.h> does not exist for the x86_64-pc-windows-msvc target.  These are
 * exactly the declarations stb_image / bink_player.c use; the definitions come
 * from test/compat_host.c and a Win32 VirtualAlloc allocator.
 */
#ifndef BKV_FREESTANDING_STDLIB_H
#define BKV_FREESTANDING_STDLIB_H
#include <stddef.h>

void *malloc(size_t n);
void *calloc(size_t count, size_t size);
void *realloc(void *p, size_t n);
void free(void *p);

#endif
