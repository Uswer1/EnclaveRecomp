# Roadmap

> **This is not a release plan.** The port is an experiment and is **not yet playable or
> completable** (see [STATUS.md](STATUS.md)). The items below are the work needed to turn the
> current technical demo into something a person could actually play through. There are no calendar
> estimates; priorities can change as the investigation reveals more.

Legend: **P0** = must be done before the port can be called playable; **P1** = needed for a finished,
shareable port; **P2** = hardening, compatibility and polish.

## Where the project stands (2026-12-18)

- Works on the test phone (TECNO LH7n, Android 12, Helio G99 / Mali-G57): original menu with intro
  movies and sound; Light campaign's first level (`Iellon_Dungeon`) to the end with a save written;
  Dark campaign through the cutscene and into `Zuranas_Mansion`; 21:9 in levels; on-screen gamepad;
  audio; 539 surfaces from `CompiledSurfaces.xsu`.
- Not playable yet: the campaign map after a level is a black screen/hang; Load/Continue hangs;
  the character and many objects are black/dark; world runs at 10–20 fps; menu hover fix needs a
  device sweep; data install is manual adb only.

## P0 — make the game playable and completable

### P0.1 Fix the post-level campaign map / Load flow (black screen, no continue)

- **What:** Find why the main thread blocks in `MSystem`'s wait helper (`0x1000620A`/`0x10006230`)
  on counters `[this+0x3c]`/`[this+0x40]` after the scoreboard/save when `campaign.XW` and
  `Gui_Map_01.bik` are opened, and why Load/Continue hangs on the device while a host `LoadGame →
  map` run works. Make the campaign map open and selectable after a level, and saves loadable.
- **Why:** Without it no campaign can be continued: saving works, continuing does not. This is the
  single biggest reason the port is "not completable".
- **Risk:** The hang is path-specific (after-level state 10 → 5 with an active level/audio) and
  device-specific; the wait-helper object/counters may be drained by a thread or state that only
  the original front-end/flow sets up. Load/Continue may share the same cause or be a second one.
  Fixes must keep the working Light first-level and Dark flow intact and avoid masking a deadlock
  with timeouts. The diagnostic `mapwait-*` probes (16:35 build) are the starting point.
- **Done when:** finishing Light's first level returns to the campaign map, a location can be
  selected, the next level loads and plays; Load/Continue from the menu restores the save on the
  device; 0 faults.

### P0.2 Fix world lighting: black character and objects

- **What:** Finish and device-verify the fixed-function GL lighting emulation: `GL_LIGHT0..7`
  enables, `GL_COLOR_MATERIAL`, up to 8 lights in the compatible shader, correct material/ambient/
  diffuse/texenv behaviour (the fix is in the tree and the 15:56/16:22 builds; host traces show a
  warm directional light + ambient light).
- **Why:** The player (Knight/Paladin) and many objects render black/dark and the world is far too
  dark; the game is not really visible until this is right.
- **Risk:** Getting light/materal semantics wrong shifts the whole scene's brightness and can
  break menus/fades, which share the same pipeline. The old 2-light shader/ABI change touched many
  translation units; keep the scene identical in geometry (draws/indices) and check on the device
  with a clean run, not only host traces. Remaining `texskip` names from `xsu` should be rechecked
  after lighting is correct.
- **Done when:** a clean device run shows a properly lit world and a brown/textured Paladin, with
  no regressions in menus/cutscenes/21:9.

### P0.3 Performance: 10–20 fps → 25–30+ fps

- **What:** Profile the **device** build (not host) and reduce the remaining costs: x87/FPU helpers,
  HLE/API call overhead, GL translation/state, dispatch/lookup, memory-access/flag helpers, ARM64
  code generation, per-frame diagnostics. Keep working on load time (`Zuranas_Mansion` ~74 s; first
  level minutes) via I/O, async work and caching.
- **Why:** 10–20 fps in the world is not playable; 25–30+ fps steady is the target. The host went
  from ~22 to ~60 fps with optimisation rounds; the device has not caught up yet.
- **Risk:** Host gains do not automatically translate to ARM64. Measurements must be clean device
  runs (no other apps, probes off, identical scene checks, 0 faults). FPU/GL/x87 changes are
  correctness-sensitive (the `FXAM`/`FISTP` history shows how subtle). Load changes touch the
  precache state machine and must not race the world start or break cutscene order; thermal
  throttling and vendor background apps can distort long runs.
- **Done when:** a clean device run holds 25–30+ fps in the world with 0 faults, and load times are
  materially shorter (documented before/after numbers).

### P0.4 Finish input verification and on-screen controls

- **What:** Device-verify the complete gamepad map in menus and gameplay (movement, camera look,
  attack/jump/crouch/use/inventory/menu/scoreboard, PAD hide), including the remapped JMP=Space,
  SPC=Q, T=Mouse2, E=Left per `options.cfg`, and confirm menu navigation and item selection for all
  points. Check pause/resume releases held inputs. Keep keyboard/mouse-over-adb working.
- **Why:** The engine only understands DirectInput keyboard/relative-mouse; on a phone the overlay
  is the only practical control scheme. Most of it works, but a full button/screen sweep is part
  of "playable".
