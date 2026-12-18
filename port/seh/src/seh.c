/* seh.c -- the Win32 structured-exception walker for the recompiled guest.
 *
 * See include/seh.h for the contract and README.md for the evidence behind the
 * guest structure offsets and the RtlUnwind resumption rules.
 *
 * Design in one paragraph: the guest owns the handler chain (it is ordinary
 * guest memory rooted at TEB+0), so this file only *drives* it.  A dispatch
 * builds a guest-resident EXCEPTION_RECORD and CONTEXT, then calls each
 * handler through the normal srec dispatch loop -- pushing the guest stdcall
 * frame, aiming cpu->pc at the handler and running srec_dispatch() until the
 * handler's `ret` lands on SREC_HOST_SENTINEL and the loop stops.  Nothing
 * is interpreted here and no guest stack frame is manufactured for the callee
 * beyond the standard argument block, so guest handlers see exactly the state
 * a real Windows dispatcher would hand them.
 */
#include <stddef.h>
#include <stdint.h>

#include "seh.h"
#include "mini.h"        /* srec_logf, memcpy */

/* ---------------------------------------------------------------------- */
/* checked guest memory access                                            */
/* ---------------------------------------------------------------------- */
/* We deliberately do *not* use load32()/store32() for chain walking: those
 * report a guest fault and halt the machine, while a corrupt chain entry must
 * simply be rejected (the exception then goes unhandled instead of taking the
 * emulator down through a bogus handler).  For the handler call itself the
 * srec_push32 helper -- which does use store32 -- is used, as required. */

static int g_ok(const cpu_t *c, uint32_t a, uint32_t n) {
  return c && c->mem && a <= c->mem_size && n <= (uint32_t)(c->mem_size - a);
}

static int g_read32(const cpu_t *c, uint32_t a, uint32_t *out) {
  if (!g_ok(c, a, 4)) return 0;
  memcpy(out, c->mem + a, 4);
  return 1;
}

static int g_write32(cpu_t *c, uint32_t a, uint32_t v) {
  if (!g_ok(c, a, 4)) return 0;
  memcpy(c->mem + a, &v, 4);
  return 1;
}

static int g_write(cpu_t *c, uint32_t a, const void *src, uint32_t n) {
  if (!g_ok(c, a, n)) return 0;
  memcpy(c->mem + a, src, n);
  return 1;
}

static int g_read(cpu_t *c, uint32_t a, void *dst, uint32_t n) {
  if (!g_ok(c, a, n)) return 0;
  memcpy(dst, c->mem + a, n);
  return 1;
}

/* ---------------------------------------------------------------------- */
/* configuration                                                          */
/* ---------------------------------------------------------------------- */
int seh_trace;

static uint32_t g_scratch_va;
static uint32_t g_scratch_size;
static uint32_t g_unhandled_filter;
static unsigned g_depth;              /* nesting level of dispatches           */
static uint32_t g_current_record;     /* innermost record/context (for the     */
static uint32_t g_current_context;    /* GetExceptionInformation equivalent)   */

void seh_set_scratch(uint32_t va, uint32_t size) {
  g_scratch_va = va;
  g_scratch_size = size & ~0xFFu;
}

void seh_set_unhandled_filter(uint32_t filter) { g_unhandled_filter = filter; }
uint32_t seh_get_unhandled_filter(void) { return g_unhandled_filter; }
uint32_t seh_current_record(void) { return g_current_record; }
uint32_t seh_current_context(void) { return g_current_context; }

/* Vectored handlers (AddVectoredExceptionHandler).  The shipped binaries never
 * import it (tools/probe_guest_seh.py), but the entry points exist and a port
 * of a newer build will want them. */
#define SEH_MAX_VECTORED 8
typedef struct seh_vectored {
  int token;
  uint32_t handler;
  int first;
} seh_vectored;
static seh_vectored g_vectored[SEH_MAX_VECTORED];
static int g_vectored_next_token = 1;

int seh_register_vectored(uint32_t guest_handler, int first) {
  for (int i = 0; i < SEH_MAX_VECTORED; i++) {
    if (g_vectored[i].token == 0) {
      if (g_vectored_next_token <= 0) g_vectored_next_token = 1;
      g_vectored[i].token = g_vectored_next_token++;
      g_vectored[i].handler = guest_handler;
      g_vectored[i].first = first ? 1 : 0;
      return g_vectored[i].token;
    }
  }
  return 0;
}

