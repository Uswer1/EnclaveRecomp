"""Host in-game input reaction test.

Runs the host harness on Iellon_Dungeon with the scripted DirectInput injector
(SREC_INPUT_DEV=1, SREC_INPUT_SEQ=state) enabled 80 s after the first input poll
(world start is ~75 s on this -O1 no-inline build), so for ~75 s the engine is
fed W down/up (800 ms each), mouse position deltas, left button, Escape down/up.
Everything else is the fast configuration (hot probes off, DS trace off).

usage: python port/work/host_input_test.py [seconds] [log_name]
"""
import os
import re
import subprocess
import sys
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
EXE = os.path.join(ROOT, "port", "srec", "out_host", "enclave_recomp_x64.exe")
WORK = os.path.join(ROOT, "port", "work")
os.makedirs(WORK, exist_ok=True)


def main():
    secs = int(sys.argv[1]) if len(sys.argv) > 1 else 175
    name = sys.argv[2] if len(sys.argv) > 2 else "host_input_state.txt"
    log = os.path.join(WORK, name)
    env = dict(os.environ)
    env.update({
        "SREC_TRACE": "0", "WIN32_TRACE": "0", "SREC_QUIET_LOAD": "1",
        "SREC_HOT_PROBES": "0", "SREC_DS_TRACE": "0",
        "SREC_MENU_TEXT": 'cg_menu "MENU"',
        "SREC_CONSOLE_CMD":
            'cg_menu "LOGO"; map "Iellon_Dungeon"; '
            'deferredscript "cg_menu \\"\\""',
        "SREC_INPUT_DEV": "1",
        "SREC_INPUT_SEQ": "state",
        "SREC_INPUT_MS": "800",
        "SREC_INPUT_DELAY": "80000",
    })
    t0 = time.time()
    with open(log, "wb") as f:
        p = subprocess.Popen([EXE], cwd=ROOT, env=env, stdout=f,
                             stderr=subprocess.STDOUT)
        print("started pid=%d log=%s secs=%d" % (p.pid, log, secs), flush=True)
        try:
            p.wait(timeout=secs)
        except subprocess.TimeoutExpired:
            p.terminate()
            try:
                p.wait(timeout=10)
            except subprocess.TimeoutExpired:
                p.kill()
                p.wait()
    print("stopped after %.1fs" % (time.time() - t0), flush=True)
    text = open(log, "r", encoding="utf-8", errors="replace").read()
    lines = text.splitlines()
    for pat in ("dinput-inject", "dinput-data", "rchain #1", "gl-census",
                "console @", "appstate", "buildscript"):
        h = [l for l in lines if pat in l]
        print("--- %s (%d) ---" % (pat, len(h)))
        for l in h[-6:]:
            print("   " + l[-140:])
    print("errors:", {p: text.count(p) for p in (
        "dispatch to unmapped", "guest halted", "TRAP", "Mda.cpp",
        "host exception", "Exception during world-rendering")}, flush=True)


if __name__ == "__main__":
    main()
