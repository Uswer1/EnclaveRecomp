# Enclave → GLES 3.0 graphics compatibility layer (`port/gles`)

The Enclave renderer plug-in `RndrGL.dll` is an OpenGL **1.1** immediate-mode
client (plus a handful of 2002-era extensions it resolves through
`wglGetProcAddress`).  Android has no GL 1.x: it has GLES 3.0, which removed
immediate mode, matrix stacks, fixed-function lighting/fog/texenv, display
lists, S3TC textures and `GL_QUADS`.  This directory is the compatibility layer
that puts those back, on top of one GLES 3.0 shader pair and one interleaved
vertex buffer.

It is a *port layer*, not a GL emulator: it does not intercept binary calls.
The Win32 shim stubs (`src/win_opengl32.c`) are what the recompiled code calls,
and they translate each entry point into this layer's C API.

```
        recompiled RndrGL.dll code
                   │  win_opengl32_glBegin(cpu) / win_gdi32_SwapBuffers(cpu)
        ┌──────────▼───────────┐
        │ src/win_opengl32.c   │  84 opengl32 + 2 glu32 + d3d8 stubs
        │ src/win_gdi32.c      │  29 gdi32 stubs (pixel format + SwapBuffers)
        └──────────┬───────────┘
                   │  glc_* API  (include/gl_compat.h)
   ┌───────────────▼──────────────────────────────────────────────┐
   │ gl_immediate.c  matrix stacks, glBegin/glEnd batching,        │
   │                 client vertex arrays, glDrawPixels            │
   │ gl_state.c      state shadow, glPush/PopAttrib, glGet*        │
   │ gl_texture.c    texture objects, format conversion, S3TC, .xtc│
   │ gl_list.c       display lists (op log + replay)               │
   │ gl_shader_compat.c  the GLSL ES 3.0 fixed-function shader pair│
   │ gl_arbvp.c      !!ARBvp1.0 interpreter (see "ARB programs")   │
   │ gl_context.c    lifecycle, frames, stats, the headless rule   │
   └───────────────┬──────────────────────────────────────────────┘
                   │  glc_backend vtable  (include/gl_compat.h)
        ┌──────────▼───────────┐        ┌──────────────────────────┐
        │ gl_device_gles.c     │   or   │ test/test_gl.c           │
        │ real EGL + GLES 3.0  │        │ recording stub backend   │
        └──────────────────────┘        └──────────────────────────┘
```

The vtable is the reason the host unit test can link **no GL at all** (it links
only `kernel32.Lib`), which in turn is what proves the "no GL calls when
headless" contract rather than merely claiming it.

## Status

| item | state |
|---|---|
| 84 `opengl32` entry points | **all 84 implemented**, 0 missing (`--inventory-check`) |
| 2 `glu32` entry points | `gluErrorString`, `gluOrtho2D` implemented (+ `gluPerspective`, `gluLookAt` as extras) |
| 1 `d3d8` entry point | `Direct3DCreate8` returns NULL by design (see below) |
| 29 `gdi32` entry points | all implemented; the five that matter are real |
| host unit test | **129 checks, 0 failures**, exit 0 (x86-64 Windows, freestanding, no GL) |
| Android build | all 10 translation units compile for `aarch64-linux-android30` (NDK r28c) |
| real-data conformance | `glc_dxt_decode()` is byte-identical to the independent decoder in `port/formats/xtc.py` on a texture taken from the shipped `CompiledTextures.xtc` |
| **on-device rendering** | **not yet run** — this layer has never executed against a Mali-G57. See Risks |

## Build and test

```bat
python port\gles\test\build_test.py                  :: host unit test (build + run)
python port\gles\test\build_test.py --android        :: + compile every TU for arm64
python port\gles\test\build_test.py --inventory-check :: every imported GL symbol has a stub
python port\gles\test\build_test.py --doc-check      :: every entry point is in this file
python port\gles\tools\gl_usage.py                   :: call-site census of RndrGL.dll
python port\gles\tools\check_stub_frames.py           :: stdcall stack-slot audit
```

Measured output of the host test (2026-11-26):

