"""Generate the AArch64 translation units for the Android build.

This is the arm64 twin of ``port/srec/build_fast.py:translate()``.  It emits
exactly the same C the Windows harness generates (the recompiled x86 guest code
is target independent C) but writes it to ``port/srec/out_arm64`` so the NDK
build can glob it without disturbing ``out_host``.

Why a separate directory instead of a flag on build_fast.py:

  * ``out_host`` holds x86-64 objects and the host .exe; mixing an Android
    object tree into it would invalidate the host's incremental build.
  * the module base table is duplicated here on purpose (see BASES), so an
    arm64-only re-layout can be tried without touching the host build.  It is
    currently identical to ``modules_info.BASES`` and *must* stay identical to
    whatever the runtime loader maps, otherwise every entry in the generated
    function table points at the wrong guest address -- ``verify_bases()``
    fails closed on divergence.

Resumability
------------
Translating all nine modules takes ~20 minutes.  Each module is therefore
translated independently and checkpointed:

    out_arm64/<module>.c            the translated C for that image
    out_arm64/parts/<module>.json   its declarations + dispatch entries
    out_arm64/srec_all.h            assembled declarations   (derived)
    out_arm64/func_table.c          assembled dispatch table (derived)

Both the .c and the .json are written to a temporary file and renamed, so an
interrupted run never leaves a half-written checkpoint.  Re-running skips every
module whose checkpoint matches the current translator fingerprint, which makes
``python gen_arm64.py`` idempotent and cheap to repeat.  The two derived files
are always rewritten from the checkpoints, in MODULES order, so the result is
byte-identical whether it took one run or ten.

    python port/apk/tools/gen_arm64.py                 # generate what is missing
    python port/apk/tools/gen_arm64.py --force         # regenerate everything
    python port/apk/tools/gen_arm64.py --module MXR.dll
    python port/apk/tools/gen_arm64.py --check         # exit 1 if incomplete
"""
import argparse
import hashlib
import json
import os
import sys
import time

# --- locate the port tree ---------------------------------------------------
HERE = os.path.dirname(os.path.abspath(__file__))          # port/apk/tools
APK = os.path.dirname(HERE)                                # port/apk
PORT = os.path.dirname(APK)                                # port
SREC = os.path.join(PORT, "srec")
sys.path.insert(0, SREC)
sys.path.insert(0, os.path.join(PORT, "toolchain", "pylib"))

import srec                                           # noqa: E402
from pe import PE                                     # noqa: E402
import modules_info                                   # noqa: E402

OUT = os.path.join(SREC, "out_arm64")
PARTS = os.path.join(OUT, "parts")
GAME = os.path.dirname(PORT)                          # installed game root
STAGE = os.path.join(PORT, "stage", "Enclave")        # verified staged copy

# Guest load bases for the arm64 build.
#
# These are *guest* (x86) addresses baked into the generated function table and
# into the `mov reg, imm32` constants inside the translated code; they have
# nothing to do with host AArch64 addresses.  They must match what
# runtime/loader.c maps the images at, i.e. modules_info.BASES.
BASES = {
    "Enclave.exe": 0x00400000,
    "MSystem.dll": 0x10000000,
    "MCCDyn.dll": 0x12000000,
    "MXR.dll": 0x14000000,
    "GameClasses.dll": 0x16000000,
    "GameWorld.dll": 0x18000000,
    "RndrGL.dll": 0x1A000000,
    "RndrD3D8.dll": 0x1C000000,
    "binkw32.dll": 0x30000000,
}

MODULES = list(modules_info.MODULES)

# Sources whose change invalidates every generated translation unit.
TRANSLATOR = ("srec.py", "pe.py", "fpu_translate.py", "translate_extra.py",
              "x86_common.py", "modules_info.py")

# A module is looked up in the install root first, then in the staged copy, so
# the generator also works on a machine that only has port/stage/Enclave.
ROOTS = [GAME, STAGE]


def short_name(rel):
    return rel.split("/")[-1].split("\\")[-1]


