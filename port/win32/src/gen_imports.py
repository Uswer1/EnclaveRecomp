#!/usr/bin/env python3
"""Generate imports.json + inventory.md for the Enclave Win32 shim.

Uses port/tools/peinfo.py (the workspace's PE reader) to enumerate the import
directory of all nine shipped 32-bit PE images, then:

  * groups the imports by normalised module name (lower case, extension
    stripped, '-' -> '_'), which is exactly the grouping the static
    recompiler uses in srec.py::_bind_imports;
  * derives the C symbol the generated code will call for every import,
    following the translator convention verbatim:

        dll  = "<module>".lower().split(".")[0]
        name = imported_name or "ord_<ordinal>"
        name = name.replace("@", "_").replace("?", "_").replace("$", "_")
        symbol = "win_%s_%s" % (dll, name)

  * cross-references which symbols the shim already implements (scanned out of
    include/*.h and src/*.c) so the report is always in sync with the code;
  * writes port/win32/imports.json and port/win32/inventory.md.

Usage:
    python port/win32/src/gen_imports.py            # regenerate both files
    python port/win32/src/gen_imports.py --check    # exit 1 if stale
"""
import argparse
import json
import os
import re
import sys
from collections import OrderedDict

HERE = os.path.dirname(os.path.abspath(__file__))
WIN32 = os.path.dirname(HERE)                 # port/win32
PORT = os.path.dirname(WIN32)                 # port
ROOT = os.path.dirname(PORT)                  # <repo root>
TOOLS = os.path.join(PORT, "tools")

if TOOLS not in sys.path:
    sys.path.insert(0, TOOLS)
import peinfo  # noqa: E402

# --------------------------------------------------------------------------
# The nine shipped PE images (relative to the game install root).
# --------------------------------------------------------------------------
BINARIES = [
    ("Enclave.exe", "Enclave.exe"),
    ("MSystem.dll", "MSystem.dll"),
    ("MCCDyn.dll", "MCCDyn.dll"),
    ("MXR.dll", "MXR.dll"),
    ("Sbz1/GameClasses.dll", "Sbz1\\GameClasses.dll"),
    ("Sbz1/GameWorld.dll", "Sbz1\\GameWorld.dll"),
    ("RndrGL.dll", "RndrGL.dll"),
    ("RndrD3D8.dll", "RndrD3D8.dll"),
    ("binkw32.dll", "binkw32.dll"),
]

# Modules that are recompiled from their own PE; imports from these are
# satisfied by the translated image itself, never by our stubs.
RECOMPILED = {
    "msystem", "mccdyn", "mxr", "gameclasses", "gameworld",
    "rndrgl", "rndrd3d8", "rndrd3d", "enclave",
}

# System modules we implement (or intend to implement) in this shim.
SHIM_MODULES = {
    "kernel32", "user32", "gdi32", "advapi32", "winmm",
    "dinput", "dsound", "comctl32", "avifil32", "binkw32",
    "opengl32", "glu32", "d3d8", "d3dx8", "ddraw",
}


def norm_dll(dll):
    """srec.py::_bind_imports: dll.lower().split('.')[0] with '-' -> '_'."""
    return dll.lower().split(".")[0].replace("-", "_")


def sym_name(dll, name):
    """srec.py::_bind_imports symbol derivation, byte for byte."""
    if not name:
        return None
    if name.startswith("#"):                      # peinfo ordinal form
        name = "ord_" + name[1:]
    nm = name.replace("@", "_").replace("?", "_").replace("$", "_")
    return "win_%s_%s" % (norm_dll(dll), nm)


def scan_implemented():
    """Collect every win_* symbol that has a definition in include/ or src/."""
    pat = re.compile(r"\b(win_[A-Za-z0-9]+_[A-Za-z0-9_]+)\s*\(")
    found = {}
    for d in ("include", "src"):
        dd = os.path.join(WIN32, d)
        if not os.path.isdir(dd):
            continue
        for fn in sorted(os.listdir(dd)):
            if not fn.endswith((".c", ".h")):
                continue
            path = os.path.join(dd, fn)
            with open(path, "r", encoding="utf-8", errors="replace") as f:
                text = f.read()
            for m in pat.finditer(text):
                found.setdefault(m.group(1), set()).add(fn)
    return found


