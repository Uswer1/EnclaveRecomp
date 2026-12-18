# port/extthunk — run-time guest thunks (`wglGetProcAddress`)

A 40 KiB guest address range the recompiled dispatcher routes to C functions that
were registered at run time.  That is what `RndrGL.dll` needs: it resolves ~20 GL
extension families through `wglGetProcAddress` and then calls the result with
`call [eax]`, so the value must be a **32-bit guest address with real dispatcher
behaviour behind it** — something a static import table cannot express, because
the set is only known once the GL layer has decided what it can honour.

This layer owns:

| what | where |
|---|---|
| the guest arena + registration/lookup/dispatch hooks | `include/extthunk.h`, `src/extthunk.c` |
| the GL extension entry points, served through `port/gles` | `src/win_gl_ext.c`, `include/win_gl_ext.h` |
| the exact patches the lead must apply (and the test applies to a copy) | `tools/srec_patch.py` |
| evidence scan of the shipped plug-in | `tools/scan_rndrgl.py` |
| host test + build | `test/test_extthunk.c`, `test/test_extthunk_nopatch.c`, `test/build_test.py` |

No C++, no external libraries, no allocation, no locks.  Everything outside
`port/extthunk/` is *patched by the lead*, never edited here.

```
$ python port/extthunk/test/build_test.py
...
== 101 checks, 0 failures ==
RESULT: PASS
...
== RESULT: PASS          (the unpatched-srec build, must degrade loudly)
overall: PASS
```

---

## 1. The problem, precisely

`port/srec` recompiles each x86 function to `void f_mod_rva(cpu_t *cpu)` and
dispatches on `cpu->pc` (`srec_dispatch` in `runtime/srec_core.c`).  Imports are
bound to fixed guest addresses `0x00E00000 + index*16`; `srec_is_thunk(pc)`
recognises that range and `srec_invoke_thunk` runs the C shim, which pops its
stdcall arguments, sets `cpu->pc` to the return address and returns.  Generated
code reaches them through `SREC_DO_CALL`, which pushes the return address and
either jumps or invokes the thunk inline.

`RndrGL.dll` does something the generated code cannot see coming:

```asm
mov  edi, ds:[wglGetProcAddress]
push offset "glActiveTextureARB"
call edi                       ; eax = entry point (or 0)
...
mov  ds:[this+0x3874], eax     ; stash it
...
call dword ptr [this+0x3874]   ; `call [eax]` with a guest address
```

Until now `win_opengl32_wglGetProcAddress` returned 0 for everything, the
extension string advertised nothing, and the renderer fell back to its GL 1.1
fixed-function path.  That is safe but leaves the two-unit shader and the
`gl_arbvp.c` interpreter unreachable.

## 2. What the plug-in actually asks for (from the shipped binary)

Read out of `RndrGL.dll` with `tools/scan_rndrgl.py` (strings + capstone
disassembly; VAs are image base `0x10000000` + file offset).  The gating pattern
is the same for every family:

```c
// 0x1003A746, the multitexture initialiser
push "GL_ARB_MULTITEXTURE"
call HasExtension              ; < 0 -> skip the whole family
jl   done
... wglGetProcAddress() for all 8 entry points ...
cmp  [esi+0x3874], 0           ; 0x1003A80A..0x1003A854: every pointer must be
je   fail                      ; non-NULL, or the family is rolled back
...
```

So **both halves matter**: advertising an extension the bridge cannot serve
makes the plug-in take a path whose entry points are NULL, and serving entry
points without advertising the family is inert (it never looks).

| evidence | finding |
|---|---|
| `0x1003A746` + `0x1003A7CC` | `GL_ARB_MULTITEXTURE` also needs `GL_MAX_TEXTURE_UNITS >= 2`, which `port/gles` reports as 1 (`gl_state.c:1093`) — the family self-disables whatever we do |
| `0x1003A8F0` | `GL_EXT_SECONDARY_COLOR` needs `glSecondaryColor3fEXT` **and** `glSecondaryColorPointerEXT` |
| `0x1003A986` | `GL_EXT_FOG_COORD` needs `glFogCoordfEXT` **and** `glFogCoordPointerEXT` |
| `0x1003AA00` | `GL_ARB_TEXTURE_COMPRESSION` needs all seven `*Image*`/`*SubImage*`/`GetCompressedTexImage` entry points |
| `0x1003AB00` | **`GL_EXT_compiled_vertex_array` is gated on the two pointers only** — no extension-string check |
| `0x1003A6C0` | `wglGetProcAddress("wglGetExtensionsStringEXT")` is called with **zero arguments** (`call eax` with nothing pushed) |
| `0x1003A700` | `glColorTableEXT` (paletted textures) is resolved and stored; there is no way to honour it |

