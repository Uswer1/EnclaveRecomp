# `scripts/` — build and test helpers

Convenience wrappers around the builds and test runs. They were copied from the development
workspace and made path-relative (they derive the repository root from their own location; logs go
to `port/work/`, which is git-ignored). They were not re-run as part of the publication packaging;
treat them as a starting point and read the header of each file.

| script | what it does |
|---|---|
| `host_any_test.py` | Run the host harness for N seconds with a configurable start script / auto-join / scripted input; prints a summary (console, rchain, frames) and error counts. `usage: python scripts\host_any_test.py <seconds> <logname> [console_cmd] [join_cmd] [join_delay_ms]`; env: `HOST_START`, `HOST_JOIN`, `HOST_JOIN_DELAY`, `HOST_INPUT`, `HOST_INPUT_MS`, `HOST_JOIN_ANY`. Logs: `port/work/<logname>`. |
| `host_campaign_test.py` | Host run with the campaign-class start (`setgamekey current_campaign=LIGHT; setgameclass Campaign; map Iellon_Dungeon`) and scripted input. `usage: [seconds] [log_name] [campaign]`. |
| `host_input_test.py` | Host run with the scripted DirectInput sequence (W, mouse deltas, button, Escape). `usage: [seconds] [log_name]`. |
| `device_world_test.py` | Device test for the **port-menu** path: installs `port/apk/out/enclave-port-debug.apk`, removes `files/srec_retail_menu` (keeps `srec_input_touch`), taps through the port menu, streams logcat, takes screenshots into `port/work/devshots/`, optionally `--input-test` (swipe/ESC/W/HOME-resume), restores the retail marker and force-stops. Resolves `adb` from `$ADB`, `PATH`, or `ANDROID_SDK_ROOT`/`ANDROID_HOME`; `--serial` or `ANDROID_SERIAL`. Exits 2 when no device is attached. (The author's current device runs use the retail-flow scripts, which are not part of the public tree.) |
| `package_apk_manual.py` | Finish packaging after a manually built native library: javac/d8/aapt2/zipalign/apksigner/verify using `port/apk/build/native/libenclave_port.so`. See `BUILD.md`. |
| `run_native_manual.py` | Run all compile + link commands from `port/work/ninja_commands.txt` without Ninja (workaround for a Ninja hang in the author's environment). Override the commands file with `ENCLAVE_NINJA_COMMANDS`. |
| `rebuild_native_one.py` | Recompile selected ARM64 objects and relink `libenclave_port.so` without Ninja: `python scripts\rebuild_native_one.py <command-index> [...]` (indices from the saved `ninja -t commands` list; 53/59 are the link steps and are added automatically). |

The real build entry points live in the tree: `port/srec/build_fast.py` (host) and
`port/apk/tools/build_apk.py` (APK). See [../BUILD.md](../BUILD.md) for prerequisites, game-data
placement, video transcoding and marker files.

**Reminder:** never commit game data, `.bkv`, generated code (`port/srec/out_*`), APKs, logs,
screenshots of the game's assets or toolchain files. `.gitignore` covers the standard locations;
run `python make_repo.py --check` before pushing.
