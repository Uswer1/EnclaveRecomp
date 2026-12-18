# Building and running

> **You need your own legally obtained copy of Enclave.** No game files are included here.
> These instructions describe how the developer's builds are produced. The build scripts are
> Windows-oriented and were exercised only on the author's machine/toolchain; treat them as a
> reproducible starting point, not a turnkey installer. **A clean-clone build has not been
> re-verified for publication.**

## 1. Prerequisites

### Game data (your copy)

The original **Enclave** (2002, PC; the GOG re-release was used) with its files placed in the
**repository root** (next to `port/`):

```
<repo root>/
  Enclave.exe        MSystem.dll   MCCDyn.dll   MXR.dll   RndrGL.dll   RndrD3D8.dll
  binkw32.dll        Sbz1/GameClasses.dll       Sbz1/GameWorld.dll
  Sbz1/              (worlds, textures, audio banks, videos, registry, fonts, ...)
  options.cfg        (optional, the game's own config)
```

The build scripts load `Enclave.exe` and the DLLs from `os.path.dirname(port/)` (= repo root).
`port/apk/tools/gen_arm64.py` also falls back to a staged copy in `port/stage/Enclave` if present
(not shipped). All game files are covered by `.gitignore` and must stay untracked.

### Host harness (Windows)

- Windows 10/11 x64.
- Python 3.12+ with **Capstone 5.0.9** (`pip install capstone`); the rest of the translator/build
  code is standard library.
- Clang and `ld.lld` from **Android NDK r28c** (`28.2.13676358`), used with
  `--target=x86_64-pc-windows-msvc`.
- Windows SDK import libraries (UM x64; the scripts default to
  `C:\Program Files (x86)\Windows Kits\10\Lib\10.0.19041.0\um\x64`).

Environment overrides in `port/srec/build_fast.py`:

| variable | meaning |
|---|---|
| `ENCLAVE_NDK_BIN` | directory containing the NDK `clang.exe` / `ld.lld.exe` |
| `ENCLAVE_SDK_LIB` | directory containing `kernel32.lib`, `user32.lib`, ... (UM x64) |
| `BUILD_JOBS` | compile jobs (default 6) |
| `SREC_PERF_BUILD` | `1` (default) builds the profiling harness; `0` builds a clean release harness |
| `SREC_OPT` | optimisation level for generated translation units (default `-O1`) |
| `SREC_NO_INLINE_FAST` | `1` disables the inline memory/flag fast paths |
| `SREC_NO_BINK_SHIM` | `1` links the recompiled original `binkw32` instead of our video shim |

### APK (Android arm64)

- JDK 17 (the script looks for `port/toolchain/jdk*`; `JAVA_HOME` is the fallback).
- Android SDK with platform `android-35` and build-tools (`aapt2`, `d8`, `zipalign`, `apksigner`,
  `android.jar`), CMake and Ninja (SDK or NDK copies).
- Android NDK r28c (`android.toolchain.cmake`, arm64-v8a).
- Python 3.12+ with Capstone.
- The scripts look under `port/toolchain/` by default: `port/toolchain/jdk*`,
  `port/toolchain/sdk/` (with `platforms/`, `build-tools/`, `ndk/28.2.13676358/android-ndk-r28c/`).
  Override with `ENCLAVE_TOOLCHAIN`, `ANDROID_SDK_ROOT`/`ANDROID_HOME`, `ANDROID_NDK_HOME`,
  `JAVA_HOME` (see `port/apk/tools/build_apk.py`). The toolchain itself is **not** in this repo.

### Video transcoding

- FFmpeg/ffprobe (Bink 1 decoder), used **offline only**; not linked or shipped. Get a build with
  `python port\video\tools\fetch_ffmpeg.py` (Windows essentials build) or pass `--ffmpeg PATH`.

## 2. Host harness build

From the repository root:

```bat
python port\srec\build_fast.py
```

- First run translates the nine modules into `port/srec/out_gen/` and compiles everything into
  `port/srec/out_host/` (translation of all modules takes ~10+ minutes; later runs are
  incremental). `--regen` forces a re-translation, `--clean` drops objects and the executable.
- Output: `port/srec/out_host/enclave_recomp_x64.exe` (a console harness, not a windowed game).
- The host harness is the fast iteration / logging environment. It uses the GLES compatibility
  layer with a diagnostic/software path and can capture frames; it is not a playable target and
  its timing differs from the phone.
- Use `SREC_PERF_BUILD=0` for clean fps numbers (the default adds profiling hooks).

Run experiments with the helper scripts (they write logs under `port/work/`, which is git-ignored):

