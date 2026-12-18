# Status

**Last updated: 2026-12-18 (evening).** This page is the honest "what works / what does not" summary.
If something here disagrees with the code, the code is newer — please open an issue **without** game
files.

> [!WARNING]
> **Этот проект пока НЕ играбелен и НЕ проходим.** Это эксперимент/исследование, а не релиз.
> Игра запускается, показывает оригинальное меню и запускает кампании, но **пройти игру сейчас
> нельзя**: карта кампании после уровня — чёрный экран/зависание, «Загрузка/Продолжить» виснет,
> у многих объектов и персонажа чёрные/тёмные текстуры, 10–20 fps в мире.
>
> **This project is NOT yet playable and NOT completable.** It is an experiment, not a release.
> The game boots, shows the original menu and starts the campaigns, but **you cannot finish the
> game today**: the campaign map after a level is a black screen/hang, Load/Continue hangs, the
> character and many objects are black/dark, and the world runs at 10–20 fps.

## Verified environment

- **Phone:** TECNO LH7n, Android 12, MediaTek Helio G99, Mali-G57 MC2, 2352×1080 display/EGL surface.
  No other phone, tablet, emulator, Android version or GPU has been tested.
- **Host:** Windows 10/11 x64 harness (`port/srec/out_host/enclave_recomp_x64.exe`), software /
  diagnostic GL, no windowed front-end. It is the fast iteration environment and an oracle for
  logs, not a playable target.
- **Game data:** GOG re-release of Enclave (2002), installed locally by the developer; its files
  are **not** in this repository. The port reads the game's original `Sbz1/` data (XTC/XWC/XRG/XMD/
  XW/XSU/XSA/Videos).
- **Build:** latest internal debug builds on 2026-12-18 (times in this file refer to those builds):
  15:56 (lighting + xsu), 16:22 (hover fix), 16:35 (campaign-map diagnostic probes). No public APK
  or release exists.

## What works

| Area | State | Notes |
|---|---|---|
| Boot / Android wrapper | works | EGL/GLES3 context, SurfaceView, lifecycle, AAudio; debug APK only |
| Original (retail) engine menu | works | intro movies with sound, arrows/d-pad move focus, hover icons/panorama; retail boot via `initcampaign 1` |
| Light campaign | **first level playable to the end** | `Iellon_Dungeon` (`l_m1`): intro cutscene completes, player controllable (WASD/mouse/ESC), level finished by the user, save written (`Save/<name>/gamestate.xrg`) — 2026-12-18 12:08–12:15 run |
| Dark campaign | **to `Zuranas_Mansion` gameplay** | side select → `STD01_01` → `csd01` cutscene → `campaign.xw` → `Zuranas_Mansion.xw` (~74 s load) → briefing → short cutscene → gameplay, controls work — 2026-12-18 16:30–16:39 run |
| 21:9 widescreen | works (device) | level 3D pass spans the full width (1568×720 client → 2352×1080 surface); 2D/menus/videos stay 4:3-centred; `srec_wide_off` restores 16:9 |
| On-screen gamepad | works | menus: d-pad/arrows + Enter/click; gameplay: WASD/arrows stick, look zone, ATK/JMP/Q/E/T/F/SPC/TAB/C/X/ESC/ENTER, PAD hide; binds follow the game's `options.cfg` |
| Keyboard / mouse | works via adb | raw `input keyevent` needs a hold (`--longpress`); DirectInput state-diff limitation |
| Audio | works | AAudio 48 kHz stereo; DirectSound → mixer; ring-cursor alignment fix (no hiss); Bink movie audio → mixer; sound audible on device |
| Textures / surfaces | works | 539 surfaces from `CompiledSurfaces.xsu` load; RGB `$$$DEFAULT$$$` placeholders gone; world textures load |
| World rendering | works | full 3D scene, sky, HUD; host world ~47–60 fps; device ~10–20 fps |
| Pause / resume (HOME → back) | verified 2026-12-16 | EGL context is kept, only the window surface is recreated; world returns after resume (not re-run in every later build) |
| Stability | no guest fault in latest runs | 0 unmapped dispatch/halt/TRAP in the Light full-level run, the Dark run and the host world runs; heap checks pass |