int seh_unregister_vectored(int token) {
  if (token <= 0) return 0;
  for (int i = 0; i < SEH_MAX_VECTORED; i++) {
    if (g_vectored[i].token == token) {
      g_vectored[i].token = 0;
      g_vectored[i].handler = 0;
      return 1;
    }
  }
  return 0;
}

void seh_reset(void) {
  g_depth = 0;
  g_current_record = 0;
  g_current_context = 0;
  g_unhandled_filter = 0;
  for (int i = 0; i < SEH_MAX_VECTORED; i++) {
    g_vectored[i].token = 0;
    g_vectored[i].handler = 0;
    g_vectored[i].first = 0;
  }
  g_vectored_next_token = 1;
}

/* ---------------------------------------------------------------------- */
/* scratch slots                                                          */
/* ---------------------------------------------------------------------- */
/* Each nesting level gets its own 2 KiB slot so a handler that throws (or
 * unwinds) cannot clobber the record its own dispatcher is still pointing
 * at.  Layout inside a slot:                                          */
#define SEH_SLOT_SIZE     0x800u
#define SEH_SLOT_RECORD   0x000u   /* seh_exception_record, 0x50            */
#define SEH_SLOT_CONTEXT  0x060u   /* seh_context, 0x2CC                    */
#define SEH_SLOT_POINTERS 0x330u   /* seh_exception_pointers, 8             */
#define SEH_SLOT_ARGS     0x340u   /* up to 16 argument dwords              */

typedef struct seh_slot {
  uint32_t base;
  uint32_t record;
  uint32_t context;
  uint32_t pointers;
  uint32_t args;
} seh_slot;

static int seh_slot_acquire(cpu_t *cpu, seh_slot *slot) {
  if (!g_scratch_va) {
    /* Default: a scratch block at the top of guest memory, one 2 KiB slot per
     * (thread, nesting level).  The port's layout keeps everything below
     * 0x80000000 image/heap/stack ranges that never reach this high (see
     * include/seh.h). */
    uint32_t need = 8u * SEH_MAX_NESTING * (uint32_t)SEH_SLOT_SIZE;
    uint32_t top = cpu->mem_size & ~0xFFFFu;
    if (top < need) return 0;
    seh_set_scratch(top - need, need);
  }
  if (g_depth >= SEH_MAX_NESTING) {
    srec_logf("seh: exception nesting deeper than %u levels\n",
              (unsigned)SEH_MAX_NESTING);
    return 0;
  }
  /* per-thread slot index: a shared depth counter made two threads at the same
   * nesting level share one record/context in guest memory, so one handler's
   * rewrite could leave the other resuming at Eip = 0 */
  unsigned slot_index = ((cpu->tid & 7u) * SEH_MAX_NESTING) + g_depth;
  if (g_scratch_size && (slot_index + 1u) * SEH_SLOT_SIZE > g_scratch_size) {
    srec_logf("seh: scratch area too small (%u bytes) for thread %u level %u\n",
              (unsigned)g_scratch_size, cpu->tid, g_depth);
    return 0;
  }
  uint32_t base = g_scratch_va + slot_index * SEH_SLOT_SIZE;
  if (!g_ok(cpu, base, SEH_SLOT_SIZE)) {
    srec_logf("seh: scratch slot %x outside guest memory (size %x)\n",
              (unsigned)base, (unsigned)cpu->mem_size);
    return 0;
  }
  slot->base = base;
  slot->record = base + SEH_SLOT_RECORD;
  slot->context = base + SEH_SLOT_CONTEXT;
  slot->pointers = base + SEH_SLOT_POINTERS;
  slot->args = base + SEH_SLOT_ARGS;
  memset(cpu->mem + base, 0, SEH_SLOT_SIZE);
  return 1;
}

/* ---------------------------------------------------------------------- */
/* CONTEXT <-> cpu                                                        */
/* ---------------------------------------------------------------------- */
/* Segment selectors: the flat Win32 user-mode values.  The port has no
 * descriptor table (fs_base/gs_base are plain guest addresses), so the
 * selectors are only ever inspected, never loaded. */
#define SEH_SEL_CODE32 0x001Bu
#define SEH_SEL_DATA32 0x0023u
#define SEH_SEL_FS     0x003Bu