The exact spellings the renderer uses (order and case matter for the table, not
for the string search) are in `src/win_gl_ext.c` and can be re-derived with
`python port/extthunk/tools/scan_rndrgl.py` (default mode prints the census).

## 3. Design

* **A thunk is an address, not code.**  `extthunk_register()` hands out
  `base + index*16` and stores `{name, fn}` in a host-resident table.  The
  patched dispatcher asks the table (`srec_ext_is_thunk`) and calls the function
  (`srec_ext_invoke_thunk`).  Nothing is written into guest memory, so
  - no hand-written x86/ARM stub can desynchronise from the host ABI,
  - no instruction-cache maintenance on ARM,
  - a guest that reads the bytes at a thunk address sees zeros, which is
    harmless: the only thing the guest does with these addresses is
    `call [eax]` (stash and call — the renderer never decodes them).
* **The metadata stays on the host.**  A guest-resident `{name, fn}` array would
  leak native pointers into guest memory for no benefit; no guest code looks
  inside the arena.
* **Publish order.**  The slot index comes from an atomic fetch-add, then `fn`
  is written, then the name, then `ready` with release semantics; readers
  acquire-load `ready` before touching either.  Registration is a start-up
  activity; a guest call can never block on it.  `<stdatomic.h>` is *not* usable
  in the freestanding Windows-on-x86_64 build (the clang builtin header wants
  `<sys/cdefs.h>`), so the `__atomic_*` builtins are used directly.
* **Idempotent by name.**  Registering `glLockArraysEXT` twice returns the same
  address, so two layers cannot disagree about one pointer.
* **Lazy, order-free wiring.**  The first `extthunk_*`/`winext_*` call installs
  the dispatcher hooks; nothing has to be initialised from `main()`, so there is
  no start-up ordering to get wrong.
* **Loud failure.**  If `srec.h` is not patched (`SREC_EXT_THUNK_HOOKS`
  undefined) registration returns 0 and logs why once, instead of handing the
  guest an address nothing can dispatch.  `test/test_extthunk_nopatch.c` is the
  test for exactly that build.
* **The two halves of an extension are derived, not duplicated.**
  `winext_gl_extension_string()` is built from the same table that
  `winext_gl_proc_address()` answers from, and a family is only advertised when
  **every** one of its entry points is registered — the invariant the test
  asserts.

### Arena layout (guest addresses)

| range | owner |
|---|---|
| `0x00400000` + image | `Enclave.exe` (ends ~`0x00A50000`) |
| `0x00E00000` … `0x00E01510` | import thunks, 16-byte stride (338 today) |
| **`0x00F00000` … `0x01000000`** | **extthunk trampoline arena** — 1 MiB, 16-byte slots |
| **`0x01000000` … `0x01040000`** | **extthunk data arena** — permanent guest strings/table blobs |
| `0x40000000` | guest heap (`0x10000000` long) |
| `0x70000000` | guest stack top |

Effective capacity is `min(bytes/16, EXTTHUNK_MAX_SLOTS)` = 4096 slots with the
defaults (the metadata is fixed-size freestanding `.bss`, ~256 KiB; the first
64 KiB of the arena is therefore in use today and the rest is reserved so the
range never collides with anything else).  Both ranges are settable with
`extthunk_set_arena()` / `extthunk_set_data_arena()`; the defaults are also
emitted into the generated `imports_gen.h` by the `gen_imports.py` hunk, which
asserts that the import thunks stop before `0x00F00000`.

## 4. API (`include/extthunk.h`)

```c
uint32_t extthunk_register(const char *name, void (*fn)(cpu_t *cpu)); /* 0 = full */
uint32_t extthunk_lookup(const char *name);        /* 0 = not registered       */
void     extthunk_set_arena(uint32_t base, uint32_t bytes);
void     extthunk_set_data_arena(uint32_t base, uint32_t bytes);
int      extthunk_is_thunk(uint32_t pc);          /* what srec_is_thunk calls */
void     extthunk_invoke(cpu_t *cpu, uint32_t pc);/* what srec_invoke_thunk calls */
int      extthunk_install_hooks(void);            /* 1 = srec.h is patched    */
uint32_t extthunk_guest_alloc(cpu_t *cpu, uint32_t bytes, uint32_t align);
uint32_t extthunk_guest_string(cpu_t *cpu, uint32_t addr, char *dst, uint32_t cap);
uint32_t extthunk_arg(cpu_t *cpu, unsigned index);            /* [esp+4+4n]    */
void     extthunk_stdcall_ret(cpu_t *cpu, unsigned nargs);    /* pop, set pc   */
void     extthunk_stdcall_ret_val(cpu_t *cpu, unsigned nargs, uint32_t value);
```