```bat
python scripts\host_any_test.py 170 host_run.txt
:: retail boot / custom start:
set HOST_START=initcampaign 1
python scripts\host_any_test.py 170 host_retail.txt
:: auto-join a level:
set HOST_JOIN=cmd2 spectator, 0; cmd joingame
python scripts\host_any_test.py 170 host_join.txt
```

`scripts/host_any_test.py` passes `SREC_CONSOLE_CMD`, `SREC_JOIN_CMD`, `SREC_JOIN_DELAY_MS`,
`SREC_HOT_PROBES=0`, `SREC_DS_TRACE=0` etc.; `scripts/host_input_test.py` and
`scripts/host_campaign_test.py` are presets for input and campaign-class experiments. Logs are the
primary evidence; look for `rchain #1`, `gl-census`, `appstate`, `loadgate`, `frames=` and any
`fault`/`unmapped`/`halt` lines.

## 3. Android APK build

From the repository root:

```bat
python port\apk\tools\build_apk.py
```

Pipeline (`port/apk/tools/build_apk.py`):

1. `gen_arm64.py` — translate the nine modules to `port/srec/out_arm64/*.c` + `srec_all.h` +
   `func_table.c` (resumable per module; ~20 min first time; `--skip-gen` reuses an existing tree,
   `--force-gen` re-translates; also usable with `--module NAME` / `--check`).
2. NDK CMake + Ninja — build `port/apk/build/native/libenclave_port.so` (`arm64-v8a`,
   `-DANDROID_PLATFORM=android-26`, Release).
3. `javac` (Java 17) → `d8` → `classes.dex`.
4. `aapt2` compile/link → manifest + resources; add `classes.dex` and the `.so`.
5. `zipalign`, `apksigner` with a debug keystore generated in `port/apk/build/debug.keystore`
   (alias `androiddebugkey`, password `android`; **development only**).
6. Verification: APK entries, `apksigner verify`, `aapt2 dump badging`, ELF AArch64 and
   `DT_NEEDED` only Android system libraries.

Output: `port/apk/out/enclave-port-debug.apk` (debug-signed). Useful flags: `--clean`,
`--skip-gen`, `--force-gen`, `--check`, `--check --apk path`, `--jobs N`.

**Known environment quirk:** the bundled Ninja 1.10.2 stalled before spawning compilers in the
author's environment. Two helper scripts work around it using commands saved from
`ninja -t commands` and a manual link/package step:

```bat
:: after generating port/apk/build/native (e.g. via cmake -S ... -B ... -G Ninja):
::   cd port\apk\build\native && <ninja.exe> -t commands > ..\..\..\work\ninja_commands.txt
python scripts\run_native_manual.py          :: all compile commands + 2 link steps
python scripts\rebuild_native_one.py 8 24 55 :: selected object indices + link
python scripts\package_apk_manual.py         :: javac/dex/aapt2/sign/verify using the built .so
```

These helpers expect `port/work/ninja_commands.txt` (override with `ENCLAVE_NINJA_COMMANDS`) and
the native build tree in `port/apk/build/native`. On a normal NDK installation `build_apk.py`'s
own CMake/Ninja stage should just work; if it does not, `port/apk/README.md` documents the stages.

### APK install, data and markers (development workflow)

The APK contains **no game data**. For development:

```bat
adb install -r port\apk\out\enclave-port-debug.apk
:: grant the development-only all-files permission (needed for adb-pushed data):
adb shell appops set org.enclave.port MANAGE_EXTERNAL_STORAGE allow
```

Game data goes into the app's external files directory
`/sdcard/Android/data/org.enclave.port/files/game/` (`Enclave.exe`, `*.dll`, `Sbz1/...`). You can
push it with `adb push` (for ~2 GB the author's scripts pushed to `/data/local/tmp` and copied with
`run-as`/`cat`), or place the files there with a file manager. The app resolves guest `C:\...`
paths against that root. **Do not use the old `adb shell cat > file` streaming push for large
files** — it truncated the movie files in testing; verify sizes/checksums after copying.

Movie sidecars: the engine opens `.bik` movies; our Bink shim plays a `.bkv` next to each `.bik`
(or under `<game root>/port/video/data/<stem>.bkv`; host also honours `SREC_BINK_DATA`). Transcode
them offline first:

```bat
python port\video\tools\fetch_ffmpeg.py                      :: once (downloads FFmpeg; not shipped)
python port\video\tools\transcode.py --all --src Sbz1\Videos --dst port\video\data --quality 8
```

