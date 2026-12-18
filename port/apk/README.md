# Enclave — Android (arm64) application shell

This directory is the Android envelope around the statically recompiled
*Enclave* (2002, Starbreeze) port. The game's x86 machine code is translated to
plain C by `port/srec`, compiled for `arm64-v8a` by the NDK, and packaged into a
normal APK. There is **no Gradle** and **no network** in the build: everything
runs from the toolchain in `port/toolchain` with one Python command.

```
port/
  android/jni/            frozen port surface (platform_android.c, render_gles.c,
                          CMakeLists.txt) — NOT modified by this directory
  srec/                   translator + runtime (out_arm64/ is generated here)
  apk/
    AndroidManifest.xml   package/component declaration          (hand written)
    java/...              4 Java sources: Activity + 3 JNI bridges
    jni/input_android.c   lock-free input ring + DirectInput translation
    jni/input_android.h   its contract, includable by the Win32 shim
    jni/port_fixups.h     force-included declarations for the frozen port sources
    jni/target_extras.cmake  appended to the frozen CMakeLists by the build
    res/values/strings.xml
    tools/gen_arm64.py    x86 -> C translation for the arm64 build (resumable)
    tools/build_apk.py    the whole APK pipeline + --check verifier
    tools/push_data.py    adb push of the staged game data
    build/                scratch (created/removed by the build)
    out/enclave-port-debug.apk
```

## Build

```bat
cd port
python port\apk\tools\build_apk.py
```

What it does, in order (each stage prints its own heading):

1. `gen_arm64.py` — translates the nine PE images into `port/srec/out_arm64/*.c`
   and writes `srec_all.h` + `func_table.c`. **~20 minutes** on first run, and it
   is checkpointed per module: if it is interrupted, re-running continues where
   it stopped. `--skip-gen` reuses an existing `out_arm64`.
2. NDK CMake — builds `libenclave_port.so` (`-DANDROID_ABI=arm64-v8a
   -DANDROID_PLATFORM=android-26`, Release, `-O2 -g0`: the NDK otherwise plants
   `-g`, and the DWARF alone made the library 359 MB instead of 94 MB) into
   `port/apk/build/native`.
3. `javac -source 17 -target 17` against the platform `android.jar`.
4. `d8 --release --lib android.jar --min-api 26` → `classes.dex`.
5. `aapt2 compile res/` + `aapt2 link --manifest ...` → manifest + resources,
   then the `.so` and `classes.dex` are added to the zip (aapt2 packages neither).
6. `zipalign -p -f 4` (page-aligns the uncompressed `.so`).
7. `apksigner sign` with a **debug keystore generated on the spot** by
   `keytool` into `port/apk/build/debug.keystore`
   (alias `androiddebugkey`, store/key password `android`).
8. Verification: `apksigner verify`, `aapt2 dump badging`, `unzip -l`, and an ELF
   check of the packaged `.so` (AArch64, and `DT_NEEDED` only Android system
   libraries).

Useful flags:

```bat
python port\apk\tools\build_apk.py --clean        :: wipe build/ + out/ first
python port\apk\tools\build_apk.py --skip-gen     :: reuse out_arm64 (fast)
python port\apk\tools\build_apk.py --force-gen    :: re-translate everything
python port\apk\tools\build_apk.py --check        :: verify the existing APK only
python port\apk\tools\build_apk.py --check --apk path\to.apk
python port\apk\tools\build_apk.py --jobs 8
```

The build is reproducible from a clean `port/apk/build`: every intermediate
(`classes/`, `dex/`, `res/`, `unsigned.apk`, `aligned.apk`, the keystore) is
regenerated there and nowhere else. The only thing it does not own is
`port/srec/out_arm64`, which is a 200 MB+ translation cache and lives with the
other generated translator output.

## Install and run

```bat
adb install -r port\apk\out\enclave-port-debug.apk
adb shell am start -n org.enclave.port/.MainActivity
adb logcat -s EnclavePort EnclaveGL EnclaveInput
```

`--check` after a build prints the package identity, the packaged entries, the
ELF header line and the `DT_NEEDED` list; that is the machine-checkable part of
"the APK is correct".

## Where the game data goes

The APK does **not** contain the game. `platform_android.c` resolves every guest
path (`C:\Sbz1\...`) against one root, handed to `EnclaveNative.start()`:

```
/sdcard/Android/data/org.enclave.port/files/game/Enclave.exe
/sdcard/Android/data/org.enclave.port/files/game/Sbz1/GameClasses.dll
/sdcard/Android/data/org.enclave.port/files/game/Sbz1/Worlds/...
```

That is the app's own external files directory, so **no permission is required**
— not `READ_EXTERNAL_STORAGE`, not `MANAGE_EXTERNAL_STORAGE`. The manifest
therefore declares no permissions at all.

```bat
python port\apk\tools\push_data.py --dry-run   :: list the 648 files / 1.92 GiB
python port\apk\tools\push_data.py             :: adb push them (~10-20 min over USB)
```
`push_data.py` pushes each top-level entry of `port\stage\Enclave` explicitly, so
the device layout is exactly `<dest>/Enclave.exe`, `<dest>/Sbz1/...`, and then
verifies that the six load-critical files arrived.

`MainActivity` prefers that external directory and falls back to the internal
`filesDir/game` (`/data/data/org.enclave.port/files/game`) if the external copy is
empty — the internal path is the one the port specification names, and it is also
what is used when external storage is unavailable. Either location works; both
are logged at startup:

```
EnclavePort: game data candidate: /storage/emulated/0/Android/data/org.enclave.port/files/game  [present]
EnclavePort: game data candidate: /data/user/0/org.enclave.port/files/game  [missing]
```

If neither has `Enclave.exe` the app toasts the exact paths to populate and logs
them; it does not crash.

## What the shell does

* `MainActivity` — a plain `Activity` (deliberately **not** a `NativeActivity`:
  the guest runs its own message loop for the whole process lifetime, so C never
  needs to call back into Android). Fullscreen landscape, `SurfaceView` filling
  the screen, keep-screen-on.
* `EnclaveSurface` → `render_gles.c` — `surfaceCreated/Changed/Destroyed` drive
  `eglCreateWindowSurface` / `eglMakeCurrent` / `eglTerminate`. `surfaceDestroyed`
  tears EGL down *before* returning, which is the only safe point.
* `EnclaveNative.start(root)` runs on a dedicated `enclave-game` thread once the
  first surface exists. It blocks until the guest halts.
* `onPause`/`onResume`/`onWindowFocusChanged` flip the native pause flag, which
  also synthesizes `KEY_UP` for every key the port thinks is held, so no key
  sticks across a resume.
* `EnclaveInput.pushEvent(type, code, x, y)` — touch becomes a virtual mouse
  (position + left button), keys are forwarded with the raw Android keycode and
  translated to DirectInput scancodes + Win32 VKs in `jni/input_android.c`.
  `BACK` is forwarded as Escape; a second `BACK` within 2 s exits.

## Toolchain notes (things that surprised the build)

* `android.jar` is **not** at `sdk\platforms\android-35\android.jar` in this
  install; it is at `sdk\android-35\android.jar`. `build_apk.py` probes both
  layouts plus a glob, so either works.
* JDK 17 refuses `-bootclasspath` together with `-target 17`
  (`error: option --boot-class-path not allowed with target 17`). The build
  therefore puts `android.jar` on `-classpath`, which yields the same API surface
  and the same class file version 61.
* **`port/android/jni/CMakeLists.txt` computes `SREC` one directory too high.**
  It sits at `port/android/jni` and uses
  `set(SREC ${CMAKE_CURRENT_SOURCE_DIR}/../../../srec)`, i.e. `<game>/srec`, while
  `srec` is at `<game>/port/srec`; `WIN32DIR` in the same file uses *two* levels
  and is correct. No single location makes both resolve, so the file cannot build
  where it lives (configure dies with
  `Cannot find source file: .../srec/runtime/srec_core.c`). The port surface is
  frozen, so `build_apk.py` copies the four files into `port/apk/build/jni_src`,
  replaces exactly those two `set()` lines with absolute paths (failing loudly if
  the text ever changes, instead of patching blindly) and appends
  `apk/jni/target_extras.cmake`. Nothing under `port/android` is modified.
* `render_gles.c` and `platform_android.c` are not warning-clean under clang 19:
  `render_gles.c` calls `ANativeWindow_fromSurface()` without
  `<android/native_window_jni.h>` (EGL only pulls in `<android/native_window.h>`)
  and calls `gles_shutdown()` in `gles_init()` before that function is declared
  or defined. Under C99 both are hard errors — implicit declaration, then
  "conflicting types" — and if the first were only a warning the returned window
  pointer would be truncated to 32 bits. Since those files are frozen,
  `apk/jni/port_fixups.h` declares the missing prototypes and the build
  force-includes it into `enclave_port` only (never into the generated
  translation units, which must not see `jni.h`).
