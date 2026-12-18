/* win_seh_stubs.c -- the Win32 entry points the guest imports that belong to
 * structured exception handling.
 *
 * These are drop-in replacements for the placeholders that currently live in
 * port/win32/src/kernel32.c; see README.md for the exact deletion hunk that
 * has to be applied there (a symbol may only be defined once).  The stdcall
 * argument ABI is the shim's usual WIN_BEGIN/WA/WRET/WEND one, so
 * imports_gen.c's `win_kernel32_<name>` thunks bind to them unchanged.
 *
 * Which of the imported SEH functions exist in the shipped game:
 *   kernel32!RaiseException            imported by all 8 modules
 *   kernel32!RtlUnwind                 imported by all 8 modules
 *   kernel32!SetUnhandledExceptionFilter imported by all 8 modules
 *   kernel32!UnhandledExceptionFilter  imported by all 8 modules
 *   kernel32!SetErrorMode              imported by Enclave.exe
 *   kernel32!RtlUnwindEx               NOT imported (implemented anyway)
 *   kernel32!AddVectoredExceptionHandler / RemoveVectoredExceptionHandler
 *                                      NOT imported (implemented anyway)
 *   GetExceptionCode / GetExceptionInformation are excpt.h *macros* in the
 *   original toolchain (they expand to reads of the EXCEPTION_POINTERS the
 *   filter receives), never imports -- verified against imports.json.
 * (tools/probe_guest_seh.py reproduces the import survey.)
 */
#include "win32_internal.h"
#include "seh.h"

/* --------------------------------------------------------------------------
 * Diagnostics: an MSVC C++ throw carries the reason in the thrown object, so
 * print every printable run in its first kilobyte.  This is what turns "the
 * engine aborted" into "the engine reported X".
 */
/* Is this a plausible printable C string at a guest address? */
static int looks_like_text(cpu_t *cpu, uint32_t a, uint32_t *len_out) {
  uint32_t i;
  if (!a || a >= cpu->mem_size || cpu->mem_size - a < 8u) return 0;
  for (i = 0; i < 96u; i++) {
    unsigned char ch = (unsigned char)cpu->mem[a + i];
    if (ch == 0) {
      if (i >= 6u) { *len_out = i; return 1; }
      return 0;
    }
    if (ch < 32 || ch >= 127) return 0;
  }
  return 0;
}

/* Follow pointer fields: the MRTC error classes keep their text on the heap. */
static void follow_pointer_strings(cpu_t *cpu, uint32_t addr, uint32_t span,
                                   const char *what) {
  uint32_t off;
  if (!addr || addr >= cpu->mem_size) return;
  if (cpu->mem_size - addr < span) span = cpu->mem_size - addr;
  for (off = 0; off + 4u <= span; off += 4u) {
    uint32_t p = (uint32_t)load32(cpu, addr + off);
    uint32_t len = 0;
    if (looks_like_text(cpu, p, &len) && len >= 6u && len < 96u)
      srec_logf("    %s+0x%02x -> \"%s\"\n", what, (unsigned)off,
                (const char *)(cpu->mem + p));
  }
}

static void dump_object_strings(cpu_t *cpu, uint32_t addr, uint32_t span,
                                const char *what) {
  if (!addr || addr >= cpu->mem_size) return;
  if (addr + span > cpu->mem_size) span = cpu->mem_size - addr;
  const char *base = (const char *)(cpu->mem + addr);
  char run[128];
  unsigned n = 0;
  for (uint32_t i = 0; i < span; i++) {
    char ch = base[i];
    if (ch >= 32 && ch < 127) {
      if (n < sizeof run - 1) run[n++] = ch;
      continue;
    }
    if (n >= 8) {
      run[n] = 0;
      srec_logf("    %s+0x%02x: \"%s\"\n", what, (unsigned)(i - n), run);
    }
    n = 0;
  }
  if (n >= 8) {
    run[n] = 0;
    srec_logf("    %s: \"%s\"\n", what, run);
  }
}