## Known issues — NOT yet playable / Известные проблемы

Ordered roughly by impact. This is why the project is not a playable game yet.

### 1. Campaign map after a level: black screen / hang (cannot continue)

After finishing Light's first level, the scoreboard is dismissed, the save is written and the
engine loads `Sbz1/WORLDS/campaign.XW`, opens `Gui_Map_01.bik`, and then stops producing frames.
The main thread blocks in the `MSystem` wait helper (`0x1000620A`/`0x10006230`) waiting for the
counters `[this+0x3c]` and `[this+0x40]` to reach zero; the worker threads idle; the audio mixer
keeps running. There is **no fault, halt or unmapped dispatch** — it is a wait, and the screen stays
black, so the next location cannot be selected. A host run of `LoadGame → campaign map` with the
user's save works (map opens, state 8, `Gui_Map_02`), so the hang is specific to the device or to
the "after level" path (scoreboard state 10 → 5 with an active level/audio). A diagnostic build
(16:35) with `mapwait-*` probes was prepared; the root cause/fix is still open (task-20).

### 2. Load / Continue hangs on the device

The save from the completed Light level exists on the phone, but loading it from the menu
("Load"/"Continue") hangs at the time of writing. On the host, `LoadGame` from the same save
reaches the campaign map, so this is part of the same post-level/load flow problem. Until it is
fixed, **there is no working continue**.

### 3. Black character / black objects / dark world (lighting)

The world is too dark and the player (Knight/Paladin) and many objects render black/dark. This is
**not** a missing-texture problem (Knight textures load and bind correctly). Root cause found:
`RndrGL.dll` uses fixed-function GL lighting (`GL_LIGHT0..7`, `glMaterialfv`, `GL_LIGHT_MODEL_AMBIENT=0`)
but the GLES compatibility layer never set the `light[i].enabled` flags and supported only two
lights, so the shading term was zero. The fix — track `GL_LIGHT0..7`, `GL_COLOR_MATERIAL`, raise the
shader light array to 8, correct material/vertex-colour semantics (`port/gles/src/gl_state.c`,
`gl_compat.h`, `gl_shader_compat.c`, `gl_immediate.c`) — is in the tree and in the 15:56/16:22
builds and is confirmed by a host trace (warm directional light + ambient light). **Device
confirmation is unfinished**, and black objects/textures are still reported by the user at the time
of publication; treat it as an open bug until a clean device screenshot/sweep confirms the fix.

### 4. Performance: 10–20 fps in the world

On the test phone the world runs at roughly **10–20 fps** (average ~14 fps over the full Light run;
instantaneous values vary 6–18 depending on the view/level); menus/intro run at ~50–65 fps. That is
not playable. Host performance is much higher (~47 fps retail campaign world, ~60 fps clean world
after the optimisations), so the remaining gap is device-side (x87/FPU, HLE, GL translation, ARM64
codegen, per-frame costs). Load times are also long (minutes for the first level; ~74 s for
`Zuranas_Mansion`). Optimisation work is ongoing (see ROADMAP).

### 5. Menu: hover crash fixed, full device sweep pending

Navigating to certain menu items (Options/Exit) could crash the guest ("chessboard" fallback): rapid
hover opened more than the 8 Bink handles the shim allowed, `BinkOpen` returned 0 and the engine
threw. The shim now allows 64 handles and logs failure (`port/video/src/win_bink.c`), the host stub
allows 64 as well; the fix is in the 16:22 build. A full device pass over all five menu items
(including selecting Options/Exit) is still on the checklist; the verdict "fixed on device" is
pending that sweep.

### 6. Data installation is developer-only

The APK contains no game data. Data is installed by hand through `adb` (push to
`/data/local/tmp` + `run-as` copy into the app's `files/game`, plus `.bkv` movie sidecars and
`files/` markers). The debug manifest declares `MANAGE_EXTERNAL_STORAGE` and `INTERNET` for this
workflow. There is no import UI, no installer, no release signing, and the APK is debug-signed.
Game data is roughly 2 GB plus ~0.8 GB of `.bkv` sidecars.