A registered function is an ordinary import-thunk shim: read arguments with
`extthunk_arg()`, finish with `extthunk_stdcall_ret()` (or, inside the Win32
shim, `WIN_BEGIN`/`WA`/`WRET`/`WEND`, which do the same).  Every guest access in
this layer is bounds-checked against `cpu->mem_size`; a fault reads 0 / returns 0
and never touches host memory out of range.

`include/win_gl_ext.h` covers the GL side: `winext_gl_proc_address()`,
`winext_gl_extension_string()`, `winext_wgl_extensions_string()`,
`winext_gl_set_profile()`, and the two stdcall shims
`winext_win_wglGetProcAddress` / `winext_win_wglGetExtensionsString{EXT,ARB}`.

## 5. Patches the lead must apply (verbatim)

These are the hunks that make the dispatcher route runtime thunks.  They are
also in `tools/srec_patch.py` (single source of truth — `--check` verifies they
still apply to the live tree, and `test/build_test.py` applies them to a copy
before building, so the test always compiles the patched text).  The line
numbers in the `@@` headers below are for orientation only: the hunks are
applied by exact context match, which is also how `--check` reports them.

Properties of the patch: it is **link-neutral** (no new undefined symbols: the
two hook variables are *defined* in `srec_core.c` and stay NULL when
`port/extthunk` is not linked, so `port/com/test/build_test.py` and friends keep
building), and it does not change behaviour when the bridge is absent.

### 5.1 `port/srec/runtime/srec.h`

```diff
@@ -67,6 +67,22 @@ typedef struct srec_thunk_entry { uint32_t addr; fn_t fn; } srec_thunk_entry;
 void srec_dispatch(cpu_t *cpu);
 int srec_is_thunk(uint32_t pc);
 void srec_invoke_thunk(cpu_t *c, uint32_t pc);
 void srec_entry(cpu_t *cpu);
 void srec_run_module(cpu_t *cpu, uint32_t guest_entry);
+
+/* ---- runtime-registered guest thunks (port/extthunk) --------------------
+ * The import thunks above are generated at translation time and live at a fixed
+ * range.  wglGetProcAddress needs the opposite: a guest-callable address for a
+ * function discovered at run time.  port/extthunk reserves a second range and
+ * installs these two hooks (see port/extthunk/README.md); NULL means "no
+ * runtime thunks in this build", which is exactly the old behaviour.
+ *
+ * Defining SREC_EXT_THUNK_HOOKS is how extthunk.c knows the patch is applied:
+ * without it extthunk_register() refuses to hand out addresses nothing can
+ * dispatch. */
+#define SREC_EXT_THUNK_HOOKS 1
+extern int (*srec_ext_is_thunk)(uint32_t pc);
+extern void (*srec_ext_invoke_thunk)(cpu_t *c, uint32_t pc);
 
 void srec_logf(const char *fmt, ...);
```

### 5.2 `port/srec/runtime/srec_core.c` — define the hooks

```diff
@@ -204,6 +204,13 @@ extern const unsigned g_thunk_count;
 extern const srec_thunk_entry g_thunks[];
 extern const unsigned g_thunk_count;
 
 #define SREC_THUNK_LO 0x00E00000u
 #define SREC_THUNK_STRIDE 16u
+
+/* Runtime-registered thunks (port/extthunk).  These stay NULL unless that layer
+ * is linked *and* it has installed itself, so this file keeps working unchanged
+ * for every build that does not use the extension bridge. */
+int (*srec_ext_is_thunk)(uint32_t pc);
+void (*srec_ext_invoke_thunk)(cpu_t *c, uint32_t pc);
 
 static int dispatch_thunk(cpu_t *cpu, uint32_t pc) {
```

### 5.3 `port/srec/runtime/srec_core.c` — recognise the address

```diff
@@ -226,6 +233,8 @@ void srec_invoke_thunk(cpu_t *c, uint32_t pc);
 /* ------------------------------------------------------------------ thunks */
 int srec_is_thunk(uint32_t pc) {
+  /* a run-time thunk address is a guest entry point just like an import thunk */
+  if (srec_ext_is_thunk && srec_ext_is_thunk(pc)) return 1;
   if (g_thunk_count == 0) return 0;
   if (pc < SREC_THUNK_LO) return 0;
   if (pc >= SREC_THUNK_LO + g_thunk_count * SREC_THUNK_STRIDE) return 0;
```

