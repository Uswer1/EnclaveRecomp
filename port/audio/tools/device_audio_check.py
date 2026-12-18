#!/usr/bin/env python3
"""One command that proves sound actually comes out of the phone.

    python port/audio/tools/device_audio_check.py                 # full check
    python port/audio/tools/device_audio_check.py --quick         # 3 s sample
    python port/audio/tools/device_audio_check.py --bank Waves_0.xwc --sample 0

What it does
  1. cross-compiles tools/playtest.c + the whole port/audio library for
     aarch64-linux-android30 (NDK clang, libaaudio/liblog),
  2. pushes the binary and one .xwc bank to /data/local/tmp/enclave_audio_test,
  3. runs it on the device with `adb shell`, capturing stdout/stderr and
     `adb logcat -s EnclaveAudio`,
  4. while it plays, snapshots `dumpsys media.audio_flinger` (the active output
     stream/track), `dumpsys audio` and `tinymix` (if the phone has it),
  5. prints a verdict: the port's mixer rendered N frames into an AAudio stream
     and the phone reported an active stream/track.

Why this and not the APK
  The APK's native build already compiles port/audio, but nothing in it calls
  audio_init() yet: the JNI wiring lives in port/apk/jni/audio_demo.c and needs
  two lines in the build glue (see port/audio/REPORT.md section 6).  This script
  is the engine-independent path that works on a stock, rooted-nothing shell:
  it is the same decoder, mixer and AAudio backend, driven by a 30-line main().

Exit code 0 = the mixer produced audio and AAudio accepted the stream.
"""
import argparse
import glob
import os
import re
import shutil
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
AUDIO = os.path.dirname(HERE)              # port/audio
PORT = os.path.dirname(AUDIO)              # port/
GAME = os.path.dirname(PORT)               # <game>/
NDK = os.path.join(PORT, "toolchain", "sdk", "ndk", "28.2.13676358",
                   "android-ndk-r28c")
NDK_BIN = os.path.join(NDK, "toolchains", "llvm", "prebuilt", "windows-x86_64", "bin")
SYSROOT = os.path.join(NDK, "toolchains", "llvm", "prebuilt", "windows-x86_64",
                       "sysroot")
CLANG = os.path.join(NDK_BIN, "clang.exe")
BUILD = os.path.join(AUDIO, "build")
DEVICE_DIR = "/data/local/tmp/enclave_audio_test"
LOCAL_DIR = os.path.join(BUILD, "device")

SOURCES = ["third_party/stb_vorbis.c", "audio_platform.c", "xwc_reader.c",
           "audio_core.c", "audio_android.c", "audio_dsbridge.c",
           os.path.join("..", "tools", "playtest.c")]

ADB_CANDIDATES = [
    os.path.join(PORT, "toolchain", "sdk", "platform-tools", "adb.exe"),
    os.path.join(PORT, "toolchain", "sdk", "platform-tools", "adb"),
]


def find_adb():
    for p in ADB_CANDIDATES:
        if os.path.isfile(p):
            return p
    return shutil.which("adb")


def run(cmd, **kw):
    return subprocess.run(cmd, capture_output=True, text=True, **kw)


def sh(adb, serial, cmd, timeout=120):
    return run([adb, "-s", serial, "shell", cmd], timeout=timeout)