Then deploy the resulting `.bkv` files to the device next to the `.bik` files (e.g.
`.../files/game/Sbz1/Videos/`) or under `.../files/game/port/video/data/`. The `.bkv` files are
game-derived media: **never commit them** (git-ignored). Many movies (menu hover/backdrop, intros,
campaign) need a sidecar; a missing `.bkv` falls back to a header-only stub (no frames) or fails
the open.

Markers (files in the app's `files/` directory, e.g. `adb shell run-as org.enclave.port touch
files/srec_retail_menu`):

| marker | effect |
|---|---|
| `srec_retail_menu` | boot the engine's own front-end (`initcampaign 1`) instead of the Java port menu; the author's device tests use this |
| `srec_wide_off` | force 16:9 (1280×720) instead of the 21:9 client |
| `srec_hot_probes` | enable per-block diagnostic probes (slow; debug only) |
| `srec_dsound_trace` | trace DirectSound calls (off by default on Android) |
| `srec_fb_dump` / `srec_fb_off` | framebuffer capture on/off |

Device test helpers: `scripts/device_world_test.py` (port-menu path: installs the APK, clears
`srec_retail_menu`, keeps `srec_input_touch`, taps through the port menu, streams logcat, takes
screenshots, optionally `--input-test`, restores the retail marker and force-stops) and the
author's retail-flow scripts (not shipped; described in the development notes). `ADB` is resolved
from `$ADB`, `PATH`, or `ANDROID_SDK_ROOT`/`ANDROID_HOME`. The phone is **not** needed to build.

## 4. Tests and component builds

Small self-tests exist for the layers (they mostly compile on Windows against the same NDK
clang/Windows SDK and hard-code `port/toolchain` paths unless patched):

| layer | build/test entry |
|---|---|
| GLES compatibility | `python port\gles\test\build_test.py` |
| Audio (mixer, dsbridge, stb_vorbis, XWC) | `python port\audio\build.py` (writes `port/audio/test/output/*.wav`) |
| Video player (BKV/stb_image) | `python port\video\test\build_host.py` (writes decoded PNGs) |
| COM / DirectInput / DirectSound shims | `python port\com\test\build_test.py` |
| Extended thunks / GL extension layer | `python port\extthunk\test\build_test.py` |
| SEH / C++ EH | `python port\seh\test\build_test.py` |
| Data-format parsers | `python port\formats\tests\test_formats.py` (needs `ENCLAVE_ROOT`/`Sbz1`; analyses your data only) |

The real verification is host runs (logs/`fb-capture`) and device runs (logcat + screenshots);
both are manual. There is no CI.

## 5. Data-format tools (optional)

`port/formats/` contains readers for the game's containers (`xtc.py` textures, `xwc.py` audio
banks, `xrg.py` registry/UI, `xmd.py` models, `xw.py` worlds, `xsa.py` animations, `xtx.py`,
`mosdf.py`) and `dump_tool.py`. They read **your** files and are useful for analysis; see
`port/formats/FORMATS.md`. No game data is included.

## 6. Limitations and troubleshooting

- **Paths:** the scripts in `port/` are path-relative to the repo layout, but several helper
  scripts (`port/audio/build.py`, `port/audio/tools/device_audio_check.py`, `port/gles/test/...`,
  `port/video/test/...`, `port/com/test/...`, `port/seh/test/...`) still assume the author's
  `port/toolchain` layout or Windows SDK path; set the environment overrides where offered or
  edit the constants.
- **Clean clone:** the toolchain, game copy, generated code, `.bkv` and work directories are not
  in git; the first build is therefore a cold start (translation ~10–20 min; generated trees are
  large). A clean-clone build was not re-tested before publication.
- **Host is Windows-only** in practice (MSVC target via clang + Windows SDK libs + Windows API
  headers in the shim design). Linux/macOS host builds are untested.
- **Stale objects:** if a rebuild seems to do nothing, delete the relevant object/`.so`/exe and
  rebuild. `build_fast.py --clean` and `build_apk.py --clean` wipe the build trees.
- **Phone requirements:** arm64-v8a, OpenGL ES 3.0+, Android 8.0+ (minSdk 26); tested only on
  Android 12 / Helio G99 / Mali-G57.
- **Do not commit** game data, `.bkv`, generated code, APKs, toolchain, logs, saves or keys.
  `.gitignore` covers the usual paths; run `python make_repo.py --check` before pushing.
- If you only want to read about the project: see [README.md](README.md), [STATUS.md](STATUS.md),
  [ARCHITECTURE.md](ARCHITECTURE.md), [ROADMAP.md](ROADMAP.md) and [docs/TECHNICAL_NOTES.md](docs/TECHNICAL_NOTES.md).