def symbol_prefix(rel):
    return "f_" + os.path.splitext(short_name(rel))[0].lower()


def module_path(rel):
    for root in ROOTS:
        p = os.path.join(root, rel.replace("/", os.sep))
        if os.path.exists(p):
            return p
    raise SystemExit("gen_arm64: cannot find module %r\n  looked in:\n    %s"
                     % (rel, "\n    ".join(ROOTS)))


def verify_bases():
    """Generated table and runtime loader must agree, or every call is wrong."""
    seen = set()
    for rel in MODULES:
        short = short_name(rel)
        seen.add(short)
        if short not in BASES:
            raise SystemExit("gen_arm64: no base for %r (module %r)"
                             % (short, rel))
        if short not in modules_info.BASES:
            raise SystemExit("gen_arm64: runtime loader does not know %r"
                             % (short,))
        if modules_info.BASES[short] != BASES[short]:
            raise SystemExit(
                "gen_arm64: arm64 base for %s is 0x%08x but the runtime loader"
                " uses 0x%08x; the generated function table would be wrong"
                % (short, BASES[short], modules_info.BASES[short]))
    stale = set(BASES) - seen
    if stale:
        raise SystemExit("gen_arm64: stale base entries %r" % sorted(stale))


def fingerprint():
    """Identity of the translator that produced a checkpoint."""
    h = hashlib.sha1()
    for f in TRANSLATOR:
        p = os.path.join(SREC, f)
        st = os.stat(p)
        h.update(("%s:%d:%d;" % (f, st.st_size, int(st.st_mtime))).encode())
    return h.hexdigest()


def atomic_write(path, text):
    tmp = path + ".tmp"
    with open(tmp, "w", encoding="utf-8", newline="\n") as f:
        f.write(text)
    os.replace(tmp, path)


def part_path(rel):
    base = os.path.splitext(short_name(rel))[0].lower()
    return os.path.join(PARTS, base + ".json")


def load_part(rel, fp):
    """Valid checkpoint for this module, or None."""
    p = part_path(rel)
    if not os.path.exists(p):
        return None
    try:
        with open(p, "r", encoding="utf-8") as f:
            part = json.load(f)
    except (OSError, ValueError):
        return None
    if part.get("fingerprint") != fp:
        return None
    base = os.path.splitext(short_name(rel))[0].lower()
    if not os.path.exists(os.path.join(OUT, base + ".c")):
        return None
    return part


def gen_module(rel, fp):
    """Translate one PE image; returns and checkpoints its part record."""
    t0 = time.time()
    path = module_path(rel)
    short = short_name(rel)
    base = os.path.splitext(short)[0].lower()
    image_base = BASES[short]
    pe = PE(path)
    rc = srec.Recompiler(pe, symbol_prefix(rel), base=image_base)

    decls = []
    entries = []
    chunks = []
    for fs in rc.func_starts:
        name, src, _ = rc.gen_function(fs)
        chunks.append(src)
        decls.append(name)
        # Every block start of this function maps to it, so a return into the
        # middle of a function can still be dispatched.
        starts = [fs]
        if fs in rc.cfg.blocks:
            starts += [b for b in rc.func_blocks.get(fs, [])
                       if b in rc.cfg.blocks]
        for b in starts:
            entries.append([image_base + b, name])

    body = ['#include "srec.h"', '#include "mini.h"', '#include "srec_all.h"']
    body.append("\n\n".join(chunks))
    body.append("")
    atomic_write(os.path.join(OUT, base + ".c"), "\n".join(body))

    part = {
        "module": rel,
        "short": short,
        "base": image_base,
        "prefix": symbol_prefix(rel),
        "fingerprint": fp,
        "generated": time.strftime("%Y-%m-%dT%H:%M:%S"),
        "funcs": len(rc.func_starts),
        "insns": rc.stats["insns"],
        "unsupported": sum(v["count"] for v in rc.stats["unsupported"].values()),
        "decls": decls,
        "entries": entries,
        "seconds": round(time.time() - t0, 1),
    }
    atomic_write(part_path(rel), json.dumps(part, separators=(",", ":")))
    print("  %-20s funcs=%5d insns=%6d unsupported=%4d entries=%6d  (%.0fs)"
          % (short, part["funcs"], part["insns"], part["unsupported"],
             len(entries), part["seconds"]), flush=True)
    return part


