/* win_gl_ext.h -- the RndrGL.dll extension bridge.
 *
 * RndrGL.dll resolves ~20 GL extension families through wglGetProcAddress() and
 * only takes a family's path when BOTH hold (verified by disassembling the
 * shipped plug-in; see tools/scan_rndrgl.py and README.md "What the plug-in
 * asks for"):
 *   1. glGetString(GL_EXTENSIONS) contains the family name, and
 *   2. every entry point of that family returns non-NULL.
 *
 * So the two halves below must always agree:
 *   - winext_gl_proc_address() / winext_win_wglGetProcAddress() hand the guest
 *     extthunk addresses for the entry points this layer can really serve;
 *   - winext_gl_extension_string() returns a guest string that lists exactly
 *     the families whose entry points are all served (plus the two families
 *     that need no entry point at all: s3tc and bgra).
 *
 * The default "safe" profile therefore advertises only what the port/gles layer
 * implements faithfully today.  WINEXT_PROFILE_EXPERIMENTAL adds the families
 * that can be *partly* served (see README.md "Profiles"): it exists so the lead
 * can measure on the real binary, and it is off unless asked for.
 */
#ifndef WIN_GL_EXT_H
#define WIN_GL_EXT_H

#include <stdint.h>
#include "srec.h"

#ifdef __cplusplus
extern "C" {
#endif

#define WINEXT_PROFILE_SAFE         0   /* default: advertise only what works */
#define WINEXT_PROFILE_EXPERIMENTAL 1   /* + partially served families        */

/* Must be called before the guest starts to have full effect; changing it later
 * only changes the advertised string (a proc that is already registered stays
 * registered, which is inert because the plug-in gates on the string).
 *
 * Also the way to recover after extthunk_reset(): that call drops every arena
 * slot, and this one makes the next winext_gl_*() call register the entry
 * points and rebuild both strings again. */
void winext_gl_set_profile(int profile);
int  winext_gl_profile(void);

/* Register the served entry points and build the guest extension strings.
 * Lazy and idempotent: every entry point below calls it, so nothing has to be
 * initialised from main().  Re-runs when the guest memory binding changes. */
void winext_gl_init(cpu_t *cpu);

/* Guest address of the entry point, or 0 when this layer cannot serve it. */
uint32_t winext_gl_proc_address(cpu_t *cpu, const char *name);

/* Guest address of a permanent NUL-terminated string:
 *   winext_gl_extension_string   -- what glGetString(GL_EXTENSIONS) returns
 *   winext_wgl_extensions_string -- what wglGetExtensionsString* returns
 * Both return 0 only when the guest data arena cannot be written. */
uint32_t winext_gl_extension_string(cpu_t *cpu);
uint32_t winext_wgl_extensions_string(cpu_t *cpu);

/* Host-side view of both strings (tests, logging).  Never NULL. */
const char *winext_gl_extension_string_native(void);
const char *winext_wgl_extension_string_native(void);

/* ---------------------------------------------------------------------- */
/* stdcall shims -- route the port/gles stubs here (patch in README.md)   */
/* ---------------------------------------------------------------------- */
/* Replaces the body of win_opengl32_wglGetProcAddress: pops 1 argument and
 * returns the guest address of the named entry point (0 when not served). */
void winext_win_wglGetProcAddress(cpu_t *cpu);

/* wglGetExtensionsStringEXT.  RndrGL.dll calls the pointer it got from
 * wglGetProcAddress with *zero* arguments (evidence in README.md), so this shim
 * pops none.  Advertising WGL extensions is not needed by the port, so this is
 * only registered in the experimental profile. */
void winext_win_wglGetExtensionsStringEXT(cpu_t *cpu);

/* wglGetExtensionsStringARB (HDC) -- the documented signature, pops 1. */
void winext_win_wglGetExtensionsStringARB(cpu_t *cpu);

/* ---------------------------------------------------------------------- */
/* Introspection (tests + the port's own log line)                        */
/* ---------------------------------------------------------------------- */
unsigned winext_proc_count(void);        /* entry points registered        */
unsigned winext_lookup_misses(void);     /* wglGetProcAddress names refused */
const char *winext_last_miss(void);      /* name of the last refused one    */

#ifdef __cplusplus
}
#endif

#endif /* WIN_GL_EXT_H */
