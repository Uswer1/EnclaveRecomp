# Technical notes — what broke and why

Curated notes from the development of the recompilation experiment. They document the interesting
failures and fixes, with the addresses/structures involved. Addresses are facts about the retail
executables; no game code or data is included. More detailed working logs from the original
development tree are not part of this repository.

## 1. Static recompilation and the runtime

- **x87 `FXAM` and 80-bit stores.** The first world load crashed in the sky layer's `fmod`. Two
  translator/runtime bugs: `x87_st_f80` multiplied by 2^64 instead of 2^63, and `FXAM` was emitted
  as an "unsupported" stub, mis-dispatching the CRT `fmod` handler. Fixed in
  `port/srec/fpu_translate.py`, `runtime/fpu.c`/`fpu_ext.c`.
- **`FISTP` rounding.** Iellon's intro camera cutscene is a scripted chain (`cutcamz` → `JUMP 9,
  cutcam2` → `JUMP 21, cutcam3` → `0x1009`). GameClasses `0x10019150` fires the JUMP when
  `round(time*20)` equals the tick; `time*20 = 178.999996` rounds to 179 on real x87 (nearest, ties
  to even), but our `x87_st_i32` truncated to 178, so the cutscene never advanced and the player
  stayed immobile. Fixed to round-to-nearest-even in `runtime/fpu.c`.
- **Call-return addresses must be block starts.** A `call` inside a block reached via an explicit
  root could be swallowed by the linear sweep as data; its return address was then not a `case`,
  so a `ret` through the shadow stack dispatched to an unmapped address (`0x1617c95e` during
  combat, plus five similar cases across modules). `srec.py` now adds call-return addresses to the
  block starts (`_collect_branch_targets`, `_ensure_call_returns`).
- **Overlapping worker stacks.** After auto-join, spawning a player crashed a few seconds later
  with a null PC on a worker thread. The created guest threads' initial `esp` values were only a
  few hundred bytes apart (hash-based placement), so one thread's SEH/return slots were overwritten
  by another's frames. Each thread now gets a disjoint 2 MiB guest stack on host and Android.
- **TEB / SEH on Android.** All guest threads shared `fs_base = 0x3000`, one `fs:[0]` exception
  chain and `cpu->tid = 0` on Android; the main thread's chain could contain a worker's registration
  frame, so `__CxxFrameHandler` read a foreign `FuncInfo`. Each thread now has a unique TID, its own
  TEB block, `fs:[0] = 0xFFFFFFFF`, and `srec_current_thread` is thread-local.
- **Heap `realloc`.** `win32_heap_realloc` left an absorbed free block linked in the free list
  (and failed to split/unlink correctly), which corrupted live payloads during the campaign
  script compile and produced `p4=27/11`-style weirdness, unmapped vtables and "random" faults.
  Free-list nodes are now unlinked/pushed properly.
- **Exception handling.** The C++ EH metadata is standard VC7+ layout; the handler is reached
  through `__ehhandler$` trampolines (`mov eax, <FuncInfo>; jmp 0x100E7AB6`). `port/seh` emulates
  the x86 frame handlers, vectored handlers and unwinding needed by the engine's script compiler.
- **Per-block probes were 92 % of runtime.** The dispatcher's diagnostic block (hundreds of static
  `pc ==` checks and loops) ran on every block. Gating it behind a probe switch gave the host
  1.81 → 22.3 fps and the device 0.87 → ~5–8 fps. Inline guest-memory/flag fast paths (`srec.h`)
  and lookup/block-chaining/x87-inlining/GL-client-array work brought the clean host world to
  ~60 fps (retail campaign world ~47 fps).

## 2. Shims

- **DirectSound 3D listener vtable.** The DX8 `IDirectSound3DListener` vtable order is all getters,
  then all setters, then `CommitDeferredSettings`. Our shim interleaved them, so slot `0x40`
  (`SetVelocity`, five pushed dwords) was a `GetVelocity` popping two dwords; the engine's
  MSystem setter (`0x1008FCED`) returned into a float in the vector and jumped to `0xbf09af1e`
  right after the first world frame. The table and pop counts are fixed.
- **DirectSound ring alignment.** Streamed voices are written at the write cursor derived from
  `GetCurrentPosition`; our shim returned `elapsed_ms * nAvgBytesPerSec / 1000`, which is not a
  multiple of `nBlockAlign` (44100 stereo: 2646, 8290, 13759, ...). The ring locked 1–3 bytes off
  the frame grid and the mixer read byte-shifted PCM → white noise. Cursors are now frame-aligned
  with a play cursor and a 20 ms write-ahead; host mix correlation with the source is ~1.0.
- **Audio never started.** The engine is DirectSound-only and never calls `waveOutOpen` /
  `mciSendString`, which were the paths that initialised the audio backend. The audio layer is now
  started explicitly at boot (`audio_init(48000, 2)` + `audio_dsbridge_install()`), and the
  DirectSound bridge feeds the mixer.
- **VK→DIK arrows.** The keyboard translation table mapped arrow VKeys `0x25–0x28` to non-extended
  numpad DIKs (`0x4B/0x48/0x4D/0x50`), while the engine (MSystem's DirectInput poll and the P3Wnd
  front-end) expects the extended arrows `0xCB/0xC8/0xCD/0xD0`. Enter (`0x1C`) is identical in
  both schemes, which is why Enter worked and arrows did not. Fixed, including the extended bit in
  `lparam`.
- **Bindings.** `Config.mpp` and `options.cfg` disagree; the game's real keys are in `options.cfg`
  (jump=Space, item use=Mouse2, next weapon=Q, potion=F, crouch=E, in-game menu=Esc). The retail
  path does not apply it because `CONFIG=devconfig.mpp` is absent from the data, so the port
  prepends the bind script (`START_BINDINGS`).
- **Window size, 21:9 and touch.** The engine's client was fixed at 1280×720 (shim screen metrics)
  while the EGL surface is 2352×1080, so the picture was 1280×720 in the lower-left corner. A
  window-size shim maps client rects → surface (`win32_map_client_rect`) and surface points → client
  for touch (`win32_map_surface_point`), with GL viewport/scissor mapped identically; the client is
  aspect-preserving and centred. For 21:9 the client is created at 1568×720 (the surface's aspect),
  the 3D pass covers it (wider horizontal FOV) and 2D/menus/videos keep a centred 4:3 viewport.
- **DirectInput state-diff bridge.** `kb_drain` compares key states per poll; a key pressed and
  released within a few milliseconds between polls is lost. Raw `adb input keyevent` needs a hold
  (`--longpress`); the on-screen gamepad holds keys for at least one poll and sends relative look
  deltas through a separate message (`EV_MOUSE_MOVE`).

## 3. GLES compatibility layer

- **Black world / black character.** `RndrGL.dll` uses fixed-function GL: up to 8 lights
  (`GL_LIGHT0..7`), `glLightfv`, `glMaterialfv`, `GL_LIGHT_MODEL_AMBIENT=0`, `GL_MODULATE` texenv,
  vertex+normal+UV client arrays. `glc_enable/glc_disable` only stored the capability in a table
  and never set `light[i].enabled`, and the shader supported 2 lights; with zero ambient/emission
  the shading term was 0 → black geometry. `gl_state.c` now tracks the light enables and
  `GL_COLOR_MATERIAL`, `gl_compat.h` has `GLC_MAX_LIGHTS 8`, and the compatible shader computes up
  to 8 lights with correct material semantics. A host trace (`wl-draw` state/probe) shows a warm
  directional light0 + ambient light1 and a brown Knight material. Device confirmation was pending
  at the time of publication (black objects still reported).
- **RGB "butterfly" squares.** Two placeholders were involved: `SPECIAL_DEFAULT` (XTC #4405) for
  missing texture names and `$$$DEFAULT$$$` (XTC #4406, `SPECIAL_DEFAULTSURF`, #4409) for missing
  surfaces. `surfaces/CompiledSurfaces.xsu` (241 924 B, 538 surfaces: decals, wallmarks, effects,
  water, dropshadows) was never read because `glob_match("*.*")` in the win32 shim rejected
  extension-less directory names (Windows `FindFirstFile("*.*")` matches them). Fixing the wildcard
  made `CWorldDataCore::Create → ScanSurfaces → CXR_SurfaceContext::AddSurfaces` recurse into
  `surfaces/`; the log shows `addsurf-scan entries=23`, `CompiledSurfaces.xsu` read, `539 surfaces
  loaded` (was 1), `id=4409 → 0`, and pure R/G/B pixels drop to 0.00 % on the device screenshots.
- **Framebuffer/diagnostics.** `gl_device_gles.c` includes `fb-target`/`fb-capture`/`gl-census`
  probes (gated), used to prove that frames are really rendered and to compare scenes. `gl_png.c`
  + `stb_image` help with captures.
- **EGL surface lifecycle.** The context is created once and kept; on `surfaceDestroyed` only the
  window surface is destroyed (deferred while the game thread still uses it), and
  `nativeSurfaceCreated` creates a new surface on the same context. `gles_ensure_current()` is
  called at the end of every `gles_swap_buffers()` so the game thread rebinds after a surface
  change. After HOME → resume the world comes back instead of a black picture.

## 4. Video (Bink → BKV)

- **No Bink decoder in the product.** Movies are transcoded offline with FFmpeg into BKV1 (one
  baseline JPEG per frame + 16-bit PCM audio); `stb_image` decodes frames at runtime. Dimensions,
  frame count and rate are cross-checked against the original `.bik` header.
- **R/B swap:** surface 5 of `BinkCopyToBuffer` is a BGRA surface; the shim's surface enum was off
  by one and wrote R,G,B,A, swapping red/blue in intros and the menu. Fixed to B,G,R,A.
- **2× movie speed:** the shim's `BinkWait` always returned 0, so the engine's movie pump advanced
  every engine frame. `BinkWait` now computes the next-frame due time (`next_due_ns`, resync only
  when ≥ 2 s behind).
- **No intro sound:** `BinkSetSoundSystem`/`SetSoundTrack`/`SetVolume` were no-ops and BKV PCM was
  never consumed. The shim now feeds the `.bkv` PCM track into the port mixer
  (`audio_guest_pcm_*`, 2 s ring, volume, seek/pause/close); the user confirmed intro audio.
- **Hover crash:** fast menu navigation opens hover movies faster than the engine closes them;
  with `BINK_MAX_HANDLES 8` the 9th `BinkOpen` returned 0, the engine threw and unwinding faulted.
  The handle table and host stub now allow 64 and log `no free handle`.
- **Campaign movies:** only a subset of `.bik` files had `.bkv` sidecars at first; the rest fell
  back to header-only stubs. All needed intro/menu/campaign movies were transcoded locally
  (`port/video/data`, git-ignored).

## 5. Campaign flow and the open hang (task-20)

- The retail boot entry is `initcampaign 1` (the first console script). Earlier experiments
  replaced it with `cg_menu "MENU"`, which skipped creation of the campaign world/client, so
  `gui_next` was unregistered and only a `cg_newgame` (which sets the save name) ran. With the real
  boot, `initcampaign 1` loads the campaign world and the intro movies, the menu's NEWGAME flow
  works, and `setgamekey "current_campaign","LIGHT"; gui_next 11` starts the new-game path
  (`loadgate init #2` + `STL01_01`).
