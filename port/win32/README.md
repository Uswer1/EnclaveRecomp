# Enclave Win32 compatibility runtime (`port/win32`)

This directory is the Win32 layer of the Enclave static-recompilation port.  The
recompiler (`port/srec`) turns the game's x86 machine code into C; whenever the
guest code would call an imported Win32 function, the generated code calls a
stub here instead of jumping into the real DLL.

* Portable C99, no C++ and no external libraries.
* Compiles for **aarch64-linux-android** (the APK target) and for
  **x86-64 Windows** (freestanding, no CRT) so the shim can be unit-tested on the
  build machine.
* Everything the shim needs from the host is behind `src/os_port.c` — that is
  the only file to port to a new platform.

```
port/win32/
  inventory.md          import inventory of all nine shipped PE images
  imports.json          the same data, machine readable (generated)
  include/win32.h       public surface: Win32 types, constants, stub declarations
  include/win32_internal.h  internals shared by the translation units
  src/os_port.c         platform layer: files, threads, time, TLS, output
  src/kernel32.c        161 entry points: heap, memory, files, process/thread,
                        sync, strings, registry (11 advapi32), misc
  src/user32.c          77 entry points: window/message/input plumbing plus the
                        display abstraction
  src/test_win32.c      the host unit test
  src/maketest.py       builds and runs the host test, optional Android check
  src/gen_imports.py    regenerates inventory.md / imports.json
  Makefile              convenience wrapper around maketest.py
  build/                build artefacts (host .exe / .obj, aarch64 .o)
```

## The calling convention contract (do not change)

`port/srec/srec.py::_bind_imports` names an import like this:

```c
dll    = "<module>".lower().split(".")[0];       /* kernel32, user32, ... */
name   = imported_name or "ord_<ordinal>";
name   = name.replace("@","_").replace("?","_").replace("$","_");
symbol = "win_" + dll + "_" + name;              /* win_kernel32_CreateFileA */
```

and the generated code calls it with

```c
SREC_CALL_NATIVE(cpu, <guest return address>, win_kernel32_CreateFileA);
```

which pushes the guest return address and then calls the stub with the guest CPU
as its only argument.  On entry to the stub:

```
[cpu->esp + 0]  = guest return address
[cpu->esp + 4]  = argument 0 (the first Win32 argument)
[cpu->esp + 8]  = argument 1
...
```

A stub must:

1. read its arguments from `cpu->esp`,
2. put the 32-bit return value in `cpu->eax`,
3. pop the arguments **and** the return address
   (`cpu->esp = esp_entry + 4 + 4*nargs`) — every imported entry point is a
   stdcall callee that removes its own arguments,
4. set `cpu->pc` to the return address it popped, and
5. return normally.  **A stub never dispatches.** The direct caller continues
   in-line after `SREC_CALL_NATIVE`.

Setting `cpu->pc` is what makes the second invocation style work too: if the
guest reaches the import through `call dword ptr [IAT]`, the port routes that
guest address to a trampoline which calls the stub and then
`srec_dispatch(cpu)`, resuming at the return address the stub installed.

A stub that must stop the guest (ExitProcess, RaiseException, a fatal fault)
sets `cpu->halt = 1` after popping.

## Adding a new stub

1. Find the symbol the translator will call — the formula above — or run
   `python src/gen_imports.py` and look in `inventory.md`.
2. Declare it in `include/win32.h`:

   ```c
   WIN32_STUB(win_kernel32_Foo);
   ```