```
== enclave GLES compatibility layer unit test ==
-- matrix stack --                       (10 checks)
-- immediate mode / batching --          (15 checks)
-- client vertex arrays --               (1 check)
-- texture objects --                    (6 checks)
-- S3TC decoding --                      (11 checks)
-- real shipped texture (S3TC conformance) --
     texture Z_BLACK 8x8 (256 bytes) vs port/formats/xtc.py
PASS real texture: glc_dxt_decode matches the reference decoder byte for byte
-- GLSL program text --                  (5 checks)
-- glGet* queries --                     (10 checks)
-- state shadow --                       (10 checks)
-- fixed-function shader --              (4 checks)
-- display lists --                      (4 checks)
-- ARBvp1.0 interpreter --               (6 checks)
-- .xtc texture bank --                  (4 checks)
-- Win32 stub ABI (stdcall frames) --    (30 checks)
PASS shim: glFrustum (6 doubles = 12 slots) restores esp and sets pc
PASS shim: a QUAD submitted through the guest ABI expands to 6 vertices
PASS shim: wglGetProcAddress returns NULL (fixed-function path)
-- headless contract --                  (6 checks)
== 129 checks, 0 failures (0.63 ms) ==
RESULT: PASS
```

The last group is `test/test_shim.c`: it builds a fake `cpu_t` over a flat guest
memory, pushes a return address and arguments exactly as `SREC_CALL_NATIVE`
does, calls the real `win_opengl32_*` / `win_gdi32_*` stubs, and asserts both the
ABI (`esp` back to `esp_entry + 4 + 4*nslots`, `pc` = return address) and the
effect.  It covers every argument shape: 0 args, ints, floats, six doubles
(12 stack slots), guest pointers, nine arguments, and return values in `eax`.
This is the graphics-side equivalent of the win32 shim's
`abi: every stub restored esp and set pc to the return address` check, and it
already earned its keep: it caught `DescribePixelFormat` filling a local
`PIXELFORMATDESCRIPTOR` without ever copying it into guest memory.

The host test is built exactly like `port/win32`'s: NDK clang
`--target=x86_64-pc-windows-msvc`, `-ffreestanding`, no CRT, entry point
`mainCRTStartup`, linked with `ld.lld -m i386pep` against the Windows SDK's
`kernel32.Lib`/`user32.Lib`.  The test supplies its own `memcpy`/`memset`/
`malloc` (via `HeapAlloc`) and a recording `glc_backend`.

The real-texture check is generated at build time: `build_test.py` reads
`Sbz1\CompiledTextures.xtc`, picks a small DXT texture, writes its compressed
blocks and `port/formats/xtc.py`'s RGBA output to `build/xtc_sample.h`, and the
test compares `glc_dxt_decode()` against it byte for byte. When the game install
is not present the check is skipped (`GLC_XTC_SAMPLE 0`) rather than faked.

## The headless contract

The port boots the game headless first (no EGL surface, e.g. during asset
loading or on a device with no window yet), so *every* entry point must be safe
with no context. The rule implemented here:

* `glc_dev()` returns `NULL` whenever `eglGetCurrentContext() == EGL_NO_CONTEXT`;
* every operation reads `glc_dev()` **once** and then records state instead of
  issuing GL (draws are discarded, `glReadPixels` returns zeros);
* GL object names handed to the guest are **ours** (small integers), never GL
  names, so `glGenTextures`/`glTexImage2D` work before any context exists; the
  real GL name is minted lazily, and levels uploaded while headless are kept in
  host memory (bounded at 64 MB) and pushed by `glc_texture_sync()` the moment a
  context appears;
* a *different* context (Android surface loss) invalidates every GL name and
  re-creates the objects (`g_context_generation` in `gl_context.c`).

The unit test asserts this: with the backend swapped for one whose
`is_current()` returns 0, `glc_dev()` is NULL, a `glBegin/glEnd` batch produces
zero draw calls, and `glTexImage2D`/`glClear`/`glPresent` all survive.

## Wiring the Win32 stubs to the EGL surface

The layer does **not** create the EGL context. `port/android/jni/render_gles.c`
already does that from the JNI surface callbacks (`nativeSurfaceCreated` →
`eglMakeCurrent`), and it stays untouched. The backend keys entirely off that:

```
glc_backend::is_current()  ==  eglGetCurrentContext() != EGL_NO_CONTEXT
```

so the whole stack flips from "recording" to "drawing" by itself the moment the
platform makes the context current, and back when it goes away.

Frame/lifecycle path, all inside the layer:

| guest call | layer path | EGL effect |
|---|---|---|
| `choosePixelFormat` / `SetPixelFormat` | `win_gdi32_*` records format 1 (RGBA8 + D24S8) and describes it back | none |
| `wglCreateContext(hdc)` | returns a fake `HGLRC` (`0x00070001`) | none |
| `wglMakeCurrent(hdc, hglrc)` | `glc_context_activate(1)` → re-probe `is_current()`, sync pending textures, compile the shader, re-apply state | none (render_gles.c owns `eglMakeCurrent`) |
| any GL call | `glc_*` | GLES 3.0 when current, recorded otherwise |
| `SwapBuffers(hdc)` | `win_gdi32_SwapBuffers` → `glc_present()` → `eglSwapBuffers(eglGetCurrentDisplay(), eglGetCurrentSurface(EGL_DRAW))` | buffer swap |
| `wglDeleteContext` | `glc_context_activate(0)` | none |

If a future platform layer would rather own the surface through this layer,
`glc_set_native_window()` / `glc_get_native_window()` are exported for it; nothing
else needs to change.

### Adding the sources to the APK build

`port/android/jni/CMakeLists.txt` is not touched by this task. To build the
layer into the APK, add:

```cmake
add_library(gles_compat STATIC
    ../../gles/src/gl_context.c
    ../../gles/src/gl_immediate.c
    ../../gles/src/gl_state.c
    ../../gles/src/gl_texture.c
    ../../gles/src/gl_list.c
    ../../gles/src/gl_shader_compat.c
    ../../gles/src/gl_arbvp.c
    ../../gles/src/gl_device_gles.c
    ../../gles/src/win_opengl32.c
    ../../gles/src/win_gdi32.c)
target_include_directories(gles_compat PUBLIC ../../gles/include)
target_link_libraries(gles_compat PUBLIC EGL GLESv3 android log)
```

and give `win_opengl32.c` the shim's include paths
(`port/win32/include`, `port/srec/runtime`).  The header the generated code can
include for the stub prototypes is `include/win_gles.h`.

One thing the port must do for the GL renderer to be selected at all: the game
picks its renderer from `Environment.cfg` (`VID_RENDER=Direct3D8` in the shipped
install). It has to run with `VID_RENDER=OpenGL` (or whatever spelling
`RndrGL.dll` expects — it is the plug-in currently registered) to load
`RndrGL.dll`. The port can rewrite that value in its writable copy of the root,
or `RenderSelector`/`Config.mpp` logic can be bypassed; that is outside this
layer.

## What is full, what is approximate, what is a stub

### The 84 `opengl32` entry points

Call-site counts are measured from `RndrGL.dll` `(.text)` by
`tools/gl_usage.py` — every one of the 84 is reachable, so none is dead code.