/* ====================================================================== */
/* RaiseException                                                         */
/* ====================================================================== */
/* DWORD RaiseException(DWORD code, DWORD flags, DWORD nargs, DWORD *args)
 *
 * Like Windows, this never returns normally: it either transfers control to a
 * guest handler (seh_dispatch has already loaded the rewritten context, so we
 * return with cpu->pc/cpu->esp pointing at the handler's continuation) or the
 * exception is unhandled and the guest is halted after the top-level filter
 * has been offered it. */
void win_kernel32_RaiseException(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  if (*((uint32_t *)(cpu->mem + 0)) == 0) { /* keep the optimizer honest */ }
  /* `throw;` arrives as RaiseException{0xE06D7363, 3, {0x19930520, 0, 0}}: the
   * guest CRT is supposed to substitute the exception currently being handled
   * from its per-thread data.  In this port the handler call is *nested* rather
   * than unwinding the guest stack, so the CRT's internal registration frames
   * are still in fs:[0] when the rethrow is dispatched; the first of them
   * (handler 0x100E7B5A) runs its cleanup and clears _curexception, after which
   * every outer frame sees an empty slot and the exception is lost -- the run
   * then dies in the CRT's "abnormal program termination" path.
   *
   * Windows semantics for `throw;` is "re-raise the exception being handled",
   * so remember the last C++ (object, ThrowInfo) pair per guest thread and put
   * it back into the argument block when the guest passes nulls.  This keeps the
   * record we hand to __CxxFrameHandler a normal (non-rethrow) one, which is
   * exactly what the CRT itself would have produced.
   */
  {
    static uint32_t g_cxx_obj[8];
    static uint32_t g_cxx_ti[8];
    uint32_t th_code0 = WA(cpu, 0);
    uint32_t th_nargs0 = WA(cpu, 2);
    uint32_t th_args0 = WA(cpu, 3);
    if (th_code0 == 0xE06D7363u && th_nargs0 >= 3 && th_args0 &&
        th_args0 + 12 <= cpu->mem_size) {
      unsigned th = cpu->tid & 7u;
      uint32_t obj0 = (uint32_t)load32(cpu, th_args0 + 4);
      uint32_t ti0 = (uint32_t)load32(cpu, th_args0 + 8);
      if (obj0 && ti0) {
        g_cxx_obj[th] = obj0;
        g_cxx_ti[th] = ti0;
      } else if (!obj0 && !ti0 && g_cxx_obj[th]) {
        store32(cpu, th_args0 + 4, g_cxx_obj[th]);
        store32(cpu, th_args0 + 8, g_cxx_ti[th]);
        srec_logf("seh: throw; resolved from thread %u's current exception "
                  "object=%x throwinfo=%x\n", (unsigned)cpu->tid,
                  (unsigned)g_cxx_obj[th], (unsigned)g_cxx_ti[th]);
      }
    }
  }
  {
    uint32_t th_code = WA(cpu, 0);
    uint32_t th_nargs = WA(cpu, 2);
    uint32_t th_args = WA(cpu, 3);
    if (th_code == 0xE06D7363u && th_nargs >= 3 && th_args &&
        th_args + 12 <= cpu->mem_size) {
      uint32_t object = load32(cpu, th_args + 4);
      uint32_t throw_info = load32(cpu, th_args + 8);
      srec_logf("    class tree at throw: head=%x tree_obj=%x (MCCDyn)\n",
                (unsigned)(cpu->mem_size > 0x1026EDE8u + 4
                               ? load32(cpu, 0x1026EDE8u) : 0),
                (unsigned)(cpu->mem_size > 0x1026EDF8u + 4
                               ? load32(cpu, 0x1026EDF8u) : 0));
      srec_logf("seh: C++ throw object=%x throwinfo=%x\n",
                (unsigned)object, (unsigned)throw_info);
      dump_object_strings(cpu, object, 1024, "object");
      follow_pointer_strings(cpu, object, 256, "object");
      dump_object_strings(cpu, throw_info, 256, "throwinfo");
      /* Some exception objects carry the *text being parsed*: the CParser::Err
       * object showed fragments like "@_expr>== " at +0x259.  Dump the raw bytes
       * as ASCII so a script fragment can be reconstructed even when it has no
       * NUL terminator (six throws per run, 12 lines each, bounded). */
      {
        unsigned off;
        for (off = 0; off < 0x300u; off += 64u) {
          char row[65];
          unsigned i;
          for (i = 0; i < 64u; i++) {
            uint32_t a = object + off + i;
            unsigned char c = (a < cpu->mem_size) ? cpu->mem[a] : 0;
            row[i] = (c >= 32 && c < 127) ? (char)c : '.';
          }
          row[64] = 0;
          srec_logf("objdump %03x: %s\n", off, row);
        }
      }
      /* The shadow call stack gives the full guest call chain at the throw,
       * which the raw stack window mostly misses (its slots are locals). Map it
       * with port/work/script_trace.py (entries of `shadow: #N ret=...`). */
      { extern void srec_shadow_dump(const char *why);
        srec_shadow_dump("c++throw"); }
      srec_logf("    guest stack at throw (esp=%x):\n", (unsigned)cpu->esp);
      for (unsigned i = 0; i < 96; i += 4) {
        uint32_t sp = cpu->esp + i;
        if (sp + 4 > cpu->mem_size) break;
        uint32_t v = load32(cpu, sp);
        if (v > 0x400000u && v < 0x20000000u)
          srec_logf("      [esp+%u] = %x\n", i, (unsigned)v);
      }
      { /* The CRT keeps the exception a `throw;` re-raises in its per-thread
         * data block, reached through TlsGetValue(module TLS index).  A rethrow
         * arrives with {object, throwinfo} = {0,0}; log the state it depends
         * on so a failed rethrow can be explained instead of guessed at. */
        extern os_thread_data *os_tlsdata(void);
        uint32_t idx = (uint32_t)load32(cpu, 0x1026AA70u); /* MSystem _getptd */
        uint32_t ptd = 0, curexc = 0, curti = 0;
        if (idx < 64u) {
          os_thread_data *td = os_tlsdata();
          if (td && td->tls[idx]) ptd = (uint32_t)(uintptr_t)td->tls[idx];
        }
        if (ptd && ptd + 0x74u < cpu->mem_size) {
          curexc = (uint32_t)load32(cpu, ptd + 0x6cu);
          curti = (uint32_t)load32(cpu, ptd + 0x70u);
        }
        srec_logf("seh: ptd tls_idx=%x ptd=%x curexc=%x curti=%x tid=%u\n",
                  (unsigned)idx, (unsigned)ptd, (unsigned)curexc,
                  (unsigned)curti, (unsigned)cpu->tid);
      }
    }
  }
  uint32_t code = WA(cpu, 0);
  uint32_t flags = WA(cpu, 1);
  uint32_t nargs = WA(cpu, 2);
  uint32_t args = WA(cpu, 3);

  if (seh_trace)
    srec_logf("seh: RaiseException(code=%x flags=%x nargs=%u args=%x) "
              "ret=%x\n", (unsigned)code, (unsigned)flags, (unsigned)nargs,
              (unsigned)args, (unsigned)g_ld32(cpu, win_sp_));

  {
    int rc = seh_dispatch(cpu, code, flags, nargs, args);
    if (seh_trace || code == 0xE06D7363u)
      srec_logf("seh: dispatch -> %d (halt=%d pc=%x esp=%x)\n", rc,
                (int)cpu->halt, (unsigned)cpu->pc, (unsigned)cpu->esp);
    if (rc) {
      /* A guest handler continued: cpu->pc/cpu->esp/cpu registers already
       * describe its continuation, so hand control back to the dispatcher. */
      return;
    }
  }
  if (cpu->halt) return;               /* the guest stopped inside a handler */

  /* Unhandled.  Windows terminates the process here; the shim records it and
   * stops the machine without ever resuming the throw site. */
  srec_logf("seh: UNHANDLED exception %x (esp=%x eax=%x) -- halting\n",
            (unsigned)code, (unsigned)cpu->esp, (unsigned)cpu->eax);
  srec_set_halt(cpu, "unhandled-exception");
}

