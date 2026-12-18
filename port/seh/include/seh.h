/* seh.h -- Win32 structured exception handling for the Enclave static
 * recompilation port.
 *
 * The guest (a 2002 MSVC i386 build) keeps its exception registrations in the
 * TEB at fs:[0]: a singly linked list of {next, handler} pairs living in guest
 * memory.  The guest CRT installs and walks those frames itself; the port only
 * has to (a) hand a guest-visible EXCEPTION_RECORD + CONTEXT to each handler,
 * (b) call the handler through the normal guest dispatch path, (c) act on the
 * disposition it returns, and (d) implement RtlUnwind, which the guest CRT
 * itself calls while it unwinds.
 *
 * Everything here is C11 and freestanding: no C++ exceptions, no CRT, no
 * external libraries.
 *
 * ---------------------------------------------------------------------------
 * Guest structure layouts (all offsets verified -- see README.md)
 * ---------------------------------------------------------------------------
 *
 *   SEH registration frame ("EXCEPTION_REGISTRATION_RECORD"), MSVC SEH3
 *   prologue:  push -1 / push <handler> / mov eax,fs:[0] / push eax /
 *              mov fs:[0],esp        =>  frame F:
 *       +0x00  next     (previous registration, 0xFFFFFFFF ends the chain)
 *       +0x04  handler  (guest VA of the handler; stdcall-ish, see below)
 *       +0x08  scope    (MSVC CRT's try-level / scope-table slot, not read by
 *                        the OS; the next two dwords are the saved ebp/retaddr)
 *
 *   EXCEPTION_RECORD (Guest sizes below are exact SDK winnt.h x86 sizes.)
 *
 *   CONTEXT (x86), sizeof = 0x2CC.
 */
#ifndef SREC_SEH_H
#define SREC_SEH_H

#include <stdint.h>
#include "srec.h"      /* cpu_t, srec_push32/pop32, srec_pushf/popf */

#ifdef __cplusplus
extern "C" {
#endif

/* ======================================================================== */
/* Guest ABI constants                                                      */
/* ======================================================================== */

/* TEB slot holding the head of the registration chain. */
#define SEH_TEB_EXCEPTION_LIST 0x0000u

/* Chain terminator (the value the CRT's __except_handler3 prologue pushes as
 * the very first "next" when no frame is installed yet, exactly like NT). */
#define SEH_CHAIN_END 0xFFFFFFFFu

/* EXCEPTION_DISPOSITION values returned by a guest handler in EAX. */
#define SEH_CONTINUE_EXECUTION 0u   /* use pContext: resume there            */
#define SEH_CONTINUE_SEARCH    1u   /* not mine: try the next frame          */
#define SEH_NESTED_EXCEPTION   2u   /* handler raised while handling         */
#define SEH_COLLIDED_UNWIND    3u   /* handler unwound while handling        */

/* EXCEPTION_RECORD.ExceptionFlags bits. */
#define SEH_NONCONTINUABLE            0x00000001u
#define SEH_UNWINDING                 0x00000002u
#define SEH_EXIT_UNWIND               0x00000004u
#define SEH_STACK_INVALID             0x00000008u

/* NTSTATUS codes used by the i386 SEH machinery. */
#define SEH_STATUS_UNWIND                     0xC0000027u
#define SEH_STATUS_NONCONTINUABLE_EXCEPTION   0x80000026u
#define SEH_STATUS_ACCESS_VIOLATION           0xC0000005u
#define SEH_STATUS_GUARD_PAGE_VIOLATION       0x80000001u

/* The MSVC C++ throw contract: RaiseException(0xE06D7363, 1, 3,
 * { 0x19930520, object, ThrowInfo }). */
#define SEH_CXX_EXCEPTION_CODE 0xE06D7363u
#define SEH_CXX_MAGIC          0x19930520u

/* CONTEXT.ContextFlags (x86). */
#define SEH_CONTEXT_i386     0x00010000u
#define SEH_CONTEXT_CONTROL  (SEH_CONTEXT_i386 | 0x00000001u) /* SS:ESP CS:EIP EFLAGS EBP */
#define SEH_CONTEXT_INTEGER  (SEH_CONTEXT_i386 | 0x00000002u) /* EAX..EDI */
#define SEH_CONTEXT_SEGMENTS (SEH_CONTEXT_i386 | 0x00000004u) /* GS..DS */
#define SEH_CONTEXT_FULL     (SEH_CONTEXT_CONTROL | SEH_CONTEXT_INTEGER | \
                              SEH_CONTEXT_SEGMENTS)       /* 0x00010007 */

/* Restored EAX for RtlUnwind(target, ip, record, value): Windows returns
 * `value` to the target_ip, and the CRT relies on that. */
#define SEH_MAX_FRAMES 512u
/* Nesting depth of guest dispatches.  The engine legitimately nests C++ throws
 * (the sound subsystem throws CWaveContext while an earlier exception is still
 * unwinding), and 8 was reached during the level load.  The scratch area below
 * is sized from this value, so raising it is cheap (8 threads x 2 KiB slots). */
