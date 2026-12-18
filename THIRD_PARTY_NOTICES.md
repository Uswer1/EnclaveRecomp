# Third-party notices

This file lists third-party components referenced by or included in the repository, with their
licenses. Nothing here is game code or a game asset.

## Vendored source code

### stb_vorbis v1.25

- File: `port/audio/src/third_party/stb_vorbis.c` (unmodified; the license text is embedded at the
  end of the file).
- Author: Sean Barrett and contributors — <https://github.com/nothings/stb>.
- License: **dual-licensed — MIT License (Alternative A) or public domain / Unlicense
  (Alternative B)**. The full text, including both alternatives, is at the end of
  `stb_vorbis.c`; it is reproduced in summary here:
  - MIT: Copyright (c) 2017 Sean Barrett. Permission is hereby granted, free of charge, to any
    person obtaining a copy of this software and associated documentation files, to deal in the
    Software without restriction, subject to the copyright notice and permission notice being
    included in all copies. THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND.
  - Public domain (Unlicense): free and unencumbered software released into the public domain.
- Used for decoding Ogg Vorbis audio streams from the game's `.xwc` banks and from Bink audio.

### stb_image v2.34

- File: `port/video/third_party/stb_image.h` (unmodified; license text embedded at the end).
- Author: Sean Barrett and contributors — <https://github.com/nothings/stb>.
- License: **dual-licensed — MIT License (Alternative A, Copyright (c) 2017 Sean Barrett) or
  public domain / Unlicense (Alternative B)**. The complete text of both alternatives is in the
  file next to the `ALTERNATIVE A - MIT License` / `ALTERNATIVE B - Public Domain` headings.
- Used for decoding the JPEG frames and PNG captures in the BKV video path and GL diagnostics.

## Build-time dependencies (not vendored, not distributed here)

### Capstone 5.0.9

- The x86/x86-64 disassembler used by `port/srec/srec.py` to decode the game's instructions.
- Installed separately (`pip install capstone`); not present in this repository.
- License: **BSD-3-Clause** — Copyright (c) 2013-2025, The Capstone Project; see the package's
  `LICENSE.TXT` / <https://www.capstone-engine.org/license.html>.
- Only used at translation time.

### Android NDK (LLVM/clang, lld), JDK, Android SDK build-tools

- Used to compile the generated C, build the APK and sign it.
- **LLVM/clang** — Apache License 2.0 with LLVM Exceptions.
- **OpenJDK** — GPLv2 with Classpath Exception (or the vendor's equivalent).
- **Android SDK** — Android Software Development Kit License / Apache 2.0 components.
- These tools are not included in this repository; you obtain them from their vendors.

### FFmpeg

- Used only as an **offline tool** to decode the user's own `.bik` movies into `.bkv` (JPEG
  frames + PCM) via `port/video/tools/transcode.py`. `port/video/tools/fetch_ffmpeg.py` can fetch a
  Windows build (gyan.dev essentials build) for convenience; the binary is not included in this
  repository.
- FFmpeg is a trademark of Fabrice Bellard, originator of the FFmpeg project. FFmpeg builds are
  typically LGPL-2.1+ (with optional GPL parts). No FFmpeg source or binaries are distributed here
  and no FFmpeg code is linked into the port or the APK. If you redistribute a build you fetched,
  you must comply with its license yourself.

### Bink (RAD Game Tools / Epic Games)

- The original game uses RAD's Bink video (`binkw32.dll`, `.bik` files). No RAD SDK code, library,
  or `.bik`/`.bkv` media is included in this repository. "Bink" is a trademark of its owner.
- Our `port/video` code is an original shim/player for the subset of the Bink API the engine
  imports, plus a custom `.bkv` container produced from your own copy of the game's movies.
- The game's `.bik` files are game assets: do not commit, upload or share them (or their `.bkv`
  transcodes).

## References (no code included)

- [Reclave](https://github.com/LIFEfreedom/reclave) — data/structure reference mapping for Enclave.
- [RaymanOriginsRecomp](https://github.com/XDanfr/RaymanOriginsRecomp) — inspiration for the
  public README structure and legal wording (unrelated codebase).

## Game and trademarks

**Enclave** (2002) and all related names, characters, artwork, music, movies, code and data are
the property of their respective rights holders (including Starbreeze Studios and successors).
This project is not affiliated with, endorsed by, or sponsored by them. No game code or assets are
included in this repository; you need your own legally obtained copy of the game.

## Project license

The project's own code is MIT-licensed (see [LICENSE](LICENSE)); GPL-3.0 is available as an
alternative for the project's own code (see [LICENSE-GPL-3.0.txt](LICENSE-GPL-3.0.txt)). Third-party
components remain under their own licenses above. Both MIT and GPL-3.0 are compatible with the
third-party components actually distributed here (stb_vorbis and stb_image are MIT/public domain;
Capstone and FFmpeg are not distributed).
