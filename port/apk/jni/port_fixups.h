/* port_fixups.h -- declarations the frozen Android port sources forgot.
 *
 * port/android/jni/{platform_android.c,render_gles.c} are part of the frozen
 * port surface and cannot be edited, but as written they do not compile under
 * clang 19 for arm64:
 *
 *   1. render_gles.c calls ANativeWindow_fromSurface() without including
 *      <android/native_window_jni.h>.  <EGL/egl.h> only pulls in
 *      <android/native_window.h>, which declares the ANativeWindow_* family but
 *      not the "from a Java Surface" constructor.  An implicit declaration is an
 *      error in C99+ under clang 16+, and if it were merely a warning the
 *      32-bit int return would truncate the window pointer on AArch64.
 *
 *   2. gles_init() calls gles_shutdown() at line 28, while gles_shutdown() is
 *      defined at line 78 and is not declared anywhere.  "Implicit declaration"
 *      followed by "conflicting types" -- two hard errors, because the implicit
 *      prototype is `int(void)` and the definition is `void(void)`.
 *
 * The build force-includes this header (see target_extras.cmake) for the
 * enclave_port target only, so the generated translation units in enclave_core
 * never see jni.h.  Declaring a function that the same translation unit later
 * defines is always valid C, so this is a pure declaration fixup: no behaviour
 * changes and no frozen file is modified.
 */
#ifndef ENCLAVE_PORT_FIXUPS_H
#define ENCLAVE_PORT_FIXUPS_H

#include <jni.h>
#include <android/native_window_jni.h>

/* Renderer backend entry points (render_gles.c).  gles_init/gles_shutdown are
 * the two that matter here; the rest are declared so the Win32 renderer shim can
 * call them without repeating the prototypes. */
int  gles_init(void *native_window);   /* 0 = context current */
void gles_shutdown(void);
void gles_begin_frame(void);
void gles_end_frame(void);
int gles_width(void);
int gles_height(void);

#endif /* ENCLAVE_PORT_FIXUPS_H */
