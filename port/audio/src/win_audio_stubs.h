/* win_audio_stubs.h -- declarations for the audio Win32 entry points.
 *
 * These replace the generated `unimplemented` fallbacks that
 * port/srec/out_gen/win32_missing.c (and win32_missing.h) currently provide
 * for dsound!#11 and the winmm!* set.  When this directory is built into the
 * port, delete those entries from the generated files (or regenerate with the
 * audio sources registered) so the linker picks these definitions:
 *
 *     dsound!#11                -> win_dsound_ord_11
 *     winmm!mciSendStringA      -> win_winmm_mciSendStringA
 *     winmm!waveOutOpen         -> win_winmm_waveOutOpen
 *     winmm!waveOutPrepareHeader-> win_winmm_waveOutPrepareHeader
 *     winmm!waveOutWrite        -> win_winmm_waveOutWrite
 *     winmm!waveOutUnprepareHeader -> win_winmm_waveOutUnprepareHeader
 *     winmm!waveOutReset        -> win_winmm_waveOutReset
 *     winmm!waveOutClose        -> win_winmm_waveOutClose
 *     winmm!waveOutPause        -> win_winmm_waveOutPause
 *     winmm!waveOutRestart      -> win_winmm_waveOutRestart
 *     winmm!waveOutSetVolume    -> win_winmm_waveOutSetVolume
 *     winmm!timeGetTime         -> win_winmm_timeGetTime
 *
 * Additionally implemented (not imported by this build of the game):
 *     waveOutGetNumDevs, waveOutGetDevCapsA, timeBeginPeriod, timeEndPeriod.
 */
#ifndef ENCLAVE_WIN_AUDIO_STUBS_H
#define ENCLAVE_WIN_AUDIO_STUBS_H

#include "srec.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- winmm ----------------------------------------------------------- */
void win_winmm_waveOutOpen(cpu_t *cpu);
void win_winmm_waveOutPrepareHeader(cpu_t *cpu);
void win_winmm_waveOutWrite(cpu_t *cpu);
void win_winmm_waveOutUnprepareHeader(cpu_t *cpu);
void win_winmm_waveOutReset(cpu_t *cpu);
void win_winmm_waveOutClose(cpu_t *cpu);
void win_winmm_waveOutPause(cpu_t *cpu);
void win_winmm_waveOutRestart(cpu_t *cpu);
void win_winmm_waveOutSetVolume(cpu_t *cpu);
void win_winmm_waveOutGetNumDevs(cpu_t *cpu);
void win_winmm_waveOutGetDevCapsA(cpu_t *cpu);
void win_winmm_timeGetTime(cpu_t *cpu);
void win_winmm_timeBeginPeriod(cpu_t *cpu);
void win_winmm_timeEndPeriod(cpu_t *cpu);
void win_winmm_mciSendStringA(cpu_t *cpu);

/* ---- dsound ---------------------------------------------------------- */
/* dsound.dll export #11 is DirectSoundCreate8; both names are provided. */
void win_dsound_ord_11(cpu_t *cpu);
void win_dsound_DirectSoundCreate8(cpu_t *cpu);
void win_dsound_DirectSoundCreate(cpu_t *cpu);

/* ---- COM dispatch ---------------------------------------------------- *
 *
 * The guest reaches IDirectSound8/IDirectSoundBuffer methods through a guest
 * vtable, i.e. `call dword ptr [eax + 4*n]`.  The recompiler only dispatches
 * guest addresses that exist in its function table or in the import-thunk
 * window, so a COM shim needs one extra hook in the runtime dispatcher:
 *
 *     void srec_dispatch(cpu_t *cpu) {
 *       uint32_t pc = cpu->pc;
 *       ...
 *       if (srec_is_thunk(pc)) { ... }
 * +     if (win_audio_com_dispatch(cpu, pc)) return;   // handles the method
 * +                                                    // and continues the
 * +                                                    // guest itself
 *       ...
 *     }
 *
 * win_audio_com_dispatch() returns 1 when `pc` is one of the audio COM
 * trampolines.  It performs the stdcall epilogue (popping the method's
 * arguments and return address) and then dispatches the continuation, exactly
 * like srec_invoke_thunk() does, so the caller must return immediately.
 *
 * Without that hook the guest halts with "dispatch to unmapped code: e0020xxx"
 * the first time it calls an interface method; see README.md.
 */
int win_audio_com_dispatch(cpu_t *cpu, uint32_t pc);

/* The guest-address windows used for the COM trampolines (diagnostics). */
uint32_t win_dsound_com_base(void);      /* IDirectSound8 methods     */
uint32_t win_dsound_buffer_base(void);   /* IDirectSoundBuffer methods*/

/* Enables best-effort software playback of DirectSound buffers through the
 * audio engine (off by default: the port's real playback path is audio_play()
 * once MSystem's CSoundSystem is redirected to it). */
extern int win_dsound_software_playback;

#ifdef __cplusplus
}
#endif

#endif /* ENCLAVE_WIN_AUDIO_STUBS_H */
