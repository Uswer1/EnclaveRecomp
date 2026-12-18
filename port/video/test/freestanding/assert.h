/* assert.h -- freestanding shim for the Windows host test (no CRT).
 * stb_image only uses assert() for internal invariants; a no-op is enough. */
#ifndef BKV_FREESTANDING_ASSERT_H
#define BKV_FREESTANDING_ASSERT_H
#define assert(expr) ((void)0)
#endif
