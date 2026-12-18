/* msvc_cxx.cpp-exceptions.c -- the MSVC C++ throw contract, in C.
 *
 * (The file name keeps the ".cpp-" in the middle on purpose: it documents that
 * this is the C++ exception machinery *of the guest* implemented without any
 * C++ of our own.  The real extension is .c and it compiles as C11.)
 *
 * ===========================================================================
 * What the guest actually does (verified on the shipped Enclave.exe)
 * ===========================================================================
 *
 * `throw` never reaches a Win32 import in this game: every module contains its
 * own statically linked MSVC CRT, so `_CxxThrowException` is *recompiled guest
 * code*.  In Enclave.exe it lives at 0x0045AB6A and does exactly this:
 *
 *     push ebp / mov ebp,esp / sub esp,0x20
 *     rep movsd  (copies a 32-byte EXCEPTION_RECORD template from 0x00479118)
 *     mov [ebp-8], <object>        ; template.ExceptionInformation[1]
 *     mov [ebp-4], <ThrowInfo*>    ; template.ExceptionInformation[2]
 *     push &template.ExceptionInformation[0] ; -> { 0x19930520, object, info }
 *     push 3                       ; NumberParameters
 *     push 1                       ; EXCEPTION_NONCONTINUABLE
 *     push 0xE06D7363              ; ExceptionCode (= "msc" | 'E')
 *     call kernel32!RaiseException
 *
 * so once the port's kernel32!RaiseException walks the frame chain correctly,
 * the C++ side works without the port knowing anything about C++ types: the
 * matching is done by the guest's own `__CxxFrameHandler` (Enclave.exe
 * 0x0045A80B, reached through a per-function `__ehhandler$...` thunk such as
 * 0x0046FF73, which loads that function's FuncInfo and jumps) from the
 * ThrowInfo RTTI it is handed in ExceptionInformation[2].
 *
 * Therefore nothing here intercepts `_CxxThrowException`: it runs as
 * recompiled guest code and calls our RaiseException shim.  The helpers below
 * exist for the two cases the port does have to own:
 *
 *   1. seh_throw()/win_msvcrt_CxxThrowException(): a thunk-ABI implementation
 *      of `_CxxThrowException` for a build whose CRT is *not* recompiled (the
 *      shipped modules do not import msvcrt.dll, so this is currently dead
 *      code kept for completeness and for the host test).
 *   2. A precise list of the guest-side MSVC runtime routines that must exist
 *      as recompiled code for `try`/`catch` to work -- see below.
 *
 * ===========================================================================
 * Guest-side routines that must exist as recompiled code (NOT intercepted)
 * ===========================================================================
 *
 *  _CxxThrowException      builds the 0xE06D7363 record and calls
 *                          RaiseException.  Enclave.exe: 0x0045AB6A.
 *                          Present in every module (each has its own CRT).
 *  __CxxFrameHandler       the C++ handler: reads ThrowInfo/FuncInfo, runs
 *                          destructors and __finally blocks (through
 *                          RtlUnwind), selects a catch block by RTTI and
 *                          rewrites CONTEXT.Eip/Esp so the dispatcher resumes
 *                          in it.  Enclave.exe: 0x0045A80B (worker 0x0045CB03).
 *  __ehhandler$<function>  compiler-generated per-function thunk that loads
 *                          the FuncInfo and jumps to __CxxFrameHandler.
 *                          371 of them in Enclave.exe alone (each SEH-prologue
 *                          handler address in tools/probe_guest_seh.py).
 *  _UnwindNestedFrames     calls RtlUnwind(target_frame, &local_label, record,
 *                          0) to run the inner __finally blocks before a catch
 *                          block is entered.  Enclave.exe: 0x0045A7BC.
 *  _global_unwind2         unwinds the whole chain (Enclave.exe: 0x0045AA7C),
 *                          also via RtlUnwind.
 *  _local_unwind2          walks the CRT's try-level table for a single
 *                          function; must be recompiled like any other guest
 *                          function.
 *  _abnormal_termination   reads EXCEPTION_UNWINDING/EXCEPTION_EXIT_UNWIND out
 *                          of the record the handler was given
 *                          (Enclave.exe: the filter-shaped routine at
 *                          0x0045AA9C tests `[record+4] & 6`).
 *  _except_handler3        the `__try/__except` handler.  It is part of the
 *                          same static CRT; the port must not intercept it
 *                          either.  Note: in these images every SEH prologue
 *                          found installs a per-function `__ehhandler$` thunk
 *                          (C++ EH), so `_except_handler3` frames may be
 *                          absent -- the walker does not care, it calls
 *                          whatever address the frame names.
 *
 * What the port *must* provide, and does (src/win_seh_stubs.c):
 *   RaiseException, RtlUnwind  -- the two imports the CRT needs in order to
 *                                throw and to unwind.
 */