void seh_context_from_cpu(const cpu_t *cpu, seh_context *ctx) {
  memset(ctx, 0, sizeof *ctx);
  ctx->context_flags = SEH_CONTEXT_FULL;
  ctx->dr0 = ctx->dr1 = ctx->dr2 = ctx->dr3 = 0;
  ctx->dr6 = 0;                       /* no hardware breakpoints in the port */
  ctx->dr7 = 0;
  ctx->float_save.control_word = cpu->fpu.fcw;
  ctx->float_save.status_word = cpu->fpu.fstat;
  ctx->float_save.tag_word = 0xFFFFu; /* "all empty" -- register area unused  */
  ctx->seg_gs = 0;
  ctx->seg_fs = SEH_SEL_FS;
  ctx->seg_es = SEH_SEL_DATA32;
  ctx->seg_ds = SEH_SEL_DATA32;
  ctx->edi = cpu->edi;
  ctx->esi = cpu->esi;
  ctx->ebx = cpu->ebx;
  ctx->edx = cpu->edx;
  ctx->ecx = cpu->ecx;
  ctx->eax = cpu->eax;
  ctx->ebp = cpu->ebp;
  ctx->eip = cpu->pc;
  ctx->seg_cs = SEH_SEL_CODE32;
  ctx->eflags = srec_pushf((cpu_t *)cpu);   /* the flags the port models */
  ctx->esp = cpu->esp;
  ctx->seg_ss = SEH_SEL_DATA32;
}

void seh_cpu_from_context(cpu_t *cpu, const seh_context *ctx) {
  cpu->edi = ctx->edi;
  cpu->esi = ctx->esi;
  cpu->ebx = ctx->ebx;
  cpu->edx = ctx->edx;
  cpu->ecx = ctx->ecx;
  cpu->eax = ctx->eax;
  cpu->ebp = ctx->ebp;
  cpu->esp = ctx->esp;
  cpu->pc = ctx->eip;
  /* Only the arithmetic/string flags are modelled by the runtime; IF/IOPL are
   * not (there is no interrupt model). */
  srec_popf(cpu, ctx->eflags);
}

const char *seh_disposition_name(uint32_t d) {
  switch (d) {
    case SEH_CONTINUE_EXECUTION: return "ContinueExecution";
    case SEH_CONTINUE_SEARCH:    return "ContinueSearch";
    case SEH_NESTED_EXCEPTION:   return "NestedException";
    case SEH_COLLIDED_UNWIND:    return "CollidedUnwind";
    default:                     return "?";
  }
}

/* ---------------------------------------------------------------------- */
/* calling one guest function synchronously                                */
/* ---------------------------------------------------------------------- */
/* Same idiom the port already uses for window procedures and thread bodies
 * (runtime/host_main.c: host_guest_call): push the arguments, push
 * SREC_HOST_SENTINEL as the return address, aim cpu->pc at the callee and let
 * the real dispatcher run until the callee's `ret` reaches the sentinel.  The
 * dispatcher signals that by setting cpu->halt, so the halt flag, pc, esp and
 * the halt reason are all saved and restored around the nested run.
 *
 * Returns the callee's EAX, or -1 if the guest died inside the call (a real
 * halt is propagated: cpu->halt stays set and nothing is restored). */

static int seh_is_guest_code_va(uint32_t va);

int seh_call_guest(cpu_t *cpu, uint32_t target, unsigned nargs,
                   const uint32_t *args, uint32_t *out_eax) {
  if (!seh_is_guest_code_va(target)) return SEH_CALL_ABORTED;
  if (cpu->esp < (nargs + 1) * 4u) return SEH_CALL_ABORTED;
  uint32_t saved_esp = cpu->esp;
  uint32_t saved_pc = cpu->pc;
  int saved_halt = cpu->halt;
  const char *saved_reason = srec_halt_reason;

  for (unsigned i = nargs; i-- > 0;) srec_push32(cpu, args[i]);
  srec_push32(cpu, SREC_HOST_SENTINEL);
  cpu->pc = target;
  cpu->halt = 0;

  srec_dispatch(cpu);

  /* The dispatcher stops either because the callee's `ret` reached the
   * sentinel (the normal case: the sentinel check runs before anything else
   * and sets halt) or because the guest really died inside the call. */
  int returned = (cpu->pc == SREC_HOST_SENTINEL);
  uint32_t eax = cpu->eax;
  if (returned) {
    cpu->esp = saved_esp;
    cpu->pc = saved_pc;
    cpu->halt = saved_halt;
    srec_halt_reason = saved_reason;
    if (out_eax) *out_eax = eax;
    return 0;
  }
  /* The guest stopped inside the call (unmapped code, ExitProcess, ...).
   * Keep the halt so the whole emulator unwinds. */
  srec_logf("seh: guest call to %x stopped inside: pc=%x halt=%d reason=%s\n",
            (unsigned)target, (unsigned)cpu->pc, (int)cpu->halt,
            srec_halt_reason ? srec_halt_reason : "?");
  if (out_eax) *out_eax = eax;
  return SEH_CALL_ABORTED;
}

