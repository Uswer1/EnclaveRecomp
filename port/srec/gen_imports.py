"""Regenerate imports_gen.c so thunks call the Win32 shim (win_<dll>_<name>).

Symbol naming follows the contract documented in port/win32/include/win32.h:

    dll  = "<module>".lower().split(".")[0]
    name = imported_name or "ord_<ordinal>"
    name = name.replace("@", "_").replace("?", "_").replace("$", "_")
    stub = "win_" + dll + "_" + name

Because the guest reaches imports through `call [IAT]`, the thunk is a guest
entry point: it calls the shim and then resumes the guest at the return address
the shim popped (srec_dispatch).  Direct-call sites behave the same way since
the shim sets cpu->pc before returning.
"""
import io
import json
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(HERE, "..", "toolchain", "pylib"))
from pe import PE  # noqa: E402
from modules_info import BASES, MODULES as ALL_MODULES  # noqa: E402

GAME = os.path.abspath(os.path.join(HERE, "..", ".."))
GAME_DLL_SETS = {"msystem", "mccdyn", "mxr", "gameclasses", "gameworld",
                 "rndrd3d8", "rndrgl", "binkw32", "enclave"}
THUNK_BASE = 0x00E00000
THUNK_STRIDE = 16

# port/extthunk reserves the guest range directly above the import thunks for
# run-time thunks and their permanent guest strings.  The generator owns these
# numbers so the three users (this file, extthunk.h, the runtime) cannot drift;
# extthunk.h documents the layout and must match.
EXTTHUNK_BASE = 0x00F00000
EXTTHUNK_BYTES = 0x00100000
EXTTHUNK_DATA_BASE = 0x01000000
EXTTHUNK_DATA_BYTES = 0x00040000


def c_symbol(dll, name, ordinal):
    """Exactly the naming the Win32 shim uses."""
    d = dll.lower().split(".")[0]
    n = name if name else ("ord_%d" % ordinal)
    n = n.replace("@", "_").replace("?", "_").replace("$", "_")
    return "win_%s_%s" % (d, n)


