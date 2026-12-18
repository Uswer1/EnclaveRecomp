"""Recompile selected arm64 objects and relink libenclave_port.so without ninja.

Usage: python rebuild_native_one.py <command-index> [<command-index> ...]

The ninja commands are the ones saved by `ninja -t commands` (the bundled ninja
1.10.2 stalls before spawning compilers here).  Indices 53 and 59 are the
archive and shared-library link steps and are always run last.
"""
import os
import subprocess
import sys
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BD = os.path.join(ROOT, "port", "apk", "build", "native")
CMD_FILE = os.environ.get("ENCLAVE_NINJA_COMMANDS", os.path.join(ROOT, "port", "work", "ninja_commands.txt"))

lines = [l.strip() for l in open(CMD_FILE, encoding="utf-8", errors="replace")
         if l.strip()]
if len(lines) != 60:
    raise SystemExit("unexpected command count %d" % len(lines))

idx = [int(a) for a in sys.argv[1:]]
if not idx:
    raise SystemExit("give at least one compile command index")
if 53 in idx or 59 in idx:
    raise SystemExit("53/59 are link steps and are added automatically")


def run(i):
    t0 = time.time()
    p = subprocess.run(lines[i], cwd=BD, shell=True)
    print("cmd %02d rc=%d %.1fs" % (i, p.returncode, time.time() - t0),
          flush=True)
    return p.returncode


for i in idx:
    if run(i) != 0:
        raise SystemExit("compile %d failed" % i)
for i in (53, 59):
    if run(i) != 0:
        raise SystemExit("link %d failed" % i)
print("done", flush=True)