- The first Light level is `l_m1` (`location Iellon`, `character paladin`, `map Iellon_Dungeon`;
  Campaign of Light `defaultcharacter paladin`, `briefingtexture GUI_BriefingL_01`). The first
  campaign level normally auto-starts as the Paladin; character select only appears after the
  first level is completed. A bare `map "<world>"` start bypasses the campaign state and shows the
  `selectclass` window (`Sbz1/Gui/P3Inv0.xrg`) plus a stale startup "Загрузка" GUI — use the retail
  flow / campaign class instead.
- **Open:** after finishing Light's first level and the save, the engine opens `Gui_Map_01.bik`
  and the main thread blocks in the `MSystem` wait helper (`0x1000620A`/`0x10006230`) on
  `[this+0x3c]`/`[this+0x40]`; frames stop (black screen), no fault. A host `LoadGame` with the
  user's save opens the campaign map fine; a diagnostic build (16:35) with `mapwait-*` probes is
  prepared. The fix is the top P0 item in [ROADMAP.md](../ROADMAP.md).

## 6. Performance notes (host)

- Profiling with a RIP-sampler (`SREC_PROF=1`, `perf.h`/`perf.c`, host-only) and per-block
  timings showed: dispatcher + hash lookup ~42 % (two random accesses to large tables per block),
  generated guest code ~32 % (MXR 15 %, GameClasses 6.5 %, ...), x87 helpers ~12.6 %, runtime core
  ~6.6 %, GL ~4.3 %. Host world 23–24 fps at that point.