| # | entry point | sites | status |
|---|---|---|---|
| 1 | `glGetTexEnviv` | 2 | **full** (mode/combine queries) |
| 2 | `wglMakeCurrent` | 3 | **full** (activates the layer) |
| 3 | `wglGetProcAddress` | 4 | **stub by design** → NULL, logs the name once |
| 4 | `glTexEnvfv` | 2 | **approx** (COMBINE → MODULATE) |
| 5 | `glTexEnvi` | 5 | **approx** (same) |
| 6 | `glStencilMask` | 3 | **full** |
| 7 | `glFogf` | 1 | **full** |
| 8 | `glFogiv` | 3 | **full** (`GL_FOG_INDEX` accepted, unused) |
| 9 | `glAlphaFunc` | 3 | **full** (in the fragment shader) |
| 10 | `glBlendFunc` | 3 | **full** |
| 11 | `glColorMask` | 3 | **full** |
| 12 | `glClear` | 2 | **full** |
| 13 | `glClearStencil` | 2 | **full** |
| 14 | `glClearColor` | 4 | **full** |
| 15 | `glGetError` | 73 | **full**, always `GL_NO_ERROR` (deliberately, see below) |
| 16 | `glClearDepth` | 2 | **full** (double argument handled) |
| 17 | `glDepthMask` | 5 | **full** |
| 18 | `glTranslatef` | 2 | **full** |
| 19 | `glLoadIdentity` | 3 | **full** |
| 20 | `glMatrixMode` | 7 | **full** |
| 21 | `glViewport` | 3 | **full** |
| 22 | `glShadeModel` | 4 | **approx** (`GL_FLAT` is interpolated) |
| 23 | `glEnable` | 32 | **full** for mapped caps, recorded otherwise |
| 24 | `glDepthFunc` | 5 | **full** |
| 25 | `glFrontFace` | 3 | **full** |
| 26 | `glFrustum` | 2 | **full** (verified against the GL matrix) |
| 27 | `wglCreateContext` | 2 | **full** (fake RC handle) |
| 28 | `wglDeleteContext` | 1 | **full** |
| 29 | `glDrawPixels` | 2 | **approx** (scratch texture + quad) |
| 30 | `glRasterPos2i` | 2 | **full** |
| 31 | `glReadPixels` | 3 | **full** for RGBA/RGB/BGRA/LUM/ALPHA + bytes; zeros headless |
| 32 | `glEnd` | 15 | **full** |
| 33 | `glVertex3f` | 2 | **full** |
| 34 | `glColor3f` | 6 | **full** |
| 35 | `glBegin` | 15 | **full** (all 10 primitive modes) |
| 36 | `glDisable` | 42 | **full** |
| 37 | `glPopAttrib` | 5 | **full** (whole attribute block) |
| 38 | `glGetFloatv` | 2 | **full** for matrices/viewport/fog/material pnames |
| 39 | `glVertex3fv` | 40 | **full** |
| 40 | `glNormal3fv` | 20 | **full** |
| 41 | `glTexCoord2fv` | 10 | **full** |
| 42 | `glTexCoord2f` | 6 | **full** |
| 43 | `glTexCoord4fv` | 6 | **full** (q divided out) |
| 44 | `glTexCoord3fv` | 6 | **full** |
| 45 | `glDrawElements` | 5 | **full** (CPU de-index into the batch; see Risks) |
| 46 | `glCallList` | 2 | **approx** (op-log replay) |
| 47 | `glEndList` | 2 | **approx** |
| 48 | `glNewList` | 2 | **approx** (`GL_COMPILE` and `GL_COMPILE_AND_EXECUTE`) |
| 49 | `glDisableClientState` | 12 | **full** |
| 50 | `glEnableClientState` | 14 | **full** |
| 51 | `glNormalPointer` | 2 | **full** |
| 52 | `glColorPointer` | 2 | **full** |
| 53 | `glTexCoordPointer` | 3 | **full** |
| 54 | `glVertexPointer` | 3 | **full** |
| 55 | `glDeleteTextures` | 5 | **full** |
| 56 | `glGenTextures` | 2 | **full** (logical ids) |
| 57 | `glTexParameterf` | 2 | **full** |
| 58 | `glTexParameteri` | 1 | **full** (`GL_CLAMP`→`CLAMP_TO_EDGE`, aniso/LOD-bias ignored) |
| 59 | `glCopyTexImage2D` | 2 | **full** (pass-through, creates the level) |
| 60 | `glCopyTexSubImage2D` | 2 | **full** (pass-through) |
| 61 | `glTexEnvf` | 2 | **approx** (as `glTexEnvi`) |
| 62 | `glTexGenfv` | 1 | **approx** (object/eye linear planes; sphere map approximate) |
| 63 | `glTexGeni` | 1 | **approx** (same) |
| 64 | `glPolygonMode` | 1 | **full** (`GL_LINE` by edge expansion; `GL_POINT`→lines) |
| 65 | `glLightfv` | 1 | **approx** (2 lights, no spot falloff) |
| 66 | `glLightf` | 3 | **approx** (attenuation only) |
| 67 | `glLightModelfv` | 3 | **full** (ambient/local-viewer/two-side) |
| 68 | `glMaterialfv` | 2 | **full** (front material; back = front) |
| 69 | `glPushMatrix` | 1 | **full** (32 deep per stack) |
| 70 | `glCullFace` | 4 | **full** |
| 71 | `glHint` | 2 | **stub** (GLES has no such hints; accepted, ignored) |
| 72 | `glFogi` | 2 | **full** |
| 73 | `glGetIntegerv` | 9 | **full** for the pnames the renderer queries |
| 74 | `glGetString` | 2 | **full** (curated; see "Extensions") |
| 75 | `glLoadMatrixf` | 4 | **full** |
| 76 | `glPopMatrix` | 1 | **full** |
| 77 | `glGetTexLevelParameteriv` | 3 | **full** (width/height/format/sizes) |
| 78 | `glBindTexture` | 12 | **full** |
| 79 | `glTexImage2D` | 7 | **full** incl. DXT1/3/5 decompression |
| 80 | `glColor4f` | 27 | **full** |
| 81 | `glVertex2f` | 1 | **full** |
| 82 | `glStencilFunc` | 4 | **full** |
| 83 | `glStencilOp` | 4 | **full** |
| 84 | `glPushAttrib` | 5 | **full** |