### 5.4 `port/srec/runtime/srec_core.c` — run it

```diff
@@ -240,6 +249,13 @@ int srec_is_thunk(uint32_t pc) {
 static const char *thunk_name(uint32_t pc);
 
 void srec_invoke_thunk(cpu_t *c, uint32_t pc) {
+  /* run-time thunk: the registered shim runs instead of a generated
+   * trampoline, and it pops its own arguments and return address */
+  if (srec_ext_invoke_thunk && srec_ext_is_thunk && srec_ext_is_thunk(pc)) {
+    srec_ext_invoke_thunk(c, pc);
+    return;
+  }
   if ((srec_trace & 1) && srec_trace_import_budget) {
     srec_trace_import_budget--;
     srec_logf("  call %s (esp=%x ret=%x)\n", thunk_name(pc), (unsigned)c->esp,
```

`SREC_DO_CALL` needs no change: it already asks `srec_is_thunk()` before
choosing between inline invocation and a plain jump, so `call [eax]` (which also
goes through `SREC_DO_CALL`) picks the runtime thunk up automatically.

### 5.5 `port/srec/gen_imports.py` — own the arena bounds

```diff
@@ -27,6 +27,16 @@ GAME_DLL_SETS = {"msystem", "mccdyn", "mxr", "gameclasses", "gameworld",
 THUNK_BASE = 0x00E00000
 THUNK_STRIDE = 16
+
+# port/extthunk reserves the guest range directly above the import thunks for
+# run-time thunks and their permanent guest strings.  The generator owns these
+# numbers so the three users (this file, extthunk.h, the runtime) cannot drift;
+# extthunk.h documents the layout and must match.
+EXTTHUNK_BASE = 0x00F00000
+EXTTHUNK_BYTES = 0x00100000
+EXTTHUNK_DATA_BASE = 0x01000000
+EXTTHUNK_DATA_BYTES = 0x00040000
```

```diff
@@ -62,6 +72,15 @@ def main():
     entries = sorted(seen.items(), key=lambda kv: kv[1])  # (key, index)
+    # the import thunks must not reach into the port/extthunk arena
+    thunk_end = THUNK_BASE + len(entries) * THUNK_STRIDE
+    if thunk_end > EXTTHUNK_BASE:
+        sys.exit("import thunks end at 0x%X, past the extthunk arena at 0x%X: "
+                 "raise EXTTHUNK_BASE in gen_imports.py and "
+                 "EXTTHUNK_DEFAULT_BASE in port/extthunk/include/extthunk.h"
+                 % (thunk_end, EXTTHUNK_BASE))
     dlls = sorted({k[0] for k, _ in entries})
```

```diff
@@ -137,6 +156,13 @@ def main():
 #define SREC_THUNK_BASE 0x%xu
 #define SREC_THUNK_STRIDE %d
+
+/* port/extthunk: run-time guest thunks and their permanent data live here */
+#define SREC_EXTTHUNK_BASE 0x%xu
+#define SREC_EXTTHUNK_BYTES 0x%xu
+#define SREC_EXTTHUNK_DATA_BASE 0x%xu
+#define SREC_EXTTHUNK_DATA_BYTES 0x%xu
 """ % (THUNK_BASE, THUNK_STRIDE, EXTTHUNK_BASE, EXTTHUNK_BYTES,
        EXTTHUNK_DATA_BASE, EXTTHUNK_DATA_BYTES)
```

After applying, run `python port/srec/gen_imports.py` once so `out_gen/imports_gen.h`
carries the new macros (it is generated; nothing else changes in it).

## 6. Wiring (switches the feature on)

### 6.1 `port/gles/src/win_opengl32.c`

```diff
 #include "win32_internal.h"
 #include "gl_compat.h"
+#include "win_gl_ext.h"   /* port/extthunk: guest-callable GL extensions */
```

```diff
-static int g_warn_no_scratch;
-static int g_warn_proc;
+static int g_warn_no_scratch;
+/* g_warn_proc only existed for the old wglGetProcAddress stub; the extension
+ * bridge (port/extthunk) logs its own refusals. */
```