/* Call one exception handler: handler(record, frame, context, dispatch). */
static int seh_call_handler(cpu_t *cpu, uint32_t handler, uint32_t record_va,
                            uint32_t frame_va, uint32_t context_va,
                            uint32_t dispatch_va, uint32_t *disposition) {
  uint32_t args[4];
  args[0] = record_va;
  args[1] = frame_va;
  args[2] = context_va;
  args[3] = dispatch_va;
  return seh_call_guest(cpu, handler, 4, args, disposition);
}

/* ---------------------------------------------------------------------- */
/* handler-chain walking                                                  */
/* ---------------------------------------------------------------------- */
static int seh_is_guest_code_va(uint32_t va) {
  extern const srec_fn_entry g_funcs[];
  extern const unsigned g_func_count;
  unsigned lo = 0, hi = g_func_count;
  if (va < 0x1000u) return 0;
  while (lo < hi) {
    unsigned mid = (lo + hi) / 2;
    if (g_funcs[mid].addr < va) lo = mid + 1; else hi = mid;
  }
  return lo < g_func_count && g_funcs[lo].addr == va;
}

int seh_is_guest_code(cpu_t *cpu, uint32_t va) {
  (void)cpu;
  return seh_is_guest_code_va(va);
}

static uint32_t seh_chain_head(cpu_t *cpu) {
  uint32_t head = SEH_CHAIN_END;
  if (!g_read32(cpu, cpu->fs_base + SEH_TEB_EXCEPTION_LIST, &head)) {
    srec_logf("seh: fs:[0] (TEB %x) is outside guest memory\n",
              (unsigned)cpu->fs_base);
    return SEH_CHAIN_END;
  }
  return head;
}

static int seh_chain_unlink_head(cpu_t *cpu, uint32_t next) {
  return g_write32(cpu, cpu->fs_base + SEH_TEB_EXCEPTION_LIST, next);
}

/* Read and validate one registration frame. */
static int seh_frame_read(cpu_t *cpu, uint32_t node, uint32_t *next,
                          uint32_t *handler) {
  if (node == SEH_CHAIN_END) return 0;
  if (node == 0 || (node & 3u)) {
    srec_logf("seh: corrupt registration pointer %x\n", (unsigned)node);
    return 0;
  }
  if (!g_ok(cpu, node, 8)) {
    srec_logf("seh: registration %x outside guest memory (size %x)\n",
              (unsigned)node, (unsigned)cpu->mem_size);
    return 0;
  }
  if (!g_read32(cpu, node + 0, next) || !g_read32(cpu, node + 4, handler))
    return 0;
  if (*handler == 0) {
    srec_logf("seh: registration %x has a null handler\n", (unsigned)node);
    return 0;
  }
  return 1;
}

/* First-chance vectored handlers.  Returns 1 when one of them resumed the
 * guest (context applied), 0 to continue with the normal chain. */
static int seh_call_vectored(cpu_t *cpu, uint32_t pointers_va,
                             uint32_t context_va) {
  for (int order = 0; order < 2; order++) {
    for (int i = 0; i < SEH_MAX_VECTORED; i++) {
      if (g_vectored[i].token == 0) continue;
      if (g_vectored[i].first != (order == 0)) continue;
      uint32_t result = 0;
      uint32_t arg = pointers_va;
      if (seh_call_guest(cpu, g_vectored[i].handler, 1, &arg, &result) ==
          SEH_CALL_ABORTED)
        return 0;
      if (seh_trace)
        srec_logf("seh: vectored handler %x returned %x\n",
                  (unsigned)g_vectored[i].handler, (unsigned)result);
      if (result == 0xFFFFFFFFu) {  /* EXCEPTION_CONTINUE_EXECUTION */
        seh_context ctx;
        if (g_read(cpu, context_va, &ctx, sizeof ctx)) {
          seh_cpu_from_context(cpu, &ctx);
          return 1;
        }
      }
      if (result == 0xFFFFFFFEu) {  /* EXCEPTION_CONTINUE_SEARCH */
        continue;
      }
    }
  }
  return 0;
}

