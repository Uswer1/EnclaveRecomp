"""Host test: start Iellon_Dungeon under the Campaign game class (the retail
single-player flow: setgamekey current_campaign=LIGHT; setgameclass Campaign;
map <world>) instead of the bare map command (which starts the P3 multiplayer
lobby / character-select screen), then inject keys/mouse to see whether the
game enters playable gameplay.

usage: python port/work/host_campaign_test.py [seconds] [log_name] [campaign]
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
    secs = int(sys.argv[1]) if len(sys.argv) > 1 else 190
    name = sys.argv[2] if len(sys.argv) > 2 else "host_campaign_input.txt"
    camp = sys.argv[3] if len(sys.argv) > 3 else "LIGHT"
    log = os.path.join(WORK, name)
    env = dict(os.environ)
    env.update({
        "SREC_TRACE": "0", "WIN32_TRACE": "0", "SREC_QUIET_LOAD": "1",
        "SREC_HOT_PROBES": "0", "SREC_DS_TRACE": "0",
        "SREC_MENU_TEXT": 'cg_menu "MENU"',
        "SREC_CONSOLE_CMD":
            'cg_menu "LOGO"; setgamekey "current_campaign","%s"; '
            'setgameclass "Campaign"; map "Iellon_Dungeon"; '
            'deferredscript "cg_menu \\"\\""' % camp,
        "SREC_INPUT_DEV": "1",
        "SREC_INPUT_SEQ": "state",
        "SREC_INPUT_MS": "800",
        "SREC_INPUT_DELAY": "80000",
    })
    t0 = time.time()
    with open(log, "wb") as f:
        p = subprocess.Popen([EXE], cwd=ROOT, env=env, stdout=f,
                             stderr=subprocess.STDOUT)
        print("started pid=%d log=%s secs=%d campaign=%s"
              % (p.pid, log, secs, camp), flush=True)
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
                "console @", "appstate", "loadstate", "Precache_Perform",
                "setgameclass", "Campaign"):
        h = [l for l in lines if pat in l]
        print("--- %s (%d) ---" % (pat, len(h)))
        for l in h[-5:]:
            print("   " + l[-140:])
    print("errors:", {p: text.count(p) for p in (
        "dispatch to unmapped", "guest halted", "TRAP", "Mda.cpp",
        "host exception", "Exception during world-rendering")}, flush=True)


if __name__ == "__main__":
    main()