def assemble(parts):
    """Write srec_all.h + func_table.c from the per-module checkpoints."""
    hdr = ['#include "srec.h"', '#include "mini.h"']
    entries = []
    for part in parts:
        for name in part["decls"]:
            hdr.append("void %s(cpu_t *cpu);" % name)
        for addr, name in part["entries"]:
            entries.append((addr, name))
    atomic_write(os.path.join(OUT, "srec_all.h"), "\n".join(hdr) + "\n")

    entries.sort()
    tab = ['#include "srec.h"', '#include "srec_all.h"',
           "const srec_fn_entry g_funcs[] = {"]
    for addr, name in entries:
        tab.append("  {0x%xu, %s}," % (addr, name))
    tab.append("};")
    tab.append("const unsigned g_func_count = %d;" % len(entries))
    atomic_write(os.path.join(OUT, "func_table.c"), "\n".join(tab) + "\n")
    return len(entries)


def status(fp):
    rows = []
    for rel in MODULES:
        part = load_part(rel, fp)
        rows.append((short_name(rel), part is not None, part))
    return rows


def main(argv=None):
    global OUT, PARTS
    ap = argparse.ArgumentParser(
        description="Generate port/srec/out_arm64 from the game modules.")
    ap.add_argument("--force", action="store_true",
                    help="re-translate every module even if checkpointed")
    ap.add_argument("--module", action="append", default=None,
                    metavar="NAME",
                    help="only this module (e.g. MXR.dll or Sbz1/GameWorld.dll)")
    ap.add_argument("--check", action="store_true",
                    help="report status and exit 1 unless out_arm64 is complete")
    ap.add_argument("--out", default=OUT, help="output directory override")
    a = ap.parse_args(argv)

    OUT = os.path.abspath(a.out)
    PARTS = os.path.join(OUT, "parts")
    verify_bases()
    fp = fingerprint()

    if a.check:
        rows = status(fp)
        for name, ok, part in rows:
            extra = "" if not ok else (" %d funcs" % part["funcs"])
            print("  %-20s %s%s" % (name, "ok" if ok else "MISSING/STALE", extra))
        for derived in ("srec_all.h", "func_table.c"):
            p = os.path.join(OUT, derived)
            print("  %-20s %s" % (derived,
                                  "ok" if os.path.exists(p) else "MISSING"))
        ok = all(r[1] for r in rows)
        print("gen_arm64: %s" % ("complete" if ok else "incomplete"))
        return 0 if ok else 1

    todo = MODULES
    if a.module:
        wanted = {m.lower() for m in a.module}
        todo = [rel for rel in MODULES
                if short_name(rel).lower() in wanted or rel.lower() in wanted]
        if not todo:
            raise SystemExit("gen_arm64: --module matched nothing (known: %s)"
                             % ", ".join(short_name(m) for m in MODULES))

    os.makedirs(PARTS, exist_ok=True)
    parts = []
    t0 = time.time()
    for rel in MODULES:
        part = None if a.force else load_part(rel, fp)
        if rel in todo and part is None:
            part = gen_module(rel, fp)
        elif part is not None and rel in todo:
            print("  %-20s cached" % short_name(rel), flush=True)
        parts.append(part)

    missing = [r for r, p in zip(MODULES, parts) if p is None]
    if missing:
        print("gen_arm64: %d module(s) still to translate: %s"
              % (len(missing), ", ".join(short_name(m) for m in missing)),
              flush=True)
        return 1

    total = assemble(parts)
    print("gen_arm64: complete -- %d modules, %d dispatch entries -> %s"
          % (len(parts), total, OUT))
    if time.time() - t0 > 5:
        print("gen_arm64: %.1f min this run" % ((time.time() - t0) / 60.0))
    return 0


if __name__ == "__main__":
    sys.exit(main())
