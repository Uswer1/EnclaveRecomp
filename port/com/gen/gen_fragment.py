#!/usr/bin/env python3
"""Emit the import-table fragment the port maintainer merges for the guest COM
shim, derived from COM_METHOD_LIST in include/com_guest.h.

Why a fragment instead of editing port/srec directly
----------------------------------------------------
Every COM vtable slot has to contain the guest address of an *import thunk*
(`SREC_THUNK_BASE + index*16`), because that is the only thing srec_dispatch()
can execute besides recompiled code.  The thunk table is generated from each
PE's import table by port/srec/gen_imports.py, and port/com is not allowed to
touch it, so the 80 synthetic imports are emitted here as data + a ready-to-paste
Python block.

The shim resolves the thunks by *name* at run time (com_guest_thunk_addr()
scans g_import_tables), so the merge order does not matter: adding the names
anywhere in the import list is enough.

Usage
-----
    python port/com/gen/gen_fragment.py            # write com_imports.json + print the fragment
    python port/com/gen/gen_fragment.py --json     # only (re)write com_imports.json
    python port/com/gen/gen_fragment.py --apply    # maintainer action: patch
                                                   # port/srec/gen_imports.py in place
                                                   # (idempotent) and report the
                                                   # win32_missing symbols to drop

After --apply, regenerate the port's generated files:

    python port/srec/gen_imports.py         # adds the com32 thunks
    python port/srec/gen_missing_stubs.py   # they are implemented now, so the
                                            # stubs must disappear

and then remove/keep port/com sources in the build (see README.md).
"""
import argparse
import json
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
COM = os.path.dirname(HERE)
PORT = os.path.dirname(COM)
HEADER = os.path.join(COM, "include", "com_guest.h")
JSON_OUT = os.path.join(HERE, "com_imports.json")
GEN_IMPORTS = os.path.join(PORT, "srec", "gen_imports.py")

MARKER = "# ---- synthetic COM imports (port/com) ----"

PROTO_BEGIN = "/* ---- BEGIN COM_STUB_PROTOTYPES (generated) ---- */"
PROTO_END = "/* ---- END COM_STUB_PROTOTYPES ---- */"
COM_GUEST_C = os.path.join(COM, "src", "com_guest.c")

# win32_missing.c currently stubs these three; port/com implements them.
SUPERSEDED_STUBS = [
    ("win_dinput_DirectInputCreateA", "dinput!DirectInputCreateA"),
    ("win_dsound_ord_11", "dsound!#11 (DirectSoundCreate8)"),
    ("win_d3d8_Direct3DCreate8", "d3d8!Direct3DCreate8"),
]


def parse_methods():
    text = open(HEADER, encoding="utf-8").read()
    try:
        block = text.split("#define COM_METHOD_LIST(X)")[1]
        block = block.split("COM_DECLARE_METHOD")[0]
    except IndexError:
        raise SystemExit("COM_METHOD_LIST not found in %s" % HEADER)
    methods = re.findall(r"X\(\s*(\w+)\s*,\s*(\w+)\s*\)", block)
    if not methods:
        raise SystemExit("COM_METHOD_LIST is empty in %s" % HEADER)
    return methods


def proto_block(names):
    lines = [PROTO_BEGIN]
    for n in names:
        lines.append("void win_com32_%s(cpu_t *cpu);" % n)
    lines.append(PROTO_END)
    return "\n".join(lines)


