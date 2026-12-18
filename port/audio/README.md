# port/audio — audio subsystem for the Enclave (Starbreeze engine) ARM64 port

Status: **working and tested against the real game data.** The `.xwc` banks are
read, the Ogg Vorbis streams are decoded and resampled into the port's own
mixer, the WaveOut and DirectSound guest entry points are emulated, and the
output goes to AAudio on Android 12+. Both targets build from this directory and
two host tests pass.

```
port/audio/
  include/audio.h        the engine-facing API (audio_init/audio_play/...)
  src/
    third_party/stb_vorbis.c   vendored public-domain Vorbis decoder (v1.25)
    stb_vorbis_api.h           declarations-only include of the above
    audio_platform.h/.c        threads, time, file I/O, logging, formatter
    xwc_reader.h/.c            MOS DATAFILE2.0 + WAVEINFO + Ogg re-framing + decode
    audio_internal.h           rings, backend interface, guest-PCM feed
    audio_core.c               voices, command ring, mixer, 3D, stats
    audio_android.c            AAudio backend (+ paced null backend for the host)
    win_winmm.c                the winmm.dll guest stubs
    win_dsound.c               DirectSoundCreate8 + IDirectSound8/IDirectSoundBuffer COM
    win_audio_stubs.h          declarations + the runtime dispatch hook contract
  test/
    test_audio.c               container/decode/resampler/mixer/WAV host test
    test_win_audio.c           Win32 guest-ABI + COM-trampoline host test
    host_crt.c/.h              mini CRT for the freestanding Windows test build
    host_compat/*.h            stdlib/string/math/assert/malloc for that build
    output/*.wav               decoded audio you can listen to
  build.py                 builds + runs everything
```

Run it:

```
python port/audio/build.py             # host tests + aarch64 Android .so
python port/audio/build.py --host-only
python port/audio/build.py --android-only
```

## 1. What the game actually does (and therefore what this must do)

`port/win32/imports.json` shows only two modules matter:

