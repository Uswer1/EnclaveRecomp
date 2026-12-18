# `port/` — source map

This directory holds the project's own code (the "port"). It mirrors the layout the build scripts
expect: the build treats the repository root as the game's install root (`GAME`) and this
directory as `PORT`. Game files, generated output, built APKs, the toolchain and work logs are
**not** here (and are git-ignored).

| path | what it is |
|---|---|
| `srec/` | **Static recompiler and runtime.** `srec.py` (Capstone-based x86 PE32 → C), `pe.py`, `fpu_translate.py`, `translate_extra.py`, `modules_info.py` (module list and load bases), `roots.txt` (explicit block roots), `mnemonics.*`; `build_fast.py` (host harness build + translation), `gen_*`/`stub_audit.py`/`coverage*.py` helpers; `runtime/` — `srec_core.c` (dispatcher, HLE, probes), `srec.h`, `fpu*.c/h`, `loader.c/h`, `mini.c`, `perf.c/h`, `host_main.c`, `host_libc.c`, `chkstk_x64.S`. |
| `gles/` | **OpenGL 1.1 → OpenGL ES 3 compatibility layer.** `src/gl_state.c`, `gl_shader_compat.c`, `gl_immediate.c`, `gl_texture.c`, `gl_device_gles.c`, `gl_context.c`, `gl_arbvp.c`, `gl_list.c`, `win_opengl32.c`, `win_gdi32.c`, `gl_png.c`; `include/`; `test/`; `tools/`. |
| `win32/` | **Win32 shim.** `src/kernel32.c`, `user32.c`, `os_port.c`, plus `gen_imports.py` / `maketest.py` / `test_win32.c`; `include/win32.h`, `win32_internal.h`, `surface_gate.h`; `Makefile`; `README.md`. |
| `com/` | **COM / DirectInput / DirectSound shims.** `src/win_dinput.c`, `win_dsound_head.c`, `com_guest.c`, `win_d3d8_head.c`; `include/com_guest.h`; `src/`; `test/`; `README.md`. |
| `extthunk/` | **Import thunking and GL extension layer.** `src/extthunk.c`, `win_gl_ext.c`; `include/`; `tools/`; `test/`; `README.md`. |
| `seh/` | **x86 SEH and MSVC C++ exception handling.** `src/seh.c`, `win_seh_stubs.c`, `msvc_cxx.cpp-exceptions.c`; `include/seh.h`; `tools/`; `test/`; `README.md`. |
| `audio/` | **Audio layer.** `src/audio_core.c`, `audio_platform.c`, `audio_android.c`, `audio_dsbridge.c`, `win_dsound.c`, `win_winmm.c`, `xwc_reader.c`, `third_party/stb_vorbis.c`; `include/`; `tools/`; `test/`; `build.py`; `README.md`. |
| `video/` | **Bink → BKV video path.** `src/win_bink.c`, `bink_player.c`, `bink_android.c`, `bkv_stub.c`, `stb_impl.c`; `include/`; `third_party/stb_image.h`; `tools/transcode.py`, `compare_frames.py`, `fetch_ffmpeg.py`; `test/`; `README.md`. No `.bik`/`.bkv` or FFmpeg binary is in the repo. |
| `android/` | **Frozen Android port surface.** `jni/platform_android.c` (startup, guest memory/threads, markers), `jni/render_gles.c` (EGL context/lifecycle, surface size), `jni/CMakeLists.txt` (staged and path-fixed by the APK build). |
| `apk/` | **Android envelope.** `AndroidManifest.xml`, `res/values/strings.xml`, `java/org/enclave/port/*.java` (`MainActivity`, `TouchGamepad`, `EnclaveInput`, `EnclaveNative`, `EnclaveSurface`, `EnclaveVideo`, `LevelCatalog`), `jni/input_android.c|h`, `port_fixups.h`, `target_extras.cmake`, `audio_demo.c`, `gl_demo.c`; `tools/build_apk.py`, `gen_arm64.py`; `README.md`. |
| `formats/` | **Game-data format readers** (analysis tools, no data): `xtc.py`, `xwc.py`, `xrg.py`, `xmd.py`, `xw.py`, `xsa.py`, `xtx.py`, `mosdf.py`, `dump_tool.py`, `FORMATS.md`, `tests/test_formats.py`. |
| `tools/` | A few general utilities: `peinfo.py`, `asset_stats.py`. |

## Notes

- **Component READMEs** (`gles/README.md`, `audio/README.md`, `apk/README.md`, ...) are the
  development write-ups of each layer. They are detailed and worth reading, but they are working
  notes: some refer to files under `port/work/` (the author's private logs/screenshots) that are
  not shipped, and a few predate the final layout (e.g. the Java file count in `apk/README.md`, or
  `port/toolchain` paths). Where a README and the code disagree, the code is authoritative. Root
  docs ([README.md](../README.md), [ARCHITECTURE.md](../ARCHITECTURE.md),
  [BUILD.md](../BUILD.md), [STATUS.md](../STATUS.md)) are kept current for publication.
- **Generated output is never committed:** `srec/out_gen/`, `srec/out_host/`, `srec/out_arm64/`,
  `srec/out/`, `apk/build/`, `apk/out/`, `port/work/`, `port/toolchain/`, `port/video/data/`,
  `*/build/`, `test/output/` are all ignored. They are derived from the game's executable/data and
  are large.
- **Third-party code:** `audio/src/third_party/stb_vorbis.c` (public domain / MIT) and
  `video/third_party/stb_image.h` (public domain / MIT), unmodified. See
  [../THIRD_PARTY_NOTICES.md](../THIRD_PARTY_NOTICES.md).
- **Our code vs. facts:** the tree contains our implementations plus facts about the original
  binaries (load bases, function/block boundaries via `roots.txt` and generated output, import
  names, HLE hook addresses and expected state, data-format descriptions). It contains no game
  code or assets.
- **Sanitisation for publication:** personal paths, device serials and the author's absolute paths
  were removed from the copied sources and docs; the build helpers moved to `../scripts/`. The
  original game copy, toolchain, logs and generated trees are excluded.