#define SEH_MAX_NESTING 32u

/* ======================================================================== */
/* Guest structures                                                         */
/* ======================================================================== */

/* The two dwords the OS reads; the third belongs to the CRT frame layout. */
typedef struct seh_frame {
  uint32_t next;      /* +0x00  previous registration                     */
  uint32_t handler;   /* +0x04  guest VA of the handler                   */
  uint32_t scope;     /* +0x08  MSVC CRT try-level / scope-table slot     */
} seh_frame;

typedef struct seh_fpu_save {          /* FLOATING_SAVE_AREA, 0x70 bytes */
  uint32_t control_word;               /* +0x00 */
  uint32_t status_word;                /* +0x04 */
  uint32_t tag_word;                   /* +0x08 */
  uint32_t error_offset;               /* +0x0C */
  uint32_t error_selector;             /* +0x10 */
  uint32_t data_offset;                /* +0x14 */
  uint32_t data_selector;              /* +0x18 */
  uint8_t  register_area[80];          /* +0x1C, st0..st7 in 387 layout */
  uint32_t cr0_npx_state;              /* +0x6C */
} seh_fpu_save;                        /* == 0x70 */

typedef struct seh_exception_record {
  uint32_t code;                 /* +0x00 ExceptionCode                   */
  uint32_t flags;                /* +0x04 ExceptionFlags                  */
  uint32_t record;               /* +0x08 nested EXCEPTION_RECORD*        */
  uint32_t address;              /* +0x0C ExceptionAddress                */
  uint32_t nparams;              /* +0x10 NumberParameters                */
  uint32_t params[15];           /* +0x14 ExceptionInformation[15]        */
} seh_exception_record;          /* == 0x50 */

typedef struct seh_context {
  uint32_t context_flags;        /* +0x000  CONTEXT_FULL                  */
  uint32_t dr0, dr1, dr2, dr3;   /* +0x004  debug registers (unmodelled)  */
  uint32_t dr6, dr7;             /* +0x014                                */
  seh_fpu_save float_save;       /* +0x01C  (0x70 bytes)                  */
  uint32_t seg_gs;               /* +0x08C */
  uint32_t seg_fs;               /* +0x090 */
  uint32_t seg_es;               /* +0x094 */
  uint32_t seg_ds;               /* +0x098 */
  uint32_t edi;                  /* +0x09C */
  uint32_t esi;                  /* +0x0A0 */
  uint32_t ebx;                  /* +0x0A4 */
  uint32_t edx;                  /* +0x0A8 */
  uint32_t ecx;                  /* +0x0AC */
  uint32_t eax;                  /* +0x0B0 */
  uint32_t ebp;                  /* +0x0B4 */
  uint32_t eip;                  /* +0x0B8 */
  uint32_t seg_cs;               /* +0x0BC */
  uint32_t eflags;               /* +0x0C0 */
  uint32_t esp;                  /* +0x0C4 */
  uint32_t seg_ss;               /* +0x0C8 */
  uint8_t  extended[512];        /* +0x0CC EXTENDED_REGISTERS             */
} seh_context;                   /* == 0x2CC */

/* Guest-resident EXCEPTION_POINTERS (the argument of an unhandled-exception
 * filter and of a vectored handler). */
typedef struct seh_exception_pointers {
  uint32_t exception_record;     /* +0 */
  uint32_t context_record;       /* +4 */
} seh_exception_pointers;

/* Familiar Windows names for the guest layouts above.  They describe the
 * *32-bit guest* structures, not the host SDK's; the port builds freestanding
 * so no SDK header is ever in scope here. */
typedef seh_frame SEH_RECORD;
typedef seh_exception_record EXCEPTION_RECORD;
typedef seh_context CONTEXT;
typedef seh_exception_pointers EXCEPTION_POINTERS;

/* ======================================================================== */
/* Interface                                                                */
/* ======================================================================== */

/* Raise an exception the way kernel32!RaiseException would.
 *
 * Walks the fs:[0] chain from the innermost frame outwards, calling each
 * guest handler with (record, frame, context, 0).  On SEH_CONTINUE_EXECUTION
 * the handler's rewritten CONTEXT is loaded into *cpu (including pc == Eip and
 * esp == Esp) and 1 is returned.  On SEH_CONTINUE_SEARCH the next frame is
 * tried.  If every frame declines, the guest unhandled-exception filter is
 * invoked (if one is installed with SetUnhandledExceptionFilter) and 0 is
 * returned: the caller must then halt the guest -- RaiseException never
 * returns normally.
 *
 * `code`/`flags`/`nargs`/`args_va` become the EXCEPTION_RECORD fields;
 * args_va is a guest VA of nargs dwords, or 0.  ExceptionAddress is taken from
 * the guest return address at cpu->esp (i.e. the address of the RaiseException
 * call site), which is what RtlRaiseException records.
 */
int seh_dispatch(cpu_t *cpu, uint32_t code, uint32_t flags, uint32_t nargs,
                 uint32_t args_va);