Extra entry points exported for safety (not imported by the shipped images):
`glRotatef`, `glScalef`, `glOrtho`, `glMultMatrixf`, `glColor4ub`, `glColor3fv`,
`glColor4fv`, `glNormal3f`, `glTexCoord1f`, `glTexCoord3f`, `glBlendEquation`,
`glScissor`, `glDepthRange`, `glFinish`, `glFlush`, `glPixelStorei`,
`glTexSubImage2D`, `glDrawArrays`, `glIsEnabled`, `glTexParameterfv`, plus
`gdi32!BitBlt`, `gluPerspective`, `gluLookAt`.

### Notable approximations

* **Alpha test** and **fog** live in the fragment shader (`discard`, and
  linear/exp/exp2 using the eye-space depth the vertex shader writes).
* **Lighting** is two lights, ambient+diffuse+specular, directional or point with
  distance attenuation.  `GL_SPOT_*` is parsed and ignored; `GL_COLOR_MATERIAL`
  is accepted; `GL_TWO_SIDE` lighting is not implemented (single-sided material).
* **Texture environment**: `MODULATE`/`DECAL`/`REPLACE`/`BLEND`/`ADD` are exact.
  `GL_COMBINE` (ARB_texture_env_combine) is accepted but evaluated as
  `MODULATE`, which is the one place where an emissive/multi-texture blend can
  look wrong.  The engine only takes that path when it advertises the extension,
  and we do not.
* **`GL_FLAT` shading** is drawn interpolated (the shader has no flat-varying
  variant).  This affects nothing the engine is known to use.
* **`glPolygonMode(GL_LINE)`** expands each triangle into its three edges at
  submit time; `GL_POINT` is drawn as lines.  Line width is forwarded to
  `glLineWidth`, which Mali clamps to 1.0 in GLES.
* **`glDrawPixels`** is drawn as a textured quad at the raster position in the
  current object space (the engine's 2D blits use an ortho projection, so this
  lands correctly); it is not a bit-exact copy path.
* **`glCopyTexSubImage2D`** passes through to GLES with the offsets GL expects.
* **Display lists** are an operation log replayed through the same `glc_*`
  functions.  Recorded: begin/end and all per-vertex attributes, all matrix ops,
  `glEnable/Disable`, `glBindTexture`, `glTexParameter*`, `glTexEnv*`,
  `glMaterialfv`, `glLight*`, `glFog*`, `glPolygonMode`, `glShadeModel`,
  `glDepthMask/Func`, `glAlphaFunc`, `glBlendFunc`, `glColorMask`,
  `glScissor`, `glViewport`, `glPush/PopAttrib`, `glRasterPos`, nested
  `glCallList`.  **Not** recorded: `glTexImage2D`, `glClear`, `glDrawElements`
  (a list containing those will lose them) — the engine is not known to do that
  and a warning-free fix would need a full command buffer.
* **`glGetError` always returns `GL_NO_ERROR`.** The renderer calls it 73 times
  and several of its paths take a "the driver is broken" branch on any error.
  Real GLES errors are logged through `win32_logf` instead.
* **`GL_CLAMP`** becomes `GL_CLAMP_TO_EDGE` (GLES has no clamp-to-border).
* **16-bit packed pixel formats** (`GL_UNSIGNED_SHORT_5_6_5` etc.) are handed
  straight to GLES when a context exists; headless they are not cached.
* **S3TC textures are decompressed on the CPU** into RGBA8 (GLES has no DXT).
  Memory: a 1024×1024 DXT5 texture becomes 4 MB of RGBA in the GPU, which is the
  single largest memory difference from the original renderer.
* **Textures are decompressed only once per source pointer** thanks to a
  16-entry/8 MB decode cache, and levels uploaded while headless are kept up to a
  64 MB budget.

