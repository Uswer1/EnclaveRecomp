"""Run the arm64 native build commands without ninja.

The ninja 1.10.2 shipped with the NDK hangs before spawning any compiler in
this environment (its dry-run and `-t commands` work, an actual build idles in
Wait/EventPairLow with no children).  The 60 commands extracted by
`ninja -t commands` are complete and topologically ordered, so run the 58
compile commands with a small thread pool, then the two link commands.
"""
import concurrent.futures
import os
import subprocess
import sys
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BD = os.path.join(ROOT, "port", "apk", "build", "native")
CMD_FILE = os.environ.get("ENCLAVE_NINJA_COMMANDS", os.path.join(ROOT, "port", "work", "ninja_commands.txt"))
LOG_DIR = os.path.join(ROOT, "port", "work", "native_manual")
os.makedirs(LOG_DIR, exist_ok=True)

cmds = [
    line.strip()
    for line in open(CMD_FILE, encoding="utf-8", errors="replace")
    if line.strip()
]
if len(cmds) != 60:
    print("unexpected command count", len(cmds), flush=True)
    sys.exit(2)

compile_idx = [i for i, c in enumerate(cmds) if " -c " in c]
link_idx = [i for i in range(len(cmds)) if i not in compile_idx]
print("compiles", len(compile_idx), "links", link_idx, flush=True)


def run_one(i):
    log_path = os.path.join(LOG_DIR, "%02d.log" % i)
    t0 = time.time()
    with open(log_path, "w", encoding="utf-8", errors="replace") as lf:
        p = subprocess.run(cmds[i], cwd=BD, shell=True, stdout=lf,
                           stderr=subprocess.STDOUT)
    return i, p.returncode, time.time() - t0, log_path


t0 = time.time()
bad = []
with concurrent.futures.ThreadPoolExecutor(max_workers=6) as ex:
    futs = [ex.submit(run_one, i) for i in compile_idx]
    for fut in concurrent.futures.as_completed(futs):
        i, rc, dt, log_path = fut.result()
        print("compile %02d rc=%d %.1fs" % (i, rc, dt), flush=True)
        if rc != 0:
            bad.append((i, log_path))
            print("--- failure tail", log_path, flush=True)
            with open(log_path, encoding="utf-8", errors="replace") as f:
                print("".join(f.readlines()[-30:]), flush=True)

if bad:
    print("COMPILE FAILED", [b[0] for b in bad], flush=True)
    sys.exit(1)

for i in link_idx:
    i, rc, dt, log_path = run_one(i)
    print("link %02d rc=%d %.1fs" % (i, rc, dt), flush=True)
    if rc != 0:
        print("--- failure tail", log_path, flush=True)
        with open(log_path, encoding="utf-8", errors="replace") as f:
            print("".join(f.readlines()[-50:]), flush=True)
        sys.exit(1)

print("native build complete in %.1fs" % (time.time() - t0), flush=True)