/* The body of kernel32!RtlUnwind.
 *
 * Calls every guest handler between fs:[0] and target_frame with
 * EXCEPTION_UNWINDING (innermost first), unlinking each frame from fs:[0] as
 * it goes, then transfers control to target_ip with
 *     eax = return_value, esp = resume_esp, pc = target_ip
 * and returns 1.  resume_esp must be the stack pointer the target_ip expects
 * (for a stdcall RtlUnwind(a,b,c,d) shim call that is
 * `entry_esp + 4 + 4*4`, i.e. the stack as if the call had returned) -- the
 * shipped MSVC CRT's two call sites both depend on exactly that value.
 * Returns 0 if the chain is corrupt (nothing was transferred).
 */
int seh_unwind(cpu_t *cpu, uint32_t target_frame, uint32_t target_ip,
               uint32_t exception_record_va, uint32_t return_value,
               uint32_t resume_esp);

/* The MSVC C++ `throw` contract: build EXCEPTION_RECORD(0xE06D7363,
 * NONCONTINUABLE, 3, {magic, object, ThrowInfo}) and seh_dispatch it.
 * Returns 1 if the guest continued at a catch handler, 0 if unhandled. */
int seh_throw(cpu_t *cpu, uint32_t object, uint32_t throw_info);

/* True when `va` is the entry of a recompiled guest function (i.e. something
 * srec_dispatch can actually run).  Used to reject corrupt chain entries
 * instead of jumping into unmapped guest memory. */
int seh_is_guest_code(cpu_t *cpu, uint32_t va);

/* Call one guest function synchronously through the real dispatcher (the same
 * mechanism the port uses for window procedures: push args, push
 * SREC_HOST_SENTINEL, run srec_dispatch until the callee's ret reaches it).
 * Returns 0 on a clean return with *out_eax = callee EAX, or
 * SEH_CALL_ABORTED when the guest halted inside the call. */
#define SEH_CALL_ABORTED (-1)
int seh_call_guest(cpu_t *cpu, uint32_t target, unsigned nargs,
                   const uint32_t *args, uint32_t *out_eax);

/* CONTEXT <-> cpu_t conversion (exposed so tests and diagnostics can use it).
 * The conversions only transfer the parts of the i386 context record the port
 * models: GPRs, EIP/ESP/EBP, EFLAGS and the segment selector values.  The x87
 * register area and the debug registers are not reconstructed (documented
 * approximation; see README "what is exact vs approximate"). */
void seh_context_from_cpu(const cpu_t *cpu, seh_context *ctx);
void seh_cpu_from_context(cpu_t *cpu, const seh_context *ctx);

/* Guest scratch arena used for the EXCEPTION_RECORD/CONTEXT the handlers see.
 * Defaults to the top 64 KiB of guest memory (mem_size - 0x10000), which the
 * port's layout leaves unused (images < 0x20000000, heap 0x40000000, stack
 * 0x70000000, mem_size 2 GiB).  Call this before the first exception to place
 * it somewhere else. */
void seh_set_scratch(uint32_t va, uint32_t size);

/* Top-level unhandled-exception filter plumbing (SetUnhandledExceptionFilter).
 * `filter` is a guest VA with the LONG WINAPI (*)(EXCEPTION_POINTERS *)
 * signature, or 0.  seh_dispatch calls it when no frame handles the
 * exception; a filter return of EXCEPTION_EXECUTE_HANDLER is reported to the
 * shim, which then halts the guest (our stand-in for process termination). */
void seh_set_unhandled_filter(uint32_t filter);
uint32_t seh_get_unhandled_filter(void);

/* AddVectoredExceptionHandler/RemoveVectoredExceptionHandler bookkeeping.
 * Registered guest handlers are called before the frame chain (first chance),
 * with a guest EXCEPTION_POINTERS*.  Returns a non-zero token, or 0 on
 * failure; removal takes the token. */
int seh_register_vectored(uint32_t guest_handler, int first);
int seh_unregister_vectored(int token);

/* The record/context guest VAs used by the innermost seh_dispatch: this is
 * what GetExceptionInformation() would return to a guest filter (the guest CRT
 * reads it from the stack in the original code; the port exposes it here for
 * the shim and for diagnostics). */
uint32_t seh_current_record(void);
uint32_t seh_current_context(void);

/* 1 = log every walk step through srec_logf (off by default). */
extern int seh_trace;

/* Forget the nesting bookkeeping (call it when the guest machine is reset or
 * when a new cpu_t takes over; the guest chain itself lives in guest memory
 * and is not touched). */
void seh_reset(void);

const char *seh_disposition_name(uint32_t disposition);

/* Optional host-side stand-in for the CRT's `_global_unwind2(frame)`:
 * RtlUnwind(frame, &local_label, NULL, NULL) with the caller's resumption
 * stack.  Not used by the current integration (the guest's own CRT runs). */
int seh_msvc_global_unwind2(cpu_t *cpu, uint32_t target_frame,
                            uint32_t target_ip, uint32_t resume_esp);

#ifdef __cplusplus
}
#endif
#endif /* SREC_SEH_H */
