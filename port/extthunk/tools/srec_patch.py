#!/usr/bin/env python3
"""The exact patches port/extthunk needs in the surrounding layers.

This module is the single source of truth for the hunks that the README
documents and that test/build_test.py applies to a *copy* of srec_core.c /
srec.h before building the host test.  That means the documented hunks are
always the ones the test actually compiles, and a stale context string fails
the test build instead of silently producing a README that no longer applies.

    python port/extthunk/tools/srec_patch.py            # print the hunks
    python port/extthunk/tools/srec_patch.py --check    # do they still apply?

Every hunk is (path relative to the game root, old text, new text) and must
match exactly once.  Applying is idempotent: if the new text is already there
the file is left alone (that is how a tree the lead already patched still
builds).
"""
import argparse
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
EXTTHUNK = os.path.dirname(HERE)
PORT = os.path.dirname(EXTTHUNK)
GAME = os.path.dirname(PORT)

# --------------------------------------------------------------------------
# 1. srec.h -- the dispatcher hooks
# --------------------------------------------------------------------------
SREC_H_OLD = """void srec_entry(cpu_t *cpu);
void srec_run_module(cpu_t *cpu, uint32_t guest_entry);
"""

SREC_H_NEW = """void srec_entry(cpu_t *cpu);
void srec_run_module(cpu_t *cpu, uint32_t guest_entry);

/* ---- runtime-registered guest thunks (port/extthunk) --------------------
 * The import thunks above are generated at translation time and live at a fixed
 * range.  wglGetProcAddress needs the opposite: a guest-callable address for a
 * function discovered at run time.  port/extthunk reserves a second range and
 * installs these two hooks (see port/extthunk/README.md); NULL means "no
 * runtime thunks in this build", which is exactly the old behaviour.
 *
 * Defining SREC_EXT_THUNK_HOOKS is how extthunk.c knows the patch is applied:
 * without it extthunk_register() refuses to hand out addresses nothing can
 * dispatch. */
#define SREC_EXT_THUNK_HOOKS 1
extern int (*srec_ext_is_thunk)(uint32_t pc);
extern void (*srec_ext_invoke_thunk)(cpu_t *c, uint32_t pc);
"""

# --------------------------------------------------------------------------
# 2. srec_core.c -- define the hooks and consult them
# --------------------------------------------------------------------------
CORE_OLD_DEFS = """#define SREC_THUNK_LO 0x00E00000u
#define SREC_THUNK_STRIDE 16u
"""

CORE_NEW_DEFS = """#define SREC_THUNK_LO 0x00E00000u
#define SREC_THUNK_STRIDE 16u

/* Runtime-registered thunks (port/extthunk).  These stay NULL unless that layer
 * is linked *and* it has installed itself, so this file keeps working unchanged
 * for every build that does not use the extension bridge. */
int (*srec_ext_is_thunk)(uint32_t pc);
void (*srec_ext_invoke_thunk)(cpu_t *c, uint32_t pc);
"""

CORE_OLD_IS = """int srec_is_thunk(uint32_t pc) {
  if (g_thunk_count == 0) return 0;
"""

CORE_NEW_IS = """int srec_is_thunk(uint32_t pc) {
  /* a run-time thunk address is a guest entry point just like an import thunk */
  if (srec_ext_is_thunk && srec_ext_is_thunk(pc)) return 1;
  if (g_thunk_count == 0) return 0;
"""

CORE_OLD_INVOKE = """void srec_invoke_thunk(cpu_t *c, uint32_t pc) {
  if ((srec_trace & 1) && srec_trace_import_budget) {
"""

CORE_NEW_INVOKE = """void srec_invoke_thunk(cpu_t *c, uint32_t pc) {
  /* run-time thunk: the registered shim runs instead of a generated
   * trampoline, and it pops its own arguments and return address */
  if (srec_ext_invoke_thunk && srec_ext_is_thunk && srec_ext_is_thunk(pc)) {
    srec_ext_invoke_thunk(c, pc);
    return;
  }
  if ((srec_trace & 1) && srec_trace_import_budget) {
"""

# --------------------------------------------------------------------------
# 3. gen_imports.py -- own the arena bounds next to the import thunk bounds
# --------------------------------------------------------------------------
GEN_OLD_CONST = """THUNK_BASE = 0x00E00000
THUNK_STRIDE = 16
"""