### Extensions advertised (`glGetString(GL_EXTENSIONS)`)

```
GL_EXT_texture_compression_s3tc GL_EXT_bgra
```

That list is deliberately short, and every entry is honest:

* `GL_EXT_texture_compression_s3tc` — honoured by `glTexImage2D`, which is how
  this renderer uploads DXT data (its own log strings read
  `GL_BuildTexture2D (glTexImage2D S3TC %dx%d)`, i.e. it uses the
  `glTexImage2D`-with-compressed-internal-format form of the extension, not
  `glCompressedTexImage2DARB`).
* `GL_EXT_bgra` — `GL_BGRA`/`GL_BGR` uploads are unpacked correctly.

`GL_VERSION` reports `1.1.0 Enclave-GLES3`, `GL_MAX_TEXTURE_SIZE` 4096 and
`GL_MAX_TEXTURE_UNITS` 1.  The reason for the minimal list is the next section.

## `wglGetProcAddress` and ARB vertex programs

`RndrGL.dll` resolves its extensions dynamically: the strings in the binary show
a table of `GL_ARB_MULTITEXTURE`→`glActiveTextureARB`,
`GL_ARB_VERTEX_PROGRAM`→`glProgramStringARB`, `GL_NV_VERTEX_PROGRAM`,
`GL_NV_REGISTER_COMBINERS`, `GL_ATI_VERTEX_ARRAY_OBJECT`,
`GL_NV_VERTEX_ARRAY_RANGE`, `GL_EXT_SECONDARY_COLOR`, `GL_EXT_FOG_COORD`, …, each
guarded by a `glGetString(GL_EXTENSIONS)` test and an Environment.cfg switch
(`GL_EXTDISABLE`).

In a static-recompilation port, a pointer returned by `wglGetProcAddress` must be
a **guest address** the generated dispatcher can execute.  The port has no
allocator for guest thunks (`srec_is_thunk`/`srec_invoke_thunk` know about the
import thunks the translator emits; there is no API to add one at runtime), so:

* `wglGetProcAddress` returns **NULL** and logs each requested name once;
* `glGetString(GL_EXTENSIONS)` therefore does not advertise anything that would
  require a dynamically resolved entry point;
* the renderer falls back to its **GL 1.1 fixed-function path** — which is
  exactly what this layer implements, and what the game used on a plain
  Voodoo3/GeForce2-class driver in 2002.

Consequences and the TODO list for wiring it up later:

1. **Guest thunk allocator** (in `srec`, not here): a small table of
   `mov eax, <id>; jmp srec_gl_ext_dispatch` trampolines placed at guest
   addresses, plus a `srec_register_thunk(addr)` so the dispatcher recognises
   them.  With that, `wglGetProcAddress` can return `win_gl_*` extension stubs
   and the following become reachable:
   * `glActiveTextureARB`/`glMultiTexCoord*ARB` → the layer already has
     `glc_multi_tex_coord2f` and two texture units in the shader;
   * `glBindProgramARB`/`glProgramStringARB`/`glProgramEnvParameter4fvARB` →
     feed `gl_arbvp.c` (already written and unit tested);
   * `glLockArraysEXT`/`glUnlockArraysEXT`, `glColorTableEXT` — no-ops.
2. **`gl_arbvp.c` is ready but unreachable from the guest.** It parses
   `!!ARBvp1.0` (ATTRIB/OUTPUT/PARAM/TEMP/ADDRESS/ALIAS, swizzles, masks,
   negation, `MOV MUL ADD SUB MAD DP3 DP4 DPH MIN MAX SLT SGE ABS RCP RSQ EX2
   LG2 POW LRP FLR FRC XPD DST ARL EXP LOG`) and executes it on the CPU.  The
   engine composes those programs at run time from `GL/vp.xrg` (a define
   template) and `GL/VPDefines_ARB.xrg` (the declaration block), so nothing
   is missing on the parsing side; what is missing is (a) the thunk bridge above
   and (b) a GLSL vertex shader variant that consumes the interpreter's output
   instead of the fixed-function maths.  Until then, GLES renders the
   fixed-function fallback.
3. **`GL_ARB_multitexture`** is *not* advertised even though the shader samples
   two units: the guest cannot select unit 1 without `glActiveTextureARB`, so
   advertising it would only produce wrong output.

