/* extthunk.h -- run-time guest thunk allocator for the Enclave static
 * recompilation port.
 *
 * Problem: the recompiled x86 guest reaches every import through a fixed
 * "thunk" guest address (0x00E00000 + index*16).  The dispatcher in
 * srec_core.c recognises such an address with srec_is_thunk() and runs the C
 * shim with srec_invoke_thunk().  A guest that resolves a *native* function
 * pointer at run time -- RndrGL.dll does exactly that for the 20-odd GL
 * extensions it asks wglGetProcAddress() for -- executes `call [eax]` where eax
 * has to be a 32-bit *guest* address with real dispatcher behaviour behind it.
 * A static import table cannot express that: the set is only known once the GL
 * layer has decided which extensions it can honour.
 *
 * Solution: a second, runtime-populated range of guest addresses ("the
 * arena") that the dispatcher routes to a registered C function by index, no
 * generated code involved.  Every thunk is a plain stdcall entry point:
 *
 *     guest:  push arg_n ... push arg_0        ; stdcall, right to left
 *             call [eax]                       ; eax = extthunk address
 *     host:   srec_dispatch -> extthunk_is_thunk(pc)
 *                          -> extthunk_invoke(cpu, pc)
 *                          -> fn(cpu)            ; reads [esp+4+4n], sets
 *                                                ; cpu->pc = [esp], pops args
 *
 * The shim must therefore pop its arguments and the return address and leave
 * cpu->pc at the return address, exactly like the import thunks; use
 * extthunk_arg()/extthunk_stdcall_ret() (or WIN_BEGIN/WA/WEND when the Win32
 * shim's macros are available -- they do the same thing).
 *
 * Wiring (one-time; see README.md for the verbatim patch hunks):
 *   - srec.h gains two function-pointer hooks and #defines SREC_EXT_THUNK_HOOKS;
 *   - srec_core.c defines them and consults them in srec_is_thunk() and
 *     srec_invoke_thunk();
 *   - this file installs the hooks on the first extthunk_*() call, so nothing
 *     has to be initialised in a particular order.
 *
 * No C++, no external libraries, freestanding-friendly: the only libc names
 * used are memcpy/memset, which the port already supplies everywhere it builds
 * the recompiled runtime.
 */
#ifndef EXTTHUNK_H
#define EXTTHUNK_H

#include <stdint.h>
#include "srec.h"        /* cpu_t, fn_t; -I port/srec/runtime */