- **Risk:** DirectInput state-diff semantics (held keys, short presses collapsing, multi-touch),
  the menu/gameplay mode switch (`worldStarted`), and the interaction between the overlay, the
  window-size mapping and the in-game chat (`Enter` in gameplay opens chat and can stop rendering
  — the overlay therefore holds Enter deliberately). Any new control must not break UI clicks or
  inject input while paused.
- **Done when:** a user can start the game, play a level, use the inventory/menu and navigate the
  front-end using only the touch overlay (or a gamepad), with a documented map.

## P1 — a finished port

### P1.1 Campaign flow, saves and game progression

- **What:** Make the whole retail flow coherent: new game → character/class setup → briefing /
  storybook → level → scoreboard → save → campaign map → next level; Load/Continue; save file
  handling in app storage; briefings and cutscenes for all levels; mission unlocking; exit/return
  to menu. Decide how much of the engine's own front-end is kept versus the Java launcher (the
  retail path currently gives the correct menu/movie/campaign behaviour and is the reference).
- **Why:** Today only the first Light level and the opening of Dark are proven; a finished port
  should let a player progress through the campaign and resume later.
- **Risk:** Campaign progression lives in engine-side campaign data/state (campaign keys,
  character unlocks, `GameCampaign`, briefing/cutscene windows). Bypassing or partially reproducing
  the front-end state already caused wrong screens (character-select on level 1, stale "Загрузка")
  and is suspected in the map hang. Save format/location and data install interact. Cutscene and
  load ordering are timing-sensitive.
- **Done when:** on a device, a new campaign can be played through multiple levels with saves and
  reloads, and the map/next-level flow works.

### P1.2 Game data installation, packaging and release

- **What:** A release-signed APK and a user-friendly way to provide game data (first-run import
  from a folder/SAF/archive, or documented side-load), app name/icon/version, landscape/immersive/
  back handling, removal of development-only permissions (`MANAGE_EXTERNAL_STORAGE`, `INTERNET`),
  and a clean build configuration reproducible from a fresh clone. Document supported game
  edition/regional data.
- **Why:** The current debug APK plus manual `adb push` of ~2 GB data and `.bkv` sidecars is only
  usable by the developer. This is required for any public build.
- **Risk:** Data size (textures ~585 MB plus models/worlds/videos) and Android storage rules;
  moving the data root can break engine paths and patch assets; release signing/build config can
  differ from debug; the `.bkv` transcode step (FFmpeg offline) currently must be run locally and
  produces ~0.8 GB for the campaign movies. Do not ship game data or APKs in the repository.
- **Done when:** a clean phone installs a signed APK, imports its own data through the app, and
  plays without adb; the repo itself still contains no game files.

### P1.3 Audio polish

- **What:** 3D audio attenuation/panning for DirectSound3D buffers/listener, stable pause/resume
  and cursor drift, latency/underrun checks on device, music/SFX balance verification.
- **Why:** Sound plays (including movie audio), but positioning is simplified and long-run/ pause
  drift is unverified.
- **Risk:** DirectSound ring cursor and AAudio timing interact; changes to the frame-aligned cursor
  logic could bring back the hissing/noise bug. Test with mix dumps (host) and by ear on the device.
- **Done when:** in-game 3D sound position follows the camera/listener, pause/resume is clean, and
  no underruns/drift are observed in a long run.

## P2 — hardening, compatibility and polish

### P2.1 Stability, leaks and soak

Long device runs (30+ min, multiple levels, repeated joins/map changes, HOME → resume, rotation,
background/foreground), memory/handle growth, thermal throttling, watchdog behaviour and 0-fault
soak logs. **Risk:** heap/thread/audio bugs often only appear after minutes or under load; the
recompiled code and our heap must survive repeated loads without leaks.

### P2.2 Compatibility

Test other phones/GPUs/Android versions (Adreno, PowerVR, older Android 26+), different display
aspect ratios (16:9, 20:9, 21:9), controller hardware, and non-English game data. **Risk:** GL
fixed-function coverage differs; EGL/surface quirks vary by vendor; data/addresses may depend on
the game's edition/localisation.

### P2.3 Polish and documentation

UI scaling/readability at 1280×720 / 21:9, loading feedback, error handling for missing/corrupt
data, logging off by default, input feedback, README/STATUS kept current, and a clean-clone build
walkthrough verified on a second machine. **Risk:** cosmetic changes can collide with the engine's
640×480 UI coordinate assumptions; documentation drifts from the fast-moving tree.

## Out of scope / not goals

- Pixel-perfect reproduction of the retail animated front-end is not a goal if the Java launcher
  (or a thin retail-mode boot) gives a working flow.
- Rewriting the game or its assets, or distributing any game content, is out of scope.
- The project does not aim to run on 32-bit Android or non-Android platforms in the near term.

## How to help (without game files)

- Reproduce and report issues on your own legally obtained copy: build the host harness or APK
  from this repo and your data, and report device/Android/GPU, build revision, steps and logs
  without game files.
- Analysis of the open problems (campaign-map wait counters, lighting, performance on ARM64) can
  be discussed from code/log excerpts that contain no game data or recompiled output.
- Please **do not** attach game files, APKs, `.bkv` movies, saves or links to downloads.