def sync_prototypes(names, check_only):
    """Keep the literal prototype block in src/com_guest.c in sync."""
    text = open(COM_GUEST_C, encoding="utf-8").read()
    if PROTO_BEGIN not in text or PROTO_END not in text:
        print("%s: prototype markers missing" % COM_GUEST_C)
        return 1
    head, rest = text.split(PROTO_BEGIN, 1)
    _, tail = rest.split(PROTO_END, 1)
    current = rest.split(PROTO_END, 1)[0]
    new = "\n" + "\n".join("void win_com32_%s(cpu_t *cpu);" % n
                           for n in names) + "\n"
    if current == new:
        print("prototypes: in sync (%d stubs)" % len(names))
        return 0
    if check_only:
        print("prototypes: OUT OF SYNC with COM_METHOD_LIST (run --sync)")
        return 1
    open(COM_GUEST_C, "w", encoding="utf-8", newline="\n").write(
        head + PROTO_BEGIN + new + PROTO_END + tail)
    print("prototypes: rewrote %d stubs in %s" % (len(names), COM_GUEST_C))
    return 0


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--json", action="store_true", help="only write the JSON")
    ap.add_argument("--apply", action="store_true",
                    help="patch port/srec/gen_imports.py in place")
    ap.add_argument("--sync", action="store_true",
                    help="rewrite the literal prototype block in src/com_guest.c")
    ap.add_argument("--check", action="store_true",
                    help="fail if the prototype block is out of sync")
    args = ap.parse_args()

    methods = parse_methods()
    names = ["%s_%s" % (iface, name) for iface, name in methods]
    symbols = ["win_com32_%s" % n for n in names]

    if args.check:
        return sync_prototypes(names, check_only=True)
    if args.sync:
        return sync_prototypes(names, check_only=False)

    data = {
        "schema": "enclave-port-com-imports/1",
        "generated_from": "port/com/include/com_guest.h COM_METHOD_LIST(X)",
        "dll": "com32",
        "naming": {
            "import_name": "<Interface>_<Method>",
            "c_stub": "win_com32_<Interface>_<Method>",
            "thunk_address": "SREC_THUNK_BASE + index*SREC_THUNK_STRIDE",
            "resolved_by": "com_guest_thunk_addr() scans g_import_tables by name",
        },
        "count": len(names),
        "imports": [{"name": n, "symbol": s, "handler": s}
                    for n, s in zip(names, symbols)],
        "superseded_missing_stubs": [
            {"symbol": s, "import": i} for s, i in SUPERSEDED_STUBS
        ],
        "build": {
            "add_sources": ["port/com/src/com_guest.c",
                            "port/com/src/win_dinput.c",
                            "port/com/src/win_d3d8_head.c",
                            "port/com/src/win_dsound_head.c"],
            "add_include_dirs": ["port/com/include"],
            "note": "win_dsound_head.c duplicates port/audio/src/win_dsound.c; "
                    "link exactly one of them.",
        },
    }
    with open(JSON_OUT, "w", encoding="utf-8", newline="\n") as f:
        json.dump(data, f, indent=1)
        f.write("\n")
    print("wrote %s (%d synthetic imports)" % (JSON_OUT, len(names)))

    fragment = []
    fragment.append(MARKER)
    fragment.append("# Emitted by port/com/gen/gen_fragment.py -- keep in sync with")
    fragment.append("# port/com/include/com_guest.h's COM_METHOD_LIST(X).  Each name")
    fragment.append("# becomes the import <dll>!<name>, i.e. the stub")
    fragment.append("#   win_com32_<name>(cpu_t *cpu)")
    fragment.append("COM_IMPORTS = {")
    fragment.append('    "com32": [')
    for n in names:
        fragment.append('        "%s",' % n)
    fragment.append("    ],")
    fragment.append("}")
    fragment.append("for _com_dll, _com_names in COM_IMPORTS.items():")
    fragment.append("    for _com_name in _com_names:")
    fragment.append("        _com_key = (_com_dll, _com_name, None)")
    fragment.append("        if _com_key not in seen:")
    fragment.append("            seen[_com_key] = len(seen)")
    fragment.append(MARKER + " end")
    block = "\n".join(fragment)

    if args.json:
        return 0

    if not args.apply:
        print()
        print("Paste this block into port/srec/gen_imports.py, immediately before")
        print('the "entries = sorted(seen.items(), ...)" line:')
        print()
        print(block)
        print()
        print("Then regenerate the port's generated import + missing-stub files:")
        print("    python port/srec/gen_imports.py")
        print("    python port/srec/gen_missing_stubs.py")
        print()
        print("and drop these now-implemented symbols from win32_missing.c:")
        for s, i in SUPERSEDED_STUBS:
            print("    %-32s (%s)" % (s, i))
        return 0

    # ---- maintainer action: patch gen_imports.py -------------------------
    text = open(GEN_IMPORTS, encoding="utf-8").read()
    if MARKER in text:
        print("%s already contains the COM import fragment" % GEN_IMPORTS)
        return 0
    anchor = "    entries = sorted(seen.items(), key=lambda kv: kv[1])"
    if anchor not in text:
        print("cannot find the insertion anchor in %s" % GEN_IMPORTS)
        return 1
    text = text.replace(anchor, block + "\n" + anchor, 1)
    open(GEN_IMPORTS, "w", encoding="utf-8", newline="\n").write(text)
    print("patched %s with %d synthetic imports" % (GEN_IMPORTS, len(names)))
    print("now run: python port/srec/gen_imports.py")
    print("         python port/srec/gen_missing_stubs.py")
    return 0


if __name__ == "__main__":
    sys.exit(main())
