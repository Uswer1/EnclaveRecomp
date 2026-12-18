"""Install the current APK and drive the port menu into Iellon_Dungeon.

Usage: python port/work/device_world_test.py [--seconds 900] [--serial SERIAL]

Sequence (what was done manually on 2026-12-14, now scripted):
  1. `adb install -r` the APK in port/apk/out.
  2. Port menu path: remove `files/srec_retail_menu` (keeps the Java level
     chooser), keep `files/srec_input_touch`.
  3. Start MainActivity and wait for the six splash movies to finish.
  4. Tap the port menu: New Game -> Campaign of Light -> Start.  The world is
     Iellon_Dungeon (also in the saved prefs).
  5. Stream logcat (written as UTF-8, because PowerShell redirection used
     UTF-16 in the earlier manual run) and poll for the milestones:
     `rchain #1`, `gl-census`, loadstate phase, and any halt markers.
  6. Take screenshots into port/work/devshots/ at several points.
  7. At the end: force-stop the app, restore `srec_retail_menu` unless
     --keep-port-menu, and print a compact verdict.

No device is required to import the module; the script exits 2 if none is
attached.  It never clears game data.
"""
import argparse
import os
import re
import shutil
import subprocess
import sys
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
PORT = os.path.join(ROOT, "port")
def _find_adb():
    exe = os.environ.get("ADB") or shutil.which("adb")
    if exe:
        return exe
    for key in ("ANDROID_SDK_ROOT", "ANDROID_HOME"):
        sdk = os.environ.get(key)
        if sdk:
            for rel in (("platform-tools", "adb.exe"), ("platform-tools", "adb")):
                p = os.path.join(sdk, *rel)
                if os.path.exists(p):
                    return p
    return "adb"


ADB = _find_adb()
APK = os.path.join(PORT, "apk", "out", "enclave-port-debug.apk")
WORK = os.path.join(PORT, "work")
SHOTS = os.path.join(WORK, "devshots")
PKG = "org.enclave.port"
ACTIVITY = PKG + "/.MainActivity"


def adb(serial, *args, timeout=300, binary=False):
    cmd = [ADB]
    if serial:
        cmd += ["-s", serial]
    cmd += list(args)
    r = subprocess.run(cmd, capture_output=True, timeout=timeout)
    if binary:
        return r.returncode, r.stdout, r.stderr
    return (r.returncode,
            r.stdout.decode("utf-8", "replace"),
            r.stderr.decode("utf-8", "replace"))


def devices():
    rc, out, err = adb(None, "devices", timeout=30)
    return [l.split("\t")[0] for l in out.splitlines()
            if "\tdevice" in l]


def current_focus(serial):
    """Focused window line, or '' if it cannot be read."""
    try:
        rc, out, _ = adb(serial, "shell",
                         "dumpsys window 2>/dev/null | grep -m1 mCurrentFocus",
                         timeout=30)
        return out.strip()
    except (subprocess.TimeoutExpired, OSError):
        return ""


def shot(serial, name):
    os.makedirs(SHOTS, exist_ok=True)
    rc, data, _ = adb(serial, "exec-out", "screencap", "-p", binary=True,
                      timeout=60)
    path = os.path.join(SHOTS, name)
    if rc == 0 and data:
        with open(path, "wb") as f:
            f.write(data)
        print("shot", path, len(data), "bytes", flush=True)
    else:
        print("shot failed", name, "rc", rc, flush=True)
    return path


def read_log(log_path):
    try:
        with open(log_path, "r", encoding="utf-8", errors="replace") as f:
            return f.read()
    except OSError:
        return ""


def pull_fb(serial):
    """Pull the engine's own framebuffer captures (files/fb_*.png, *.ppm)."""
    os.makedirs(SHOTS, exist_ok=True)
    rc, out, _ = adb(serial, "shell",
                     "run-as %s ls files 2>/dev/null" % PKG, timeout=60)
    names = [n for n in out.split()
             if re.match(r"fb_\d+(_post)?\.(png|ppm)$", n)]
    if not names:
        print("fb-captures: none in files/", flush=True)
        return 0
    got = 0
    for n in names:
        rc, data, _ = adb(serial, "exec-out", "run-as", PKG,
                          "cat", "files/" + n, binary=True, timeout=60)
        if rc == 0 and data:
            with open(os.path.join(SHOTS, "fb_" + n), "wb") as f:
                f.write(data)
            got += 1
    print("fb-captures: pulled %d/%d into %s" % (got, len(names), SHOTS),
          flush=True)
    return got