GEN_NEW_CONST = """THUNK_BASE = 0x00E00000
THUNK_STRIDE = 16

# port/extthunk reserves the guest range directly above the import thunks for
# run-time thunks and their permanent guest strings.  The generator owns these
# numbers so the three users (this file, extthunk.h, the runtime) cannot drift;
# extthunk.h documents the layout and must match.
EXTTHUNK_BASE = 0x00F00000
EXTTHUNK_BYTES = 0x00100000
EXTTHUNK_DATA_BASE = 0x01000000
EXTTHUNK_DATA_BYTES = 0x00040000
"""

GEN_OLD_SORT = """    entries = sorted(seen.items(), key=lambda kv: kv[1])  # (key, index)
"""

GEN_NEW_SORT = """    entries = sorted(seen.items(), key=lambda kv: kv[1])  # (key, index)
    # the import thunks must not reach into the port/extthunk arena
    thunk_end = THUNK_BASE + len(entries) * THUNK_STRIDE
    if thunk_end > EXTTHUNK_BASE:
        sys.exit("import thunks end at 0x%X, past the extthunk arena at 0x%X: "
                 "raise EXTTHUNK_BASE in gen_imports.py and "
                 "EXTTHUNK_DEFAULT_BASE in port/extthunk/include/extthunk.h"
                 % (thunk_end, EXTTHUNK_BASE))
"""

GEN_OLD_HEADER = '''#define SREC_THUNK_BASE 0x%xu
#define SREC_THUNK_STRIDE %d
""" % (THUNK_BASE, THUNK_STRIDE)
'''

GEN_NEW_HEADER = '''#define SREC_THUNK_BASE 0x%xu
#define SREC_THUNK_STRIDE %d

/* port/extthunk: run-time guest thunks and their permanent data live here */
#define SREC_EXTTHUNK_BASE 0x%xu
#define SREC_EXTTHUNK_BYTES 0x%xu
#define SREC_EXTTHUNK_DATA_BASE 0x%xu
#define SREC_EXTTHUNK_DATA_BYTES 0x%xu
""" % (THUNK_BASE, THUNK_STRIDE, EXTTHUNK_BASE, EXTTHUNK_BYTES,
       EXTTHUNK_DATA_BASE, EXTTHUNK_DATA_BYTES)
'''

# --------------------------------------------------------------------------
# 4. port/gles/src/win_opengl32.c -- where the bridge is entered
# --------------------------------------------------------------------------
GLES_OLD_INC = '''#include "win32_internal.h"
#include "gl_compat.h"
'''

GLES_NEW_INC = '''#include "win32_internal.h"
#include "gl_compat.h"
#include "win_gl_ext.h"   /* port/extthunk: guest-callable GL extensions */
'''

GLES_OLD_PROC = '''/* Dynamic extension lookup.  Returning NULL is load-bearing: the renderer then
 * takes its GL 1.1 fixed-function path, which is the path this layer
 * implements.  A non-NULL return here would have to be a *guest* trampoline
 * address; the port has no allocator for those yet (README.md, "wglGetProcAddress"). */
GLSTUB(wglGetProcAddress) {
  WIN_BEGIN(cpu);
  static char seen[16][32];
  static int nseen;
  char name[32];
  unsigned addr = WA(cpu, 0);
  int i;
  shim_ready(cpu);
  g_strcpy_out(cpu, addr, name, sizeof name);
  for (i = 0; i < nseen; i++)
    if (!strcmp(seen[i], name)) break;
  if (i == nseen) {
    if (nseen < 16) {
      strncpy(seen[nseen], name, sizeof seen[0] - 1);
      nseen++;
    }
    glc_warn_once(&g_warn_proc,
                  "wglGetProcAddress(\\"%s\\") -> NULL (fixed-function path)", name);
  }
  WRET(cpu, 1, 0);
}
'''

GLES_NEW_PROC = '''/* Dynamic extension lookup, now backed by port/extthunk: every extension entry
 * point this layer can honour gets a real guest address (a run-time thunk the
 * dispatcher routes to the C shim), and anything it cannot honour still returns
 * NULL, which sends the renderer down its GL 1.1 fixed-function path.  The
 * extension list advertised by glGetString(GL_EXTENSIONS) is derived from the
 * same table, so the two halves always agree -- see port/extthunk/README.md. */
GLSTUB(wglGetProcAddress) {
  winext_win_wglGetProcAddress(cpu);
}
'''