### The 29 `gdi32` entry points

GDI is not a rendering path in this port; the plug-in uses it for the
window/pixel-format plumbing and a few bitmap helpers.  Everything below is
implemented in `src/win_gdi32.c`.

| entry point | status |
|---|---|
| `ChoosePixelFormat` | **full** - always returns format 1 (RGBA8 + D24S8), logs the requested bpp/depth |
| `SetPixelFormat` | **full** - records the format |
| `DescribePixelFormat` | **full** - writes a 40-byte `PIXELFORMATDESCRIPTOR` (window+OpenGL+double-buffer, 32/24/8) |
| `SwapBuffers` | **full** - the frame boundary: `glc_present()` then `eglSwapBuffers` |
| `GetDeviceCaps` | **full** - 32 bpp, 1 plane, no palette, surface size; port extensions also return max texture 4096, max viewport 4096, 4 texture units |
| `CreateCompatibleDC`, `DeleteDC`, `SelectObject`, `DeleteObject` | **no-op true** (fake object handles) |
| `CreateFontA`, `CreateFontIndirectA`, `CreateSolidBrush`, `CreateCompatibleBitmap` | **stub** (fake handle) |
| `TextOutW` | **no-op true** |
| `GetTextExtentPoint32W` | **stub** - 8 px/char, 16 px high (the engine only uses it for debug/UI layout) |
| `SetTextColor`, `SetBkColor`, `SetBkMode`, `SetTextAlign`, `SetStretchBltMode` | **full** (remembered and returned as the "previous" value) |
| `Rectangle`, `StretchBlt` (plus extra `BitBlt`) | **no-op true** |
| `SetPixel`, `GetPixel` | **stub** (returns the colour / `CLR_INVALID`) |
| `CreateDIBSection` | **approx** - allocates guest memory for the pixels and returns it in `*bits` |
| `GetDIBits` | **approx** - zero-fills the requested rows and rewrites the `BITMAPINFOHEADER` as `BI_RGB` |
| `GetObjectA` | **approx** - fills a LOGFONT-ish block (height -12, "Arial") |
| `SetDeviceGammaRamp`, `GetDeviceGammaRamp` | **stub** - accepted; the identity ramp is returned |

## `d3d8!Direct3DCreate8`

`RndrGL.dll` imports it (once) purely to detect a D3D8 runtime.  It returns NULL
and logs one line explaining that this port renders through `RndrGL` + GLES3.
`RndrD3D8.dll` (the D3D8 renderer) is **not** covered by this layer; running the
game with `VID_RENDER=Direct3D8` would need a separate D3D8→GLES8 layer.

## Top 3 risks for rendering the actual game

1. **The GL 1.1 fallback may not be a complete path in the shipped plug-in.**
   The extension census (`GL/VPDEFINES_ARB.xrg`, the `vp.xrg` template, the
   `GL_LOGVP`/`GL_VPALWAYS` switches) shows the renderer has a vertex-program
   path *and* a fixed-function path, and the fixed-function path is what a 2002
   GL 1.1 driver got.  But the engine may still require at least one extension
   for its world material (`GL_ARB_texture_env_combine` for the multi-texture
   blend modes, or `GL_EXT_secondary_color` for specular).  If the shipped
   build's fixed-function fallback only covers the menu/UI, the world will
   render flat or not at all.  *Mitigation*: the thunk bridge in the TODO list;
   instrument `wglGetProcAddress` (already logged) and the extension string the
   renderer parses to see which path it chose.  This is the biggest unknown and
   it is measurable in one run of the real binary.

2. **`glDrawElements` throughput on the Helio G99 / Mali-G57.**
   The world path is client-side vertex arrays (`glVertexPointer` +
   `glDrawElements`, 5 call sites) and this layer de-indexes everything through a
   per-vertex C loop that converts to the interleaved layout, then uploads the
   expanded buffer.  For a frame with ~200 k triangles that is ~600 k vertex
   conversions, plus 36 MB/frame of vertex traffic at 60 fps if nothing is
   cached.  Correct, but likely CPU-bound on a 2.2 GHz A76/A55 pair.
   *Mitigation*: (a) stream the client arrays straight into the VBO with an index
   buffer instead of de-indexing (`glDrawElements` on GLES directly — the guest
   index and vertex layouts are already GPU-friendly), and/or (b) cache static
   world buffers keyed by (pointer,count).  The batch model already coalesces
   draw calls; the de-index step is the part to replace.