def build():
    per_binary = OrderedDict()
    by_dll = OrderedDict()          # norm dll -> OrderedDict(name -> set(binary))
    by_dll_sources = OrderedDict()  # norm dll -> set(original spelling)
    total = 0
    for rel, disp in BINARIES:
        path = os.path.join(ROOT, rel.replace("/", os.sep))
        if not os.path.isfile(path):
            print("warning: missing %s" % path, file=sys.stderr)
            per_binary[disp] = {"error": "file not found"}
            continue
        pe = peinfo.PE(path)
        imps = pe.imports()
        entry = OrderedDict()
        n = 0
        for dll, names in imps.items():
            key = norm_dll(dll)
            entry[norm_dll_orig := dll] = names
            dst = by_dll.setdefault(key, OrderedDict())
            by_dll_sources.setdefault(key, set()).add(dll)
            for nm in names:
                dst.setdefault(nm, set()).add(disp)
            n += len(names)
        s = pe.summary()
        per_binary[disp] = OrderedDict(
            pe32=not pe.is64, arch=s["arch"], subsystem=s["subsystem"],
            image_base=hex(pe.image_base), size=os.path.getsize(path),
            import_count=n, import_modules=len(imps), imports=entry,
        )
        total += n
    return per_binary, by_dll, by_dll_sources, total


def classify(dll):
    if dll in RECOMPILED:
        return "recompiled"
    if dll in SHIM_MODULES:
        return "shim"
    return "unknown"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--check", action="store_true",
                    help="do not write; exit 1 when the files are out of date")
    args = ap.parse_args()

    per_binary, by_dll, by_dll_sources, total = build()
    implemented = scan_implemented()

    # one symbol per (dll, import); the same import can appear in many images
    symbols = OrderedDict()
    for dll, names in by_dll.items():
        for nm in names:
            sym = sym_name(dll, nm)
            if sym is None:
                continue
            rec = symbols.setdefault(sym, {"dll": dll, "name": nm,
                                           "binaries": []})
            rec["binaries"] = sorted(names[nm])

    for sym, rec in symbols.items():
        rec["implemented"] = sym in implemented
        rec["impl_files"] = sorted(implemented.get(sym, ()))

    doc = OrderedDict()
    doc["schema"] = "enclave-win32-imports/1"
    doc["generated_from"] = "port/tools/peinfo.py"
    doc["translator_convention"] = (
        "dll=module.lower().split('.')[0]; name=name or 'ord_<ord>'; "
        "name=name.replace('@','_').replace('?','_').replace('$','_'); "
        "symbol='win_%s_%s' % (dll, name)")
    doc["root"] = ROOT
    doc["binaries"] = per_binary
    doc["total_imports"] = total
    doc["modules"] = OrderedDict()
    for dll in sorted(by_dll):
        names = by_dll[dll]
        doc["modules"][dll] = OrderedDict(
            classification=classify(dll),
            source_spellings=sorted(by_dll_sources[dll]),
            import_count=len(names),
            names=list(names.keys()),
            symbols=[sym_name(dll, n) for n in names],
        )
    doc["symbols"] = symbols
    doc["counts"] = OrderedDict(
        total_imports=total,
        total_unique_symbols=len(symbols),
        implemented=sum(1 for r in symbols.values() if r["implemented"]),
        shim_modules=sum(1 for d in by_dll if classify(d) == "shim"),
        recompiled_modules=sum(1 for d in by_dll if classify(d) == "recompiled"),
        unique_imports_per_module={d: len(by_dll[d]) for d in sorted(by_dll)},
    )

    json_text = json.dumps(doc, indent=1) + "\n"
    md_text = render_md(doc, symbols, by_dll, per_binary)

    jpath = os.path.join(WIN32, "imports.json")
    mpath = os.path.join(WIN32, "inventory.md")

    if args.check:
        stale = 0
        for p, new in ((jpath, json_text), (mpath, md_text)):
            old = ""
            if os.path.isfile(p):
                with open(p, "r", encoding="utf-8") as f:
                    old = f.read()
            if old != new:
                print("STALE %s" % p)
                stale = 1
        return stale

    with open(jpath, "w", encoding="utf-8", newline="\n") as f:
        f.write(json_text)
    with open(mpath, "w", encoding="utf-8", newline="\n") as f:
        f.write(md_text)
    print("wrote %s (%d bytes)" % (jpath, len(json_text)))
    print("wrote %s (%d bytes)" % (mpath, len(md_text)))
    print("binaries=%d total_imports=%d unique_symbols=%d implemented=%d"
          % (len(per_binary), total, len(symbols),
             doc["counts"]["implemented"]))
    return 0


