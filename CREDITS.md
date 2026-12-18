# Credits

## The project

This is an unofficial, volunteer research experiment: an attempt to statically recompile the 2002
PC game **Enclave** and run it on Android, with our own runtime and compatibility shims. It is not
a release and is not yet playable (see [STATUS.md](STATUS.md)). Contributions and analysis are
welcome — without game files or recompiled output in issues/PRs.

Work in this tree includes the x86→C static recompiler and runtime (`port/srec`), the Win32 /
DirectInput / DirectSound / COM / SEH shims (`port/win32`, `port/com`, `port/extthunk`, `port/seh`),
the OpenGL 1.1 → OpenGL ES 3 compatibility layer (`port/gles`), the audio layer (`port/audio`), the
Bink→BKV video path (`port/video`), the Android wrapper (`port/android`, `port/apk`), data-format
tools (`port/formats`) and the documentation.

## Third-party code and tools

Only the components below are third-party. Detailed license texts are in
[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).

- **stb_vorbis** v1.25 by Sean Barrett and contributors — Ogg Vorbis decoder, vendored unmodified
  in `port/audio/src/third_party/stb_vorbis.c`. Dual-licensed **MIT / public domain (Unlicense)**.
- **stb_image** v2.34 by Sean Barrett and contributors — JPEG/PNG image loader, vendored in
  `port/video/third_party/stb_image.h`. Dual-licensed **MIT / public domain (Unlicense)**.
- **Capstone** 5.0.9 — x86 disassembler used by the translator (`pip install capstone`). It is a
  **build-time dependency**, not vendored or distributed here. BSD-3-Clause.
- **FFmpeg** — used **only offline** as a build-time tool to transcode the user's own `.bik` movies
  to `.bkv` (`port/video/tools/transcode.py`, `fetch_ffmpeg.py`). FFmpeg is not linked into the
  port or included in this repository; if you fetch a build, it is under its own license (LGPL/GPL
  depending on the build). No FFmpeg code is in this repository or in the APK.
- **Android NDK / LLVM clang & lld**, **JDK**, **Android SDK build-tools** — build tools, not
  distributed here; used under their respective licenses.
- **Bink** is a video format/SDK by RAD Game Tools (Epic Games). No RAD SDK code is included. The
  `.bik` movies are assets of the game and are not included; our `win_bink.c` shim, BKV container
  and player are original implementations that behave like the parts of the `binkw32` API the
  engine imports. You transcode your own movies locally.

## References and inspiration

- [Reclave](https://github.com/LIFEfreedom/reclave) — used as a **reference for mapping** Enclave's
  game data and structures during analysis. No code from it is included here.
- [RaymanOriginsRecomp](https://github.com/XDanfr/RaymanOriginsRecomp) — the public README layout
  and wording of the legal/status sections were inspired by this project. It is a different
  recompilation project (Xbox 360 / XenonRecomp); no code is shared.
- The many people behind the open-source tools listed above.

## Enclave

**Enclave** (2002) was developed by **Starbreeze Studios** and published by **Swing! Entertainment /
Conspiracy Entertainment** and later rights holders. Enclave and related names are the property of
their respective owners. This project is **not affiliated with, endorsed by, or sponsored by** them.
Please buy the game.

## License

The project's own original code is licensed under the **MIT License** — see [LICENSE](LICENSE).
**GPL-3.0** is offered as an alternative for the project's own code if a copyleft/share-alike license
is preferred; the text is in [LICENSE-GPL-3.0.txt](LICENSE-GPL-3.0.txt). All third-party components
are compatible with either choice. How to switch is described in
[PUBLISH_INSTRUCTIONS.md](PUBLISH_INSTRUCTIONS.md) (Russian) and in the License section of
[README.md](README.md).

*If you are the maintainer publishing this repository and want your name/handle in the copyright
line, update `LICENSE` (and the lines above) before the first push.*
