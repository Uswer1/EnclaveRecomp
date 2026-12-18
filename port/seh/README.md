# Win32 structured exception handling for the Enclave recompilation port

Status: **implemented, built and tested on this machine** -- 96/96 checks pass,
exit code 0 (`test/build_test.py`), and the three SEH sources also compile for
the APK target (`--android`).  Nothing outside `port/seh/` was modified; the
handful of lines that must change elsewhere are in
[Integration contract](#integration-contract).

The guest is a 2002 MSVC i386 build.  Every module carries its own static CRT,
so all of the C++ exception machinery (`_CxxThrowException`,
`__CxxFrameHandler`, the per-function `__ehhandler$` thunks, `_UnwindNestedFrames`,
`_global_unwind2`, `_except_handler3`) **already exists as recompiled guest
code**.  The port therefore does not re-implement C++ exceptions at all: it
implements the four OS services those routines call into, and walks the guest's
own `fs:[0]` handler chain.

```
 guest throw site
   |  call kernel32!RaiseException(0xE06D7363, 1, 3, {0x19930520, object, ThrowInfo})
   v
 win_kernel32_RaiseException          (src/win_seh_stubs.c)
   |  seh_dispatch(cpu, code, flags, nargs, args_va)
   v
 src/seh.c:  build guest EXCEPTION_RECORD + CONTEXT, then for each registration
   |         from fs:[0] outwards:
   |            handler(record, frame, context, 0)   <-- guest code, run through
   |                                                    the real dispatcher
   |         disposition 1 (ContinueSearch)  -> next frame
   |         disposition 0 (ContinueExecution) -> load the rewritten CONTEXT
   |                                             (Eip/Esp/regs) and resume
   |         nothing handled -> call the guest unhandled filter, halt
   v
 guest handler (e.g. __CxxFrameHandler via an __ehhandler$ thunk)
   |  calls kernel32!RtlUnwind(target_frame, target_ip, record, value)
   v
 win_kernel32_RtlUnwind -> seh_unwind(): calls the passed frames with
   EXCEPTION_UNWINDING (innermost first), unlinks them from fs:[0], then
   transfers to target_ip with EAX=value and ESP = call-site ESP.
```

## Contents

| File | Purpose |
| --- | --- |
| `include/seh.h` | interface + guest structure layouts (`seh_frame`, `seh_exception_record`, `seh_context`, `seh_fpu_save`), dispositions, flags |
| `src/seh.c` | chain walker, record/context construction, handler invocation, disposition handling, `seh_unwind` (RtlUnwind), `seh_throw` (C++ contract), vectored handlers, unhandled filter |
| `src/msvc_cxx.cpp-exceptions.c` | the MSVC C++ throw contract as C; documents exactly which CRT routines must be guest code and which are host-side; optional thunk-ABI `win_msvcrt_CxxThrowException` |
| `src/win_seh_stubs.c` | the imported Win32 SEH entry points: `RaiseException`, `RtlUnwind`, `RtlUnwindEx`, `SetUnhandledExceptionFilter`, `UnhandledExceptionFilter`, `Add/RemoveVectoredExceptionHandler`, `SetErrorMode` |
| `test/test_seh.c` | host unit test: real dispatcher + real walker, handlers are **raw x86 machine code in guest memory** |
| `test/build_test.py` | build + run (and `--android` compile check) |
| `tools/probe_guest_seh.py` | survey of the shipped binaries: imports, IAT/thunk call sites, SEH frame prologues and the handler they install |
| `tools/find_seh_callers.py` | finds the real call sites of the SEH imports and disassembles their callers |
| `tools/dump_crt_seh.py` | disassembles a range of a shipped module (used for the CRT evidence quoted below) |
| `build/` | build output, `probe.txt`, `callers.txt`, `test_run.txt` |

## How handlers are called (and why that is the port's own idiom)

`seh_call_guest()` in `src/seh.c` does exactly what
`runtime/host_main.c:host_guest_call()` already does for window procedures and
thread bodies:

```c
for (i = nargs; i-- > 0;) srec_push32(cpu, args[i]);
srec_push32(cpu, SREC_HOST_SENTINEL);   /* the handler's ret lands here */
cpu->pc = target;
cpu->halt = 0;
srec_dispatch(cpu);                     /* the real dispatcher */
```

The handler's `ret` sets `pc = SREC_HOST_SENTINEL`, the dispatcher's
sentinel check stops the loop and the walker resumes with the disposition in
`cpu->eax`, after restoring `esp`, `pc`, `halt` and `srec_halt_reason`.  The
handler is *not* assumed to pop its arguments: the shipped CRT's handlers end
in plain `ret` (`__CxxFrameHandler` at Enclave.exe `0x0045A80B` ends
`mov esp,ebp / pop ebp / ret`), so the walker restores `esp` from its own saved
copy, exactly like the NT dispatcher does.

`RtlUnwind` is different: it must not return to its caller.  `seh_unwind()`
performs the unwind pass and then sets `cpu->eax = return_value`,
`cpu->esp = resume_esp`, `cpu->pc = target_ip` and returns; the enclosing
dispatch loop continues at `target_ip`.  No fake call frame is involved.

## Guest structure layouts (all offsets asserted by the test)

### SEH registration frame, `fs:[0]` chain node

The MSVC SEH3 prologue that the recompiled CRT executes is

```asm
push -1                    ; 6A FF        frame+8  (CRT try level / scope slot)
push <handler>             ; 68 imm32     frame+4
mov  eax, fs:[0]           ; 64 A1 00 00 00 00
push eax                   ; 50           frame+0  (next)
mov  fs:[0], esp           ; 64 89 25 00 00 00 00
```

so at the frame address `F`:

| off | field | notes |
| --- | --- | --- |
| `+0x00` | `next` | previous registration; `0xFFFFFFFF` terminates the chain |
| `+0x04` | `handler` | guest VA of the handler (`__ehhandler$...` thunk or `_except_handler3`) |
| `+0x08` | `scope` | MSVC CRT try-level / scope-table slot; **not read by the OS** |
| `+0x0C` | saved `ebp` | belongs to the CRT frame, not to the SEH record |
| `+0x10` | return address | ditto |

`tools/probe_guest_seh.py` found 371 / 807 / 394 / 760 / 1129 / 1235 / 233 /
193 such prologues in Enclave.exe / MSystem / MCCDyn / MXR / GameClasses /
GameWorld / RndrGL / RndrD3D8 (0 in binkw32.dll), each installing a distinct
per-function handler address (the `__ehhandler$` thunks: e.g. Enclave.exe
`0x0046FF73` is `mov eax, <FuncInfo>; jmp 0x0045A80B`).

### `EXCEPTION_RECORD` (guest, 0x50 bytes)

| off | field |
| --- | --- |
| `+0x00` | `ExceptionCode` |
| `+0x04` | `ExceptionFlags` |
| `+0x08` | `ExceptionRecord` (nested record pointer) |
| `+0x0C` | `ExceptionAddress` |
| `+0x10` | `NumberParameters` |
| `+0x14` | `ExceptionInformation[15]` (0x3C bytes) |

This is confirmed *by the artifact itself*: `_CxxThrowException` in Enclave.exe
(`0x0045AB6A`) copies a 0x20-byte template from `.rdata` `0x00479118`:

```
0x479118: 63 73 6d e0  01 00 00 00  00 00 00 00  00 00 00 00
          03 00 00 00  20 05 93 19  00 00 00 00  00 00 00 00
          ^code       ^flags=1     ^rec=0       ^addr=0
          ^nparams=3  ^info[0]=0x19930520  ^info[1]=object  ^info[2]=ThrowInfo
```

and then patches `ExceptionInformation[1]`/`[2]` with the object and the
`ThrowInfo*` before calling `kernel32!RaiseException` (see
`tools/dump_crt_seh.py Enclave.exe 0045ab60 120`).

### `CONTEXT` (x86, 0x2CC bytes)

Taken from the Windows SDK `winnt.h` x86 definition
(`C:\Program Files (x86)\Windows Kits\10\Include\10.0.19041.0\um\winnt.h`,
`_CONTEXT` under `#ifdef _X86_`, `SIZE_OF_80387_REGISTERS 80`,
`MAXIMUM_SUPPORTED_EXTENSION 512`, `pshpack4`):

| off | field | off | field |
| --- | --- | --- | --- |
| `0x000` | `ContextFlags` | `0x0B0` | `Eax` |
| `0x004` | `Dr0` | `0x0B4` | `Ebp` |
| `0x008` | `Dr1` | `0x0B8` | **`Eip`** |
| `0x00C` | `Dr2` | `0x0BC` | `SegCs` |
| `0x010` | `Dr3` | `0x0C0` | `EFlags` |
| `0x014` | `Dr6` | `0x0C4` | **`Esp`** |
| `0x018` | `Dr7` | `0x0C8` | `SegSs` |
| `0x01C` | `FLOATING_SAVE_AREA` (0x70) | `0x0CC` | `ExtendedRegisters[512]` |
| `0x08C` | `SegGs` | | |
| `0x090` | `SegFs` | | |
| `0x094` | `SegEs` | | |
| `0x098` | `SegDs` | | |
| `0x09C` | `Edi` .. `0x0AC` `Ecx` | | |

`sizeof(CONTEXT) == 0x2CC`; `CONTEXT_FULL == 0x10007` (`CONTEXT_i386 0x10000 |
CONTROL 1 | INTEGER 2 | SEGMENTS 4`).  `EXCEPTION_POINTERS` is two pointers
(`ExceptionRecord`, `ContextRecord`).

The test asserts every one of these offsets (`test_layout`), so a typo cannot
silently ship.

## What the shipped binaries prove

Collected with the tools in `tools/`; raw output is in `build/probe.txt` and
`build/callers.txt`.

**1. The imports that matter.** Every one of the 8 modules imports
`kernel32!RaiseException`, `kernel32!RtlUnwind`,
`kernel32!SetUnhandledExceptionFilter`, `kernel32!UnhandledExceptionFilter`;
Enclave.exe also imports `SetErrorMode`.  `RtlUnwindEx`,
`AddVectoredExceptionHandler` and `RemoveVectoredExceptionHandler` are **not**
imported.  `GetExceptionCode` / `GetExceptionInformation` are excpt.h *macros*
in the original toolchain, never imports (they are not in `imports.json`).
`IsDebuggerPresent` is not imported either; the existing kernel32.c stub stays
as it is.

**2. `_CxxThrowException` at `0x0045AB6A`** builds exactly the record above and
calls `RaiseException` -- so no interception is needed or wanted; it is
recompiled guest code.  (This is the frame the boot log stops in today.)

**3. `__CxxFrameHandler` at `0x0045A80B`** (reached from the `__ehhandler$`
thunks) is the C++ handler.  Its entry prologue shows the four handler
arguments, and its dispatch core (`0x0045CB03`) shows the two passes the walker
must drive:

```
0045cb19  mov  eax,[ebp+8]          ; ExceptionRecord
0045cb1c  test byte ptr [eax+4],66h ; flags & (UNWINDING|EXIT_UNWIND|...)
0045cb20  je   45cb41               ; 0 -> first pass
   ...    call 45ce58               ; unwinding: run this frame's __finally blocks
0045cb97  push 1 / pop eax          ; return ExceptionContinueSearch
0045cb41  ...
0045cb47  cmp  dword ptr [eax],0e06d7363h   ; C++ exception?
0045cb4f  cmp  dword ptr [eax+14h],0x19930520
0045cb54  mov  ecx,[eax+1Ch]        ; ExceptionInformation[2] == ThrowInfo
0045cb57  mov  ecx,[ecx+8]          ; -> the per-throwsite catch matcher
   ...    call ecx                  ; matching is done by *guest* code
```

**4. `_UnwindNestedFrames` at `0x0045A7BC`** is the CRT helper that runs inner
`__finally` blocks before a catch is entered, and it pins down `RtlUnwind`'s
resumption contract:

```
0045a7bc  push ebp / mov ebp,esp / push ecx,ecx,ebx,esi,edi
0045a7c4  mov  eax,fs:[0] / mov [ebp-8],eax     ; save the chain head
0045a7cd  mov  dword ptr [ebp-4],45a7e4h        ; the local "target ip" variable
0045a7d4  push 0                                 ; ReturnValue
0045a7d6  push [ebp+0ch]                         ; ExceptionRecord
0045a7d9  push [ebp-4]                           ; TargetIp = *(dword*)&[ebp-4] = 0x45A7E4
0045a7dc  push [ebp+8]                           ; TargetFrame
0045a7df  call RtlUnwind
0045a7e4  mov  eax,[ebp+0ch]                     ; execution resumes here,
0045a7e7  mov  eax,[eax+4] / and al,0fdh         ;   clearing EXCEPTION_UNWINDING
0045a7f2  mov  eax,fs:[0] / mov ebx,[ebp-8] / mov [ebx],eax / mov fs:[0],ebx
0045a804  pop edi / pop esi / pop ebx / leave / ret 8
```

The target ip is the instruction *after* the call, and the code immediately
uses `[ebp-8]` and `[ebp+0ch]`: therefore `RtlUnwind` must resume with
`ESP` = the stack pointer the call had (arguments popped), i.e. `entry_esp + 4 +
4*4` for the 4-argument stdcall, and `EBP` intact.  `seh_unwind()` is written
exactly to that rule (`resume_esp` is passed by the shim).

**5. `_global_unwind2(PVOID frame)` at `0x0045AA7C`** independently confirms it:

```
0045aa7c  push ebp / mov ebp,esp / push ebx,esi,edi
0045aa82  push ebp                      ; saved for the resumption path
0045aa83  push 0 / push 0               ; ReturnValue, ExceptionRecord
0045aa87  push 45aa94h                  ; TargetIp
0045aa8c  push [ebp+8]                  ; TargetFrame
0045aa8f  call RtlUnwind
0045aa94  pop ebp                       ; <- resumes exactly at the saved ebp
0045aa95  pop edi / pop esi / pop ebx / mov esp,ebp / pop ebp / ret
```

If `RtlUnwind` resumed with any other `ESP` these pops would read the argument
block and the function would corrupt the stack; with `ESP = entry_esp + 20`
they read the saved registers.  Both shipped call sites agree.

## What is exact vs approximate

| Aspect | Status |
| --- | --- |
| `fs:[0]` chain read/write, frame layout, chain termination, bounds validation | **exact** (guest memory, 32-bit little-endian, `mem_size` checked on every access) |
| `EXCEPTION_RECORD` layout and the `RaiseException` argument mapping | **exact** (template in `.rdata` + SDK layout) |
| `CONTEXT` layout, `ContextFlags`, `Eip`/`Esp`/`Ebp`/GPR/`EFlags` transfer | **exact** for the fields the port models; every offset asserted by the test |
| Dispositions `ContinueSearch` / `ContinueExecution` handling | **exact** for what MSVC emits; `NestedException`/`CollidedUnwind` degrade to continue-search with a log |
| `RtlUnwind` walk order, `EXCEPTION_UNWINDING` flag, chain unlinking, `EAX`/`ESP`/`EIP` on transfer | **exact** (verified against both CRT call sites) |
| Unhandled path: guest filter first, then halt | **approximate**: Windows shows the "send/don't send" dialog and terminates the process; the port logs and halts with reason `unhandled-exception` |
| `CONTEXT.FloatSave` | **partial**: `ControlWord`/`StatusWord` are filled from `cpu->fpu`, the 80-byte register area is zeroed, `TagWord` is `0xFFFF` ("empty").  The CRT never reads the x87 area from a CONTEXT on this path |
| `CONTEXT.Dr*` / `ExtendedRegisters` | **zero** (the port has no debug registers / no SSE state in the CONTEXT) |
| Segment selectors | fixed flat Win32 values (`CS 0x1B`, `SS/DS/ES 0x23`, `FS 0x3B`, `GS 0`); the port has no descriptor table |
| `ExceptionAddress` | the guest return address found at `cpu->esp` when the shim runs (= the address of the `RaiseException` call site), which is what `RtlRaiseException` records |
| Vectored handlers | implemented and called first-chance, but **dead code for this game** (nothing imports `AddVectoredExceptionHandler`) |
| Non-continuable exceptions | see deliberate deviation below |
| `CONTEXT` x87 restore, `NtContinue` semantics, kernel-mode transitions | **not modelled** (not reachable from user-mode SEH on this path) |

### Deliberate deviations (and why)

1. **The NT "noncontinuable exception cannot be continued" rule is relaxed to a
   trace warning.**  `_CxxThrowException` always sets
   `EXCEPTION_NONCONTINUABLE` on `0xE06D7363`, yet MSVC handlers legitimately
   answer with a context rewrite.  In the shipped CRT the C++ catch path even
   transfers into the catch itself: `_CallCatchBlock` (`0x0045CF0C`) calls the
   jump helper at `0x0045A773`, which unlinks the current registration
   (`mov ebx,fs:[0] / mov eax,[ebx] / mov fs:[0],eax`), restores
   `ESP = [ebx-4]` and `EBP` from the catch frame and then `jmp eax` -- it
   never returns to the handler's caller.  Enforcing the rule would break every
   `catch` and every `__except(EXCEPTION_EXECUTE_HANDLER)` around a `throw`.
   The port only raises guest-requested exceptions through this path; hardware
   faults are not modelled, so the rule has no safety value here.
2. **`NestedException` / `CollidedUnwind`** are logged and treated as
   continue-search.  They only appear when a handler raises or unwinds while
   handling, which the shipped CRT reaches through the "collided unwind"
   callback at `0x0045AA9C` (it returns 3 during unwinding).  A faithful
   implementation needs the NT second-pass bookkeeping; the current behaviour
   is safe (the walk continues outward) but not identical.
3. **Unwinding handlers are called with `DispatchContext = NULL`**, which is
   what the second pass passes when no nested unwind is in flight; ntdll uses a
   `DISPATCHER_CONTEXT` for the collided case (see 2).
4. **The nested dispatch is a host C call** (see risk 1).

## Integration contract

### 1. Delete the placeholder SEH stubs from `port/win32/src/kernel32.c`

A symbol may only be defined once, and the current placeholders are wrong (they
`WEND` instead of transferring control).  In `port/win32/src/kernel32.c`
(today: lines 3748-3792 and 3799-3802) delete exactly these five functions;
keep `SetConsoleCtrlHandler` (between them) untouched:

```c
void win_kernel32_RaiseException(struct cpu *cpu) { ... }            /* 3748-3777 */
void win_kernel32_RtlUnwind(struct cpu *cpu) { ... }                 /* 3779-3782 */
void win_kernel32_UnhandledExceptionFilter(struct cpu *cpu) { ... }  /* 3784-3787 */
void win_kernel32_SetUnhandledExceptionFilter(struct cpu *cpu) { ... } /* 3789-3792 */
void win_kernel32_SetErrorMode(struct cpu *cpu) { ... }              /* 3799-3802 */
```

The replacements live in `port/seh/src/win_seh_stubs.c` with the same symbol
names and the same `WIN_BEGIN/WA/WRET/WEND` ABI, so `imports_gen.c`'s
`win_kernel32_*` thunks bind to them unchanged.

`win_kernel32_IsDebuggerPresent` is not part of this work and stays in
`kernel32.c`.

### 2. Add the sources to the builds

`port/srec/build_hostx64.py` (host harness):

```python
srcs += sorted(glob.glob(os.path.join(PORT, "seh", "src", "*.c")))
incs += ["-I", os.path.join(PORT, "seh", "include")]
```

`port/apk/jni/target_extras.cmake` (APK), next to the existing globs:

```cmake
file(GLOB ENCLAVE_SEH_SRC "${ENCLAVE_PORT_ROOT}/seh/src/*.c")
target_sources(enclave_core PRIVATE ${ENCLAVE_SEH_SRC})
target_include_directories(enclave_core PRIVATE "${ENCLAVE_PORT_ROOT}/seh/include")
```

The three sources compile clean for `aarch64-linux-android24` already
(`python port/seh/test/build_test.py --android`).

### 3. Optional: entry points that win32.h does not declare yet

`RtlUnwindEx`, `AddVectoredExceptionHandler`, `RemoveVectoredExceptionHandler`
and the C++ throw thunk are implemented but not imported by the shipped
modules, so `include/win32.h` does not declare them.  If a future build imports
one, add next to the other `WIN32_STUB(...)` lines (and wire the import in
`imports_gen.c` / `imports.json`):

```c
WIN32_STUB(win_kernel32_RtlUnwindEx);
WIN32_STUB(win_kernel32_AddVectoredExceptionHandler);
WIN32_STUB(win_kernel32_RemoveVectoredExceptionHandler);
WIN32_STUB(win_msvcrt_CxxThrowException);
```

### 4. No dispatcher hook is required today

`seh_dispatch`, `seh_unwind` and `seh_throw` are reached only through
`win_kernel32_RaiseException` / `win_kernel32_RtlUnwind` /
`win_msvcrt_CxxThrowException`, and the handler calls use the public
`srec_dispatch`, `srec_is_thunk`, `srec_invoke_thunk` and `srec_push32`
surface -- i.e. `srec_core.c` needs **no modification**.  The hook that would
remove the nesting hazard is described under risk 1 as a follow-up.

## Which MSVC runtime routines must exist as recompiled guest code

These are *not* intercepted.  They are ordinary guest functions and must be in
the recompiled image (`g_funcs`) for `try`/`catch` to work; the walker only
calls the address each frame names.

| Guest routine | Where it was found | Role |
| --- | --- | --- |
| `_CxxThrowException` | Enclave.exe `0x0045AB6A` (in all 8 modules) | builds the `0xE06D7363` record and calls `RaiseException` |
| `__CxxFrameHandler` | Enclave.exe `0x0045A80B` (worker `0x0045CB03`) | reads `ThrowInfo`/`FuncInfo`, matches the catch, runs `__finally`/dtors through `RtlUnwind`, enters the catch |
| `__ehhandler$<function>` x 3000+ | per frame prologue (e.g. `0x0046FF73`) | loads `FuncInfo` and jumps to `__CxxFrameHandler` |
| `_UnwindNestedFrames` | Enclave.exe `0x0045A7BC` | `RtlUnwind(target, &label, record, 0)` before a catch |
| `_global_unwind2` | Enclave.exe `0x0045AA7C` | unwinds the whole chain via `RtlUnwind` |
| `_local_unwind2` | static CRT (present in each module) | walks one function's try-level table; called on normal exit and unwinding |
| `_abnormal_termination` | filter-shaped routine at Enclave.exe `0x0045AA9C` tests `[record+4] & 6` | tells `__finally` whether it was entered abnormally |
| `_except_handler3` | static CRT | `__try`/`__except` handler; in these images every SEH prologue found installs a per-function `__ehhandler$` thunk, so `_except_handler3` frames may be absent.  The walker does not care: it calls whatever address the frame names |

Host-side (this directory): `RaiseException`, `RtlUnwind` (+ `RtlUnwindEx`),
`SetUnhandledExceptionFilter`, `UnhandledExceptionFilter`,
`Add/RemoveVectoredExceptionHandler`, `SetErrorMode`, and the optional
`_CxxThrowException` thunk.

Practical consequence: if a module's recompile coverage has a hole exactly at a
handler address, the walker refuses to jump into unrecompiled bytes, logs
`seh: handler <addr> of frame <frame> is not recompiled code`, and reports the
exception as unhandled instead of executing garbage.  That is deliberate (risk
2): it turns a coverage gap into a clean halt with a precise message.

## Test

```powershell
cd port\seh
python test\build_test.py            # build + run (96 checks)
python test\build_test.py --android  # + compile the three sources for arm64 Android
python tools\probe_guest_seh.py      # re-derive the artifact evidence
```

What the test does (see the header of `test/test_seh.c`): it builds a real
`cpu_t` with 8 MiB of guest memory, a guest TEB at `0x3000`, eleven guest
handler/continuation stubs assembled byte-by-byte into guest memory at fixed
addresses, and registers those addresses in `g_funcs` (the table
`func_table.c` normally supplies) pointing at a small decoder (`exec_stub`) for
the `mov/inc/xor/push/pop/jmp/ret` subset the stubs use.  Everything else --
the chain walk, record/context building, dispositions, `RtlUnwind`, the
`0xE06D7363` record, the unhandled filter -- is the production code, and the
dispatcher is `runtime/srec_core.c` itself.

Covered: layout assertions; `CONTEXT` round trip; ContinueSearch skipping; a
handler rewriting `Eip`/`Esp`/`Eax` and the guest really executing at the
rewritten address; the record contents a handler sees (code, flags, nparams,
three `ExceptionInformation` dwords); `RtlUnwind` order, `EXCEPTION_UNWINDING`,
target frame exclusion, `fs:[0]` relinking, `EAX`/`ESP` on transfer, and the
target stub executing; the unhandled path (filter called, halt, no normal
return); corrupt chains (out-of-range `fs:[0]`, handler outside `g_funcs`, null
handler, wrapped `next`) rejected without a guest fault; the MSVC C++ throw
record; and ABI hygiene of returning shims.

Verbatim output (`build/test_run.txt`, exit code 0):

```
== enclave SEH unit test ==
PASS layout: seh_frame is 12 bytes
PASS layout: frame.next @0
PASS layout: frame.handler @4
PASS layout: frame.scope @8 (MSVC CRT slot)
PASS layout: EXCEPTION_RECORD is 0x50 bytes
PASS layout: record.code @0
PASS layout: record.flags @4
PASS layout: record.record @8
PASS layout: record.address @0C
PASS layout: record.nparams @10
PASS layout: record.params @14
PASS layout: CONTEXT is 0x2CC bytes (x86)
PASS layout: CONTEXT.SegFs @90
PASS layout: CONTEXT.Edi @9C
PASS layout: CONTEXT.Eax @B0
PASS layout: CONTEXT.Ebp @B4
PASS layout: CONTEXT.Eip @B8
PASS layout: CONTEXT.EFlags @C0
PASS layout: CONTEXT.Esp @C4
PASS layout: CONTEXT.SegSs @C8
PASS layout: CONTEXT.ExtendedRegisters @CC
PASS layout: FLOATING_SAVE_AREA is 0x70 bytes
PASS layout: CONTEXT_FULL == 0x10007
PASS layout: EXCEPTION_POINTERS is 8 bytes
PASS context: flags == FULL
PASS context: Eip comes from cpu->pc
PASS context: Esp comes from cpu->esp
PASS context: Ebp is copied
PASS context: SegCs is 0x1b
PASS context: SegSs is 0x23
PASS context: SegFs is 0x3b
PASS context: EFLAGS.CF mirrors cpu->cf
PASS context: EFLAGS.ZF mirrors cpu->zf
PASS context: apply restores EAX
PASS context: apply restores Eip -> pc
PASS context: apply restores Esp
PASS context: apply restores EFLAGS.ZF
PASS exec: no decoder fault so far
PASS exec: seh_call_guest runs a guest stub to its ret
PASS exec: the guest stub's store took effect
PASS exec: the guest stub used only decoded opcodes
PASS search: inner handler ran once
PASS search: outer handler ran once (skip worked)
PASS search: guest resumed at the rewritten EIP
PASS search: guest resumed with the rewritten EAX
PASS search: guest resumed on the rewritten stack
PASS search: the guest stub at the rewritten EIP really executed
PASS search: the rewritten EAX is what the guest code resumes with
PASS search: a first-pass dispatch leaves fs:[0] alone
PASS record: the handler was called
PASS record: ExceptionCode is the RaiseException code
PASS record: ExceptionFlags is the RaiseException flags
PASS record: NumberParameters is the RaiseException nargs
PASS record: ExceptionInformation[0] copied from guest memory
PASS record: ExceptionInformation[1] copied from guest memory
PASS record: ExceptionInformation[2] copied from guest memory
PASS record: resumed at the rewritten EIP
PASS record: the continuation stub executed
PASS unwind: innermost frame handler ran
PASS unwind: second frame handler ran
PASS unwind: target frame handler did NOT run
PASS unwind: frame 0 saw EXCEPTION_UNWINDING in the record
PASS unwind: frame 1 saw EXCEPTION_UNWINDING in the record
PASS unwind: control transferred to target_ip
PASS unwind: EAX = RtlUnwind return_value
PASS unwind: ESP = call-site stack (stdcall arguments popped)
PASS unwind: fs:[0] relinked to the target frame
PASS unwind: the target_ip guest stub executed after the transfer
PASS unhandled: SetUnhandledExceptionFilter returns the old filter
PASS unhandled: the filter VA is remembered
seh: UNHANDLED exception 0xe06d7363 (esp=0xfffec eax=0x1) -- halting
PASS unhandled: the chain was searched
PASS unhandled: the top-level filter was called
PASS unhandled: the filter saw the exception code
PASS unhandled: RaiseException halted the guest
PASS unhandled: the stub kept its return address (no normal return)
PASS unhandled: RaiseException did not return to its caller
PASS unhandled: the halt reason says unhandled-exception
seh: registration 0xfffffff0 outside guest memory (size 0x800000)
seh: UNHANDLED exception 0xc0000005 (esp=0xfffec eax=0x0) -- halting
PASS corrupt: out-of-range fs:[0] is rejected
PASS corrupt: reported as unhandled, not as a guest fault
seh: handler 0xdead00 of frame 0xfd000 is not recompiled code -- cannot dispatch
seh: UNHANDLED exception 0xc0000005 (esp=0xfffec eax=0x0) -- halting
PASS corrupt: handler outside g_funcs is rejected
seh: registration 0xfd000 has a null handler
seh: UNHANDLED exception 0xc0000005 (esp=0xfffec eax=0x0) -- halting
PASS corrupt: null handler is rejected
seh: registration 0x7ffffff0 outside guest memory (size 0x800000)
seh: UNHANDLED exception 0xc0000005 (esp=0xfffec eax=0x1) -- halting
PASS corrupt: the valid frame still ran
PASS corrupt: the wrapped next pointer stopped the walk
PASS corrupt: no stub decoder fault was involved
PASS cxx: a handler saw the throw
PASS cxx: ExceptionCode is 0xE06D7363
PASS cxx: ExceptionFlags is EXCEPTION_NONCONTINUABLE
PASS cxx: NumberParameters is 3
PASS cxx: ExceptionInformation[0] is the 0x19930520 signature
PASS cxx: ExceptionInformation[1] is the thrown object
PASS cxx: ExceptionInformation[2] is the ThrowInfo
PASS cxx: control resumed in the catch block
PASS cxx: the catch continuation executed
PASS abi: returning shims restored esp and pc
PASS exec: the decoder never faulted
PASS asm: every guest stub fit in its code slot
== 96 checks, 0 failures ==
```

The build only warning is pre-existing in the runtime
(`srec_core.c:207: 'SREC_THUNK_STRIDE' macro redefined`, from `imports_gen.h`),
not from these sources.

## Top 3 risks

**1. The handler call is a nested host call, so a guest handler that transfers
into a catch block leaves that nesting in place for the rest of the run.**
This is the important one.  The walker runs each handler with a nested
`srec_dispatch` (the port's own idiom, also used for window procedures).  If a
handler *returns*, the nesting unwinds immediately -- the normal case for
`ContinueSearch` and for the SEH3 `__except` path.  But the shipped MSVC CRT
does not always return: `_CallCatchBlock` (`0x0045CF0C`) transfers into the
catch block with `jmp` (`0x0045A773`), so after a successful C++ `catch` the
guest keeps executing *inside* the nested dispatch and never comes back to
`win_kernel32_RaiseException`.  Consequences:

* the native C stack grows by one dispatch level per throw that is caught this
  way.  `SEH_MAX_NESTING` (8) bounds it: after 8 unreturned transfers the walker
  logs `seh: exception nesting deeper than 8 levels` and the exception is
  reported as unhandled, so the port **halts cleanly instead of overflowing the
  stack** -- but a game that throws in a loop would stop working after 8 throws;
* the port's "constant native stack" invariant is broken for those paths;
* the `__except`-style paths (handler returns a disposition) are *not* affected.

Recommended follow-up (needs a ~6-line dispatcher hook, then the walker becomes
a state machine with zero recursion):

```c
/* runtime/srec_core.c */
uint32_t srec_seh_return_pc;                  /* 0 = disabled */
int (*srec_seh_on_return)(cpu_t *cpu);        /* 1 = keep dispatching */

/* in srec_dispatch(), right after the `cpu->halt` check at the top of the loop: */
    if (srec_seh_return_pc && pc == srec_seh_return_pc && srec_seh_on_return) {
      if (srec_seh_on_return(cpu)) continue;
      return;
    }
```

`seh.c` would then push `srec_seh_return_pc` instead of `SREC_HOST_SENTINEL`,
set `cpu->pc = handler` and *return* to the caller instead of calling
`srec_dispatch`; `srec_seh_on_return` reads the disposition from `cpu->eax` and
advances the walk.  I did not do this now because the brief specifies the
nested-call contract ("push ret-sentinel; pc = handler; srec_dispatch(cpu)"),
and the current form needs no changes outside `port/seh/`.

**2. The walker trusts the guest chain only after validation, but a *valid*
frame can still name a handler the recompiler never translated.**  The chain is
bounds-checked on every read, alignment-checked, null-checked, and the handler
must be an entry in `g_funcs`; a coverage hole therefore turns into
`seh: handler <addr> ... is not recompiled code` + unhandled rather than a jump
into garbage.  The catch: if the game *does* have a `__try`/`catch` in a
function the recompiler skipped, the port now halts with a precise message
instead of silently misbehaving -- correct, but it will look like "SEH is
broken".  Check `srec/coverage.json` / the boot log for that message before
blaming the walker.

**3. `CONTEXT` fidelity is partial: x87 register area, debug registers,
segment-selector semantics and `EFlags` beyond the arithmetic/string flags are
not reproduced.**  MSVC's handlers on this path only touch `Eip`/`Esp`/`Ebp`
(and sometimes `Eax`), so `try`/`catch` and `__except` work, but a filter that
inspects `ContextRecord->FloatSave` or continues an x87 fault, or that relies
on `SegFs` actually addressing the TEB, would see a plausible-looking but not
authentic context.  The same applies to `ExceptionAddress` (the call-site
return address, which is what NT records) and to `EFLAGS` (IF/IOPL are not
modelled by the runtime at all).

Also worth knowing (not in the top 3 but real): the unhandled path halts
instead of terminating the process the way Windows would after the
send/don't-send dialog; `NestedException`/`CollidedUnwind` degrade to
continue-search; and `SetUnhandledExceptionFilter` stores one guest filter
globally (Windows stores one per process too -- but a filter registered from a
guest thread that then dies is not cleared).

## Not done / next steps

* The dispatcher-hook state machine from risk 1 (removes the nesting hazard).
* Faithful `NestedException` / `CollidedUnwind` bookkeeping (needs the
  `DISPATCHER_CONTEXT` the CRT passes at `0x0045AA9C`).
* Running the *real* recompiled image through `seh_dispatch` end to end: that
  needs the kernel32.c deletion above plus a full host build
  (`python port/srec/build_hostx64.py`), which was out of scope for this
  directory-only change.  The unit test covers the same code with a synthetic
  chain plus raw-x86 handlers.
* `__try`-specific coverage: the artifact survey found only `__ehhandler$`
  (C++ EH) prologues in these images; if `_except_handler3` frames turn up at
  runtime (from a module built with `/EHs-` C code), the walker already handles
  them because it simply calls the handler address from the frame, but no such
  frame exists in the survey to test against.