def render_md(doc, symbols, by_dll, per_binary):
    L = []
    A = L.append
    c = doc["counts"]
    A("# Win32 import inventory -- Enclave (2002, Starbreeze engine)")
    A("")
    A("Generated by `port/win32/src/gen_imports.py` from `port/tools/peinfo.py`;"
      " do not edit by hand.")
    A("")
    A("Every shipped image is 32-bit x86 `PE32`.  Import counts below are raw"
      " *entries* (a name imported by five images counts five times);"
      " `unique` is the number of distinct symbol names per module.")
    A("")
    A("## Totals")
    A("")
    A("| | |")
    A("|---|---|")
    A("| binaries scanned | %d |" % len(per_binary))
    A("| raw import entries | %d |" % c["total_imports"])
    A("| unique C symbols (`win_<dll>_<name>`) | %d |" % c["total_unique_symbols"])
    A("| implemented in this shim | %d |" % c["implemented"])
    A("| shim modules | %d |" % c["shim_modules"])
    A("| recompiled modules (never stubbed) | %d |"
      % c["recompiled_modules"])
    A("")
    A("## Per-binary counts")
    A("")
    A("| binary | size | imports | modules |")
    A("|---|---:|---:|---:|")
    for disp, info in per_binary.items():
        if "error" in info:
            A("| `%s` | - | - | %s |" % (disp, info["error"]))
            continue
        A("| `%s` | %d | %d | %d |" % (disp, info["size"],
                                       info["import_count"],
                                       info["import_modules"]))
    A("")
    A("## Per-module counts")
    A("")
    A("`class` is `shim` (implemented here), `recompiled` (the recompiled game"
      " module satisfies the import; no stub) or `unknown` (third-party module"
      " with no shipped implementation -- see README).")
    A("")
    A("| module | class | unique | raw entries | implemented | missing |")
    A("|---|---|---:|---:|---:|---:|")
    mods = sorted(by_dll)
    rows = []
    for dll in mods:
        syms = [s for s in symbols.values() if s["dll"] == dll]
        impl = sum(1 for s in syms if s["implemented"])
        raw = 0
        for disp, info in per_binary.items():
            if "error" in info:
                continue
            for oname, names in info["imports"].items():
                if norm_dll(oname) == dll:
                    raw += len(names)
        rows.append((dll, classify(dll), len(syms), raw, impl, len(syms) - impl))
    rows.sort(key=lambda r: (-r[3], r[0]))
    for dll, cls, uniq, raw, impl, miss in rows:
        A("| `%s` | %s | %d | %d | %d | %d |"
          % (dll, cls, uniq, raw, impl, miss))
    A("")
    A("## Symbol derivation")
    A("")
    A("`srec.py::_bind_imports` renders an imported function as a C identifier:")
    A("")
    A("```c")
    A('dll  = "<module>".lower().split(".")[0]        /* kernel32, user32, ... */')
    A('name = imported_name or "ord_" + ordinal')
    A('name = name.replace("@", "_").replace("?", "_").replace("$", "_")')
    A('symbol = "win_" + dll + "_" + name')
    A("```")
    A("")
    A("So `KERNEL32.dll!CreateFileA` becomes `win_kernel32_CreateFileA`,"
      " `MSystem.dll!?Foo@@QAEXXZ` becomes `win_msystem__Foo__QAEXXZ` and"
      " `binkw32.dll!_BinkOpen@8` becomes `win_binkw32__BinkOpen_8`.")
    A("")
    A("## Full import list per module")
    A("")
    for dll in sorted(by_dll):
        names = list(by_dll[dll].keys())
        A("### `%s` -- %d unique / %s"
          % (dll, len(names), classify(dll)))
        A("")
        A("| # | import | symbol | implemented |")
        A("|---:|---|---|---|")
        for i, nm in enumerate(sorted(names), 1):
            sym = sym_name(dll, nm)
            mark = "yes" if sym and sym in doc["symbols"] and \
                doc["symbols"][sym]["implemented"] else ""
            A("| %d | `%s` | `%s` | %s |" % (i, nm, sym, mark))
        A("")
    return "\n".join(L) + "\n"


if __name__ == "__main__":
    sys.exit(main())