```diff
-/* Dynamic extension lookup.  Returning NULL is load-bearing: ... */
-GLSTUB(wglGetProcAddress) {
-  WIN_BEGIN(cpu);
-  static char seen[16][32];
-  ... 20 lines of "log once, return NULL" ...
-  WRET(cpu, 1, 0);
-}
+/* Dynamic extension lookup, now backed by port/extthunk: every extension entry
+ * point this layer can honour gets a real guest address (a run-time thunk the
+ * dispatcher routes to the C shim), and anything it cannot honour still returns
+ * NULL, which sends the renderer down its GL 1.1 fixed-function path.  The
+ * extension list advertised by glGetString(GL_EXTENSIONS) is derived from the
+ * same table, so the two halves always agree -- see port/extthunk/README.md. */
+GLSTUB(wglGetProcAddress) {
+  winext_win_wglGetProcAddress(cpu);
+}
```

```diff
   shim_ready(cpu);
+  if (WA(cpu, 0) == GL_EXTENSIONS) {
+    /* port/extthunk: advertise exactly the families whose entry points the
+     * thunk bridge serves (the layer's own list is the base set) */
+    uint32_t ext = winext_gl_extension_string(cpu);
+    if (ext) { WRET(cpu, 1, ext); return; }
+  }
   addr = guest_scratch(cpu, 256);
   n = glc_get_string(WA(cpu, 0), buf, (int)sizeof buf);
```

### 6.2 build lists

`port/srec/build_hostx64.py` (Windows harness):

```diff
     srcs += sorted(f for f in glob.glob(os.path.join(WIN32, "src", "*.c"))
                    if not os.path.basename(f).startswith("test_"))
+    # port/extthunk: run-time guest thunks + the GL extension bridge
+    ext = os.path.join(PORT, "extthunk")
+    srcs += sorted(glob.glob(os.path.join(ext, "src", "*.c")))
```

```diff
-    incs = ["-I", rt, "-I", out, "-I", gen, "-I", os.path.join(WIN32, "include")]
+    incs = ["-I", rt, "-I", out, "-I", gen, "-I", os.path.join(WIN32, "include"),
+            "-I", os.path.join(PORT, "extthunk", "include"),
+            "-I", os.path.join(PORT, "gles", "include")]
```

`port/apk/jni/target_extras.cmake` (Android):

```diff
 # the import thunk file and the auto-generated fallbacks live here too
 target_include_directories(enclave_core PRIVATE "${ENCLAVE_PORT_ROOT}/srec/out_gen")
+
+# port/extthunk: run-time guest thunks (wglGetProcAddress) and the GL extension
+# bridge that publishes them
+target_include_directories(enclave_core PRIVATE
+                           "${ENCLAVE_PORT_ROOT}/extthunk/include")
+file(GLOB ENCLAVE_EXTTHUNK_SRC "${ENCLAVE_PORT_ROOT}/extthunk/src/*.c")
+target_sources(enclave_core PRIVATE ${ENCLAVE_EXTTHUNK_SRC})
```

### 6.3 follow-ups the wiring implies

* `port/gles/test/build_test.py` has one check that asserts the old behaviour
  (`port/gles/test/test_shim.c`, "shim: wglGetProcAddress returns NULL (fixed-
  function path)").  With 6.1 applied it must become an assertion that the
  *served* names resolve and unserved ones do not, e.g.
  `r != 0 && r == extthunk_lookup("glLockArraysEXT")`.
* `port/gles/README.md` ("`wglGetProcAddress` and ARB vertex programs") and
  `port/srec`'s own notes describe the old "no allocator" state; they are now
  out of date.  Both say the missing piece is a guest thunk allocator, which is
  this directory.
* Optional: log `winext_gl_extension_string_native()` at start-up (it is callable
  without a `cpu_t`) so the extension list in the log always matches what is
  served.

## 7. Extension list

`GL_EXTENSIONS` is exactly `winext_gl_extension_string_native()`; a family is
listed iff all of its entry points are registered (invariant enforced by
`winext_build_string()` and asserted by the test).

### Served today (default = "safe" profile)

```
GL_EXT_texture_compression_s3tc GL_EXT_bgra GL_EXT_compiled_vertex_array
```

| family | entry points | why it is honest |
|---|---|---|
| `GL_EXT_texture_compression_s3tc` | *(none — core `glTexImage2D`)* | `port/gles` decodes DXT1/3/5 in `glc_tex_image_2d`, which is the form the renderer uses |
| `GL_EXT_bgra` | *(none)* | `GL_BGRA`/`GL_BGR` uploads are unpacked correctly |
| `GL_EXT_compiled_vertex_array` | `glLockArraysEXT`, `glUnlockArraysEXT` | pure hints: ignoring lock/unlock is always correct, and the layer re-reads client arrays at every draw.  The plug-in gates this family on the two pointers alone (`0x1003AB00`), so this is a real win today |