* `d8.bat` / `apksigner.bat` are batch files: the build invokes them through
  `cmd /c` with `JAVA_HOME` and `PATH` pointing at the bundled JDK 17. The
  bundled JDK deliberately wins over an ambient `JAVA_HOME` so the build does not
  depend on the developer's machine.

## Do it by hand (no build script, or in Android Studio)

Everything the script does is four commands; this is the equivalent by hand:

```bat
set JAVA_HOME=port\toolchain\jdk-17.0.21.1+2
set SDK=port\toolchain\sdk
set NDK=%SDK%\ndk\28.2.13676358\android-ndk-r28c
set BT=%SDK%\build-tools\35.0.0
set JAR=%SDK%\android-35\android.jar
set PATH=%JAVA_HOME%\bin;%PATH%

:: 1. native
"%SDK%\cmake\3.22.1\bin\cmake.exe" -G Ninja ^
  -S port\apk\jni -B port\apk\build\native ^
  -DCMAKE_TOOLCHAIN_FILE="%NDK%\build\cmake\android.toolchain.cmake" ^
  -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-26 -DCMAKE_BUILD_TYPE=Release
"%SDK%\cmake\3.22.1\bin\cmake.exe" --build port\apk\build\native --target enclave_port

:: 2. java + dex
"%JAVA_HOME%\bin\javac" -source 17 -target 17 -encoding UTF-8 ^
  -classpath "%JAR%" -d port\apk\build\classes ^
  port\apk\java\org\enclave\port\*.java
call "%BT%\d8.bat" --release --lib "%JAR%" --min-api 26 ^
  --output port\apk\build\dex port\apk\build\classes\org\enclave\port\*.class

:: 3. resources + package
"%BT%\aapt2" compile --dir port\apk\res -o port\apk\build\res
"%BT%\aapt2" link -o port\apk\build\unsigned.apk -I "%JAR%" ^
  --manifest port\apk\AndroidManifest.xml --min-sdk-version 26 ^
  --target-sdk-version 35 --version-code 1 --version-name 1.0 ^
  port\apk\build\res\*.flat
:: add classes.dex and lib\arm64-v8a\libenclave_port.so to that zip
::   (any zip tool; the .so must stay STORED, not deflated)
"%BT%\zipalign" -p -f 4 port\apk\build\unsigned.apk port\apk\build\aligned.apk

:: 4. sign
"%JAVA_HOME%\bin\keytool" -genkeypair -keystore port\apk\build\debug.keystore ^
  -storetype PKCS12 -storepass android -keypass android ^
  -alias androiddebugkey -keyalg RSA -keysize 2048 -validity 10000 ^
  -dname "CN=Android Debug,O=Android,C=US"
call "%BT%\apksigner.bat" sign --ks port\apk\build\debug.keystore ^
  --ks-key-alias androiddebugkey --ks-pass pass:android --key-pass pass:android ^
  --out port\apk\out\enclave-port-debug.apk port\apk\build\aligned.apk
```

**Android Studio**: the project is intentionally Gradle-free, so Studio cannot
open `port\apk` as a project. Two supported routes:

* *Install/debug the APK you built*: `File > Profile or Debug APK…` and pick
  `port\apk\out\enclave-port-debug.apk`. You get the manifest, the dex and the
  native library in the APK analyzer, and can attach the debugger to the running
  app (it is `android:debuggable="true"`).
* *Build inside Studio*: create a new "Empty Views Activity" project with package
  `org.enclave.port`, then copy `apk/java/org` into `app/src/main/java/org`,
  `apk/AndroidManifest.xml` to `app/src/main/AndroidManifest.xml`,
  `apk/res/values/strings.xml` to `app/src/main/res/values/`, and the `apk/jni`
  directory next to it; then in `app/build.gradle`:
  ```groovy
  android {
      namespace "org.enclave.port"
      compileSdk 35
      defaultConfig {
          applicationId "org.enclave.port"
          minSdk 26
          targetSdk 35
          ndk { abiFilters "arm64-v8a" }
          externalNativeBuild { cmake { arguments "-DENCLAVE_JNI_SOURCE=<abs>/port/android/jni" } }
      }
      externalNativeBuild { cmake { path "src/main/jni/CMakeLists.txt" } }
  }
  ```
  That path needs network access for the Gradle distribution and the AGP
  artifacts, which is exactly why the shipped build does not use it.