GLES_OLD_WARN = '''static int g_warn_no_scratch;
static int g_warn_proc;
'''

GLES_NEW_WARN = '''static int g_warn_no_scratch;
/* g_warn_proc only existed for the old wglGetProcAddress stub; the extension
 * bridge (port/extthunk) logs its own refusals. */
'''

GLES_OLD_GETSTRING = '''  shim_ready(cpu);
  addr = guest_scratch(cpu, 256);
  n = glc_get_string(WA(cpu, 0), buf, (int)sizeof buf);
'''

GLES_NEW_GETSTRING = '''  shim_ready(cpu);
  if (WA(cpu, 0) == GL_EXTENSIONS) {
    /* port/extthunk: advertise exactly the families whose entry points the
     * thunk bridge serves (the layer's own list is the base set) */
    uint32_t ext = winext_gl_extension_string(cpu);
    if (ext) { WRET(cpu, 1, ext); return; }
  }
  addr = guest_scratch(cpu, 256);
  n = glc_get_string(WA(cpu, 0), buf, (int)sizeof buf);
'''

# --------------------------------------------------------------------------
# 5. build lists (no code change, just where the sources are found)
# --------------------------------------------------------------------------
BUILD_OLD_HOST = '''    srcs += sorted(f for f in glob.glob(os.path.join(WIN32, "src", "*.c"))
                   if not os.path.basename(f).startswith("test_"))
'''

BUILD_NEW_HOST = '''    srcs += sorted(f for f in glob.glob(os.path.join(WIN32, "src", "*.c"))
                   if not os.path.basename(f).startswith("test_"))
    # port/extthunk: run-time guest thunks + the GL extension bridge
    ext = os.path.join(PORT, "extthunk")
    srcs += sorted(glob.glob(os.path.join(ext, "src", "*.c")))
'''

BUILD_OLD_HOST_INC = '''    incs = ["-I", rt, "-I", out, "-I", gen, "-I", os.path.join(WIN32, "include")]
'''

BUILD_NEW_HOST_INC = '''    incs = ["-I", rt, "-I", out, "-I", gen, "-I", os.path.join(WIN32, "include"),
            "-I", os.path.join(PORT, "extthunk", "include"),
            "-I", os.path.join(PORT, "gles", "include")]
'''

CMAKE_OLD = '''# the import thunk file and the auto-generated fallbacks live here too
target_include_directories(enclave_core PRIVATE "${ENCLAVE_PORT_ROOT}/srec/out_gen")
'''

CMAKE_NEW = '''# the import thunk file and the auto-generated fallbacks live here too
target_include_directories(enclave_core PRIVATE "${ENCLAVE_PORT_ROOT}/srec/out_gen")

# port/extthunk: run-time guest thunks (wglGetProcAddress) and the GL extension
# bridge that publishes them
target_include_directories(enclave_core PRIVATE
                           "${ENCLAVE_PORT_ROOT}/extthunk/include")
file(GLOB ENCLAVE_EXTTHUNK_SRC "${ENCLAVE_PORT_ROOT}/extthunk/src/*.c")
target_sources(enclave_core PRIVATE ${ENCLAVE_EXTTHUNK_SRC})
'''

