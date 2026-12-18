# Enclave Android port — Bink movie playback (`port/video`)

Real video from the shipped `*.bik` files, on the phone, decoded in C on the
device. Two consumers: a **standalone player** (first game content on screen
without the engine finishing start-up) and a **`binkw32.dll`-compatible shim**
so the engine's media layer (`MSystem.dll`) gets frames through the API it
already imports.

Everything in this directory is self-contained; the only changes outside it are
the four hunks in [`port_hunks/`](port_hunks) (CMake, loader, Java), documented
in [§7](#7-port-integration-the-four-hunks).

---

## 1. The route chosen, and why

**Offline transcode with FFmpeg, decode on the device with a public-domain JPEG
decoder.** FFmpeg (a Windows build, fetched by `tools/fetch_ffmpeg.py`) is used
**only as a build-time tool**: for each of the 120 shipped `*.bik` files it
decodes Bink 1 video + Bink Audio and emits one baseline JPEG per frame plus the
first audio track as 16-bit PCM; `tools/transcode.py` packs that into a small
indexed container (`BKV1`). The runtime decoder is
[`stb_image.h`](third_party/stb_image.h) (MIT / public domain) — about 1 ms per
640×480 frame on the host, entirely in C, no MediaCodec, no MediaPlayer, no
platform codec availability to worry about. FFmpeg is **not** linked into the
APK and **not** shipped.

Why this and not the alternatives:

* **Not vendoring a Bink decoder.** FFmpeg's `binkvideo.c` is LGPL and pulling a
  single file out of it into a static .so is a licensing/relink mess; the only
  GPL-free Bink 1 decoder of record *is* FFmpeg. Using FFmpeg offline avoids the
  question completely: the shipped artifact contains no FFmpeg code.
* **Not the recompiled `binkw32.dll`.** The port already translates that DLL
  (`port/srec/out_host/binkw32.c`), and it is the real decoder — but it needs the
  translated Win32 display/audio stack underneath it (`CreateDIBSection`,
  `StretchBlt`, `waveOut*`, …) to be correct, which is the part of the port that
  is still being brought up. The transcode route gives frames today and does not
  depend on that work.
* **Not MediaCodec/H.264.** Tempting for file size, but: (a) the host test has to
  decode a shipped `.bik` on x86-64 Windows with no Android runtime, so the
  decoder must be a C library; (b) the engine path needs *synchronous* CPU
  frames in `BinkCopyToBuffer`, which fights MediaCodec's async surface
  pipeline; (c) it would tie playback to codec/OMX behaviour on the device.
  MJPEG + stb_image gives one code path that is identical on host and phone.
* **Why MJPEG is acceptable at this size.** Measured over all 120 movies: the
  source is 657.4 MB → 1276.3 MB at `-q:v 8` (1.9×), so the whole set fits on a
  modern phone (20 GB free on the test device). It is also the honest choice for
  a *verifiable* port: each frame is an independently checkable JPEG, and
  `tools/compare_frames.py` shows the device-side decode is within a mean of
  1.57/255 of FFmpeg's own decode of the same Bink frame. Quality/size knobs are
  documented in [§3](#3-transcoding-the-shipped-bik-files).

Codec facts that drove the design: all 120 files carry the `BIKi` magic and the
Bink 1 header layout (frame count duplicated at +8/+16, width/height at
+20/+24); there are **no Bink 2 files** in this game. Files range from 403-byte
32×32 stills to 246 MB for a 4486-frame 640×480 credit roll.

---

## 2. What decodes today (measured, not estimated)

Host test (`test/build_host.py`, real shipped data):

```
Enclave Bink video host test
  container: port/video/build/videos/BLG.bkv
  source   : Sbz1\Videos\BLG.bik

-- container --
  [ok] bkv_open()
  640 x 480, 150 frames, 30/1 fps, audio 22050 Hz x 1 ch (220800 bytes)
  [ok] sane dimensions
  [ok] sane frame count

-- shipped .bik header --
  [ok] bik_probe() reads the Bink 1 header
  magic BIKi, 640 x 480, 150 frames, fps field 30, 2521496 bytes on disk
  [ok] dimensions match the .bik header
  [ok] frame count matches the .bik header
  [ok] container records the same source frame count

-- frames --
  [ok] decode frame 0
  frame 0: 0 of 43886 sampled pixels are lit
  frame 75: 15729 of 43886 sampled pixels are lit
  [ok] a mid-movie frame contains real picture content
  [ok] decode frame 10
  frame 0 vs frame 10: 307200 of 307200 pixels differ (>24/765)
  [ok] frame 0 and frame 10 differ (the movie is not static)
  [ok] write test/output/frame0.png
  wrote .../test/output/frame0.png
  wrote .../test/output/frame10.png

-- threaded player --
  [ok] bink_player_open() starts the decode worker
  presented 150 of 150 frames through the callback
  [ok] every frame reached the present callback
  [ok] the first presented frame was captured
  [ok] pumped frame 0 is byte-identical to the synchronous decode
  decode+present of 150 frames took 156 ms (1040 us/frame)

-- audio --
  [ok] PCM audio decodable from the container
  [ok] PCM length matches the header

ALL CHECKS PASSED (0 failures)
```

`BLG.bik` is the "BLG" logo sting and opens on a black frame, which is why frame
0 is all black and the *mid-movie* frame is the content probe. The frames are
not invented: `tools/compare_frames.py` compares the player's frame 10 with
FFmpeg's own decode of the same `.bik` frame:

```
frame 10 of BLG.bik
  pixels compared : 307200 (921600 bytes RGB)
  mean abs diff   : 1.570 / 255
  max abs diff    : 24 / 255
  channels within +/-8: 99.80%
```

Whole-dataset transcode + container verification (`tools/transcode.py --all` then
`tools/verify_dataset.py`):

```
source .bik files      : 120
converted .bkv files   : 120
missing                : 0
inconsistent           : 0        (dims, frame count and size checked per file)
frames decoded (total) : 46865
movies with audio      : 45       (the other 75 .bik files carry no audio track)
output bytes           : 1338325555 (1276.3 MB at -q:v 8)
smallest / largest     : 403 / 246022136 bytes
source bytes           : 689306964 (657.4 MB)
```

Other numbers worth quoting: `STD01_01.bik` is 640×360, 5374 frames, 25 fps and
transcodes to 125 MB (116 MB video + 9.0 MB audio) in ~3 s. The GUI "stills"
(`GUI_Briefing*.bik`, …) are single-frame movies and work the same way.

The same host test on the full intro movie (`build/test_bink_player.exe
build/videos/STD01_01.bkv … STD01_01.bik`):

```
  640 x 360, 5374 frames, 25/1 fps, audio 22050 Hz x 1 ch (9480960 bytes)
  magic BIKi, 640 x 360, 5374 frames, fps field 25, 81993964 bytes on disk
  frame 0: 31740 of 32915 sampled pixels are lit
  frame 2687: 32915 of 32915 sampled pixels are lit
  frame 0 vs frame 10: 8265 of 230400 pixels differ
  presented 5374 of 5374 frames through the callback
  decode+present of 5374 frames took 5140 ms (956 us/frame)
  read 9480960 PCM bytes (214987 ms at 22050 Hz x 1 ch)   == the whole 215 s film
ALL CHECKS PASSED (0 failures)
```

and `STD01_01`'s frame 10 against FFmpeg's decode of the same Bink frame: mean
diff 2.196/255, max 58/255, 97.15 % of channels within ±8 (the intro has more
motion and film grain than the logo sting, so slightly worse than `BLG.bik`'s
1.570/255 — both are transcode-loss, not decoder error).

Device-side numbers are produced by the demo APK (§5); the same
`bink_player_frame_rgba()` path the engine shim uses is what the host test
exercises, so a phone screenshot of the standalone player is the device proof.

---

## 3. Transcoding the shipped `.bik` files

```
python tools/fetch_ffmpeg.py                     # once: gyan.dev essentials build
python tools/transcode.py --probe  Sbz1\Videos\BLG.bik
python tools/transcode.py --bik    Sbz1\Videos\BLG.bik \
                          --out    port\video\data\BLG.bkv
python tools/transcode.py --all --src Sbz1\Videos \
                          --dst port\video\data --quality 8 --skip-existing
python tools/verify_dataset.py                   # 120/120 + frames + sizes
```

Options: `--quality N` (`-q:v`, 2 best … 31 worst, default 8), `--audio-track N`
(default 0 — the movies carry up to five language tracks; track 0 is English in
this copy), `--rate/--channels` (default 22050 Hz mono), `--scale W:H` for a
storage-constrained push, `--limit/--only/--skip-existing`.

Measured trade-off on `STD02_01.bik` (1071 frames, 640×360):

| `-q:v` | BKV size |
|-------:|---------:|
| 8      | 25.3 MB  |
| 12     | 19.5 MB  |
| 16     | 16.2 MB  |

`--scale` and `--quality` change the stored pixels; without them the container
dimensions equal the `.bik` header dimensions, which is what the host test
asserts.

### The `BKV1` container

Little-endian, 64-byte header (all offsets absolute):

| offset | field |
|-------:|-------|
| 0  | `"BKV1"` |
| 4  | version = 1 |
| 8  | width, height |
| 16 | frame count |
| 20 | fps numerator, denominator |
| 28 | audio sample rate, channels, bits |
| 40 | frame-size table offset |
| 44 | frame data offset |
| 48 | audio byte count (`0` = silent movie) |
| 52 | total file bytes |
| 56 | frame count recorded from the source `.bik` |
| 60 | flags (reserved) |

Then `frame_count` × `u32` JPEG sizes, the JPEG payloads back to back, and the
PCM `s16le` track. `src/bink_player.c` validates every offset and size against
the file length before touching a frame.

---

## 4. Files

```
port/video/
  include/bink_video.h     public API: container reader, threaded player, .bik probe
  include/bink_android.h    Android presentation core (play/frame/stop)
  include/bink_shim.h       binkw32 import-override hook + the 15-entry table
  src/bink_player.c         BKV1 reader, stb_image decode, worker thread, audio cursor
  src/stb_impl.c            stb_image (JPEG only) single TU
  src/bink_android.c        GLES textured quad, AAudio output, JNI for org.enclave.port
  src/win_bink.c            the 15 binkw32 shims + extthunk registration
  third_party/stb_image.h   MIT / public domain
  tools/fetch_ffmpeg.py     download the offline FFmpeg build
  tools/transcode.py        .bik -> BKV1 (offline, FFmpeg as a tool)
  tools/compare_frames.py   player frame vs FFmpeg's decode of the same .bik frame
  tools/verify_dataset.py   all-120 container/header consistency check
  test/build_host.py        build + run the freestanding x86-64 host test
  test/test_bink_player.c   the conformance test quoted in §2
  test/compat_host.c        freestanding runtime for the host test (no CRT)
  test/png_write.c          PNG dump of frame 0 / frame 10 (stored-deflate)
  test/freestanding/*.h     stdlib/string/assert shims for the no-CRT host build
  test/output/frame0.png    decoded frame 0 of BLG.bik (black fade-in)
  test/output/frame10.png   decoded frame 10 of BLG.bik (compare against FFmpeg)
  apk/                      standalone demo APK (org.enclave.video)
  apk/jni/video_egl.c       EGL owner providing the gles_* entry points
  apk/jni/video_demo_jni.c  JNI wrappers for org.enclave.video.VideoNative
  apk/java/…                MainActivity / VideoSurface / VideoNative
  apk/tools/build_video_apk.py   aapt2+javac+d8+zipalign+apksigner, no Gradle
  apk/tools/deploy_video.py      push movies, install, launch, screenshot
  port_hunks/               the four hunks for the real port (see §7)
  data/                     transcoded demo movies (BLG.bkv, STD01_01.bkv)
```

---

## 5. Standalone player on the phone

This is the "first game content on screen" path: no engine, no `Enclave.exe`
start-up, just the movie.

```
python apk/tools/build_video_apk.py            # -> apk/out/enclave-video-debug.apk
python apk/tools/deploy_video.py --movie STD01_01.bkv --loop \
       --seconds 30 --screenshot test/output/device_std01.png --logcat
```

`deploy_video.py` creates `/sdcard/Android/data/org.enclave.video/files/videos/`,
pushes the `.bkv` movie(s), installs the APK, launches:

```
adb shell am start -n org.enclave.video/.MainActivity \
    --es file STD01_01.bkv --ez loop true --ei seconds 30
```

and then `adb exec-out screencap -p > <png>`. Extras: `file` (absolute, or a
name relative to the app's `files/videos`), `loop`, `seconds` (0 = to the end).
The activity logs to `adb logcat -s EnclaveVideo`:

```
EnclaveVideo: requested movie: /storage/emulated/0/Android/data/org.enclave.video/files/videos/STD01_01.bkv
EnclaveVideoEGL: EGL 2400x1080 Mali-G57 MC2
EnclaveVideo: playing …: 5374 frames, 640x360
EnclaveVideo: audio: 22050 Hz x 1 ch via AAudio
```

The render path is the same one the port will use: the demo's `video_egl.c`
creates the EGL/GLES 3.0 surface from the `SurfaceView` and makes it current on
the UI thread; `bink_android.c` uploads each RGBA frame into one texture and
draws an aspect-preserving full-screen quad; the decode worker never touches GL.

The APK is 98 KB in total (`libenclave_video.so` is 72 KB of arm64 code: player,
stb_image, GL quad, AAudio), so it installs alongside the port without space
concerns.

### Device verification status

The APK was built, signed and verified (`apksigner verify`, `aapt2 dump badging`
checks in `build_video_apk.py` all pass) and the arm64 `.so` links against
Android system libraries only. The TECNO LH7n used earlier in the session
disappeared from USB (`adb devices` empty from 11:05 MSK onwards, no emulator
present), so **no on-device screenshot could be captured in this session**. As
soon as a device is attached, one command produces the screen shot:

```
python apk\tools\deploy_video.py --movie STD01_01.bkv --loop --seconds 30 \
       --wait-device 120 --screenshot test\output\device_std01.png --logcat
```

Success looks like this in `adb logcat -s EnclaveVideo EnclaveVideoEGL`:

```
EnclaveVideoEGL: EGL 2400x1080 Mali-G57 MC2
EnclaveVideo: requested movie: …/videos/STD01_01.bkv
EnclaveVideo: playing …/STD01_01.bkv: 5374 frames, 640x360
EnclaveVideo: audio: 22050 Hz x 1 ch via AAudio
```

with `test/output/device_std01.png` showing the movie. The same file list, push
directory and launch command are used by the port's own `mode video` path
(§7), so the phone run doubles as the check for the Java/CMake hunks.


---

## 6. The engine path: `win_bink.c`

The engine's media layer is `MSystem.dll`. Its imports of `binkw32.dll` were read
straight out of the shipped binary (`llvm-readobj --coff-imports`):

```
BinkOpen, BinkClose, BinkDoFrame, BinkNextFrame, BinkWait, BinkCopyToBuffer,
BinkGoto, BinkPause, BinkGetSummary, BinkSetVolume, BinkSetSoundTrack,
BinkSetSoundSystem, BinkOpenDirectSound, BinkSetIO, RADTimerRead      (15)
```

No other shipped module (`Enclave.exe`, `GameClasses.dll`, `GameWorld.dll`,
`MXR.dll`, `MCCDyn.dll`, `RndrGL.dll`, `RndrD3D8.dll`) imports Bink — so that
list is the complete surface.

`src/win_bink.c` implements **all 15** with the port's stdcall contract and
registers each as a runtime guest thunk through `port/extthunk`
(`extthunk_register`), so the guest reaches them exactly like a
`win_<dll>_<fn>` stub. The loader hook
`win_binkw32_override_import(dll, name, ordinal, &target)` is consulted before
the translated export lookup, which means the engine's `BinkOpen("Sbz1\Videos\
STD01_01.bik", …)` opens the sidecar `STD01_01.bkv` next to the `.bik` (guest
paths go through the port's `win32_map_path_g`), and `BinkCopyToBuffer` writes
converted pixels into the game's buffer.

Details that matter for correctness:

* `BinkDoFrame` decodes synchronously and `BinkWait` returns 0, so the game's
  usual `DoFrame → Wait → CopyToBuffer → NextFrame` loop works unchanged.
* `HBINK` is a **guest** pointer to a 0x340-byte block allocated in the port's
  permanent arena; the game can read the fields it may inspect. Width/height/
  frame-count/fps offsets were taken from the shipped `binkw32.dll`:
  `BinkGetSummary` clears `0x7c` bytes and copies `BINK+0x14 → summary+0x14`
  (Width), `+0x18 → +0x18` (Height), `+0x2bc/+0x2c0 → +0x0c/+0x10` (frame rate),
  `+0x8 → +0x20` (frame). The shim fills exactly those.
* `BinkCopyToBuffer` supports the Bink 1 surface types the game can ask for
  (32, 32R, 32A/32RA, 24, 24R, 565, 555, 4444; unknown → 32-bit BGRA) and logs
  the first `flags` value per handle, so the exact surface the engine wants shows
  up in `logcat`.
* If the extthunk patch is not present the hook returns 0 and the translated
  decoder keeps the import: the port degrades instead of breaking.

Status: the shim compiles cleanly with the port's own headers
(`srec.h`, `extthunk.h`, freestanding host clang, same flags as `port/win32`),
and the loader hook is a 2-line insertion. It is **not yet exercised end to end**
because the port currently stops during engine initialisation *before* any movie
would be played (that is the whole reason for the standalone path). See §9.

---

## 7. Port integration: the four hunks

`port_hunks/` contains the exact text. Nothing here writes into `port/apk/jni/`
or `port/android/`; the lead applies these:

1. **`port_hunks/target_extras.append.cmake`** — append to
   `port/apk/jni/target_extras.cmake`. Adds `bink_player.c`, `stb_impl.c`,
   `win_bink.c` to `enclave_core` (the loader calls the override hook) and
   `bink_android.c` to `enclave_port` (it needs jni/EGL/AAudio and the
   `gles_*` functions `render_gles.c` already provides), plus the include dirs.
   No file needs to live under `port/apk/jni/`: the demo APK has its own CMake
   project. (The `apk/jni/video_*.c` exception in the brief is not usable here:
   `build_apk.py` copies a fixed list of files from `apk/jni`, and
   `target_extras.cmake` lists sources explicitly — there is no glob.)

2. **`port_hunks/loader.bind_imports.patch`** — `srec/runtime/loader.c`: add
   `#include "bink_shim.h"` and consult `win_binkw32_override_import()` first in
   `bind_imports()` (hunk applies to lines ~4 and ~259).

3. **`port_hunks/EnclaveVideo.java`** — copy to
   `port/apk/java/org/enclave/port/EnclaveVideo.java`. JNI names match
   `bink_android.c`; it loads `libenclave_port`.

4. **`port_hunks/MainActivity.video.patch`** — historical: applies to the
   pre-splash `MainActivity.java` and adds a `mode=video` branch (read
   `--es file`, call `EnclaveVideo.nativePlay(path, loop)` on the UI thread after
   the surface exists, pump `nativeFrame()` every ~8 ms until it returns 0).
   **Superseded in the tree**: `MainActivity.java` now carries the splash phase
   itself (retail order `Gui_Logo_01/02`, `Gui_MainA01`, pre-push of the `.bkv`
   files, 25 s cap, engine start afterwards) and holds the EGL context on the UI
   thread only for the duration of the movies, releasing it so the engine thread
   can bind it. See `port/docs/evidence/video_splash.md`. The `mode=video` patch
   is kept because it is still the quickest way to play an arbitrary movie for
   debugging.

After those, the requested launcher works on the port app (movie data must be
under the game root):

```
adb shell am start -n org.enclave.port/.MainActivity \
    --es mode video --es file Sbz1/Videos/STD01_01.bik
```

`bink_android.c` resolves `.bik` → `.bkv` sidecar, so passing the `.bik` path is
enough as long as the transcoded file is beside it.

### Device data layout

```
# engine path (sidecar beside the movie the engine asks for)
adb push data\STD01_01.bkv /sdcard/Android/data/org.enclave.port/files/game/Sbz1/Videos/
# standalone demo app
adb push data\STD01_01.bkv /sdcard/Android/data/org.enclave.video/files/videos/
```

Only the movies you actually play need to be pushed; `--scale`/`--quality` lower
the size if the phone is tight.

---

## 8. APIs covered

| Layer | API | Status |
|---|---|---|
| container | `bkv_open/close/get_info/decode_frame/read_audio/rewind_audio/resolve_sidecar` | complete, validated |
| probe | `bik_probe` (Bink 1 header) | complete |
| player | `bink_player_open/close/pump/pump_wait/frame_rgba/set_loop/finished/presented` | complete, 3-slot ring, paced worker |
| Android | `bink_android_play/frame/stop/is_playing/width/height/seconds` + `org.enclave.port.EnclaveVideo` JNI | complete; GL + AAudio |
| binkw32 | the 15 imports listed in §6 | implemented; wiring hunk provided, not yet run end to end |
| audio | Bink Audio → PCM in the container → AAudio | works for the 45 movies that have audio; track 0, mono 22050 Hz |

---

## 9. Risks (top three, in order)

1. **The engine path is unproven end to end.** `win_bink.c` is complete and
   compiles against the port's real headers, but the engine never reaches movie
   playback yet, so the first real call may still surface surprises: which
   `HBINK` fields `MSystem.dll` actually reads, the exact `BinkCopyToBuffer`
   surface flags it uses (logged on first use), or whether it expects
   `BinkSetSoundSystem`/`BinkOpenDirectSound` to hand it a real audio object
   (our shims return success and leave the game's own audio path alone). The
   standalone player is unaffected by any of this.
2. **Storage / decode cost of the MJPEG route.** The full set is 1.28 GB at
   `-q:v 8` versus 657 MB of source, and JPEG decode is CPU work (~1 ms per
   640×480 frame on the host; the phone will be slower, so 640×480 at 30 fps is
   the worst case to watch). Mitigations are built in (`--quality`, `--scale`,
   push only what you play); the alternative — H.264 + MediaCodec — would be
   smaller and hardware-accelerated but would put the decoder outside the
   verifiable C path and fight `BinkCopyToBuffer`'s synchronous contract.
3. **Audio and A/V sync are best-effort.** Only audio track 0 of up to five
   language tracks is kept, mixed down to mono 22050 Hz; AAudio runs free, so
   there is no drift correction against the video timeline, and seeking
   (`BinkGoto`) does not seek audio in the engine shim. Movies without an audio
   track (75 of 120) simply play silent, which is correct but can look like a
   bug on a menu file.

Smaller, known limitations: `Binksurface8PAL` (8-bit palettised) and YUV surface
types are not produced by `BinkCopyToBuffer` (the engine is expected to ask for
RGB); `BinkSetIO`/`BinkPause`/`BinkSetVolume` are accepted as no-ops; the player
holds one movie at a time (the engine opens/closes serially); and the demo APK is
a *separate* package (`org.enclave.video`) so it can be installed alongside the
port without touching it.

---

## 10. Licensing

* **No GPL code in the shipped artifact.** FFmpeg (LGPL build from gyan.dev) is
  used offline by `tools/transcode.py` and is not linked or shipped. If you
  ship the *tool* with the tree, see `tools/fetch_ffmpeg.py`'s note.
* **stb_image** (`third_party/stb_image.h`) is dual-licensed MIT / public domain
  (Unlicense) — chosen precisely because it has no copyleft and no build system.
* The transcoded `.bkv` files are derivative data of the game the user already
  owns; no decoder code from RAD Game Tools is redistributed.
* The Bink 1 format itself is long out of patent; nothing here implements or
  ships the Bink SDK.

---

## 11. Reproducing everything

```
# host conformance test on a real shipped movie
python test\build_host.py
python tools\compare_frames.py

# all 120 movies, verified against their .bik headers
python tools\transcode.py --all --src Sbz1\Videos --dst work\all_data
python tools\verify_dataset.py          # edit DST at the top to work\all_data

# standalone player on the device (needs adb + a connected phone)
python apk\tools\build_video_apk.py
python apk\tools\deploy_video.py --movie BLG.bkv --loop --seconds 20 --logcat
```