/* ====================================================================== */
/* RtlUnwind / RtlUnwindEx                                                */
/* ====================================================================== */
/* VOID RtlUnwind(PVOID target_frame, PVOID target_ip,
 *                PEXCEPTION_RECORD record, PVOID return_value)
 *
 * Called by the guest CRT itself (`_UnwindNestedFrames` and `_global_unwind2`
 * in the shipped binaries), always with the target_ip pointing at the
 * instruction after the call.  Windows resumes there with ESP exactly as if
 * the stdcall had returned -- 4 arguments popped -- and EAX = return_value;
 * the shipped CRT depends on both (README.md quotes the disassembly). */
void win_kernel32_RtlUnwind(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t target_frame = WA(cpu, 0);
  uint32_t target_ip = WA(cpu, 1);
  uint32_t record = WA(cpu, 2);
  uint32_t value = WA(cpu, 3);
  uint32_t resume_esp = win_sp_ + 4u + 4u * 4u;

  if (seh_trace)
    srec_logf("seh: RtlUnwind(frame=%x ip=%x rec=%x value=%x)\n",
              (unsigned)target_frame, (unsigned)target_ip, (unsigned)record,
              (unsigned)value);

  if (!seh_unwind(cpu, target_frame, target_ip, record, value, resume_esp)) {
    /* RtlUnwind is noreturn on Windows, so a failed (or partially aborted)
     * unwind must not kill the guest.  The engine nests C++ throws: a subsystem
     * throws while an earlier exception is still unwinding, which used to hit
     * the nesting cap and halt the machine with "rtlunwind-failed".  Transfer
     * to the caller's continuation at target_ip with the stdcall resumption
     * stack and EAX = ReturnValue; whatever frames were not unwound simply stay
     * linked.  Only a missing continuation address is fatal. */
    if (!target_ip) {
      srec_logf("seh: RtlUnwind(%x, 0) failed; no continuation address\n",
                (unsigned)target_frame);
      srec_set_halt(cpu, "rtlunwind-failed");
      return;
    }
    srec_logf("seh: RtlUnwind(%x, %x) incomplete; best-effort transfer\n",
              (unsigned)target_frame, (unsigned)target_ip);
    cpu->eax = value;
    cpu->esp = resume_esp;
    cpu->pc = target_ip;
    return;
  }
  /* seh_unwind installed pc/esp/eax for target_ip; never return to the call
   * site (RtlUnwind is noreturn on Windows too). */
}