3. **Never executed on a real device, and surface loss loses texture pixels.**
   The GLSL pair has been syntax-checked structurally and the code paths are
   exercised through the recording backend, but no Mali driver has compiled it:
   uniform-array indexing (`uLightOn[2]`, `uLightPos[2]`), `flat`/`highp`
   precision on the fragment side and the `#version 300 es` dialect are exactly
   the kind of thing a driver rejects with a link error, which this layer can
   only log (`glsl: program link failed: …`) and then draw nothing.  Related: on
   Android surface loss the EGL context and every uploaded texture disappear;
   the layer re-creates names and re-uploads anything still pending, but pixel
   data already on the GPU is gone — the engine must reload its textures when it
   re-created its renderer, which is expected but unverified.
   *Mitigation*: run `gles_init` + `glc_begin_frame` on the device and read the
   `glsl:` log lines; keep `win32_trace_level` at 1 to see the first unsupported
   call.

## Files

```
include/gl_enums.h          GL constants (own copy; GLES3 lacks the fixed-function ones)
include/gl_compat.h         the internal API: lifecycle, state shadow, matrices,
                            vertex accumulator, textures, shaders, lists, backend vtable
include/win_gles.h          prototypes for all 116 graphics-side Win32 stubs
src/gl_context.c            logging, allocator, guest-memory binding, backend select,
                            frames, stats, context-loss handling
src/gl_immediate.c          matrix stacks + math, glBegin/glEnd batching, client
                            vertex arrays, glDrawPixels, batch flush
src/gl_state.c              state shadow + GLES mapping, glPush/PopAttrib, glGet*
src/gl_texture.c            texture objects, format conversion, DXT decode+cache,
                            the .xtc bank reader
src/gl_shader_compat.c      the GLSL ES 3.0 fixed-function shader pair + uniforms
src/gl_arbvp.c              !!ARBvp1.0 interpreter subset
src/gl_list.c               display lists
src/gl_device_gles.c        real EGL/GLES 3.0 backend (the only file with GL headers)
src/win_opengl32.c          84 opengl32 + 2 glu32 (+4 extra) stubs, d3d8!Direct3DCreate8
src/win_gdi32.c             29 gdi32 stubs; pixel format + SwapBuffers bridge
test/test_gl.c              host unit test (freestanding x86-64 Windows, no GL)
test/test_shim.c            drives the real win_opengl32/win_gdi32 stubs through the
                            stdcall contract with a fake cpu_t (esp/pc/arguments)
test/build_test.py          builds/runs the host test, the arm64 compile pass,
                            the inventory check and the real-texture sample
tools/gl_usage.py           call-site census of RndrGL.dll's GL imports
tools/check_stub_frames.py  audits every stub's stdcall stack-slot count
```

## Design notes worth knowing before editing

* **Column-major throughout.** `float m[16]` is `m[col*4+row]`, exactly GL's
  layout, so `glLoadMatrixf` is a copy and `glGetFloatv` is a copy back.  The
  test asserts the frustum and ortho matrices value by value.
* **Batching.** Immediate-mode vertices accumulate in one interleaved
  `glc_vertex` array (15 floats: position, normal, two UV sets, colour, fog)
  split into triangle/line/point segments.  `glEnd` does *not* flush; the flush
  happens on the next rasterisation-relevant state change, on a discrete draw,
  on clear/present or when the buffer is full.  Each state setter calls
  `glc_flush_batch()` *before* mutating the shadow, so a batch is always drawn
  with the state it was built under.
* **Quads and polygons are triangulated at submit time** with winding preserved
  (`QUADS`: `(0,1,2)+(0,2,3)`; `POLYGON`/`FAN`: fan from the first vertex;
  `TRIANGLE_STRIP`: alternating order; `QUAD_STRIP`: `(a,b,d)+(a,d,c)`).
* **`GL_COMPILE` does not execute.** Every recorded entry point returns right
  after appending to the list when `glc_st.list_mode == 1`, and continues when
  it is `2` (`GL_COMPILE_AND_EXECUTE`).
* **Never crash on bad input.** Unknown enums, ids and names are logged once
  (`glc_warn_once`) and ignored; there is no assertion anywhere in the layer.
