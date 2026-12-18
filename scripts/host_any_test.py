"""Generic host run: custom start script / auto-join script.

usage: python port/work/host_any_test.py <seconds> <logname> [console_cmd] [join_cmd] [join_delay_ms]

Defaults: console_cmd = cg_menu "LOGO"; map "Iellon_Dungeon"; deferredscript "cg_menu \"\""
          join_cmd = "" (off), join_delay_ms = 6000
Fast configuration: hot probes off, DS trace off, quiet load, scripted input off.
"""
import os
import subprocess
import sys
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
EXE = os.path.join(ROOT, "port", "srec", "out_host", "enclave_recomp_x64.exe")
WORK = os.path.join(ROOT, "port", "work")
os.makedirs(WORK, exist_ok=True)


def main():
    secs = int(sys.argv[1]) if len(sys.argv) > 1 else 150
    name = sys.argv[2] if len(sys.argv) > 2 else "host_any.txt"
    start = os.environ.get("HOST_START") or (sys.argv[3] if len(sys.argv) > 3 else
        'cg_menu "LOGO"; map "Iellon_Dungeon"; deferredscript "cg_menu \\"\\""')
    join = os.environ.get("HOST_JOIN") or (sys.argv[4] if len(sys.argv) > 4 else "")
    delay = os.environ.get("HOST_JOIN_DELAY") or (sys.argv[5] if len(sys.argv) > 5 else "6000")
    log = os.path.join(WORK, name)
    env = dict(os.environ)
    env.update({
        "SREC_TRACE": os.environ.get("SREC_TRACE", "0"),
        "WIN32_TRACE": os.environ.get("WIN32_TRACE", "0"),
        "SREC_QUIET_LOAD": os.environ.get("SREC_QUIET_LOAD", "1"),
        "SREC_HOT_PROBES": os.environ.get("SREC_HOT_PROBES", "0"),
        "SREC_DS_TRACE": os.environ.get("SREC_DS_TRACE", "0"),
        # perf-agent (task-14): the 240-frame debug block (heap validate/report,
        # watchdog, thread samples, console-heap scan) is diagnostic; off by
        # default in this fast run, enable with SREC_FRAME_DIAG=1.
        "SREC_FRAME_DIAG": os.environ.get("SREC_FRAME_DIAG", "0"),
        "SREC_MENU_TEXT": 'cg_menu "MENU"',
        "SREC_CONSOLE_CMD": start,
        "SREC_JOIN_CMD": join,
        "SREC_JOIN_DELAY_MS": delay,
    })
    inp = os.environ.get("HOST_INPUT", "")
    if inp:
        env["SREC_INPUT_DEV"] = "1"
        env["SREC_INPUT_SEQ"] = inp if inp != "1" else "state"
        env["SREC_INPUT_MS"] = os.environ.get("HOST_INPUT_MS", "800")
        env["SREC_INPUT_DELAY"] = os.environ.get("HOST_INPUT_DELAY", "20000")
    else:
        env.pop("SREC_INPUT_DEV", None)
    if os.environ.get("HOST_JOIN_ANY", "") not in ("", "0"):
        env["SREC_JOIN_ANY"] = "1"
    else:
        env.pop("SREC_JOIN_ANY", None)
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
    for pat in ("autojoin", "dispatch to unmapped", "faultsite",
                "guest thread finished", "console @", "rchain #1",
                "frames="):
        h = [l for l in lines if pat in l]
        print("--- %s (%d) ---" % (pat, len(h)))
        for l in h[-4:]:
            print("   " + l[-140:])
    print("errors:", {p: text.count(p) for p in (
        "dispatch to unmapped", "guest halted", "TRAP", "Mda.cpp",
        "host exception", "Exception during world-rendering")}, flush=True)


if __name__ == "__main__":
    main()