#ifdef __cplusplus
extern "C" {
#endif

/* ---------------------------------------------------------------------- */
/* Arena layout                                                           */
/* ---------------------------------------------------------------------- */
/* Guest address space used by the port (see port/srec/modules_info.py):
 *   0x00400000  Enclave.exe image (ends ~0x00A50000)
 *   0x00E00000  import thunks, 16-byte stride (338 today, ends 0x00E01510)
 *   0x00F00000  THIS FILE: extthunk trampoline arena, 1 MiB by default
 *   0x01000000  THIS FILE: extthunk data arena (permanent guest strings)
 *   0x40000000  guest heap       0x70000000  guest stack top
 * The arena must not overlap the import thunks; extthunk_arena_overlaps()
 * reports the two ranges it knows about so the port's own test can assert it. */
#define EXTTHUNK_DEFAULT_BASE       0x00F00000u
#define EXTTHUNK_DEFAULT_BYTES      0x00100000u   /* 1 MiB                  */

/* One guest address per thunk.  16 matches the import-thunk stride so that a
 * guest which computes "thunk + n*16" style addresses sees nothing unusual;
 * it is not an alignment requirement of this allocator. */
#define EXTTHUNK_STRIDE             16u

/* Table size (host-resident metadata).  The default 1 MiB arena can address
 * 65536 slots; the metadata is fixed-size (this is a freestanding runtime), so
 * the effective capacity is min(bytes/EXTTHUNK_STRIDE, EXTTHUNK_MAX_SLOTS).
 * 4096 slots = the first 64 KiB of the default arena; raise this if a layer
 * ever needs more (each slot is EXTTHUNK_NAME_MAX+8 bytes of .bss). */
#ifndef EXTTHUNK_MAX_SLOTS
#define EXTTHUNK_MAX_SLOTS          4096
#endif

/* Longest accepted thunk/entry-point name (47 chars + NUL).  Longer names are
 * refused instead of truncated, so two names can never collide. */
#define EXTTHUNK_NAME_MAX           48

/* Permanent guest allocations (extension strings, small tables). */
#define EXTTHUNK_DATA_DEFAULT_BASE  0x01000000u
#define EXTTHUNK_DATA_DEFAULT_BYTES 0x00040000u   /* 256 KiB                */

/* ---------------------------------------------------------------------- */
/* Arena                                                                  */
/* ---------------------------------------------------------------------- */
/* Where the trampoline table lives inside cpu->mem.  Must be called before the
 * guest runs (defaults are used otherwise).  Invalid arguments are ignored;
 * calling it after thunks exist is ignored too, so a stray late call cannot
 * move addresses that are already in the guest's hands. */
void     extthunk_set_arena(uint32_t base, uint32_t bytes);
uint32_t extthunk_base(void);        /* first thunk address (0 if unusable)  */
uint32_t extthunk_end(void);         /* one past the last thunk address      */
uint32_t extthunk_capacity(void);    /* slots the current arena provides     */
uint32_t extthunk_count(void);       /* slots handed out so far              */

/* Same for the permanent-data arena (guest strings). */
void     extthunk_set_data_arena(uint32_t base, uint32_t bytes);

/* ---------------------------------------------------------------------- */
/* Registration / lookup                                                  */
/* ---------------------------------------------------------------------- */
/* Register `fn` under `name` and return its guest address, or 0 when the arena
 * is exhausted, the name is empty/too long, or the srec patch is missing.
 * Registering the same name twice returns the same address (the first function
 * wins).  `name` is copied; the caller may free it.  Safe to call at start-up
 * from one thread; the publish is lock-free (see extthunk.c). */
uint32_t extthunk_register(const char *name, void (*fn)(cpu_t *cpu));

/* Guest address of an already-registered name, else 0. */
uint32_t extthunk_lookup(const char *name);

/* Function behind a guest address, else NULL.  extthunk_name() returns the
 * registered name or NULL.  Both are safe for arbitrary addresses. */
fn_t        extthunk_fn(uint32_t addr);
const char *extthunk_name(uint32_t addr);

/* Drop every registration and reset both bump allocators (tests, or a full
 * guest restart).  The arena addresses are kept. */
void extthunk_reset(void);

/* ---------------------------------------------------------------------- */
/* Dispatcher hooks (srec_core.c)                                         */
/* ---------------------------------------------------------------------- */
/* Install srec_ext_is_thunk / srec_ext_invoke_thunk (the two variables the
 * srec_core.c patch defines).  Called automatically
 * by extthunk_set_arena()/extthunk_register(); safe to call repeatedly.
 * Returns 1 when the hooks are installed, 0 when this build was compiled
 * against an unpatched srec.h (SREC_EXT_THUNK_HOOKS undefined) -- in that case
 * registration fails and the reason is logged once. */
int  extthunk_install_hooks(void);
int  extthunk_hooks_installed(void);

/* 1 when `pc` is a registered runtime thunk.  This is what the patched
 * srec_is_thunk() calls; it is a pure address/range test plus one acquire
 * load, so it is safe on the dispatcher's hot path. */
int  extthunk_is_thunk(uint32_t pc);

/* Run the thunk at `pc`: calls the registered shim, which is responsible for
 * reading its stdcall arguments and setting cpu->pc to the return address. */
void extthunk_invoke(cpu_t *cpu, uint32_t pc);

/* ---------------------------------------------------------------------- */
/* Guest memory helpers (all bounds-checked against cpu->mem_size)        */
/* ---------------------------------------------------------------------- */
int      extthunk_guest_range(cpu_t *cpu, uint32_t addr, uint32_t bytes);
uint32_t extthunk_guest_load32(cpu_t *cpu, uint32_t addr);   /* 0 on fault  */
int32_t  extthunk_guest_load_i32(cpu_t *cpu, uint32_t addr);
void     extthunk_guest_store32(cpu_t *cpu, uint32_t addr, uint32_t v);
uint8_t  extthunk_guest_load8(cpu_t *cpu, uint32_t addr);

/* Copy a NUL-terminated guest string into `dst` (always NUL-terminated).
 * Returns the length, or 0 when the address is not fully readable. */
uint32_t extthunk_guest_string(cpu_t *cpu, uint32_t addr, char *dst,
                               uint32_t cap);

/* Bump-allocate `bytes` (rounded up to `align`, a power of two) in the data
 * arena, zeroed, and return its guest address; 0 when it does not fit or would
 * leave cpu->mem_size.  Permanent: there is no free. */
uint32_t extthunk_guest_alloc(cpu_t *cpu, uint32_t bytes, uint32_t align);

/* Copy `bytes` from host memory into a fresh permanent guest allocation and
 * return the guest address (0 on failure).  Also NUL-terminates when the data
 * is a string and room allows: `bytes` excludes the NUL. */
uint32_t extthunk_guest_put(cpu_t *cpu, const void *src, uint32_t bytes,
                            uint32_t align);

/* ---------------------------------------------------------------------- */
/* stdcall frame helpers                                                  */
/* ---------------------------------------------------------------------- */
/* Argument `index` of the current call ([esp + 4 + 4*index]); 0 when the read
 * would leave guest memory. */
uint32_t extthunk_arg(cpu_t *cpu, unsigned index);

/* Finish a stdcall shim: cpu->pc = [esp], cpu->esp += 4 + 4*nargs.  Reads are
 * bounds-checked; on a bad frame the guest is stopped instead of resuming at a
 * garbage address. */
void extthunk_stdcall_ret(cpu_t *cpu, unsigned nargs);

/* Return a value from a stdcall shim and pop `nargs` arguments. */
void extthunk_stdcall_ret_val(cpu_t *cpu, unsigned nargs, uint32_t value);

/* ---------------------------------------------------------------------- */
/* Diagnostics                                                            */
/* ---------------------------------------------------------------------- */
/* Optional log sink; the default is silent.  Point it at the port's logger
 * (win32_logf / glc_logf) to see arena exhaustion and "patch missing". */
void extthunk_set_log(void (*fn)(const char *msg, void *user), void *user);

/* 1 when the arena (trampolines or data) overlaps [lo, hi) -- used by the
 * port's tests to prove the arena does not collide with the import thunks. */
int  extthunk_arena_overlaps(uint32_t lo, uint32_t hi);

#ifdef __cplusplus
}
#endif

#endif /* EXTTHUNK_H */