3. Implement it in `src/kernel32.c` (or `src/user32.c`):

   ```c
   void win_kernel32_Foo(struct cpu *cpu) {
     WIN_BEGIN(cpu);                        /* caches the entry esp           */
     uint32_t a = WA(cpu, 0);               /* argument 0                     */
     uint32_t b = WA(cpu, 1);               /* argument 1                     */
     char name[260];
     g_strcpy_out(cpu, a, name, sizeof name);   /* read a guest string        */
     /* ... do the work; guest pointers -> cpu->mem + addr via g_ld32/g_st32 */
     WRET(cpu, 2, result);                  /* eax = result, pop 2 args + ret */
   }
   ```

   * `WIN_BEGIN(cpu)` / `WA(cpu, n)` / `WRET(cpu, nargs, value)` /
     `WEND(cpu, nargs)` are in `include/win32_internal.h`.  For cdecl entry
     points (only `wsprintfA` today) use `WEND_CDECL(cpu)`, which pops just the
     return address because the caller removes the arguments.
   * Arguments that are pointers are **32-bit guest addresses** into
     `cpu->mem`.  Never pass a host stack address to a stub.
   * Return values that are pointers must be guest addresses as well; allocate
     them from the guest heap (`win32_heap_alloc`) or the shim's string arena.
   * Keep the stack frame below **4096 bytes**: the freestanding Windows test
     build has no CRT stack probe, so a frame that skips the guard page faults.
     Put big scratch buffers in `static` storage (see `reg_save`/`reg_load`).
4. Re-run `python src/maketest.py` and `python src/gen_imports.py`.

## Memory model

`win32_init(cpu, heap_base, heap_size)` must be called once before any stub:

* `cpu->mem` is the flat guest memory (`cpu->mem_size` bytes).
* The Win32 **heap arena** is carved *inside* guest memory, so a `HeapAlloc`
  pointer is directly usable by the guest.  It is a first-fit free list with a
  bump pointer and neighbour coalescing (`hblk` headers, 8-byte aligned).
  `HeapCreate` creates additional arenas out of the same guest address window.
* `VirtualAlloc` grows inside a separate guest window (`win32_va_lo..hi`) with a
  region table; `MEM_RELEASE` returns regions to the free list, `MEM_DECOMMIT`
  keeps them reserved.  Committed memory is zeroed.
* Passing `heap_base = heap_size = 0` derives the windows from `cpu->mem_size`
  (heap at 5/8 of memory, VirtualAlloc above it).  A port whose image layout
  clashes with that must pass explicit values, or call
  `win32_set_memory_window(cpu, lo, hi)`.

Handles handed to the guest are small opaque integers (`(type << 24) | index`),
never `0` and never `INVALID_HANDLE_VALUE`.

## File system: path mapping

The guest sees a normal Windows drive; the host sees the Android app directory:

