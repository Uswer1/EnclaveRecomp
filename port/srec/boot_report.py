"""Run the recompiled host binary and summarise the boot trace.

Turns a raw trace into a report: how far the guest got, which Win32 services it
used, whether it reached the message loop, and where it stopped.  Used as the
regression check after every translator/runtime fix.

    python boot_report.py [--trace N] [--timeout S]
"""
import argparse
import collections
import os
import re
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
EXE = os.path.join(HERE, "out_host", "enclave_recomp_x64.exe")
LOG = os.path.join(HERE, "out_host", "boot.log")

# guest landmarks we can recognise in the trace
LANDMARKS = {
    "0x45c58e": "PE entry (CRT startup)",
    "0x4047e0": "main()",
    "0x40dec0": "WinMain",
    "0x415e00": "CSystemWin32 / single-instance check",
    "0x45d36c": "_heap_init companion",
}


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--timeout", type=float, default=30.0)
    ap.add_argument("--tail", type=int, default=25)
    a = ap.parse_args()

    if not os.path.exists(EXE):
        raise SystemExit("build the host binary first: python build_fast.py")

    with open(LOG, "w", encoding="utf-8") as log:
        p = subprocess.Popen([EXE], stdout=log, stderr=subprocess.STDOUT,
                             cwd=os.path.dirname(EXE))
        try:
            p.wait(timeout=a.timeout)
            reason = "exited rc=%s" % p.returncode
        except subprocess.TimeoutExpired:
            p.kill()
            p.wait()
            reason = "still running after %.0fs (killed)" % a.timeout

    lines = open(LOG, encoding="utf-8", errors="replace").read().splitlines()
    calls = [l.strip()[5:].split(" (")[0] for l in lines if l.strip().startswith("call ")]
    w32 = collections.Counter(calls)
    enters = [l for l in lines if l.startswith("enter ")]
    halt = [l for l in lines if l.startswith("HALT:")]
    traps = [l for l in lines if l.startswith("TRAP at")]

    print("=" * 72)
    print("boot report: %s" % reason)
    print("trace lines      : %d" % len(lines))
    print("guest entries    : %d" % len(enters))
    print("win32 calls      : %d (%d distinct)" % (len(calls), len(w32)))
    print("traps            : %d" % len(traps))
    if enters:
        uniq = len({l.split()[1] for l in enters})
        print("distinct blocks  : %d" % uniq)
    print("-" * 72)
    if w32:
        print("win32 services used:")
        for name, n in w32.most_common(30):
            print("   %-46s %d" % (name, n))
    print("-" * 72)
    if halt:
        print("halt: %s" % halt[-1])
    for t in traps[-5:]:
        print("trap: %s" % t)
    print("-" * 72)
    print("last %d trace lines:" % a.tail)
    for l in lines[-a.tail:]:
        print("   " + l)
    print("=" * 72)
    print("full log: %s" % LOG)


if __name__ == "__main__":
    main()