COM_IMPORTS = {
    "com32": [
        "IUnknown_QueryInterface",
        "IUnknown_AddRef",
        "IUnknown_Release",
        "IDirectInput_CreateDevice",
        "IDirectInput_EnumDevices",
        "IDirectInput_GetDeviceStatus",
        "IDirectInput_RunControlPanel",
        "IDirectInput_Initialize",
        "IDirectInput_CreateDeviceEx",
        "IDirectInput8_FindDevice",
        "IDirectInput8_EnumDevicesBySemantics",
        "IDirectInput8_ConfigureDevices",
        "IDirectInputDevice8_GetCapabilities",
        "IDirectInputDevice8_EnumObjects",
        "IDirectInputDevice8_GetProperty",
        "IDirectInputDevice8_SetProperty",
        "IDirectInputDevice8_Acquire",
        "IDirectInputDevice8_Unacquire",
        "IDirectInputDevice8_GetDeviceState",
        "IDirectInputDevice8_GetDeviceData",
        "IDirectInputDevice8_SetDataFormat",
        "IDirectInputDevice8_SetEventNotification",
        "IDirectInputDevice8_SetCooperativeLevel",
        "IDirectInputDevice8_GetObjectInfo",
        "IDirectInputDevice8_GetDeviceInfo",
        "IDirectInputDevice8_RunControlPanel",
        "IDirectInputDevice8_Initialize",
        "IDirectInputDevice8_CreateEffect",
        "IDirectInputDevice8_EnumEffects",
        "IDirectInputDevice8_GetEffectInfo",
        "IDirectInputDevice8_GetForceFeedbackState",
        "IDirectInputDevice8_SendForceFeedbackCommand",
        "IDirectInputDevice8_EnumCreatedEffectObjects",
        "IDirectInputDevice8_Escape",
        "IDirectInputDevice8_Poll",
        "IDirectInputDevice8_SendDeviceData",
        "IDirectInputDevice8_EnumEffectsInFile",
        "IDirectInputDevice8_WriteEffectToFile",
        "IDirectInputDevice8_BuildActionMap",
        "IDirectInputDevice8_SetActionMap",
        "IDirectInputDevice8_GetImageInfo",
        "IDirectSound8_CreateSoundBuffer",
        "IDirectSound8_GetCaps",
        "IDirectSound8_DuplicateSoundBuffer",
        "IDirectSound8_SetCooperativeLevel",
        "IDirectSound8_Compact",
        "IDirectSound8_GetSpeakerConfig",
        "IDirectSound8_SetSpeakerConfig",
        "IDirectSound8_Initialize",
        "IDirectSoundBuffer8_GetCaps",
        "IDirectSoundBuffer8_GetCurrentPosition",
        "IDirectSoundBuffer8_GetFormat",
        "IDirectSoundBuffer8_GetVolume",
        "IDirectSoundBuffer8_GetPan",
        "IDirectSoundBuffer8_GetFrequency",
        "IDirectSoundBuffer8_GetStatus",
        "IDirectSoundBuffer8_Initialize",
        "IDirectSoundBuffer8_Lock",
        "IDirectSoundBuffer8_Play",
        "IDirectSoundBuffer8_SetCurrentPosition",
        "IDirectSoundBuffer8_SetFormat",
        "IDirectSoundBuffer8_SetVolume",
        "IDirectSoundBuffer8_SetPan",
        "IDirectSoundBuffer8_SetFrequency",
        "IDirectSoundBuffer8_Stop",
        "IDirectSoundBuffer8_Unlock",
        "IDirectSoundBuffer8_GetObjectInPath",
        "IDirectSound3DListener_GetAllParameters",
        "IDirectSound3DListener_SetAllParameters",
        "IDirectSound3DListener_GetDistanceFactor",
        "IDirectSound3DListener_SetDistanceFactor",
        "IDirectSound3DListener_GetDopplerFactor",
        "IDirectSound3DListener_SetDopplerFactor",
        "IDirectSound3DListener_GetOrientation",
        "IDirectSound3DListener_SetOrientation",
        "IDirectSound3DListener_GetPosition",
        "IDirectSound3DListener_SetPosition",
        "IDirectSound3DListener_GetRolloffFactor",
        "IDirectSound3DListener_SetRolloffFactor",
        "IDirectSound3DListener_GetVelocity",
        "IDirectSound3DListener_SetVelocity",
        "IDirectSound3DListener_CommitDeferredSettings",
        "IDirectSound3DBuffer_GetAllParameters",
        "IDirectSound3DBuffer_GetConeAngles",
        "IDirectSound3DBuffer_GetConeOrientation",
        "IDirectSound3DBuffer_GetConeOutsideVolume",
        "IDirectSound3DBuffer_GetMaxDistance",
        "IDirectSound3DBuffer_GetMinDistance",
        "IDirectSound3DBuffer_GetMode",
        "IDirectSound3DBuffer_GetPosition",
        "IDirectSound3DBuffer_GetVelocity",
        "IDirectSound3DBuffer_SetAllParameters",
        "IDirectSound3DBuffer_SetConeAngles",
        "IDirectSound3DBuffer_SetConeOrientation",
        "IDirectSound3DBuffer_SetConeOutsideVolume",
        "IDirectSound3DBuffer_SetMaxDistance",
        "IDirectSound3DBuffer_SetMinDistance",
        "IDirectSound3DBuffer_SetMode",
        "IDirectSound3DBuffer_SetPosition",
        "IDirectSound3DBuffer_SetVelocity",
        "IDirect3D8_RegisterSoftwareDevice",
        "IDirect3D8_GetAdapterCount",
        "IDirect3D8_GetAdapterIdentifier",
        "IDirect3D8_GetAdapterModeCount",
        "IDirect3D8_EnumAdapterModes",
        "IDirect3D8_GetAdapterDisplayMode",
        "IDirect3D8_CheckDeviceType",
        "IDirect3D8_CheckDeviceFormat",
        "IDirect3D8_CheckDeviceMultiSampleType",
        "IDirect3D8_CheckDepthStencilMatch",
        "IDirect3D8_GetDeviceCaps",
        "IDirect3D8_GetAdapterMonitor",
        "IDirect3D8_CreateDevice",
    ],
}


def main():
    outdir = os.path.join(HERE, "out_gen")
    os.makedirs(outdir, exist_ok=True)
    seen = {}
    per_module = {}
    for rel in ALL_MODULES:
        pe = PE(os.path.join(GAME, rel))
        rows = []
        for imp in pe.imports:
            dll = imp["dll"].lower()
            base = dll.split(".")[0]
            rows.append({"dll": dll, "name": imp["name"],
                         "ordinal": imp["ordinal"], "iat": imp["iat_rva"]})
            if base in GAME_DLL_SETS:
                continue  # resolved by the loader to a guest export address
            key = (base, imp["name"], imp["ordinal"])
            if key not in seen:
                seen[key] = len(seen)
        per_module[rel] = rows