# (path, old, new, target) -- target is "srec" (needed for the runtime thunk
# allocator to work at all) or "wiring" (needed to actually switch it on).
HUNKS = [
    ("port/srec/runtime/srec.h", SREC_H_OLD, SREC_H_NEW, "srec"),
    ("port/srec/runtime/srec_core.c", CORE_OLD_DEFS, CORE_NEW_DEFS, "srec"),
    ("port/srec/runtime/srec_core.c", CORE_OLD_IS, CORE_NEW_IS, "srec"),
    ("port/srec/runtime/srec_core.c", CORE_OLD_INVOKE, CORE_NEW_INVOKE, "srec"),
    ("port/srec/gen_imports.py", GEN_OLD_CONST, GEN_NEW_CONST, "srec"),
    ("port/srec/gen_imports.py", GEN_OLD_SORT, GEN_NEW_SORT, "srec"),
    ("port/srec/gen_imports.py", GEN_OLD_HEADER, GEN_NEW_HEADER, "srec"),
    ("port/gles/src/win_opengl32.c", GLES_OLD_INC, GLES_NEW_INC, "wiring"),
    ("port/gles/src/win_opengl32.c", GLES_OLD_WARN, GLES_NEW_WARN, "wiring"),
    ("port/gles/src/win_opengl32.c", GLES_OLD_PROC, GLES_NEW_PROC, "wiring"),
    ("port/gles/src/win_opengl32.c", GLES_OLD_GETSTRING, GLES_NEW_GETSTRING, "wiring"),
    ("port/srec/build_hostx64.py", BUILD_OLD_HOST, BUILD_NEW_HOST, "wiring"),
    ("port/srec/build_hostx64.py", BUILD_OLD_HOST_INC, BUILD_NEW_HOST_INC, "wiring"),
    ("port/apk/jni/target_extras.cmake", CMAKE_OLD, CMAKE_NEW, "wiring"),
]


def _read(path):
    with open(path, "r", encoding="utf-8", newline="") as f:
        return f.read()


def _write(path, text):
    with open(path, "w", encoding="utf-8", newline="") as f:
        f.write(text)


def _fit_newlines(text, sample):
    """Express `text` (always written with LF) in the file's newline style."""
    if "\r\n" in sample:
        return text.replace("\r\n", "\n").replace("\n", "\r\n")
    return text


def apply_hunk(root, rel, old, new):
    """Return 'applied', 'already' or raise SystemExit with the reason."""
    path = os.path.join(root, rel.replace("/", os.sep))
    text = _read(path)
    o = _fit_newlines(old, text)
    n = _fit_newlines(new, text)
    if n in text:
        return "already"
    if text.count(o) != 1:
        sys.exit("hunk does not apply cleanly to %s (context found %d times):\n%s"
                 % (rel, text.count(o), old[:400]))
    _write(path, text.replace(o, n, 1))
    return "applied"


def copy_and_patch(src_root, out_dir, target="srec"):
    """Copy every file the hunks touch into out_dir and patch the copies.

    Returns {relative path: patched path}.  Only the files named by hunks of
    `target` are copied.
    """
    made = {}
    for rel, old, new, tag in HUNKS:
        if tag != target:
            continue
        src = os.path.join(src_root, rel.replace("/", os.sep))
        dst = os.path.join(out_dir, os.path.basename(rel))
        if rel not in made:
            os.makedirs(out_dir, exist_ok=True)
            _write(dst, _read(src))
            made[rel] = dst
        text = _read(dst)
        o = _fit_newlines(old, text)
        n = _fit_newlines(new, text)
        if n in text:
            continue
        if text.count(o) != 1:
            sys.exit("hunk does not apply cleanly to %s (context found %d times)"
                     % (rel, text.count(o)))
        _write(dst, text.replace(o, n, 1))
    return made


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--check", action="store_true",
                    help="verify every hunk still applies to the live tree")
    args = ap.parse_args()

    if args.check:
        bad = 0
        for rel, old, new, tag in HUNKS:
            path = os.path.join(GAME, rel.replace("/", os.sep))
            if not os.path.isfile(path):
                print("MISSING %s" % rel)
                bad += 1
                continue
            text = _read(path)
            o = _fit_newlines(old, text)
            n = _fit_newlines(new, text)
            if n in text:
                print("applied %-40s %s" % (rel, tag))
            elif text.count(o) == 1:
                print("ready   %-40s %s" % (rel, tag))
            else:
                print("STALE   %-40s %s (context found %d times)"
                      % (rel, tag, text.count(o)))
                bad += 1
        return 1 if bad else 0

    for rel, old, new, tag in HUNKS:
        print("=" * 78)
        print("### %s  [%s]" % (rel, tag))
        print("=" * 78)
        print("--- %s" % rel)
        print("+++ %s (patched)" % rel)
        added = [line for line in new.splitlines()
                 if line not in set(old.splitlines())]
        print("@@ +%d lines @@  (context: the lines after the anchor above)" % len(added))
        for line in added:
            print("+%s" % line)
        print()
    return 0


if __name__ == "__main__":
    sys.exit(main())