/* VOID RtlUnwindEx(PVOID target_frame, PVOID target_ip, PEXCEPTION_RECORD rec,
 *                  PVOID return_value, PCONTEXT context, PVOID history)
 *
 * Not imported by the shipped binaries; provided for a future build that uses
 * it.  When a context is supplied its Esp/Eip win, otherwise the stdcall
 * resumption rule above is used (6 arguments). */
void win_kernel32_RtlUnwindEx(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t target_frame = WA(cpu, 0);
  uint32_t target_ip = WA(cpu, 1);
  uint32_t record = WA(cpu, 2);
  uint32_t value = WA(cpu, 3);
  uint32_t context = WA(cpu, 4);
  uint32_t resume_esp = win_sp_ + 4u + 4u * 6u;

  if (context) {
    seh_context ctx;
    if (g_range(cpu, context, (uint32_t)sizeof ctx)) {
      memcpy(&ctx, cpu->mem + context, sizeof ctx);
      if (ctx.esp) resume_esp = ctx.esp;
      if (ctx.eip) target_ip = ctx.eip;
    } else {
      srec_logf("seh: RtlUnwindEx context %x is outside guest memory\n",
                (unsigned)context);
    }
  }
  if (seh_trace)
    srec_logf("seh: RtlUnwindEx(frame=%x ip=%x value=%x ctx=%x)\n",
              (unsigned)target_frame, (unsigned)target_ip, (unsigned)value,
              (unsigned)context);
  if (!seh_unwind(cpu, target_frame, target_ip, record, value, resume_esp)) {
    if (!target_ip) {
      srec_logf("seh: RtlUnwindEx failed; no continuation address\n");
      srec_set_halt(cpu, "rtlunwindex-failed");
      return;
    }
    srec_logf("seh: RtlUnwindEx incomplete; best-effort transfer\n");
    cpu->eax = value;
    cpu->esp = resume_esp;
    cpu->pc = target_ip;
  }
}