def main(argv=None):
    ap = argparse.ArgumentParser()
    ap.add_argument("--seconds", type=int, default=900)
    ap.add_argument("--serial", default=None)
    ap.add_argument("--no-install", dest="install", action="store_false",
                    default=True, help="skip `adb install -r`")
    ap.add_argument("--keep-port-menu", action="store_true")
    ap.add_argument("--input-test", action="store_true",
                    help="once rchain #1 fires, inject a touch swipe / Escape / "
                         "W and capture before/after screenshots")
    a = ap.parse_args(argv)

    devs = devices()
    if not devs:
        print("no Android device attached", flush=True)
        return 2
    serial = a.serial or devs[0]
    print("device", serial, flush=True)

    if a.install:
        print("installing", APK, flush=True)
        rc, out, err = adb(serial, "install", "-r", APK, timeout=600)
        print((out + err).strip().splitlines()[-1] if (out + err).strip()
              else "install rc=%d" % rc, flush=True)
        if rc != 0:
            return 3

    # markers: port menu (no retail marker), touch input on
    adb(serial, "shell",
        "run-as %s sh -c 'rm -f files/srec_retail_menu; "
        "touch files/srec_input_touch && ls files/srec_*'" % PKG,
        timeout=60)

    os.makedirs(WORK, exist_ok=True)
    log_path = os.path.join(WORK, "device_world_test_log.txt")
    adb(serial, "logcat", "-c", timeout=60)
    logf = open(log_path, "wb")
    lp = subprocess.Popen([ADB, "-s", serial, "logcat", "-v", "time",
                           "-s", "EnclavePort", "EnclaveGL", "EnclaveInput",
                           "enclave-audio", "AndroidRuntime", "DEBUG"],
                          stdout=logf, stderr=subprocess.DEVNULL)
    try:
        adb(serial, "shell", "am force-stop %s" % PKG, timeout=60)
        adb(serial, "shell", "input keyevent 224", timeout=30)
        adb(serial, "shell", "am start -n %s" % ACTIVITY, timeout=60)
        print("launched; waiting for splash to finish", flush=True)

        # wait for splash end (port-menu mode logs "menu: shown" when the Java
        # menu appears; "splash: starting engine" is only logged in retail mode)
        t0 = time.time()
        splash_done = False
        while time.time() - t0 < 140:
            text = read_log(log_path)
            if ("menu: shown" in text or "splash: starting engine" in text
                    or "splash: showing the port menu" in text):
                splash_done = True
                break
            time.sleep(2)
        print("splash done:", splash_done,
              "after %.1fs" % (time.time() - t0), flush=True)
        time.sleep(6)
        shot(serial, "01_menu.png")

        # New Game -> Campaign of Light -> Start
        for name, x, y in (("newgame", 1230, 556),
                           ("light", 1230, 478),
                           ("start", 1150, 941)):
            adb(serial, "shell", "input tap %d %d" % (x, y), timeout=30)
            time.sleep(3)
            shot(serial, "02_%s.png" % name)
            text = read_log(log_path)
            if "menu: new game" in text:
                print("port menu: level chosen", flush=True)
                break

        # wait for the world render and watch the rest of the run
        start = time.time()
        last_report = 0.0
        rchain = 0
        errors = []
        shot_points = [30, 90, 180]
        input_done = False
        input_t0 = 0.0
        while time.time() - start < a.seconds:
            time.sleep(5)
            text = read_log(log_path)
            # A vendor "install scan" activity (com.transsion.phonemaster) or
            # any other app can steal the foreground mid-run; that pauses the
            # game's surface and would corrupt the measurement.  Bring the
            # game back whenever it is not the focused window.
            focus = current_focus(serial)
            if focus and "org.enclave.port" not in focus:
                print("focus is not the game:", focus[:90],
                      "-> bringing it back", flush=True)
                adb(serial, "shell", "am start -n %s" % ACTIVITY, timeout=60)
                time.sleep(2)
                text = read_log(log_path)
            ms = re.findall(r"rchain #1 pc=\w+ hits=(\d+)", text)
            rchain = int(ms[-1]) if ms else 0
            for pat in ("dispatch to unmapped", "guest halted",
                        "Exception during world-rendering", "Mda.cpp",
                        "18113a7a", "host exception"):
                if pat in text and pat not in errors:
                    errors.append(pat)
            el = time.time() - start
            if el - last_report >= 60:
                last_report = el
                frames = re.findall(r"frames=(\d+)", text)
                cens = re.findall(r"gl-census: frame=(\d+).*?draws=(\d+) "
                                  r"indices=(\d+)", text)
                print("t=%5.1fs rchain#1=%d frames=%s last_census=%s errors=%s"
                      % (el, rchain, frames[-1] if frames else "?",
                         cens[-1] if cens else "?", errors), flush=True)
            for sp in list(shot_points):
                if el >= sp:
                    shot(serial, "03_%03ds.png" % sp)
                    shot_points.remove(sp)
            if a.input_test and not input_done and rchain >= 1:
                if input_t0 == 0.0:
                    input_t0 = time.time()
                    print("input-test: rchain seen; quiet baseline 40s "
                          "(clean fps window)", flush=True)
                elif time.time() - input_t0 >= 40:
                    input_done = True
                    print("input-test: starting", flush=True)
                    shot(serial, "05_before_input.png")
                    n0 = len(text)
                    adb(serial, "shell", "input swipe 1000 540 1900 540 1500",
                        timeout=30)
                    time.sleep(6)
                    shot(serial, "06_after_swipe.png")
                    t1 = read_log(log_path)
                    print("input-test: after swipe, new log lines:",
                          [l[-90:] for l in t1[n0:].splitlines()
                           if any(k in l for k in
                                  ("buildscript", "console", "gui-", "pause",
                                   "dinput", "input"))][:6], flush=True)
                    n0 = len(t1)
                    adb(serial, "shell", "input keyevent --longpress 111",
                        timeout=30)
                    time.sleep(6)
                    shot(serial, "07_after_esc.png")
                    t2 = read_log(log_path)
                    print("input-test: after Escape, new log lines:",
                          [l[-90:] for l in t2[n0:].splitlines()
                           if any(k in l for k in
                                  ("buildscript", "console", "gui-", "pause",
                                   "dinput", "input"))][:6], flush=True)
                    n0 = len(t2)
                    adb(serial, "shell", "input keyevent --longpress 51",
                        timeout=30)
                    time.sleep(6)
                    shot(serial, "08_after_w.png")
                    t3 = read_log(log_path)
                    print("input-test: after W, new log lines:",
                          [l[-90:] for l in t3[n0:].splitlines()
                           if any(k in l for k in
                                  ("buildscript", "console", "gui-", "pause",
                                   "dinput", "input"))][:6], flush=True)
                    n0 = len(t3)
                    adb(serial, "shell", "input keyevent --longpress 111",
                        timeout=30)
                    time.sleep(6)
                    shot(serial, "09_after_esc2.png")
                    t4 = read_log(log_path)
                    print("input-test: after 2nd Escape, new log lines:",
                          [l[-90:] for l in t4[n0:].splitlines()
                           if any(k in l for k in
                                  ("buildscript", "console", "gui-", "pause",
                                   "dinput", "input"))][:6], flush=True)
                    # Deliberate pause/resume: HOME then back.  Validates the
                    # EGL re-bind fix (gles_ensure_current): the picture must
                    # come back, not stay black.
                    adb(serial, "shell", "input keyevent 3", timeout=30)
                    time.sleep(3)
                    shot(serial, "10_home.png")
                    adb(serial, "shell", "am start -n %s" % ACTIVITY,
                        timeout=60)
                    time.sleep(8)
                    shot(serial, "11_after_home_resume.png")
                    t5 = read_log(log_path)
                    print("input-test: after HOME/resume, new log lines:",
                          [l[-90:] for l in t5[n0:].splitlines()
                           if any(k in l for k in
                                  ("onPause", "onResume", "surface",
                                   "paused", "resumed", "fb-target"))][:8],
                          flush=True)
            if errors:
                break

        shot(serial, "04_end.png")
        pull_fb(serial)
        text = read_log(log_path)
        ms = re.findall(r"rchain #1 pc=\w+ hits=(\d+)", text)
        frames = re.findall(r"frames=(\d+)", text)
        print("FINAL rchain#1=%s frames=%s errors=%s log=%s"
              % (ms[-1] if ms else "0", frames[-1] if frames else "?",
                 errors, log_path), flush=True)
        # keep a per-run copy: the next run overwrites device_world_test_log.txt
        try:
            arch = log_path.replace(
                ".txt", "_%s.txt" % time.strftime("%Y%m%d_%H%M%S"))
            shutil.copy2(log_path, arch)
            print("log archived:", arch, flush=True)
        except OSError as e:
            print("log archive failed:", e, flush=True)
    finally:
        lp.terminate()
        try:
            lp.wait(timeout=10)
        except subprocess.TimeoutExpired:
            lp.kill()
        logf.close()
        adb(serial, "shell", "am force-stop %s" % PKG, timeout=60)
        if not a.keep_port_menu:
            adb(serial, "shell",
                "run-as %s sh -c 'touch files/srec_retail_menu'" % PKG,
                timeout=60)
    return 0


if __name__ == "__main__":
    sys.exit(main())