WGL extension string: `""` (we honour no WGL extensions, and an empty string is
what makes the renderer use the Win32 pixel-format path it already implements).

### Experimental profile (`winext_gl_set_profile(WINEXT_PROFILE_EXPERIMENTAL)`)

Adds the families that can be *partly* served, so the lead can measure on the
real binary.  Off by default because each one changes rendering on a path the
layer cannot complete:

```
GL_ARB_multitexture GL_EXT_secondary_color GL_EXT_fog_coord      (+ GL_EXTENSIONS above)
WGL_EXT_extensions_string                                        (WGL string)
```

| family | entry points served | what is missing |
|---|---|---|
| `GL_ARB_multitexture` | all 8 (`glActiveTextureARB`, `glClientActiveTextureARB`, `glMultiTexCoord{2f,2fv,3f,3fv,4f,4fv}ARB`) | `glClientActiveTextureARB` has no counterpart in the layer (one client texcoord array → unit 1 keeps unit 0's UVs), **and** `glGetIntegerv(GL_MAX_TEXTURE_UNITS)` is 1, which makes the plug-in refuse the family anyway |
| `GL_EXT_secondary_color` | `glSecondaryColor3fEXT`, `3fvEXT`, `PointerEXT` (accepted, counted) | the fixed-function GLSL pair has no secondary-colour input |
| `GL_EXT_fog_coord` | `glFogCoordfEXT` (recorded in `glc_st.cur_fog`), `PointerEXT` (accepted) | nothing consumes per-vertex fog; the vertex builder sets `v->fog = 0` |

### Refused (returns 0 — the renderer stays on its fixed-function path)

`GL_ARB_vertex_program` (needs 14 entry points and a GLSL variant that consumes
`gl_arbvp.c`), `GL_NV_vertex_program`, `GL_NV_register_combiners`,
`GL_NV_vertex_array_range` (+NV fences), `GL_NV_occlusion_query`,
`GL_ATI_vertex_array_object`, `GL_ATI_vertex_attrib_array_object`,
`GL_ARB_texture_compression` (needs 1D/3D `*Image*`), `GL_ARB_texture_cube_map`,
`GL_ARB_texture_env_combine`/`_dot3`, `GL_EXT_texture_filter_anisotropic`,
`GL_EXT_texture_lod_bias`, `glColorTableEXT` (paletted textures),
`wglChoosePixelFormatARB`/`wglGetPixelFormatAttrib*` (WGL_ARB_pixel_format),
`wglSwapIntervalEXT` (no vsync control in the layer).

### What it would take to serve multitexture properly

1. `port/gles/src/gl_state.c:1093` — report `GLC_MAX_TEXTURE_UNITS` (2) instead of
   1 for `GL_MAX_TEXTURE_UNITS`; the plug-in then stops refusing the family.
2. `port/gles/src/gl_immediate.c` — `glc_client_state`/`glc_tex_coord_pointer`
   write `client[GLC_ATTR_UV0]` unconditionally and `build_vertex`
   (`gl_immediate.c:994`) only reads UV0: add a client-active-unit field and read
   `GLC_ATTR_UV1` (the GPU attribute already exists at offset 32).
3. `src/win_gl_ext.c` — then move `XG_MULTITEX` into the default-on set; nothing
   else changes, the string follows automatically.

## 8. Test

```
$ python port/extthunk/test/build_test.py
```

1. copies `srec.h` / `srec_core.c` into `build/patched/` and applies the §5 hunks
   (`tools/srec_patch.py`); a stale context fails the build;
2. builds `test/test_extthunk.c` against those patched copies, the real
   `port/gles` layer, the real `win_gl_ext.c`, **and the real
   `win_opengl32.c` with the §6.1 wiring applied** — so the assertions cover the
   entry points the game will call;
3. builds `test/test_extthunk_nopatch.c` against the *unpatched* `srec.h` to
   prove the missing-patch path is loud;
4. runs both (NDK clang `--target=x86_64-pc-windows-msvc`, `-ffreestanding`,
   `ld.lld -m i386pep --entry=mainCRTStartup` against `kernel32.Lib`, exactly the
   recipe `port/gles/test/build_test.py` uses).

Full output of the patched binary (`test_extthunk.exe`, exit 0):

```
== enclave run-time guest thunk allocator test ==
-- arena and registration --
PASS the default arena sits at 0x00F00000
PASS a 1 MiB arena with 16-byte slots caps at 4096 thunks
PASS arena end is consistent
PASS the arena does not overlap the import thunk range
PASS the arena does not overlap Enclave.exe's image range
PASS three handlers registered
PASS thunks are handed out in order, 16 bytes apart
PASS the allocator accounts for three thunks
PASS extthunk_lookup returns the same address for the same name
PASS lookup is stable across calls
PASS extthunk_lookup returns 0 for an unknown name
PASS extthunk_lookup returns 0 for an empty name
PASS extthunk_fn resolves the handler
PASS extthunk_name resolves the registered name
PASS an address between thunks is not a thunk
PASS extthunk_is_thunk accepts registered addresses
PASS an unregistered arena slot is not a thunk
PASS an address below the arena is not a thunk
PASS an import thunk address is not ours
PASS re-registering a name returns the same address
PASS re-registering a name does not consume a slot
PASS a name longer than 47 characters is refused
PASS an empty name is refused
PASS a NULL handler is refused
PASS refused registrations do not consume slots
-- stdcall dispatch through srec_dispatch --
PASS 0-arg thunk: esp restored, pc == return address
PASS 0-arg thunk: the registered C function ran
PASS 0-arg thunk: saw the frame at the caller's esp
PASS 2-arg thunk: esp restored, pc == return address
PASS 2-arg thunk: the registered C function ran
PASS 2-arg thunk: the shim read both arguments at [esp+4+4n]
PASS 3-arg thunk: esp restored, pc == return address
PASS 3-arg thunk: the registered C function ran
PASS 3-arg thunk: all three arguments arrived
PASS 3-arg thunk: the return value reached eax
PASS a thunk can be called repeatedly (no leftover frame state)
PASS import thunk: esp restored, pc == return address
PASS import thunk: still dispatched to its shim after the patch
PASS no recompiled guest function was entered
-- arena exhaustion --
PASS a 32-byte arena provides two slots
PASS the two available slots were handed out
PASS the third registration returns 0 (arena exhausted)
PASS a refused registration does not consume a slot
PASS the arena bytes in guest memory were not corrupted
PASS the two registered thunks still resolve after the refusal
PASS the refused name does not resolve
PASS the address past the arena is not a thunk
PASS a thunk from a nearly full arena still dispatches
PASS that thunk still saw its arguments
PASS a known name still resolves when the arena is full
PASS the default arena can be restored
PASS a reset drops every registration
-- guest memory helpers --
PASS extthunk_guest_string copies a guest string
PASS an unterminated string at the end of memory is refused
PASS extthunk_guest_range rejects an out-of-bounds address
PASS an out-of-bounds load returns 0 instead of faulting the host
PASS an out-of-range argument index reads 0 instead of faulting
-- GL extension bridge (safe profile) --
PASS safe profile advertises exactly the served GL families
PASS safe profile does not advertise GL_ARB_multitexture
PASS safe profile does not advertise GL_ARB_vertex_program
PASS safe profile does not advertise GL_EXT_secondary_color
PASS safe profile advertises no WGL extensions
PASS the extension string has a permanent guest home
PASS the guest copy matches the host string
PASS glLockArraysEXT resolves to an arena thunk
PASS glUnlockArraysEXT resolves (its family is advertised)
PASS glActiveTextureARB is refused in the safe profile
PASS glColorTableEXT (paletted textures) is refused
PASS glProgramStringARB is refused (no GLSL vertex-program path)
PASS refused lookups are counted
PASS an unadvertised family is not served either (string and procs agree)
PASS glLockArraysEXT pops its two arguments and returns
-- wglGetProcAddress and the WGL extension strings --
PASS the WGL shims registered
PASS wglGetProcAddress("glLockArraysEXT") returns its guest thunk
PASS wglGetProcAddress("glCombinerInputNV") returns NULL
PASS wglGetExtensionsStringEXT pops ZERO arguments (plug-in ABI)
PASS it returns the guest WGL extension string
-- GL extension bridge (experimental profile) --
PASS experimental profile advertises GL_ARB_multitexture
PASS experimental profile advertises GL_EXT_secondary_color
PASS experimental profile advertises GL_EXT_fog_coord
PASS experimental profile advertises WGL_EXT_extensions_string
PASS all eight GL_ARB_multitexture entry points are served
PASS the secondary-colour and fog-coord entry points are served
PASS the experimental string has a guest home
PASS the guest copy matches the new host string
PASS glActiveTextureARB(GL_TEXTURE1_ARB) set the layer's active unit
PASS glMultiTexCoord2fARB stored unit 1's s coordinate in the layer
PASS glMultiTexCoord2fARB stored unit 1's t coordinate in the layer
PASS the active unit was restored after the call
PASS GL_MAX_TEXTURE_UNITS is still 1, so the plug-in would refuse the family
PASS switching back to the safe profile restores the honest string
-- the real patched win_opengl32 entry points --
PASS wglGetProcAddress: esp restored, pc == return address
PASS the real wglGetProcAddress returns the extension's guest thunk
PASS the returned address is a live run-time thunk
PASS the real wglGetProcAddress still returns NULL for NV_vertex_array_range
PASS glGetString: esp restored, pc == return address
PASS glGetString(GL_EXTENSIONS) returns a guest pointer
PASS glGetString(GL_EXTENSIONS) returns the bridge's list byte for byte
PASS the advertised list contains the family the bridge serves
PASS glGetString(GL_VENDOR) still uses the layer's scratch buffer
PASS glGetString(GL_VENDOR) returns the layer's text
== 101 checks, 0 failures ==
RESULT: PASS
```

`test_extthunk_nopatch.exe` (exit 0) — the same `extthunk.c` compiled against an
**unpatched** `srec.h`, which is what a tree without the §5 hunk looks like:

```
== enclave guest thunk allocator, unpatched-srec build ==
PASS without the srec.h patch the dispatcher hooks are NOT installed
PASS registration returns 0 instead of a dead guest address
PASS nothing is registered
PASS the arena runs nothing
PASS the reason is logged once (SREC_EXT_THUNK_HOOKS missing)
== RESULT: PASS
```

## 9. Risks

1. **A served-but-wrong extension changes rendering in ways a crash would not
   reveal.**  The plug-in trusts the string, so advertising a family whose
   semantics the layer only approximates silently changes the world path (the
   `port/gles` README's risk #1).  Mitigation: the default profile advertises
   only families served completely (`GL_EXT_compiled_vertex_array` is
   semantics-free, s3tc/bgra are already implemented), the experimental profile
   is off unless asked for, and the string is *derived* from the registered set
   so the two can never disagree.
2. **`wglGetExtensionsStringEXT` is called with zero arguments** (`0x1003A6C0`).
   The shim pops zero to match *this* plug-in; a guest that passed the documented
   `HDC` would leave 4 bytes on its stack.  That is why the family is
   experimental and off by default.  (The test asserts the zero-argument frame
   arithmetic explicitly: if the shim popped one argument, `run_thunk()`'s exact
   `esp` check fails.)
3. **The arena is guest address space nobody else arbitrates.**  `0x00F00000`
   (and the data arena at `0x01000000`) are free in today's layout, but a future
   module base, heap or `VirtualAlloc` window that grows into them would collide
   — silently, because nothing ever reads the arena bytes.  Mitigations: the
   `gen_imports.py` hunk owns the numbers and refuses to generate a colliding
   thunk table, `extthunk_arena_overlaps()` lets a test (or a start-up assert)
   check against the loader's ranges, and the test asserts no overlap with the
   import thunks and the exe image.

Smaller ones, in order of likelihood: the `windows`-style ABI assumption that an
extension shim's `esp` frame is exactly `4 + 4*nargs` (true for stdcall, wrong
for a cdecl entry point — none of the served ones is); `extthunk_reset()` while
the guest is live (invalidates addresses the guest already holds — it exists for
tests and a full restart); `glActiveTextureARB` writing `glc_st.active_unit`
directly, which bypasses the layer's display-list recorder, so a list that
switches units loses the switch; and the data arena's bump allocator leaks the
old strings when the guest memory binding changes (`winext_gl_init` reallocates ~120
bytes per guest restart).

## 10. Files

```
include/extthunk.h          arena, registration, dispatcher hooks, guest helpers
include/win_gl_ext.h        GL side: proc table, extension strings, stdcall shims
src/extthunk.c              bump allocator, lock-free publish, bounds checks
src/win_gl_ext.c            the served GL extension entry points + profile switch
tools/srec_patch.py         the §5/§6 hunks (single source of truth); --check
tools/scan_rndrgl.py        extension/proc census of RndrGL.dll (strings + xrefs)
test/test_extthunk.c        101 checks: ABI, arena, exhaustion, both profiles
test/test_extthunk_nopatch.c  the "patch missing" build must degrade loudly
test/build_test.py          patch-a-copy, build, run, report
```