| guest path | host path |
|---|---|
| `C:\` | `<root>` |
| `Sbz1\GameData\x.dat` | `<root>/<cwd>/Sbz1/GameData/x.dat` |
| `C:\Sbz1\x.dat` | `<root>/Sbz1/x.dat` |
| `..\other.dat` | resolved against the virtual cwd |

`win32_set_root(const char *host_root)` selects `<root>`; pass `""` to use the
process working directory (what the host unit test does).  Android:

```c
win32_set_root("/storage/emulated/0/Android/data/org.enclave.port/files");
```

`SetCurrentDirectoryA` maintains a virtual cwd; `GetCurrentDirectoryA` and
`GetFullPathNameA` report `C:\...` style paths.  `CreateDirectoryA` creates
missing parents (the original game assumes its installer already did), and a
file created in a missing directory gets its parent created too — this is a
deliberate port convenience, noted here because it is more forgiving than
Windows.

The registry hive is persisted to `<root>/win32_registry.ini`, a small text
file (`K <hex key path>` / `V <type> <hex name> <hex data>` lines).  The game
uses `HKEY_CURRENT_USER\Software\Starbreeze\Enclave`; every predefined HKEY is
folded into one hive because there is only one user here.

## Hooks the port installs

Both hooks exist so that this directory never has to include the dispatcher
implementation, keeping `kernel32.c`/`user32.c` free of `srec_core.c`
dependencies (that is what lets the host test link without the recompiler).

### 1. `win32_set_guest_call()` — synchronous call *into* the guest

`DispatchMessageA`, `CreateWindowExA` (WM_CREATE), `ShowWindow`, `MoveWindow`,
`SetFocus` and `SetWindowTextA` must run the guest window procedure with the
message arguments on its stack.  Reference implementation for the srec port:

```c
static uint32_t guest_call(cpu_t *cpu, uint32_t fn, const uint32_t *args,
                           unsigned nargs) {
  uint32_t saved_esp = cpu->esp, saved_halt = cpu->halt, ret;
  for (unsigned i = nargs; i > 0; i--) PUSH32(cpu, args[i - 1]);
  PUSH32(cpu, 0);          /* sentinel return address outside the image   */
  cpu->halt = 0;           /* srec_dispatch halts on a pc outside the image */
  srec_run_module(cpu, fn);
  ret = cpu->eax;
  cpu->halt = saved_halt;
  cpu->esp = saved_esp;
  return ret;
}
win32_set_guest_call(guest_call);
```

The guest's `ret N` unwinds the arguments, then pops the sentinel, which
`srec_dispatch` rejects as "outside image" — that is the return-to-host signal.
Restoring `esp` and `halt` afterwards makes the trick safe to nest.

### 2. `win32_set_thread_body()` — a new Win32 thread runs guest code

`CreateThread` creates a real OS thread (pthread on Android, `CreateThread` on
the host) and calls this hook with the guest start address and parameter:

```c
static void thread_body(cpu_t *cpu, uint32_t start, uint32_t param) {
  cpu_t *t = (cpu_t *)srec_alloc(sizeof(cpu_t));
  *t = *cpu;                       /* share mem/mem_size/image base */
  t->esp = guest_alloc_stack();    /* a fresh guest stack per thread */
  t->eax = t->ebx = t->ecx = t->edx = t->esi = t->edi = t->ebp = 0;
  t->halt = 0;
  PUSH32(t, param);                /* ThreadProc(LPVOID) argument    */
  PUSH32(t, 0);                    /* sentinel return address        */
  srec_run_module(t, start);
  srec_free_stack(t->esp);
}
win32_set_thread_body(thread_body);
```

Without the hook `CreateThread` still creates the OS thread and it exits
immediately, which is what the host test relies on.

### 3. `win32_set_display()` — the window/display abstraction

`src/user32.c` owns a window table, one message queue, timers, focus/capture and
the key-state array; anything that would touch a real screen goes through
`win32_display_ops` (`window_create/show/move/title`, `message_box`, `beep`,
`screen_size`, `pump`, `shutdown`).  The built-in default is headless: it logs,
fakes a 1280x720 screen and returns `IDOK`.  The Android layer installs its own
ops and pushes input with `win32_post_input(hwnd, msg, wparam, lparam)`,
`win32_set_key_state(vk, down)` and `win32_request_quit(code)`.

Painting is a no-op: `GetDC`/`BeginPaint` return a dummy HDC, `EndPaint` does
nothing, `DrawTextA` returns the text length.  The renderer draws straight into
its own surface, so no GDI is involved.

## What is implemented

`inventory.md` is generated from the actual import directories of the nine
shipped PE images and cross-references which symbols this shim provides.
Current state (unique symbols, not raw import entries):

| module | class | unique | implemented | missing |
|---|---|---:|---:|---:|
| `kernel32` | shim | 142 | **142** | 0 |
| `user32` | shim | 50 | **50** | 0 |
| `advapi32` | shim | 6 | **6** | 0 |
| `gdi32` | shim | 29 | 0 | 29 |
| `opengl32` | shim | 84 | 0 | 84 |
| `glu32` | shim | 2 | 0 | 2 |
| `winmm` | shim | 11 | 0 | 11 |
| `avifil32` | shim | 10 | 0 | 10 |
| `binkw32` | shim | 15 | 0 | 15 |
| `comctl32`, `d3d8`, `dinput`, `dsound` | shim | 4 | 0 | 4 |
| `MSystem`, `MCCdyn`, `MXR`, `GameClasses`, `GameWorld`, `RndrGL`, `RndrD3D8` | recompiled | 679 | – | – |

"Recompiled" imports are satisfied by the translated images themselves — they
never need a stub.  The remaining 155 symbols are the graphics/audio/video SDKs
that are separate port tasks (OpenGL ES / GLES-native renderer, D3D8 shim, Bink
and AVI playback, WinMM/MCI music, GDI font blitting).  `src/gen_imports.py`
keeps this table honest: run `python src/gen_imports.py --check` in CI.

## What is intentionally a stub or unsupported

| area | behaviour | why |
|---|---|---|
| `RaiseException`, `RtlUnwind`, `UnhandledExceptionFilter` | log and halt the guest | there is no SEH unwinder in the runtime; C++ exceptions come from MSVC's `__CxxThrowException` which needs a real frame chain |
| `LoadLibraryA`, `GetProcAddress`, `FreeLibrary` | always fail (`ERROR_MOD_NOT_FOUND` / `ERROR_PROC_NOT_FOUND`) | the game's modules are linked into the image at their PE base; the translator resolves those calls statically. Failing lets optional features be skipped instead of calling a NULL pointer |
| `FindResourceA/W`, `SizeofResource`, `LoadResource`, `LockResource` | 0 / NULL | PE resource sections are not mapped; nothing in Enclave's code path needs them (the strings are in .rdata) |
| `SetFileTime` | returns TRUE, does not touch the host timestamps | the game only compares FileTime values it wrote itself |
| `VirtualProtect` | reports success, protections are not enforced | guest memory is a flat always-writable array |
| `SetEnvironmentVariableA` | accepted, not visible to later reads | the environment is a fixed table (`PATH`, `TEMP`, `SystemRoot`, ...) |
| `CreateDialogParamA`, `GetDlgItem`, `EndDialog` | no dialogs (no dialog templates in the resource section) | |
| `TerminateThread` | sets the exit code; the OS thread is not killed | killing a thread that holds the shim's locks would corrupt state |
| `GetThreadTimes`, `GetTimeZoneInformation` | zeroed / `TIME_ZONE_ID_UNKNOWN` | |
| `OutputDebugStringA`, `MessageBoxA`, all stubs when `win32_trace_level >= 1` | go to the log (`stderr` / logcat) | |
| timestamp precision | `GetTickCount` = monotonic ms, `QueryPerformanceFrequency` = 1e9 | |
| window/message model | one message queue, not per-thread; no child-window clipping; `SendMessage` to another thread runs on the caller | the game drives everything from one UI thread |

## Building and testing

```sh
# host unit test (x86-64 Windows, freestanding, kernel32.dll only)
python port/win32/src/maketest.py