# ---- synthetic COM imports (port/com) ----
# Emitted by port/com/gen/gen_fragment.py -- keep in sync with
# port/com/include/com_guest.h's COM_METHOD_LIST(X).  Each name
# becomes the import <dll>!<name>, i.e. the stub
#   win_com32_<name>(cpu_t *cpu)
    for _com_dll, _com_names in COM_IMPORTS.items():
        for _com_name in _com_names:
            _com_key = (_com_dll, _com_name, None)
            if _com_key not in seen:
                seen[_com_key] = len(seen)
    # ---- synthetic COM imports (port/com) ---- end
    entries = sorted(seen.items(), key=lambda kv: kv[1])  # (key, index)
    # the import thunks must not reach into the port/extthunk arena
    thunk_end = THUNK_BASE + len(entries) * THUNK_STRIDE
    if thunk_end > EXTTHUNK_BASE:
        sys.exit("import thunks end at 0x%X, past the extthunk arena at 0x%X: "
                 "raise EXTTHUNK_BASE in gen_imports.py and "
                 "EXTTHUNK_DEFAULT_BASE in port/extthunk/include/extthunk.h"
                 % (thunk_end, EXTTHUNK_BASE))
    dlls = sorted({k[0] for k, _ in entries})
    dll_id = {d: i for i, d in enumerate(dlls)}

    lines = ['/* generated by gen_imports.py -- do not edit */',
             '#include "srec.h"',
             '#include "imports_gen.h"',
             '#include "win32.h"',
             '#include "win32_missing.h"',
             '#include "win_all_decls.h"',
             '']
    lines.append('/* one guest-addressable trampoline per Win32 import */')
    for (dll, name, ordinal), idx in entries:
        sym = c_symbol(dll, name, ordinal)
        lines.append('static void thunk_%d(cpu_t *c) {' % idx)
        lines.append('  %s(c);' % sym)
        lines.append('  /* the shim already popped its arguments and the return')
        lines.append('   * address; the generated caller continues in line */')
        lines.append('}')
    lines.append('')
    lines.append('const srec_thunk_entry g_thunks[] = {')
    for (dll, name, ordinal), idx in entries:
        lines.append('  {0x%xu, thunk_%d},' % (THUNK_BASE + idx * THUNK_STRIDE, idx))
    if not entries:
        lines.append('  {0, 0},')
    lines.append('};')
    lines.append('const unsigned g_thunk_count = %d;' % len(entries))
    lines.append('')
    lines.append('const char *const g_dll_names[] = {')
    for d in dlls:
        lines.append('  "%s",' % d)
    lines.append('};')
    lines.append('const unsigned g_dll_count = %d;' % len(dlls))
    lines.append('')
    for d in dlls:
        rows = [((k, i)) for k, i in entries if k[0] == d]
        lines.append('static const srec_import_desc dll_%s_desc[] = {' % d)
        for (dd, name, ordinal), idx in rows:
            nm = ('"%s"' % name.replace("\\", "\\\\").replace('"', '\\"')) if name else "0"
            lines.append('  {%s, %d, %d},' % (nm, ordinal or 0, idx))
        lines.append('};')
    lines.append('')
    lines.append('const srec_import_table g_import_tables[] = {')
    for d in dlls:
        n = len([1 for k, _ in entries if k[0] == d])
        lines.append('  {"%s", dll_%s_desc, %d},' % (d, d, n))
    lines.append('};')
    lines.append('const unsigned g_import_table_count = %d;' % len(dlls))
    io.open(os.path.join(outdir, "imports_gen.c"), "w", encoding="utf-8",
            newline="\n").write("\n".join(lines) + "\n")

    h = """/* generated by gen_imports.py -- do not edit */
#pragma once
#include <stdint.h>
#include "srec.h"

typedef struct srec_import_desc {
  const char *name;   /* NULL for ordinal-only imports */
  uint16_t ordinal;
  uint16_t thunk;
} srec_import_desc;

typedef struct srec_import_table {
  const char *dll;
  const srec_import_desc *descs;
  unsigned count;
} srec_import_table;

extern const srec_thunk_entry g_thunks[];
extern const unsigned g_thunk_count;
extern const char *const g_dll_names[];
extern const unsigned g_dll_count;
extern const srec_import_table g_import_tables[];
extern const unsigned g_import_table_count;

#define SREC_THUNK_BASE 0x%xu
#define SREC_THUNK_STRIDE %d

/* port/extthunk: run-time guest thunks and their permanent data live here */
#define SREC_EXTTHUNK_BASE 0x%xu
#define SREC_EXTTHUNK_BYTES 0x%xu
#define SREC_EXTTHUNK_DATA_BASE 0x%xu
#define SREC_EXTTHUNK_DATA_BYTES 0x%xu
""" % (THUNK_BASE, THUNK_STRIDE, EXTTHUNK_BASE, EXTTHUNK_BYTES,
       EXTTHUNK_DATA_BASE, EXTTHUNK_DATA_BYTES)
    io.open(os.path.join(outdir, "imports_gen.h"), "w", encoding="utf-8",
            newline="\n").write(h)

    data = {"dlls": dlls,
            "imports": [{"dll": k[0], "name": k[1], "ordinal": k[2],
                         "symbol": c_symbol(*k), "thunk_index": i,
                         "thunk_addr": THUNK_BASE + i * THUNK_STRIDE}
                        for k, i in entries],
            "per_module": per_module}
    io.open(os.path.join(outdir, "imports.json"), "w", encoding="utf-8",
            newline="\n").write(json.dumps(data, indent=1))

    print("win32 thunks: %d across %d dlls" % (len(entries), len(dlls)))
    for d in dlls:
        print("  %-14s %4d" % (d, len([1 for k, _ in entries if k[0] == d])))
    print("wrote", outdir)


if __name__ == "__main__":
    main()
