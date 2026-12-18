#ifndef BINK_SHIM_H
#define BINK_SHIM_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* win_bink.c -- the binkw32.dll-compatible video shim.
 *
 * The engine's media layer (MSystem.dll) imports 15 Bink 1 entry points:
 *
 *     _BinkOpen@8            _BinkClose@4          _BinkDoFrame@4
 *     _BinkNextFrame@4       _BinkWait@4           _BinkCopyToBuffer@28
 *     _BinkGoto@12           _BinkPause@8          _BinkGetSummary@8
 *     _BinkSetVolume@12      _BinkSetSoundTrack@8  _BinkSetSoundSystem@8
 *     _BinkOpenDirectSound@4 _BinkSetIO@4          _RADTimerRead@0
 *
 * In the static recompilation binkw32.dll is itself a translated guest module,
 * so those calls bind to guest addresses inside the translated decoder.  This
 * shim is the alternative: it answers the same imports from the host, playing
 * the transcoded BKV1 movie instead of decoding Bink.
 *
 * WIRING (see port/video/README.md for the verbatim hunks)
 *   1. add port/video/src/win_bink.c + port/video/include to enclave_core;
 *   2. in srec/runtime/loader.c bind_imports(), consult this hook before the
 *      existing guest export lookup:
 *
 *          uint32_t target = 0;
 *          if (win_binkw32_override_import(dll, fname, ordinal, &target)) {
 *            // answered by port/video -- keep target
 *          } else if (is_game_dll) {
 *            target = srec_find_export(dll, fname, ordinal);
 *          } else {
 *            target = resolve_win32(dll, fname, ordinal);
 *          }
 *
 * The hook registers one extthunk per answered import, so the guest reaches it
 * through the port's normal runtime-thunk mechanism and the shim uses the same
 * stdcall contract as any win_<dll>_<fn> stub.  If the extthunk support is not
 * compiled in, the hook returns 0 and the translated decoder keeps the import:
 * the port degrades instead of breaking.
 */
int win_binkw32_override_import(const char *dll, const char *name,
                                uint32_t ordinal, uint32_t *out_guest_thunk);

/* Diagnostics: how many imports the shim answered, and the last error it saw. */
int win_bink_shim_imports(void);
const char *win_bink_shim_error(void);

#ifdef __cplusplus
}
#endif

#endif /* BINK_SHIM_H */