/* Call the guest's top-level unhandled-exception filter (if any).  Returns 1
 * when the filter asked for EXCEPTION_EXECUTE_HANDLER, i.e. the process is
 * about to die, 0 otherwise. */
static int seh_call_unhandled(cpu_t *cpu, uint32_t pointers_va) {
  uint32_t filter = g_unhandled_filter;
  if (!filter) return 0;
  if (!seh_is_guest_code_va(filter)) {
    srec_logf("seh: unhandled filter %x is not recompiled guest code\n",
              (unsigned)filter);
    return 0;
  }
  uint32_t arg = pointers_va;
  uint32_t result = 0;
  if (seh_call_guest(cpu, filter, 1, &arg, &result) == SEH_CALL_ABORTED)
    return 0;
  if (seh_trace)
    srec_logf("seh: unhandled filter %x returned %x\n", (unsigned)filter,
              (unsigned)result);
  return result == 1u;                 /* EXCEPTION_EXECUTE_HANDLER */
}

/* ---------------------------------------------------------------------- */
/* seh_dispatch                                                           */
/* ---------------------------------------------------------------------- */
int seh_dispatch(cpu_t *cpu, uint32_t code, uint32_t flags, uint32_t nargs,
                 uint32_t args_va) {
  seh_slot slot;
  seh_exception_record rec;
  seh_context ctx;
  uint32_t outer_record, outer_context, address;

  if (!cpu || !cpu->mem) return 0;
  outer_record = g_current_record;
  outer_context = g_current_context;
  address = cpu->pc;
  if (!seh_slot_acquire(cpu, &slot)) return 0;
  g_depth++;

  /* ExceptionAddress: the guest return address at the shim entry is the
   * address of the RaiseException call site (what RtlRaiseException stores). */
  (void)g_read32(cpu, cpu->esp, &address);

  memset(&rec, 0, sizeof rec);
  rec.code = code;
  rec.flags = flags;
  rec.record = 0;
  rec.address = address;
  rec.nparams = (nargs > 15u) ? 15u : nargs;
  if (args_va && rec.nparams) {
    (void)g_read(cpu, args_va, rec.params, rec.nparams * 4u);
  }

  seh_context_from_cpu(cpu, &ctx);

  if (code == 0xE06D7363u) {
    /* what the engine's __CxxFrameHandler will read */
    const uint32_t *inf = rec.params;
    uint32_t ti0 = 0, ti1 = 0, ti2 = 0, ti3 = 0;
    if (rec.nparams >= 2 && inf[1] && inf[1] + 16 < cpu->mem_size) {
      ti0 = (uint32_t)load32(cpu, inf[1] + 0u);
      ti1 = (uint32_t)load32(cpu, inf[1] + 4u);
      ti2 = (uint32_t)load32(cpu, inf[1] + 8u);
      ti3 = (uint32_t)load32(cpu, inf[1] + 12u);
    }
    srec_logf("seh: record addr=%x nparams=%u info=[%x %x %x] ctx eip=%x "
              "esp=%x ebp=%x throwinfo=%x\n",
              (unsigned)rec.address, (unsigned)rec.nparams,
              (unsigned)(rec.nparams > 0 ? inf[0] : 0u),
              (unsigned)(rec.nparams > 1 ? inf[1] : 0u),
              (unsigned)(rec.nparams > 2 ? inf[2] : 0u),
              (unsigned)ctx.eip, (unsigned)ctx.esp, (unsigned)ctx.ebp,
              (unsigned)(rec.nparams > 1 ? inf[1] : 0u));
    srec_logf("seh: throwinfo dwords = %x %x %x %x\n", (unsigned)ti0,
              (unsigned)ti1, (unsigned)ti2, (unsigned)ti3);
  }

  if (!g_write(cpu, slot.record, &rec, sizeof rec) ||
      !g_write(cpu, slot.context, &ctx, sizeof ctx)) {
    g_depth--;
    return 0;
  }
  {
    seh_exception_pointers ep;
    ep.exception_record = slot.record;
    ep.context_record = slot.context;
    (void)g_write(cpu, slot.pointers, &ep, sizeof ep);
  }
  g_current_record = slot.record;
  g_current_context = slot.context;

  if (seh_trace) {
    srec_logf("seh: dispatch code=%x flags=%x nargs=%u at %x (esp=%x)\n",
              (unsigned)code, (unsigned)flags, (unsigned)rec.nparams,
              (unsigned)address, (unsigned)cpu->esp);
  }

  /* First chance: vectored handlers. */
  if (seh_call_vectored(cpu, slot.pointers, slot.context)) {
    if (code == 0xE06D7363u) {
      const seh_context *c2 = (const seh_context *)(cpu->mem + slot.context);
      srec_logf("seh: continuation after vectored: frame=%x handler=vectored "
                "eip=%x esp=%x\n", (unsigned)slot.pointers,
                (unsigned)c2->eip, (unsigned)c2->esp);
    }
    if (seh_trace) srec_logf("seh: resumed by a vectored handler\n");
    g_current_record = outer_record;
    g_current_context = outer_context;
    g_depth--;
    return 1;
  }

  /* Second chance: the fs:[0] chain, innermost first. */
  uint32_t node = seh_chain_head(cpu);
  if (code == 0xE06D7363u)
    srec_logf("seh: C++ walk tid=%u fs=%x head=%x esp=%x frames_max=%u\n",
              (unsigned)cpu->tid, (unsigned)cpu->fs_base, (unsigned)node,
              (unsigned)cpu->esp, (unsigned)SEH_MAX_FRAMES);
  for (unsigned frame_no = 0; frame_no < SEH_MAX_FRAMES; frame_no++) {
    uint32_t next = 0, handler = 0;
    uint32_t disposition = 0;
    if (!seh_frame_read(cpu, node, &next, &handler)) break;

    if (seh_trace || code == 0xE06D7363u) {
      /* pRN->state (+8) is the frame's current MSVC try level -- what
       * __CxxFrameHandler compares against FuncInfo->maxState and against the
       * try-block map, so a "declines everything" walk is explained by it.
       * Every module's __ehhandler$ trampoline is `mov eax, <FuncInfo>; jmp
       * __CxxFrameHandler`, so the FuncInfo the guest will use can be read from
       * the handler's first instruction. */
      uint32_t state = (uint32_t)load32(cpu, node + 8);
      uint32_t funcinfo = 0;
      if ((uint8_t)load8(cpu, handler) == 0xB8u)
        funcinfo = (uint32_t)load32(cpu, handler + 1);
      srec_logf("seh: frame %u at %x handler %x next %x state=%x "
                "funcinfo=%x\n", frame_no, (unsigned)node, (unsigned)handler,
                (unsigned)next, (unsigned)state, (unsigned)funcinfo);
    }

    if (!seh_is_guest_code_va(handler)) {
      /* Recompile coverage has a hole: the walker must not jump into
       * unrecompiled guest bytes. */
      srec_logf("seh: handler %x of frame %x is not recompiled code -- "
                "cannot dispatch\n",
                (unsigned)handler, (unsigned)node);
      break;
    }

    /* CRT-internal registration frames -- the ones __CallSettingFrame
     * (0x100E7B06) and _CallCatchBlock2 (0x100EBB97) install around a handler
     * call -- use a different node layout:
     *     {next, handler, FuncInfo, state, ...}
     * so the word at +8 is a .rdata pointer, not a try level.  In this port a
     * handler that catches is *nested* (we never unwind the guest stack), so
     * those frames are still linked when a catch body executes `throw;`.
     * Windows would have unwound them before the catch body ran; calling them
     * for the rethrow makes the CRT re-enter its own catch machinery and call
     * terminate ("Runtime Error! ... abnormal program termination").  Skip
     * them for C++ exceptions -- a try level is always -1 or a small integer,
     * an image pointer is at least 0x400000. */
    if (code == 0xE06D7363u) {
      uint32_t st = (uint32_t)load32(cpu, node + 8);
      if (st >= 0x100000u) {
        srec_logf("seh: skip CRT-internal frame %x (word at +8 = %x, "
                  "handler %x)\n", (unsigned)node, (unsigned)st,
                  (unsigned)handler);
        node = next;
        continue;
      }
    }

    if (seh_call_handler(cpu, handler, slot.record, node, slot.context, 0,
                         &disposition) == SEH_CALL_ABORTED) {
      /* The guest stopped inside the handler; leave the halt as it is. */
      g_current_record = outer_record;
      g_current_context = outer_context;
      g_depth--;
      return 0;
    }

    if (seh_trace || code == 0xE06D7363u)
      srec_logf("seh: frame %x -> %s (%x) pc=%x esp=%x halt=%d\n",
                (unsigned)node, seh_disposition_name(disposition),
                (unsigned)disposition, (unsigned)cpu->pc, (unsigned)cpu->esp,
                (int)cpu->halt);

    switch (disposition) {
      case SEH_CONTINUE_EXECUTION: {
        /* The handler rewrote the context: that is how an __except body or a
         * C++ catch block is entered.  Re-read it (handlers edit guest
         * memory, not our local copy) and continue there.
         *
         * NT forbids continuing a noncontinuable exception, but MSVC's own
         * handlers do exactly that for 0xE06D7363 (which _CxxThrowException
         * always marks EXCEPTION_NONCONTINUABLE), so the rule is relaxed to a
         * trace warning instead of an error -- see README "deliberate
         * deviations".  Hardware faults, where the NT rule matters, are not
         * raised through this path. */
        if ((flags & SEH_NONCONTINUABLE) && seh_trace)
          srec_logf("seh: handler continued a noncontinuable exception %x "
                    "(permitted: MSVC C++ EH depends on it)\n",
                    (unsigned)code);
        if (!g_read(cpu, slot.context, &ctx, sizeof ctx)) {
          g_depth--;
          return 0;
        }
        if (code == 0xE06D7363u)
          srec_logf("seh: continue frame=%x handler=%x eip=%x esp=%x\n",
                    (unsigned)node, (unsigned)handler, (unsigned)ctx.eip,
                    (unsigned)ctx.esp);
        seh_cpu_from_context(cpu, &ctx);
        if (seh_trace)
          srec_logf("seh: resuming at eip=%x esp=%x eax=%x\n",
                    (unsigned)cpu->pc, (unsigned)cpu->esp,
                    (unsigned)cpu->eax);
        g_current_record = outer_record;
        g_current_context = outer_context;
        g_depth--;
        return 1;
      }
      case SEH_CONTINUE_SEARCH:
        node = next;
        continue;
      case SEH_NESTED_EXCEPTION:
        /* A handler raised while handling.  Windows remembers the frame and
         * keeps searching; the nested exception is dispatched on its own.
         * Approximation: keep searching (documented in README). */
        node = next;
        continue;
      case SEH_COLLIDED_UNWIND:
        srec_logf("seh: collided unwind at frame %x (approximated as "
                  "continue-search)\n", (unsigned)node);
        node = next;
        continue;
      default:
        srec_logf("seh: frame %x returned unknown disposition %x\n",
                  (unsigned)node, (unsigned)disposition);
        node = next;
        continue;
    }
  }

  /* Nobody handled it.  Windows now calls the top-level filter and, if that
   * does not ask to continue, terminates the process; the shim halts. */
  (void)seh_call_unhandled(cpu, slot.pointers);
  if (seh_trace) srec_logf("seh: unhandled exception %x\n", (unsigned)code);
  g_current_record = outer_record;
  g_current_context = outer_context;
  g_depth--;
  return 0;
}