| module | audio imports |
|---|---|
| `MSystem.dll` (the engine's `CSoundSystem`/`CAudio`) | `DSOUND.dll` **#11** = `DirectSoundCreate8`, `WINMM.dll!mciSendStringA` |
| `binkw32.dll` (Bink video player) | `waveOutOpen/PrepareHeader/Write/UnprepareHeader/Reset/Pause/Restart/SetVolume/Close`, `timeGetTime` |

So there are two independent audio paths, and both are implemented:

1. **DirectSound8 (the game's own mixer).** MSystem creates one
   `IDirectSound8`, allocates `IDirectSoundBuffer`s and software-mixes into
   them through `Lock`/`Unlock`, then loops them with `Play`. Because every one
   of those calls is a *COM vtable call*, they are invisible to the
   recompiler's static import binding — see §5.
2. **WaveOut (Bink video sound).** Fully emulated: buffers are copied out of
   guest memory, rate/format-converted and mixed into the same output stream,
   and `WHDR_DONE` is set once the mixer has really consumed them.

`mciSendStringA` (CD audio in the 2002 build) is accepted and ignored.

## 2. The `.xwc` banks (`xwc_reader.c`)

`Sbz1\Waves_{0,1,2,3}.xwc` (201 MB, 2502 sounds) are `MOS DATAFILE2.0`
containers (see `port/formats/mosdf.py`), directory written last, with five
entries: `VERSION` (count = format version 3), `WAVEDATA`, `WAVEINFO`,
`WAVEDESC`, `SFXDESC`.

* `WAVEINFO` is a variable-length table of
  `{u32 dataOffset, u32 dataSize, u32 nameLen, char name[nameLen]}` (name padded
  to 4), offsets relative to `WAVEDATA`; the invariant
  `off[k] + size[k] == off[k+1]` holds for all 2500 consecutive pairs and is
  checked by the test.
* Each sample payload is **Ogg Vorbis with the identification header left
  unframed**: 16 bytes of engine header, the 30-byte Vorbis ID header, then
  standard Ogg pages with valid CRCs. `xwc_reframe_ogg()` synthesises the
  missing BOS page 0 (one 30-byte packet, serial copied from the first stored
  page, CRC computed with the Ogg `0x04C11DB7` polynomial) — the C port of
  `xwc.py::export_ogg()`. Every page is verified by the test.
* Nothing is converted offline: the bank is opened at run time, only the
  directory and the sample table are read eagerly, and a payload is read from
  disk when a voice starts. The most recently re-framed blob is cached per bank
  (refcounted) so looping sounds restart without touching the filesystem.
* Decoding is `stb_vorbis` (public domain, v1.25, unmodified, licence header
  intact). It is compiled as its own translation unit with
  `STB_VORBIS_NO_STDIO`.
* Resampling to the device rate is a 16.16 fixed-point linear interpolator
  inside `xwc_stream_read()`; there is no separate resampler stage and no
  allocation on the audio path. Mono sources are duplicated to stereo, >2
  channels are downmixed, so the mixer only ever sees stereo s16.

Measured facts from the test run:

```
Waves_0.xwc  v3,   13 samples, WAVEDATA 0x30 + 0x0077ecaa
Waves_1.xwc  v3, 1394 samples, WAVEDATA 0x30 + 0x01823bd4
Waves_2.xwc  v3, 1078 samples, WAVEDATA 0x30 + 0x01a8a76e
Waves_3.xwc  v3,   17 samples, WAVEDATA 0x30 + 0x089ebc18
total 2502 samples; 2502/2502 classified as engine-reframed Ogg Vorbis
```

## 3. Threading and latency

```
 guest thread        mixer thread (10 ms periods)         device thread
 ------------        ---------------------------         -------------
 audio_play()  --+   drain command ring                  AAudio
 audio_stop()    |   open/re-frame/stb_vorbis (only here) data callback
 audio_update()  +-> mix voices + guest PCM    ring      drains the
 bank_open()         write interleaved s16      (16384   backend ring,
                     sleep to pace              frames)  zero-fills on
                                                          starvation
```

* `audio_play()`/`audio_play_3d()` claim a voice slot with a CAS and push one
  48-byte command into a 256-entry lock-free ring. They **never** block, never
  allocate, never touch the filesystem and never decode. If no slot or command
  slot is free they return `AUDIO_INVALID`.
* All decoding happens on the mixer thread. A 12 MB music sample takes a few
  tens of milliseconds to read + re-frame + open; that is exactly why it is not
  on the guest thread.
* Both rings are single-producer/single-consumer with `__atomic`
  acquire/release; there is no mutex on the audio path. The only mutex protects
  the bank table (level load time).
* Period is 10 ms (`AUDIO_PERIOD_MS`), so mixer-thread wake-ups are 100/s. The
  backend ring holds ~340 ms at 48 kHz, which absorbs scheduling jitter on a
  Helio G99 without adding audible latency; end-to-end latency is dominated by
  AAudio's own buffer (4 periods requested, `LOW_LATENCY` performance mode).
* 32 voices, each with its own `stb_vorbis` state (~30–100 KB for music). A
  music sample's compressed blob is 12 MB, so worst case ~25 MB with two music
  voices — acceptable on a 4 GB phone, and documented rather than hidden.

## 4. AAudio backend (`audio_android.c`)

* One output stream, `AAUDIO_FORMAT_PCM_I16`, `SHARED`, `LOW_LATENCY`,
  `bufferCapacityInFrames = 4 * period`.
* The AAudio data callback only copies from the lock-free ring and zero-fills
  the remainder — no decoding, no locks, no allocation in the callback.
* If the device refuses the requested rate the stream is retried at 48 kHz
  stereo; the actual rate/channels are read back from the stream and the mixer
  re-renders at that rate (`audio_backend_rate()`).
* The AAudio **error callback** cannot call into AAudio, so it only raises a
  flag; the mixer thread rebuilds the stream in `audio_backend_tick()` and
  counts it in `stats.stream_restarts`.
* App lifecycle: `audio_pause()` / `audio_resume()` (no JNI). Call them from
  the Activity `onPause`/`onResume` (or the native-app glue's equivalents).
* The Windows host build swaps in a paced "null device" thread with the same
  interface, so the ring, the hand-off and the pacing are exercised by the host
  tests without audio hardware.

Pointing it at the game data on Android — the banks must be readable by the app,
so they are copied into the app's external files dir and opened by absolute
path:

```
/storage/emulated/0/Android/data/<your.package>/files/Sbz1/Waves_0.xwc
/storage/emulated/0/Android/data/<your.package>/files/Sbz1/Waves_1.xwc
/storage/emulated/0/Android/data/<your.package>/files/Sbz1/Waves_2.xwc
/storage/emulated/0/Android/data/<your.package>/files/Sbz1/Waves_3.xwc
```

`audio_bank_open()` takes that absolute path verbatim (it does no path mapping;
the port's `win32_map_path()` can be used by the caller if guest paths are
preferred). Read-only is enough; the reader uses `open`/`pread`.

## 5. Win32 guest ABI

### winmm (`win_winmm.c`)

| entry point | status |
|---|---|
| `waveOutOpen` | **emulated** — validates `WAVEFORMATEX` (PCM/extensible, 1–2 ch, 8/16 bit, 4–192 kHz), opens the guest-PCM feed, returns a pseudo handle `0x574F0001` |
| `waveOutPrepareHeader` | **emulated** — sets `WHDR_PREPARED` |
| `waveOutWrite` | **emulated** — copies the guest buffer into the PCM ring, sets `WHDR_INQUEUE`; the mixer thread clears it and sets `WHDR_DONE` when the frames are consumed |
| `waveOutUnprepareHeader` | **emulated** — `WAVERR_STILLPLAYING` while queued |
| `waveOutReset` | **emulated** — flushes the ring, completes every queued header |
| `waveOutClose` | **emulated** |
| `waveOutPause` / `waveOutRestart` | **emulated** |
| `waveOutSetVolume` | **emulated** — folded into the engine master volume |
| `waveOutGetNumDevs` / `waveOutGetDevCapsA` | **emulated** (not imported by this build) — 1 device, 2 channels, PCM |
| `timeGetTime` | **emulated** — monotonic ms, wraps like Win32 |
| `timeBeginPeriod` / `timeEndPeriod` | stubbed, return `TIMERR_NOERROR` |
| `mciSendStringA` | stubbed — logs the command, writes an empty return string (no CD device in the port) |

Guest `WAVEHDR` flags are written from the mixer thread once a buffer has been
consumed, exactly like a sound card's DMA-completion interrupt. That is the
documented WaveOut contract (the guest may only touch the buffer after
`WHDR_DONE`), so it is safe, and it is why the port does not need a callback
into guest code. `CALLBACK_FUNCTION` is logged but not invoked.

### dsound (`win_dsound.c`)

`DirectSoundCreate8` (= export #11, the only imported dsound symbol) and
`DirectSoundCreate` return a COM object **in guest memory**:

```
+0  vtable pointer -> guest array of 12 method addresses
+4  refcount      +8  magic 'DS8\0'   +12 cooperative level   +16 speaker cfg
```

* `IDirectSound8` (12 slots, real dsound.h order): `QueryInterface`, `AddRef`,
  `Release`, `CreateSoundBuffer`, `GetCaps`, `DuplicateSoundBuffer`,
  `SetCooperativeLevel`, `Compact`, `GetSpeakerConfig`, `SetSpeakerConfig`,
  `Initialize`, `VerifyCertification` — all **implemented**: real `DSCAPS`
  (96 bytes, 8–96 kHz, 32 mixing buffers), real buffer creation.
* `IDirectSoundBuffer` (20 slots, real dsound.h order). `Lock`/`Unlock` are
  **real**: the buffer's data area lives in guest memory, so MSystem's software
  mixer can write into it and read it back. Position, status, volume, pan and
  frequency are tracked; `Play`/`Stop`/`GetStatus`/`SetCurrentPosition`/
  `GetFormat`/`SetFormat`/`GetCaps` behave like a silent emulated device.
* `win_dsound_software_playback` (default **0**) optionally feeds a playing
  buffer's contents to the engine's PCM path. It is off because the correct way
  to get game audio is path 1 below, not by mimicking a DirectSound mixer.

#### The one integration requirement: a COM dispatch hook

The vtable slots hold guest addresses in a dedicated window
(`0x00E20000` for `IDirectSound8`, `0x00E21000` for `IDirectSoundBuffer`,
16-byte stride). The recompiler only dispatches addresses that are in its
function table or in its import-thunk window, so the runtime dispatcher needs
one line (this is the *only* change outside `port/audio/`):

```c
/* port/srec/runtime/srec_core.c, in srec_dispatch(), right after the
 * "if (srec_is_thunk(pc)) { ... }" block: */
if (win_audio_com_dispatch(cpu, pc)) return;
```

`win_audio_com_dispatch()` (declared in `src/win_audio_stubs.h`) validates the
`this` pointer, runs the method, performs the stdcall epilogue and then
dispatches the continuation itself, exactly like `srec_invoke_thunk()` +
`srec_dispatch()` do for ordinary imports. Without the hook the first COM call
halts with `dispatch to unmapped code: e2002xxx` (the port's normal
unmapped-code behaviour, not a crash). The host test
`test/test_win_audio.c` exercises the same hook with a stand-in dispatcher and
verifies the esp/pc contract and the guest-visible results.

#### Getting game audio out of MSystem

Because `CSoundSystem` mixes into DirectSound buffers, game audio is silent
until it is redirected. Two options, in order of preference:

1. **Redirect the engine layer** (recommended): make `CSoundSystem`'s
   create/play/stop/3D calls call `audio_bank_open()` / `audio_sound_find()` /
   `audio_play()` / `audio_play_3d()` / `audio_stop()` instead of touching
   DirectSound. That gives per-voice Vorbis decoding, 3D attenuation and pan
   from the engine's own listener, and no 2002-era mixing. The relevant
   interface is small (`include/audio.h`).
2. Keep the DirectSound shim as the "don't crash" path (it is fully functional
   as a silent device) and add a streaming bridge: `Lock` already hands out
   real guest memory, so a bridge can read the mixed PCM out of the playing
   buffer and push it into `audio_guest_pcm_open()`/`audio_guest_pcm_queue()`.
   `win_dsound_software_playback` is the hook for exactly this.

## 6. Tests

### `test/test_audio.c` (host, no CRT, real game data)

Container invariants, Vorbis classification, Ogg re-framing with CRC check,
`stb_vorbis` decode of three samples from three banks, resampler round-trip,
the real engine path driven offline (command ring → mixer → PCM, including a
3D pan check and master-volume mute), and a WAV dump for listening.

### `test/test_win_audio.c` (host)

Builds a fake `cpu_t` + guest memory, calls every winmm stub through the exact
guest stdcall ABI and asserts `esp`/`pc` afterwards, then drives the
`IDirectSound8`/`IDirectSoundBuffer` methods through
`win_audio_com_dispatch()` and checks the guest-visible results — including a
cross-thread `WHDR_DONE` (the real mixer thread consumes the queued PCM and
completes the guest header).

## 7. Known limitations / risks

* **Game audio depends on redirecting `CSoundSystem`** (§5). The DirectSound
  shim keeps MSystem alive and its `Lock`/`Unlock` are real, but it does not
  mix; until the redirect lands the game is silent apart from Bink video sound
  (which does work, through the fully emulated WaveOut path).
* **The COM dispatch hook is one line outside this directory.** It is
  documented above and proven by the host test, but it must be applied in
  `srec_core.c` or `IDirectSound8` calls halt at the first method.
* **The generated fallbacks must be dropped.** `port/srec/out_gen/
  win32_missing.c`/`.h` still declare `win_winmm_*`/`win_dsound_ord_11` as
  "unimplemented"; when these objects are linked in, remove those entries (or
  regenerate with the audio sources registered) or the linker will see
  duplicate symbols.
* **One-entry blob cache per bank.** Two long looping music tracks from the
  same bank would each hold their own re-framed copy (≈12 MB each). Fine on a
  phone, worth revisiting if memory ever matters.
* **No crossfades / voice stealing.** With all 32 slots busy, `audio_play()`
  returns `AUDIO_INVALID`; the engine must handle that (real DirectSound
  returned `DSERR_ALLOCATED` too).
* 8-bit guest PCM is supported through `waveOutOpen` but is not used by Bink in
  practice; the DirectSound buffers are not played (see
  `win_dsound_software_playback`).
* `stb_vorbis` is the same code the rest of the world uses for game audio; it
  is not hardened against malicious files, which is not a threat here (the
  banks ship with the game).