#include "win32_internal.h"
#include "seh.h"

/* ---------------------------------------------------------------------- */
/* _CxxThrowException, thunk ABI                                          */
/* ---------------------------------------------------------------------- */
/* void __stdcall _CxxThrowException(void *object, ThrowInfo *info)
 *
 * Builds the same EXCEPTION_RECORD the recompiled CRT builds and dispatches
 * it.  Never returns normally: either a catch handler continues execution
 * (seh_throw has already loaded the rewritten context into the cpu) or the
 * exception is unhandled and the machine halts.
 *
 * Wiring: imports_gen.c does not currently reference this symbol because no
 * shipped module imports `_CxxThrowException` (the CRT is static).  If a build
 * ever does, add the import pair to port/srec/out_gen/imports_gen.c (or
 * regenerate it) exactly like the kernel32 entries:
 *
 *     { "msvcrt", "CxxThrowException", win_msvcrt_CxxThrowException, ... }
 */
void win_msvcrt_CxxThrowException(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t object = WA(cpu, 0);
  uint32_t throw_info = WA(cpu, 1);

  if (seh_trace)
    srec_logf("seh: _CxxThrowException(object=%x throwinfo=%x) ret=%x\n",
              (unsigned)object, (unsigned)throw_info,
              (unsigned)g_ld32(cpu, win_sp_));

  if (seh_throw(cpu, object, throw_info)) return;   /* a catch block resumed */
  if (cpu->halt) return;                            /* guest stopped inside   */

  srec_logf("seh: C++ exception (object=%x throwinfo=%x) not caught -- "
            "terminating the guest\n",
            (unsigned)object, (unsigned)throw_info);
  srec_set_halt(cpu, "unhandled-cxx-exception");
}

/* ---------------------------------------------------------------------- */
/* Optional: the two CRT helpers as host-side shims                       */
/* ---------------------------------------------------------------------- */
/* These are NOT used by the current integration (the guest's own copies run),
 * but they document the exact call contracts and are handy for a module whose
 * CRT is not recompiled.  Both are "one-way" like their guest counterparts:
 * after seh_unwind the cpu is already aimed at the target ip.
 *
 * void _global_unwind2(PVOID target_frame)
 *   == RtlUnwind(target_frame, target_ip=&label_after_the_call, NULL, NULL)
 *   with the caller's resumption stack (4 arguments popped).
 *
 * void __local_unwind2(PVOID frame, int try_level)
 *   walks frame's scope table from try_level down, calling the __finally
 *   blocks; no RtlUnwind involved for the common case.  A host shim cannot do
 *   this without interpreting the scope table, which is guest data -- so this
 *   stays guest code in every supported build.
 */
int seh_msvc_global_unwind2(cpu_t *cpu, uint32_t target_frame,
                            uint32_t target_ip, uint32_t resume_esp) {
  return seh_unwind(cpu, target_frame, target_ip, 0, 0, resume_esp);
}