- Optimisations: hash-based special-PC dispatch, O(1) thunk index, lookup cache, x87/shadow
  inlining, 2-way cache, block chaining (direct block→block transitions), GL client-array fast
  path, HLE merge, and gating a 240-frame debug block. Clean host world reached ~60 fps; a retail
  campaign world ~47 fps; host load-to-world 70–78 s → ~37–38 s.
- The device remains at 10–20 fps; it has not had a full device-side profile round yet (top P0
  item).

## 7. Diagnostic tools in the tree

- `rchain #1` (`0x1407B54C`): one hit per rendered world frame; `gl-census`: cumulative draw/index
  counts; `appstate`, `loadgate`, `buildscript`, `dinput-data`, `pad`, `csg-*` and `frames=` logs.
- Framebuffer capture (`fb-target`, `fb-capture`): non-black %, mean, distinct colours, optional PNG
  dump; used to prove the world is rendered and resumes after HOME.
- `SREC_HOT_PROBES`, `SREC_FRAME_DIAG`, `SREC_PERF_BUILD`, `SREC_PROF`, `SREC_WL_TRACE`,
  `SREC_GL_COLOR_TRACE` etc. gate probes so production runs don't pay for them.
- Markers on Android are files in `files/` (see BUILD.md and ARCHITECTURE.md §10).