### 7. Compatibility and build limits

- Only one phone and Android 12 have been tested. `minSdk 26` is declared, but older/newer Android,
  other GPUs (Adreno/PowerVR), tablets and emulators are untested.
- Host build is Windows-only in practice (NDK clang/lld targeting `x86_64-pc-windows-msvc` + Windows
  SDK import libraries). Linux/macOS host builds are untested.
- Build scripts assume a specific Windows layout/toolchain; see BUILD.md for the environment
  overrides and known limitations. A clean-clone build has not been re-verified for publication.
- No CI, no automated test suite for the recompiler; component tests and host runs are manual.

### 8. Audio, visuals and other smaller gaps

- 3D audio attenuation/panning is simplified; pause/resume and long-run cursor drift remain risk
  areas; only AAudio 48 kHz stereo output is exercised.
- Surfaces referenced from `xsu` whose names are missing from the XTC container are skipped
  (`texskip`); rare effects/GUI elements may be missing in some scenes.
- Intro/menu timing is corrected via `BinkWait` pacing and other fixes; other timing-dependent
  script/cutscene paths are only as tested as the runs above.
- Character select / later levels, the full campaign map, other cutscenes, saves created by the
  original game, and the Options/Exit menu screens are **not verified** in this port.
- The port is an experiment: expect hangs/crashes in untested paths, missing polish, and a manual
  build process.

## Fixed recently (for context)

- **Cutscene hangs**: x87 `FISTP` truncation instead of round-to-nearest-even broke the JUMP
  triggers in Iellon's camera cutscene; fixed in `runtime/fpu.c`.
- **Spawn crash after auto-join**: guest worker threads had overlapping stacks; each thread now
  gets a disjoint 2 MiB stack (host and Android).
- **`dispatch to unmapped code` after ~4 min of combat**: a `call` inside a block decoded as data
  by the linear sweep meant its return address was not a block start; the translator now makes
  call-return addresses block starts (6 lost returns across modules fixed).
- **Campaign load / heap corruption**: `win32_heap_realloc` free-list bug; fixed.
- **RGB placeholder squares**: `glob_match("*.*")` did not match extension-less directory names,
  so `surfaces/` was never scanned and `CompiledSurfaces.xsu` (538 surfaces) never loaded; fixed →
  539 surfaces loaded, placeholders gone.
- **Audio hiss**: DirectSound ring cursors were not block-aligned; fixed to frame-aligned play/write
  cursors; host correlation ~1.0.
- **Intro movies**: R/B swap (surface format), 2× speed (`BinkWait` always returned 0), and no sound
  (Bink audio now feeds the mixer); fixed.
- **Menu arrows didn't move focus**: VK→DIK table mapped arrows to numpad DIKs; extended arrow DIKs
  fixed; jump/mouse2 bindings corrected to `options.cfg`.
- **EGL black picture after resume**: context is created once and kept; only the surface is
  recreated; the game thread re-binds to it.
- **Widescreen 21:9**: 1568×720 client on the 2352×1080 surface; user confirmed.
- **Performance**: probe gate + inline fast paths (~12× host), opt1–4 (lookup caches, inline
  x87/shadow, block chaining, GL client-array fast path, debug-block gating): host clean world
  21.7 → ~60 fps; load-to-world 70–78 s → ~37–38 s.
- **Menu hover crash**: `BINK_MAX_HANDLES` 8 → 64 (in the 16:22 build; device sweep pending).

## Reporting issues

- Issues are welcome **only without game files, recompiled output, APKs, extracted assets/data, or
  links to where to obtain the game**. Such content will be removed.
- Useful reports: device/Android/GPU, which build/commit, exact steps, whether the menu or in-game,
  and a logcat snippet if you built the port yourself (no game data).
- Please **buy the game** if you want to try it; this repository cannot provide it.
