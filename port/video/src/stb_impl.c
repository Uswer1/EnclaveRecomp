/* stb_impl.c -- single translation unit that compiles the public-domain
 * stb_image JPEG decoder (third_party/stb_image.h).
 *
 * Licensing: stb_image is distributed under the MIT license OR the
 * Unlicense (public domain); see the header of third_party/stb_image.h.  No
 * GPL code is involved on the decode path.
 *
 * Only the JPEG path is compiled in, no stdio and no HDR/linear conversion, so
 * the freestanding Windows host test needs no CRT math or file APIs.
 */
#if defined(BKV_FREESTANDING_WIN)
/* The recompiled Windows harness links no CRT and its host_libc.c free() is a
 * no-op, which would leak one decoded frame per bkv_decode_frame().  bink_player.c
 * provides this real Win32-heap pair for that build only; on Android the normal
 * libc allocator is used. */
#include <stddef.h>
void *bkv_host_alloc(size_t n);
void  bkv_host_free(void *p);
void *bkv_host_realloc(void *p, size_t n);
#define STBI_MALLOC(sz)      bkv_host_alloc(sz)
#define STBI_FREE(p)         bkv_host_free(p)
#define STBI_REALLOC(p, sz)  bkv_host_realloc((p), (sz))
#endif

#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_JPEG
#define STBI_NO_STDIO
#define STBI_NO_HDR
#define STBI_NO_LINEAR
/* no TLS: the freestanding host test links no CRT (this avoids _tls_index) */
#define STBI_NO_THREAD_LOCALS
#include "stb_image.h"