# additionally compile every shim source for aarch64-linux-android
python port/win32/src/maketest.py --android

# regenerate the import inventory after adding stubs
python port/win32/src/gen_imports.py
```

The host build mirrors what `port/srec/build_hostx64.py` does: NDK `clang.exe`
with `--target=x86_64-pc-windows-msvc -ffreestanding -fno-stack-protector
-mno-stack-arg-probe`, linked by `ld.lld -m i386pep --subsystem=console
--entry=mainCRTStartup` against `kernel32.Lib`/`user32.Lib`/`advapi32.Lib` from
`C:\Program Files (x86)\Windows Kits\10\Lib\10.0.19041.0\um\x64`.  There is no C
runtime in that binary — which is exactly why the shim cannot use `<string.h>`,
`printf` or `malloc`, and why stack frames must stay below one page.

The test (121 checks) covers the heap allocator (including 400-block churn and a
private heap), VirtualAlloc/Free/Protect/Query, file create/write/read/seek/
truncate/attributes/enumeration/delete, critical sections with four real threads,
events and mutexes, registry round-trip including a flush + reload from disk,
the window/message queue (post/peek/dispatch/WM_QUIT/timers), the string and
code-page conversions, path mapping, and it verifies for *every* stub that the
guest stack pointer is restored and `pc` is set to the return address.

## Known limitations / follow-ups

* `RaiseException` halts the port instead of unwinding — a real SEH emulation
  (or replacing MSVC's throw helper) is needed before engine error paths work.
* `win32_ui_reset()` is called from `win32_init`; calling `win32_init` twice in
  one process restarts the shim but leaks the previous guest heap.
* `os_alloc_native()` is a fixed 256 KiB bump arena that never reuses memory —
  it only backs short-lived directory-iteration state.
* File handles stay valid until `CloseHandle`; there is no CRT-style descriptor
  table, so a guest that leaks handles eventually hits `ERROR_TOO_MANY_OPEN_FILES`.
* The critical-section spin lock sleeps 1 ms under contention.  Fine for the
  game's short critical sections, but not a fair lock.