## Current state and remaining gaps (2026-12-15)

The early "black screen" limitations are outdated: the port now has the GLES3
mapping layer (`port/gles/src/`), the DirectInput shim
(`port/com/src/win_dinput.c`), the AAudio/OpenSL ES audio backend
(`port/audio/src/audio_android.c`), the port's own level/menu UI and the
DirectSound 3D listener/buffer COM objects.  On the host harness the world now
loads and is submitted every frame (`rchain #1`, ~300 draws/frame) after the
x87 and listener fixes — see `docs/evidence/x87_fmod_fxam.md` and
`docs/evidence/dsound_listener_vtable.md`.

What still has to be checked or is missing:

1. **The game data has to be on the device.** 1.92 GiB of assets are not shippable
   in the APK, so `start()` cannot load a single module until `push_data.py` has
   run. Without it the app starts, toasts the path to populate, and stops.
2. **Device re-test of the 2026-12-15 APK.** The load-completion crash
   (`dispatch to unmapped code`) was fixed in the DirectSound listener shim and
   verified on the host; no device was attached when the APK was rebuilt, so the
   world render, loading-screen closure and long-run stability still need one
   device run.  The previous device run reached the world render and halted only
   at that listener call.
3. **Gameplay/input/audio on the device** have not been re-verified together with
   the current world path: the touch-to-DirectInput mouse bridge is wired
   (`srec_input_touch`), analog gamepad axes and touch-to-client-rect scaling are
   not, and the audio backend was verified earlier against a different build.

Smaller, known gaps: no way to change the resolution (`options.cfg` is pushed
as-is), guest `CreateThread` bodies share the single dispatch thread, and there
is no save-file management beyond whatever the guest writes under the data root.

## Verification

`--check` is the acceptance test and can be re-run at any time:

```bat
python port\apk\tools\build_apk.py --check
```

It asserts, and prints the evidence for: the package name, `minSdkVersion`,
`targetSdkVersion`, the `arm64-v8a` native code entry, the APK signature
(`apksigner verify`), the presence of `AndroidManifest.xml` / `classes.dex` /
`resources.arsc` / `lib/arm64-v8a/libenclave_port.so`, and the packaged library's
ELF header (64-bit LSB, `e_machine` = 183 = AArch64, `ET_DYN`) together with its
`DT_NEEDED` entries, which must all be Android system libraries
(`libc.so`, `libm.so`, `liblog.so`, `libandroid.so`, `libEGL.so`, `libGLESv3.so`,
…). A non-Android dependency, a 32-bit library or a missing entry fails the
check.

Last verified build (clean `build/`, `--clean --skip-gen --jobs 6`, 141 s):

```
apk\out\enclave-port-debug.apk: 94.3 MB (98865633 bytes)
Verifies
Verified using v2 scheme (APK Signature Scheme v2): true
Verified using v3 scheme (APK Signature Scheme v3): true
Signer #1 certificate DN: CN=Android Debug, O=Android, C=US

package: name='org.enclave.port' versionCode='1' versionName='1.0' ...
minSdkVersion:'26'
targetSdkVersion:'35'
native-code: 'arm64-v8a'

        2936  AndroidManifest.xml
         560  resources.arsc
        9884  classes.dex
    98841112  lib/arm64-v8a/libenclave_port.so

ELF header line : ELF 64-bit LSB shared object, AArch64, version 1 (SYSV)
raw header      : e_type=3 (DYN), e_machine=183 (AArch64), e_phnum=9
DT_NEEDED       : libandroid.so, liblog.so, libGLESv3.so, libEGL.so,
                  libm.so, libdl.so, libc.so

VERIFICATION PASSED
```

The build emits ~190 `-Wincompatible-pointer-types` warnings from the generated
translation units, all of one shape: `x87_ld_f80(cpu, …)` / `x87_st_f80(cpu, …)`
where the prototype takes `srec_fpu_t *`. They are benign — both helpers in
`runtime/fpu_ext.c` start with `(void)f;` and never dereference the parameter —
and they are equally present in the host build, which silences them with `-w`.
`--verbose` shows the full compiler output if you need it.