/* ====================================================================== */
/* Unhandled-exception filter                                             */
/* ====================================================================== */
/* LPTOP_LEVEL_EXCEPTION_FILTER
 *   SetUnhandledExceptionFilter(LPTOP_LEVEL_EXCEPTION_FILTER filter)
 * Returns the previously installed filter (a guest VA, 0 for none). */
void win_kernel32_SetUnhandledExceptionFilter(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t previous = seh_get_unhandled_filter();
  uint32_t filter = WA(cpu, 0);
  seh_set_unhandled_filter(filter);
  if (seh_trace)
    srec_logf("seh: SetUnhandledExceptionFilter(%x) previous=%x\n",
              (unsigned)filter, (unsigned)previous);
  WRET(cpu, 1, previous);
}

/* LONG UnhandledExceptionFilter(PEXCEPTION_POINTERS info)
 *
 * The guest calls this itself on its own crash path (Enclave.exe does it from
 * its top-level __try/__except).  It must not raise anything: it simply
 * offers the pointers to the installed top-level filter and reports the
 * verdict, or EXCEPTION_CONTINUE_SEARCH when nothing is installed (our
 * stand-in for "start the debugger / terminate"). */
void win_kernel32_UnhandledExceptionFilter(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t info = WA(cpu, 0);
  uint32_t filter = seh_get_unhandled_filter();
  uint32_t result = 0;                   /* EXCEPTION_CONTINUE_SEARCH */

  if (filter && seh_is_guest_code(cpu, filter)) {
    uint32_t arg = info;
    uint32_t dummy = 0;
    /* seh_dispatch is not involved here: this is a plain guest call. */
    if (seh_call_guest(cpu, filter, 1, &arg, &dummy) == 0) result = dummy;
  } else if (!filter) {
    srec_logf("seh: UnhandledExceptionFilter: no filter installed, "
              "reporting EXCEPTION_CONTINUE_SEARCH\n");
  }
  WRET(cpu, 1, result);
}

/* ====================================================================== */
/* Vectored exception handlers                                            */
/* ====================================================================== */
/* PVOID AddVectoredExceptionHandler(ULONG first, PVOID handler) */
void win_kernel32_AddVectoredExceptionHandler(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t first = WA(cpu, 0);
  uint32_t handler = WA(cpu, 1);
  int token = seh_register_vectored(handler, first != 0);
  if (seh_trace)
    srec_logf("seh: AddVectoredExceptionHandler(first=%u handler=%x) -> %d\n",
              (unsigned)first, (unsigned)handler, token);
  WRET(cpu, 2, token ? (uint32_t)token : 0u);
}

/* ULONG RemoveVectoredExceptionHandler(PVOID handle) */
void win_kernel32_RemoveVectoredExceptionHandler(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t handle = WA(cpu, 0);
  WRET(cpu, 1, (uint32_t)seh_unregister_vectored((int)handle));
}

/* ====================================================================== */
/* Error mode                                                             */
/* ====================================================================== */
/* UINT SetErrorMode(UINT mode) -- returns the previous mode, like Windows.
 * (kernel32.c currently discards the mode and always returns 0; the game only
 * uses it to suppress the hard-error popups.) */
static uint32_t g_error_mode;

void win_kernel32_SetErrorMode(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t previous = g_error_mode;
  g_error_mode = WA(cpu, 0);
  if (seh_trace)
    srec_logf("seh: SetErrorMode(%x) previous=%x\n", (unsigned)g_error_mode,
              (unsigned)previous);
  WRET(cpu, 1, previous);
}