/* ---------------------------------------------------------------------- */
/* seh_unwind (the body of RtlUnwind)                                     */
/* ---------------------------------------------------------------------- */
int seh_unwind(cpu_t *cpu, uint32_t target_frame, uint32_t target_ip,
               uint32_t exception_record_va, uint32_t return_value,
               uint32_t resume_esp) {
  seh_slot slot;
  seh_exception_record rec;
  seh_context ctx;
  uint32_t outer_record, outer_context;
  uint32_t frames = 0;

  if (!cpu || !cpu->mem) return 0;
  outer_record = g_current_record;
  outer_context = g_current_context;
  if (!seh_slot_acquire(cpu, &slot)) return 0;
  g_depth++;

  memset(&rec, 0, sizeof rec);
  if (exception_record_va) {
    if (!g_read(cpu, exception_record_va, &rec, sizeof rec)) {
      g_depth--;
      return 0;
    }
  } else {
    rec.code = SEH_STATUS_UNWIND;
    rec.nparams = 0;
  }
  rec.flags |= SEH_UNWINDING;      /* the flag every __finally/catch checks */
  rec.address = target_ip;

  seh_context_from_cpu(cpu, &ctx);
  if (!g_write(cpu, slot.record, &rec, sizeof rec) ||
      !g_write(cpu, slot.context, &ctx, sizeof ctx)) {
    g_depth--;
    return 0;
  }
  {
    seh_exception_pointers ep;
    ep.exception_record = slot.record;
    ep.context_record = slot.context;
    (void)g_write(cpu, slot.pointers, &ep, sizeof ep);
  }
  g_current_record = slot.record;
  g_current_context = slot.context;

  if (seh_trace)
    srec_logf("seh: RtlUnwind to frame %x ip %x value %x (resume esp=%x)\n",
              (unsigned)target_frame, (unsigned)target_ip,
              (unsigned)return_value, (unsigned)resume_esp);

  uint32_t node = seh_chain_head(cpu);
  while (node != target_frame && node != SEH_CHAIN_END &&
         frames < SEH_MAX_FRAMES) {
    uint32_t next = 0, handler = 0, disposition = 0;
    if (!seh_frame_read(cpu, node, &next, &handler)) break;
    if (!seh_is_guest_code_va(handler)) {
      srec_logf("seh: unwind hit handler %x that is not recompiled code\n",
                (unsigned)handler);
      break;
    }
    if (seh_trace)
      srec_logf("seh: unwind frame %x handler %x (flags %x)\n",
                (unsigned)node, (unsigned)handler, (unsigned)rec.flags);
    /* Windows hands the unwinding record to every frame it passes; the
     * dispatch context of an unwind call is not a frame (NULL is the value
     * ntdll passes for the second pass). */
    if (seh_call_handler(cpu, handler, slot.record, node, slot.context, 0,
                         &disposition) == SEH_CALL_ABORTED) {
      g_current_record = outer_record;
      g_current_context = outer_context;
      g_depth--;
      return 0;
    }
    if (seh_trace)
      srec_logf("seh: unwind frame %x -> %s\n", (unsigned)node,
                seh_disposition_name(disposition));
    /* The frame has been unwound: take it out of the chain so handlers
     * further out (and the resumption code) see the shortened list. */
    (void)seh_chain_unlink_head(cpu, next);
    node = next;
    frames++;
  }

  g_current_record = outer_record;
  g_current_context = outer_context;
  g_depth--;

  if (node != target_frame && target_frame != 0 && node != SEH_CHAIN_END) {
    /* Chain ended before reaching the target: corrupt or already unwound.
     * Still transfer (RtlUnwind never returns to its caller). */
    srec_logf("seh: RtlUnwind did not find target frame %x (reached %x)\n",
              (unsigned)target_frame, (unsigned)node);
  }

  /* Transfer: the target_ip runs with the stack as if the RtlUnwind stdcall
   * had returned normally, and EAX = ReturnValue (both verified against the
   * shipped CRT's call sites).  EBP is preserved. */
  cpu->eax = return_value;
  cpu->esp = resume_esp;
  cpu->pc = target_ip;
  return 1;
}

/* ---------------------------------------------------------------------- */
/* seh_throw -- the MSVC C++ throw contract                                */
/* ---------------------------------------------------------------------- */
int seh_throw(cpu_t *cpu, uint32_t object, uint32_t throw_info) {
  seh_slot slot;
  uint32_t args[3];
  int rc;
  if (!cpu || !cpu->mem) return 0;
  if (!seh_slot_acquire(cpu, &slot)) return 0;
  g_depth++;                     /* reserve this level for the argument block */
  args[0] = SEH_CXX_MAGIC;       /* 0x19930520: the MSVC EH signature */
  args[1] = object;
  args[2] = throw_info;
  if (!g_write(cpu, slot.args, args, sizeof args)) {
    g_depth--;
    return 0;
  }
  if (seh_trace)
    srec_logf("seh: throw object=%x throwinfo=%x\n", (unsigned)object,
              (unsigned)throw_info);
  rc = seh_dispatch(cpu, SEH_CXX_EXCEPTION_CODE,
                    SEH_NONCONTINUABLE, 3, slot.args);
  g_depth--;
  return rc;
}