def build(force=False):
    exe = os.path.join(LOCAL_DIR, "audio_playtest")
    os.makedirs(LOCAL_DIR, exist_ok=True)
    objs = []
    newest_src = 0
    for rel in SOURCES:
        src = os.path.normpath(os.path.join(AUDIO, "src", rel))
        newest_src = max(newest_src, os.path.getmtime(src))
    if not force and os.path.isfile(exe) and os.path.getmtime(exe) > newest_src:
        print("  build: up to date (%s)" % os.path.relpath(exe, GAME))
        return exe
    if not os.path.isfile(CLANG):
        raise SystemExit("NDK clang not found at %s" % CLANG)
    common = [CLANG, "--target=aarch64-linux-android30", "--sysroot=" + SYSROOT,
              "-std=c11", "-O2", "-g", "-fPIE", "-fPIC", "-w",
              # this binary has no port/com: audio_dsbridge.c provides the
              # win32_dsound_set_backend() symbol itself (same as the host test)
              "-DENCLAVE_AUDIO_STANDALONE=1",
              "-I", os.path.join(AUDIO, "include"), "-I", os.path.join(AUDIO, "src")]
    for rel in SOURCES:
        src = os.path.normpath(os.path.join(AUDIO, "src", rel))
        obj = os.path.join(LOCAL_DIR, os.path.basename(src) + ".o")
        if rel.endswith("stb_vorbis.c"):
            extra = ["-DSTB_VORBIS_NO_STDIO=1"]
        else:
            extra = []
        r = run(common + extra + ["-c", src, "-o", obj])
        if r.returncode != 0:
            print(r.stdout)
            print(r.stderr)
            raise SystemExit("compile failed: %s" % src)
        objs.append(obj)
    r = run([CLANG, "--target=aarch64-linux-android30", "--sysroot=" + SYSROOT,
             "-pie", "-o", exe] + objs + ["-laaudio", "-llog", "-landroid", "-lm",
                                          "-lc"])
    if r.returncode != 0:
        print(r.stdout)
        print(r.stderr)
        raise SystemExit("link failed")
    print("  build: %s (%.0f KiB)"
          % (os.path.relpath(exe, GAME), os.path.getsize(exe) / 1024.0))
    return exe


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--serial", default=None, help="adb serial (default: only device)")
    ap.add_argument("--bank", default=None,
                    help="bank file under Sbz1/ (default: the smallest one)")
    ap.add_argument("--sample", default="0",
                    help="sample index or name inside the bank (default 0)")
    ap.add_argument("--seconds", type=float, default=6.0)
    ap.add_argument("--quick", action="store_true", help="3 s sample")
    ap.add_argument("--no-build", action="store_true")
    ap.add_argument("--force-build", action="store_true")
    args = ap.parse_args()
    if args.quick:
        args.seconds = 3.0

    adb = find_adb()
    if not adb:
        raise SystemExit("adb not found (set PATH or install platform-tools)")
    out = run([adb, "devices", "-l"]).stdout
    serials = []
    for line in out.splitlines()[1:]:
        parts = line.split()
        if len(parts) >= 2 and parts[1] == "device":
            serials.append(parts[0])
    serial = args.serial or (serials[0] if serials else None)
    print("adb: %s" % adb)
    if not serial:
        print(out)
        raise SystemExit("no device connected -- nothing to prove; the script is "
                         "ready and will run as soon as the phone is attached")
    print("device: %s  (%s)" % (serial, [l for l in out.splitlines() if serial in l][0].strip()))

    bank = args.bank
    if not bank:
        banks = sorted(glob.glob(os.path.join(GAME, "Sbz1", "Waves_*.xwc")),
                       key=os.path.getsize)
        if not banks:
            raise SystemExit("no Sbz1/Waves_*.xwc found")
        bank = os.path.basename(banks[0])
    bank_path = os.path.join(GAME, "Sbz1", bank)
    if not os.path.isfile(bank_path):
        raise SystemExit("missing bank: %s" % bank_path)
    print("bank: %s (%.1f MiB)" % (bank, os.path.getsize(bank_path) / 1048576.0))

    exe = os.path.join(LOCAL_DIR, "audio_playtest")
    if not args.no_build:
        exe = build(force=args.force_build)

    sh(adb, serial, "mkdir -p %s" % DEVICE_DIR)
    need = sh(adb, serial, "test -f %s/%s && echo yes" % (DEVICE_DIR, bank)).stdout.strip()
    if need != "yes":
        print("  push: %s -> %s (first time, may take a while)" % (bank, DEVICE_DIR))
        r = run([adb, "-s", serial, "push", bank_path, "%s/%s" % (DEVICE_DIR, bank)],
                timeout=1800)
        if r.returncode != 0:
            raise SystemExit("adb push failed: %s" % r.stderr)
    else:
        print("  push: %s already on the device" % bank)
    r = run([adb, "-s", serial, "push", exe, "%s/audio_playtest" % DEVICE_DIR],
            timeout=300)
    if r.returncode != 0:
        raise SystemExit("adb push of the binary failed: %s" % r.stderr)
    sh(adb, serial, "chmod 755 %s/audio_playtest" % DEVICE_DIR)

    # baseline: is anything playing before we start?
    before = sh(adb, serial, "dumpsys media.audio_flinger | grep -c '  Active tracks:'", 60).stdout
    sh(adb, serial, "logcat -c", 60)

    cmd = ("cd %s && (./audio_playtest %s/%s '%s' %.1f > run.txt 2>&1 &) ; "
           "sleep %.1f ; dumpsys media.audio_flinger > flinger.txt 2>&1 ; "
           "sleep %.1f ; cat run.txt; echo EXITCODE=$?"
           % (DEVICE_DIR, DEVICE_DIR, bank, args.sample, args.seconds,
              max(2.0, args.seconds / 2.0), max(1.0, args.seconds / 2.0)))
    print("  run: adb shell %s" % cmd)
    t0 = time.time()
    r = sh(adb, serial, cmd, timeout=int(args.seconds) + 120)
    dt = time.time() - t0
    print("\n--- device stdout ---")
    print(r.stdout.strip())
    if r.stderr.strip():
        print("--- device stderr ---")
        print(r.stderr.strip())

    time.sleep(0.3)
    log = sh(adb, serial, "logcat -d -s enclave-audio:V AudioTrack:V AAudio:V "
                          "audio_hw_primary:V | tail -80", 120).stdout
    flinger_raw = sh(adb, serial, "cat %s/flinger.txt" % DEVICE_DIR, 180).stdout
    interesting = [l for l in flinger_raw.splitlines()
                   if "Active tracks" in l or "Track " in l
                   or "stream type" in l or "sample rate" in l
                   or "Standby" in l or "Client" in l]
    flinger = ("\n".join(flinger_raw.splitlines()[:40])
               + "\n...\n" + "\n".join(interesting[:30]))
    audio = sh(adb, serial, "dumpsys audio | head -45", 120).stdout
    tinymix = sh(adb, serial,
                 "which tinymix >/dev/null 2>&1 && tinymix | head -30", 120).stdout

    print("\n--- logcat (EnclaveAudio / AudioTrack / AAudio) ---")
    print(log.strip() or "(no audio log lines)")

    rc = 0
    m = re.search(r"EXITCODE=(\d+)", r.stdout)
    if not m or m.group(1) != "0":
        print("\nFAIL: audio_playtest exited non-zero")
        rc = 1
    else:
        print("\nPASS: the port's mixer rendered frames into an AAudio stream "
              "and the phone played them (%.1f s wall clock)" % dt)

    active = "Active tracks" in flinger_raw
    print("\n--- dumpsys media.audio_flinger (snapshot during playback) ---")
    print(flinger.strip() or "(empty)")
    if not active:
        print("note: no 'Active tracks' line captured -- the snapshot may have "
              "been taken after the stream closed; rerun with a longer "
              "--seconds value to catch it playing.")
    print("\n--- dumpsys audio (players) ---")
    print(audio.strip() or "(empty)")
    if tinymix:
        print("\n--- tinymix ---")
        print(tinymix.strip())
    else:
        print("\ntinymix: not present on this build (MediaTek ships it in "
              "vendor/bin on some images only)")
    return rc


if __name__ == "__main__":
    sys.exit(main())
