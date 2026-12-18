"""Split the generated C file into chunks and syntax-check each chunk.

Large translation units make compiler diagnostics ambiguous (a single bad
function can hide the rest of the file), so this checks each function group
separately and reports which generated function fails.
"""
import os
import subprocess
import sys

SREC = os.path.dirname(os.path.abspath(__file__))
OUT = os.path.join(SREC, "out_host")
NDK_BIN = os.path.join(SREC, "..", "toolchain", "sdk", "ndk", "28.2.13676358",
                       "android-ndk-r28c", "toolchains", "llvm", "prebuilt",
                       "windows-x86_64", "bin")
CLANG = os.path.join(NDK_BIN, "clang.exe")
RUNTIME = os.path.join(SREC, "runtime")
WORK = os.path.join(SREC, "work")

TARGET = ["--target=x86_64-pc-windows-msvc"]


def split_functions(src):
    marker = "/* guest 0x"
    parts = []
    idx = 0
    while True:
        j = src.find(marker, idx)
        if j < 0:
            break
        k = src.find("\n\n", j)
        if k < 0:
            k = len(src)
        parts.append(src[j:k])
        idx = k
    return parts


def main():
    path = sys.argv[1] if len(sys.argv) > 1 else os.path.join(OUT, "enclave.c")
    src = open(path, encoding="utf-8").read()
    funcs = split_functions(src)
    print("functions:", len(funcs))
    os.makedirs(WORK, exist_ok=True)
    env = dict(os.environ)
    env["TMP"] = os.path.join(SREC, "..", "downloads")
    env["TEMP"] = env["TMP"]
    bad = []
    chunk = 25
    for i in range(0, len(funcs), chunk):
        group = funcs[i:i + chunk]
        test = os.path.join(WORK, "chunk.c")
        with open(test, "w", encoding="utf-8") as f:
            f.write('#include "srec.h"\n')
            f.write("#include \"srec_all.h\"\n")
            f.write("\n\n".join(group))
            f.write("\n")
        r = subprocess.run([CLANG] + TARGET + ["-fsyntax-only", "-w", "-ferror-limit=3",
                                               "-I", RUNTIME, "-I", OUT, test],
                           capture_output=True, text=True, env=env, timeout=600)
        if r.returncode != 0:
            names = [g.split("*/")[0].replace("/* guest ", "") for g in group]
            errs = [l for l in r.stderr.splitlines() if "error:" in l][:3]
            print("FAIL group @%d %s" % (i, names[:2]))
            for e in errs:
                print("   ", e[:200])
            bad.append((i, names[:2], errs))
    print("bad groups:", len(bad))


if __name__ == "__main__":
    main()