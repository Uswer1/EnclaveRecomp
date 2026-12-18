/* Recompilation runtime core: CPU state, guest memory, flags, dispatcher.
 *
 * Guest memory is a flat image addressed by 32-bit guest addresses; images are
 * mapped at their preferred base and the mapped ranges are copied from the PE
 * files by the platform layer.  No interpreting happens here: generated native
 * code calls these primitives and the dispatcher only jumps between generated
 * functions.
 */
#include "srec.h"
#include "mini.h"
#include "imports_gen.h"
#include "surface_gate.h"   /* plausibility gate for guest surface descriptors */
#include "../perf.h"        /* host-only profiler (no-ops without SREC_PERF_BUILD) */

/* provided by port/audio when present, weak otherwise */
extern int win_audio_com_dispatch_probe(uint32_t pc);
extern int win_audio_com_dispatch(cpu_t *cpu, uint32_t pc);

unsigned char *srec_guest_mem;
uint32_t srec_guest_mem_size;

/* Heavy diagnostics (block traces, rate counters) are for the host harness only: on a
 * device they flood logcat and slow the engine.  Enable with -DSREC_HEAVY_DIAG=1. */
#ifndef SREC_HEAVY_DIAG
#define SREC_HEAVY_DIAG 0
#endif

unsigned srec_frame_count;
volatile unsigned long long g_path_count;   /* path-parse blocks (loading progress) */
SREC_THREAD_LOCAL unsigned srec_current_thread;
int srec_trace;
const char *srec_halt_reason = "";

/* forward declarations for the diagnostics used by srec_set_halt */
static void srec_call_ring_dump(void);
static void srec_hist_dump(void);
static int cpu_trace_wanted(void);

/* Bounds-checked guest read for *diagnostics*: unlike load32() it never reports a
 * fault and never halts the machine, so a probe can look at a pointer the guest is
 * about to validate without changing the program's behaviour. */
uint32_t srec_dbg_rd(cpu_t *c, uint32_t a) {
  uint32_t v = 0;
  if (c && c->mem && c->mem_size >= 4u && a <= c->mem_size - 4u)
    memcpy(&v, c->mem + a, 4);
  return v;
}

void srec_dbg_wr(cpu_t *c, uint32_t a, uint32_t v) {
  if (c && c->mem && c->mem_size >= 4u && a <= c->mem_size - 4u)
    memcpy(c->mem + a, &v, 4);
}

/* timing-agent (task-7) diagnostics: the engine's wall clock.
 * GameWorld f_gameworld_f776a (guest 0x100F776A) returns
 * `rdtsc() * *(double*)(env+0x460)` where env = [0x101B0330] (0x508-byte
 * object built lazily by f_gameworld_f6eba, ctor 0x100F6CDA; env+0x450 is a
 * timer subobject initialised by f_gameworld_f536a).  f_gameworld_f32fa
 * (guest 0x100F32FA) calibrates it: 11 samples of f_gameworld_f320a (RDTSC
 * delta over QPC/100 = 10 ms), median -> (int) Hz into `[env+0x458]` and
 * 1.0/Hz into `[env+0x460]`.  Fades (0x10025A10 start / 0x10026260 update)
 * and the P3NewGame tick (0x1003D09A) use f776a, so a wrong factor makes
 * game time run fast/slow relative to wall time.  The probes below log the
 * calibration and the fade start/elapsed values (seconds scaled to ms as
 * integers: the freestanding formatter has no %f). */
static double timing_rd_f64(cpu_t *c, uint32_t a) {
  uint64_t bits = (uint64_t)srec_dbg_rd(c, a) |
                  ((uint64_t)srec_dbg_rd(c, a + 4u) << 32);
  return (double)x87_ld_f64(bits);
}

static uint32_t timing_sec_ms(double sec) {
  if (!(sec > 0.0) || sec > 4000000.0) return 0xffffffffu;
  return (uint32_t)(sec * 1000.0);
}

/* -------- WORKAROUND: force CWFrontEnd_P3::Create -------------------------
 * The engine creates the client game (`CWFrontEnd_P3`, GameWorld 0x18028B50 is
 * vtable slot +0x30) and calls only its `Init` (slot +0x24) - see
 * docs/evidence/round_frontend_gui.md.  `Create` is the function that loads the
 * `GUI\P3Wnd` window set and fills [frontEnd+8]/[frontEnd+0x18]; nothing calls it
 * in this run, so the campaign GUI is never built (black screen on the phone).
 * As a *port-side workaround* we invoke slot +0x30 exactly once, right after
 * `Init` returns (block 0x435BD0 in CGameContext::CreateClientGame), with the
 * CGameContext-captured front-end object as `ecx` (thiscall).
 *
 * Disable with -DSREC_FORCE_FRONTEND_CREATE=0 (or set the global
 * srec_force_frontend_create = 0) once the engine's natural activator is found.
 * Risky by construction: it runs Create outside the engine's state machine, so it
 * is skipped when the GUI manager ([frontEnd+0x18]) is still NULL. */
#ifndef SREC_FORCE_FRONTEND_CREATE
/* OFF by default: forcing `Create` was tried and is NOT safe yet - the method
 * takes two stack dwords (`ret 8`) whose contract is unknown, and every guessed
 * argument pair either crashed (unmapped pc) or left the window set empty.
 * See docs/evidence/round_frontend_forced.md.  Set to 1 to re-run the
 * experiment (host only). */
#define SREC_FORCE_FRONTEND_CREATE 0
#endif
int srec_force_frontend_create = SREC_FORCE_FRONTEND_CREATE;
/* Server-slot force-call experiment (Track B, see round_frontend_gui.md Р’В§7.9):
 * 0x18 = slot offset in the CWorld_Server vtable (ctx+0x34) to call once, or -1
 * for off.  Set by the host harness from the SREC_SRV_SLOT environment variable;
 * the argument count comes from a static table built from each target's `ret N`. */
int srec_force_srv_slot = -1;
/* Console-injection lever (dev): when non-empty, the FIRST
 * CConsole::ExecuteString call has its CStr text replaced by this command, so the
 * engine's own compile+execute path runs it (no synthetic CStr, no refcount
 * games).  Set by the host harness from SREC_CONSOLE_CMD (host) or
 * EnclaveNative.setStartScript (Android).  Default off.  2048 bytes: the port
 * start script carries the default key bindings (bind2/bind/mousemove) before
 * cg_menu/map, which is ~950 chars with a 13-char world name. */
char srec_console_cmd[2048];
extern int srec_warndbg;   /* temporary probe switch, defined in mini.c */
extern int srec_actdbg;    /* world-activation probe switch, defined in mini.c */
static int g_console_injected;
/* Scratch guest block for injected text: a fixed page high above every guest
 * allocation (modules end at 0x1F000000, heap 0x40000000..0x50000000, the
 * VirtualAlloc window grows up from 0x50100000, stack top is 0x70000000), so the
 * callee's stack frame and the allocator cannot overwrite it.  Layout is what
 * CStr::Length/GetData expect: 16-bit flags (0 = narrow) then NUL-terminated text. */
#define SREC_TEXT_SCRATCH 0x7FFF0000u
static uint32_t srec_put_guest_text(cpu_t *cpu, const char *txt, unsigned len) {
  char *m = (char *)cpu->mem;
  unsigned i;
  if (!m || len > 4000u) return 0u;
  m[SREC_TEXT_SCRATCH] = 0;
  m[SREC_TEXT_SCRATCH + 1u] = 0;
  for (i = 0; i < len; i++) m[SREC_TEXT_SCRATCH + 2u + i] = txt[i];
  m[SREC_TEXT_SCRATCH + 2u + len] = 0;
  return SREC_TEXT_SCRATCH;
}

/* WORKAROUND switch: fix the engine's `cg_menu ""` to a real menu name so
 * CWFrontEnd_P3::Create gets a non-empty name and builds the GUI.
 * Ordered candidates from GameWorld's own literal table (orbis offsets):
 *   0x1771F4 "cg_menu \"LOGO\""  + CMWnd_P3EnclaveLogo   <- default (logo movie)
 *   0x17871C "cg_menu \"logo\""  + *VIDEO_Gui_MainA01
 *   0x176BF4 "cg_menu \"MENU\"" / 0x177AAC / 0x17B73C
 *   0x177A90 "cg_menu \"GAMEMENU_CAMPAIGN\"" (last resort)
 * Pick with SREC_CG_MENU_IDX (host) or -DSREC_CG_MENU_IDX=n; 0 = LOGO.
 * Disable entirely with -DSREC_CG_MENU_FIX=0 or SREC_CG_MENU_FIX=0. */
#ifndef SREC_CG_MENU_FIX
#define SREC_CG_MENU_FIX 1
#endif
#ifndef SREC_CG_MENU_IDX
#define SREC_CG_MENU_IDX 0
#endif
int srec_cg_menu_fix = SREC_CG_MENU_FIX;
int srec_cg_menu_idx = SREC_CG_MENU_IDX;
char srec_cg_menu_text[512];   /* dev: full replacement text for `cg_menu ""` */
static const char *srec_cg_menu_names[] = {
  "cg_menu \"LOGO\"",
  "cg_menu \"logo\"",
  "cg_menu \"MENU\"",
  "cg_menu \"GAMEMENU_CAMPAIGN\""
};
static unsigned n_exec_fix;
/* DEV WORKAROUND switch for the engine's first script (see the block that uses
 * it at CConsole::ExecuteString): default ON, disable with -DSREC_START_FIX=0 or
 * SREC_START_FIX=0 (host). */
#ifndef SREC_START_FIX
#define SREC_START_FIX 1
#endif
int srec_start_fix = SREC_START_FIX;
static unsigned n_start_fix;
/* Diagnostic workaround for the P3NewGame DONE script: GameWorld .data holds
 *   "setgamekey \"current_campaign\",\"LIGHT\"; gui_next 11"   (0x18179430)
 *   "setgamekey \"current_campaign\",\"DARK\"; gui_next 11"    (0x181794a0)
 * The front-end script context has no `gui_next` command (it is an in-game
 * client command), so the script fails to compile ("Bad expression
 * 'gui_next'") and `cg_newgame <name>` never runs.  Blank the `gui_next 11`
 * token so the script compiles and runs `setgamekey` + `cg_newgame`. */
static void srec_p3ng_gui_next_patch(cpu_t *cpu) {
  static const char key[] = "setgamekey \"current_campaign\",\"";
  char *m = (char *)cpu->mem;
  uint32_t off, p;
  if (!m) return;
  for (off = 0x18170000u; off + 0x60u < 0x18190000u; off++) {
    unsigned i;
    for (i = 0; i < sizeof(key) - 1u; i++)
      if (m[off + i] != key[i]) break;
    if (i != sizeof(key) - 1u) continue;
    for (p = off + (uint32_t)(sizeof(key) - 1u); p < off + 0x60u; p++) {
      if (m[p] == 'g' && m[p+1] == 'u' && m[p+2] == 'i' && m[p+3] == '_' &&
          m[p+4] == 'n' && m[p+5] == 'e' && m[p+6] == 'x' &&
          m[p+7] == 't' && m[p+8] == ' ' && m[p+9] == '1' &&
          m[p+10] == '1') {
        /* blank the preceding "; " too: a trailing semicolon would make the
         * parser fail with "Bad expression ''" (empty statement). */
        for (i = 0; i < 13u; i++) m[p - 2u + i] = ' ';
        srec_logf("p3ng-fix: blanked gui_next 11 at %x\n", (unsigned)p);
        break;
      }
    }
  }
}
/* MENU-TICK EXPERIMENT (default OFF, env SREC_MENU_TICK): create the engine's own
 * menu object with its factory (GameWorld 0x10032E20) and drive its stage handler
 * (0x10032170) once per rendered frame, so the engine itself runs the retail
 * sequence (stage 0x15 *VIDEO_BLG -> 0x16 issues cg_menu "LOGO" -> stage 2 ...).
 * See docs/evidence/video_decode.md. */
int srec_menu_tick = 0;
/* EXPERIMENT (default OFF, env SREC_MENU_LATER): once the front end has a window set
 * ([frontEnd+8] != 0), issue `cg_menu "MENU"` through the engine's own console so the
 * menu command switches windows AFTER Create built them (retail order). */
int srec_menu_later = 0;
int srec_con_invis;   /* experiment: force app+0x64C (CON_INVISIBLE) to 0 (off by default) */
int srec_tex_skip_missing = 1;  /* tex-agent workaround: hide layers with id==0 */
int srec_tex_hide_defaultsurf = 1;  /* tex-agent (task-16): also drop the
                                     * $$$DEFAULT$$$ surface layer (id 4409 =
                                     * SPECIAL_DEFAULTSURF, RGB bowtie) that the
                                     * engine uses for surfaces it cannot find */
static uint32_t g_surfctx;   /* tex-agent: CXR_SurfaceContext* (MXR Create) */
static unsigned n_loop;
static uint32_t g_loop_esi;
static uint32_t g_loop_target;
char srec_menu_text[80] = "cg_menu \"MENU\"";
static uint32_t g_console_obj;
static int g_menu_later_done;
/* AUTO-JOIN lever (default OFF): once the world render root (0x1407B54C) has
 * been running for srec_join_delay_ms, execute srec_join_cmd through the
 * engine console.  With a level started by the bare `map` command the engine
 * sits at the pre-game join/character-select screen and the player never
 * joins; the "РќР°С‡Р°С‚СЊ РёРіСЂСѓ" button in Sbz1/Gui/P3Inv0.xrg (selectclass window)
 * runs exactly `cmd2 spectator, 0; cmd joingame; cl_toggleinv`.  Host:
 * SREC_JOIN_CMD / SREC_JOIN_DELAY_MS; Android: files/srec_autojoin marker. */
char srec_join_cmd[256];
int srec_join_delay_ms = 2500;
int srec_join_trace;      /* diagnostic: trace imports from the auto-join on */
int srec_join_any;        /* 1: allow the auto-join before/without a world
                           * (retail menu screens); 0: wait for the first
                           * world frame (rchain) as before */
uint32_t srec_watch_ccfile; /* diagnostic: the disk CCFile the sound-streaming
                             * thread seeks (heap alloc/free of its block is
                             * logged in kernel32.c to catch the stale free) */
static int g_autojoin_done;
static uint64_t g_rchain_first_ms;
/* First hit of the MXR render-chain root (0x1407B54C): the engine has a world
 * on screen (gameplay), as opposed to the front-end/menu screens, which never
 * reach this call site (measured on the device: no rchain line while the
 * retail intro/menu is up).  Set unconditionally (not only when the auto-join
 * lever is configured) and read by the Android gamepad via
 * srec_world_started(); see jni/input_android.c EnclaveInput.worldStarted. */
static int g_world_seen;
static uint64_t g_app_first_ms;   /* first XApp::OnRender: base for the join
                                   * delay when no world/rchain starts (menu
                                   * screens: cg_menu "MENU" + cg_newgame ...) */
extern uint64_t os_tick_ms(void);

/* 1 once a world frame was rendered (see g_world_seen); 0 while only the
 * front end / menu screens are running.  Exported for the Android input JNI. */
int srec_world_started(void) { return g_world_seen; }

static uint32_t g_menu_obj;
static uint32_t g_menu_stage = 0xFFFFFFFFu;
static unsigned g_menu_ticks, g_menu_frames;
static int g_srv_forced;
static unsigned srv_slot_nargs(int off) {
  switch (off) {
  case 0x08: case 0x18: case 0x28: case 0x38: case 0x44: return 1;
  case 0x24: case 0x40: return 0;
  case 0x34: return 4;
  case 0x54: return 2;
  default: return 0;
  }
}

static uint32_t g_fe_obj;            /* front end captured at CreateClientGame */
static uint32_t g_arg0, g_arg1;      /* the two CStr slots the engine built for Init */
static uint32_t g_gt_obj, g_gt_slot[20];
static uint32_t g_srv_slot[24];
static int g_gt_dumped;
static uint32_t g_fe_ctx;
static int g_fe_forced;

/* Call one guest `thiscall` method (`ecx` = thisv, `nargs` stack dwords) from
 * inside the interpreter.  A private copy of the CPU is used so the interrupted
 * guest state is untouched; the sentinel return address makes srec_dispatch
 * return when the callee rets. */
static uint32_t srec_thiscall_guest_n(cpu_t *cpu, uint32_t fn, uint32_t thisv,
                                      const uint32_t *args, unsigned nargs) {
  cpu_t tmp;
  uint32_t sp;
  unsigned i;
  memcpy(&tmp, cpu, sizeof tmp);
  sp = (uint32_t)((tmp.esp - 0x1000u) & ~3u);
  /* Push the arguments in reverse so arg0 ends up at [esp+4] when the callee
   * starts (stdcall/thiscall order), then the sentinel return address at
   * [esp]: the callee's `ret` pops the sentinel and srec_dispatch stops.
   * (The earlier order put the sentinel at the highest address and arg0 at
   * [esp], so the callee's ret jumped to arg0 -- e.g. CConsole::ExecuteString
   * jumped to the CStr vtable 0x1814A8C4.  Fixed 2026-12-16.) */
  for (i = nargs; i-- > 0u; ) {
    sp -= 4;
    memcpy(tmp.mem + sp, &args[i], 4u);
  }
  sp -= 4;
  memcpy(tmp.mem + sp, &(uint32_t){ SREC_HOST_SENTINEL }, 4u);
  tmp.esp = sp;
  tmp.ecx = thisv;
  tmp.pc = fn;
  tmp.halt = 0;
  srec_dispatch(&tmp);
  return tmp.eax;
}

/* Call one guest function with explicit ECX/ESI/EDI (used to replay the
 * dispatcher-built scene context that the chain roots consume). */
static uint32_t srec_ctxcall_guest(cpu_t *cpu, uint32_t fn, uint32_t ecxv,
                                   uint32_t esiv, uint32_t ediv) {
  cpu_t tmp;
  uint32_t sp;
  memcpy(&tmp, cpu, sizeof tmp);
  sp = (uint32_t)((tmp.esp - 0x1000u) & ~3u);
  sp -= 4;
  memcpy(tmp.mem + sp, &(uint32_t){ SREC_HOST_SENTINEL }, 4u);
  tmp.esp = sp;
  tmp.ecx = ecxv;
  tmp.esi = esiv;
  tmp.edi = ediv;
  tmp.pc = fn;
  tmp.halt = 0;
  srec_dispatch(&tmp);
  return tmp.eax;
}

/* Call one guest method with the object in ESI (and EAX = its table), for
 * entries like f_gameworld_43645 that take their receiver from ESI instead of
 * ECX.  Same private-CPU/sentinel scheme as srec_thiscall_guest_n. */
static uint32_t srec_esicall_guest(cpu_t *cpu, uint32_t fn, uint32_t esiv) {
  cpu_t tmp;
  uint32_t sp;
  memcpy(&tmp, cpu, sizeof tmp);
  sp = (uint32_t)((tmp.esp - 0x1000u) & ~3u);
  sp -= 4;
  memcpy(tmp.mem + sp, &(uint32_t){ SREC_HOST_SENTINEL }, 4u);
  tmp.esp = sp;
  tmp.esi = esiv;
  tmp.eax = srec_dbg_rd(cpu, esiv);
  tmp.ecx = esiv;
  tmp.pc = fn;
  tmp.halt = 0;
  srec_dispatch(&tmp);
  return tmp.eax;
}

/* Public wrapper so shim TUs (win_bink.c etc.) can drive one guest call on
 * the current thread with a real guest stack and a sentinel return. */
/* Same as srec_guest_call but also reports where the private dispatch stopped
 * (pc after return) and whether it halted on the sentinel.  Diagnostic only. */
uint32_t srec_guest_call_probe(cpu_t *cpu, uint32_t fn, uint32_t ecxv,
                               const uint32_t *args, int nargs,
                               uint32_t *pc_out, int *halt_out) {
  cpu_t tmp;
  uint32_t sp, r;
  int i;
  memcpy(&tmp, cpu, sizeof tmp);
  sp = (uint32_t)((tmp.esp - 0x1000u) & ~3u);
  sp -= 4;
  memcpy(tmp.mem + sp, &(uint32_t){ SREC_HOST_SENTINEL }, 4u);
  for (i = nargs; i-- > 0; ) {
    sp -= 4;
    memcpy(tmp.mem + sp, &args[i], 4u);
  }
  tmp.esp = sp;
  tmp.ecx = ecxv;
  tmp.pc = fn;
  tmp.halt = 0;
  srec_dispatch(&tmp);
  r = tmp.eax;
  if (pc_out) *pc_out = tmp.pc;
  if (halt_out) *halt_out = tmp.halt;
  return r;
}

uint32_t srec_guest_call(cpu_t *cpu, uint32_t fn, uint32_t ecxv,
                         const uint32_t *args, int nargs) {
  return srec_thiscall_guest_n(cpu, fn, ecxv, args,
                               nargs > 0 ? (unsigned)nargs : 0u);
}

static void srec_dbg_cstr(cpu_t *c, uint32_t obj, char *out, unsigned cap) {
  uint32_t p;
  unsigned i;
  if (out == 0 || cap == 0) return;
  out[0] = 0;
  if (obj < 0x10000u || obj >= 0x70000000u) return;
  p = srec_dbg_rd(c, obj + 4u);
  if (p < 0x10000u || p >= 0x70000000u) return;
  if (srec_dbg_rd(c, p) & 0xA000u) return;      /* wide/empty data block */
  for (i = 0; i + 1u < cap && i < 60u; i++) {
    unsigned ch = srec_dbg_rd(c, p + 2u + i) & 0xFFu;
    if (!ch) break;
    out[i] = (ch >= 32u && ch < 127u) ? (char)ch : '.';
  }
  out[i] = 0;
}

/* Raw NUL-terminated guest string (a plain char*, not an inline CStr).  Used by
 * the MRTC create-by-name census: MRTC_SafeCreateObject takes the class name as
 * a narrow character pointer in ecx. */
static void srec_dbg_rawstr(cpu_t *c, uint32_t va, char *out, unsigned cap) {
  unsigned i;
  if (out == 0 || cap == 0) return;
  out[0] = 0;
  if (va < 0x10000u || va >= c->mem_size) return;
  for (i = 0; i + 1u < cap && i < 60u; i++) {
    unsigned ch = (unsigned char)load8(c, va + i);
    if (!ch) break;
    out[i] = (ch >= 32u && ch < 127u) ? (char)ch : '.';
  }
  out[i] = 0;
}

/* ================= SREC_ACT_SPAWN (temporary, default off) =================
 * Sufficiency experiment for the world-activation hunt: call the engine's own
 * CWorld_ServerCore::World_SpawnObjectsFromMap (GameWorld port VA 0x180C282B)
 * once, on the live CWorld_ServerCore object, and see whether the parsed map
 * object records are turned into world objects.
 *
 * srec_act_spawn: 0 = off (default)
 *                 1 = call right after World_LoadObjects returns
 *                     (probe at the map-load driver continuation 0x180BF1BD,
 *                     where esi is the server object and [esi+0x1FC] was just
 *                     called)
 *                 2 = same call, but deferred until the engine console shows
 *                     "(CWorld_ClientCore::Precache_Perform)", which is printed
 *                     when the level load has finished
 *
 * The call goes through srec_thiscall_guest_n, which runs the callee on a
 * private copy of the CPU with a sentinel return address, so the interrupted
 * guest state is not modified by the experiment itself. */
extern int srec_act_spawn;
extern int srec_act_cnt;   /* decoded-update-count proof switch */
extern int srec_scene_tick; /* per-frame scene-pass driver switch */
static int g_act_srv_cap;
static uint32_t g_act_srv;
static int g_act_spawn_done;
static int g_act_load_done;

static void act_spawn_fire(cpu_t *cpu, const char *why) {
  uint32_t srv = g_act_srv;
  uint32_t vt = 0u, eax, args[4];
  uint32_t fn = 0x180C282Bu;      /* "from file" spawn (mode 1/2) */
  unsigned k;
  if (g_act_spawn_done || srv < 0x40000000u || srv >= 0x50000000u) return;
  g_act_spawn_done = 1;
  vt = srec_dbg_rd(cpu, srv);
  for (k = 0; k < 4u; k++) args[k] = 0u;
  if (srec_act_spawn == 3) {      /* the natural in-memory walker, slot +0x1F4 */
    fn = 0x180BF085u;
    if (vt) {
      uint32_t slot = srec_dbg_rd(cpu, vt + 0x1F4u);
      if (slot) fn = slot;
    }
  }
  srec_logf("actspawn: firing (%s) srv=%x vtbl=%x slot1f4=%x slot1fc=%x "
            "slot28=%x slot24=%x fn=%x ecx=this nargs=0\n", why,
            (unsigned)srv, (unsigned)vt,
            (unsigned)(vt ? srec_dbg_rd(cpu, vt + 0x1F4u) : 0u),
            (unsigned)(vt ? srec_dbg_rd(cpu, vt + 0x1FCu) : 0u),
            (unsigned)(vt ? srec_dbg_rd(cpu, vt + 0x28u) : 0u),
            (unsigned)(vt ? srec_dbg_rd(cpu, vt + 0x24u) : 0u),
            (unsigned)fn);
  eax = srec_thiscall_guest_n(cpu, fn, srv, args, 0u);
  srec_logf("actspawn: returned eax=%x | srv[+10]=%x srv[+1ac]=%x "
            "srv[+2e8]=%x srv[+264]=%x\n", (unsigned)eax,
            (unsigned)srec_dbg_rd(cpu, srv + 0x10u),
            (unsigned)srec_dbg_rd(cpu, srv + 0x1ACu),
            (unsigned)srec_dbg_rd(cpu, srv + 0x2E8u),
            (unsigned)srec_dbg_rd(cpu, srv + 0x264u));
}

/* =================== gate fingerprint (translator audit) ====================
 * WHY: the translator audit fixes latent semantic bugs (sign extension, x87
 * operand order, shift counts, unaligned access).  Each fix may move the run
 * forward or change what a gate observes, and that must never be confused with
 * "we regressed".  Counting log lines is not enough: counters depend on frame
 * timing, and pointer values differ on every run.  So every gate the harness
 * already reports also contributes a small *semantic* digest, computed only
 * from fields that are stable across runs:
 *   - role / boolean facts (a pointer is NULL or not, which branch was taken);
 *   - image-resident vtable addresses (identical on every run; never a heap
 *     pointer, never a timer, never raw struct bytes);
 *   - counts passed through a log2-style bucket, so a different run length or
 *     a couple of extra frames does not change the fingerprint;
 *   - class vtable identities, folded order-independently.
 * One compact line is emitted per stage transition, every 2048 frames and at
 * halt, e.g.
 *   gate-fp reach=5 create=.... sco=.... rchain=.... glc=.... vc=.... why=halt
 * `port/work/gate_compare.py` compares such a run against
 * `port/work/gate_baseline.txt`.  The per-gate definitions are documented in
 * `port/docs/evidence/translator_audit_patches.md`.
 *
 * COST: compiled in by default (SREC_GATE_FP), INACTIVE at run time unless the
 * harness sets SREC_GATE_FP=1 (host_main.c).  Off: one global load per gate
 * event and per frame; nothing per translated block.  On: a few dozen hash
 * steps per gate event only.
 * ========================================================================= */
#ifndef SREC_GATE_FP
#define SREC_GATE_FP 1            /* compile the probes in (they stay inactive) */
#endif
#ifndef SREC_GATE_FP_DEFAULT
#define SREC_GATE_FP_DEFAULT 0    /* run-time default: OFF; SREC_GATE_FP env overrides */
#endif
int srec_gate_fp = SREC_GATE_FP_DEFAULT;

/* Translator-audit revert mask: bit N disables audit fix N (see srec.h and the
 * patch table).  Set from the host with SREC_AUDIT_OLD=0x... . */
unsigned srec_audit_old;

#if SREC_GATE_FP
#define GATEFP(stmt) do { if (srec_gate_fp) { stmt; } } while (0)

enum { GATEFP_CREATE = 0, GATEFP_SCO, GATEFP_RCHAIN, GATEFP_GLC, GATEFP_VC,
       GATEFP_N };
static const char *const g_gate_name[GATEFP_N] = {
  "create", "sco", "rchain", "glc", "vc"
};

/* --- state folded by the gates (digests are computed at flush time) ------- */
/* create-path: which of the three branch blocks were taken, whether the
 * window-set pointer at [frontEnd+8] is NULL (by role), and which GUI win-call
 * slots have been dispatched (a 24-bit mask; slot numbers are vtable offsets,
 * not function addresses). */
static uint32_t g_gate_create_branch, g_gate_create_ws;
static unsigned g_gate_create_nev;
static uint32_t g_gate_win_mask;

/* sco-counts: per-module entry/miss counts plus one entry per (module,
 * class-vtable) pair seen at the post-LookupClass block. */
#define GATEFP_SCO_MODS 7u
#define GATEFP_SCO_TAB 64u
static unsigned g_gate_sco_n[GATEFP_SCO_MODS], g_gate_sco_miss[GATEFP_SCO_MODS];
static struct { uint32_t vt; uint32_t mod; unsigned n; }
    g_gate_sco_tab[GATEFP_SCO_TAB];
static unsigned g_gate_sco_tabn, g_gate_sco_ovf;

/* rchain: per-site hit counters (bucketed at digest time). */
#define GATEFP_RCHAIN_SITES 4u
static unsigned g_gate_rchain_hits[GATEFP_RCHAIN_SITES];
static unsigned g_gate_rchain_sites;

/* gl-census: the exact (immBegin, immEnd, quads, tris) of the FIRST sample
 * that actually drew (a deterministic anchor), plus the largest per-sample
 * quad/tri increments seen. */
static uint32_t g_gate_glc_prev[4];
static uint32_t g_gate_glc_first[4];
static unsigned g_gate_glc_first_ok, g_gate_glc_samples, g_gate_glc_draws;
static uint32_t g_gate_glc_maxq, g_gate_glc_maxt;

/* vcensus: per-vtable live-object counts (bucketed at digest time). */
#define GATEFP_VC_MAX 16u
static unsigned g_gate_vc_counts[GATEFP_VC_MAX], g_gate_vc_n;

/* --- reach marker: which stages the run reached, as a BIT MASK ------------
 * bit 1 console-inject (host only, never set here), 2 buildscript,
 * 3 create-path, 4 sco-counts, 5 rchain, 6 gl-census with a drawing sample,
 * 7 vcensus.  A mask, not a level: vcensus fires during loading (window set
 * NULL) and can precede drawing, so a linear "how far" order would be a lie.
 * Comparison is set inclusion: new bits = further, lost bits = earlier. */
static unsigned g_gate_reach;
static unsigned g_gate_frames;
static unsigned g_gate_next_flush = 2048u;
static int g_gate_halt_flushed;
static int g_gate_any_flush;

#define GATEFP_SEED 0xCBF29CE484222325ull
static uint64_t gatefp_mix(uint64_t h, uint64_t v) {
  unsigned i;
  for (i = 0; i < 8u; i++) {
    h ^= (v >> (8u * i)) & 0xFFu;
    h *= 0x100000001B3ull;              /* FNV-1a 64 prime */
  }
  return h;
}
/* 0 stays 0 (absence is meaningful), otherwise 1 -> 1, 2-3 -> 2, 4-7 -> 3 ... */
static unsigned gatefp_bucket(unsigned v) {
  unsigned b = 0;
  if (!v) return 0;
  while (v > 1u && b < 31u) { v >>= 1; b++; }
  return b + 1u;
}

static uint64_t gatefp_digest_create(void) {
  uint64_t h = GATEFP_SEED;
  h = gatefp_mix(h, 0x63726561u);             /* "crea" */
  h = gatefp_mix(h, g_gate_create_branch);
  h = gatefp_mix(h, g_gate_create_ws);
  h = gatefp_mix(h, g_gate_win_mask);
  h = gatefp_mix(h, gatefp_bucket(g_gate_create_nev));
  return h;
}
static uint64_t gatefp_digest_sco(void) {
  uint64_t h = GATEFP_SEED;
  unsigned order[GATEFP_SCO_TAB];
  unsigned i, j, tot = 0, tmiss = 0;
  h = gatefp_mix(h, 0x73636f75u);             /* "scou" */
  for (i = 0; i < GATEFP_SCO_MODS; i++) { tot += g_gate_sco_n[i]; tmiss += g_gate_sco_miss[i]; }
  h = gatefp_mix(h, gatefp_bucket(tot));
  h = gatefp_mix(h, gatefp_bucket(tmiss));
  for (i = 0; i < GATEFP_SCO_MODS; i++) {
    h = gatefp_mix(h, gatefp_bucket(g_gate_sco_n[i]));
    h = gatefp_mix(h, gatefp_bucket(g_gate_sco_miss[i]));
  }
  for (i = 0; i < g_gate_sco_tabn; i++) order[i] = i;
  /* order-independent: sort by (module, vtable) so first-seen order is not
   * part of the fingerprint */
  for (i = 1; i < g_gate_sco_tabn; i++) {
    unsigned k = order[i];
    j = i;
    while (j > 0u &&
           (g_gate_sco_tab[order[j - 1u]].mod > g_gate_sco_tab[k].mod ||
            (g_gate_sco_tab[order[j - 1u]].mod == g_gate_sco_tab[k].mod &&
             g_gate_sco_tab[order[j - 1u]].vt > g_gate_sco_tab[k].vt))) {
      order[j] = order[j - 1u];
      j--;
    }
    order[j] = k;
  }
  for (i = 0; i < g_gate_sco_tabn; i++) {
    h = gatefp_mix(h, g_gate_sco_tab[order[i]].mod);
    h = gatefp_mix(h, g_gate_sco_tab[order[i]].vt);
    h = gatefp_mix(h, gatefp_bucket(g_gate_sco_tab[order[i]].n));
  }
  h = gatefp_mix(h, gatefp_bucket(g_gate_sco_ovf));
  return h;
}
static uint64_t gatefp_digest_rchain(void) {
  uint64_t h = GATEFP_SEED;
  unsigned i;
  h = gatefp_mix(h, 0x72636861u);             /* "rcha" */
  for (i = 0; i < g_gate_rchain_sites && i < GATEFP_RCHAIN_SITES; i++)
    h = gatefp_mix(h, gatefp_bucket(g_gate_rchain_hits[i]));
  return h;
}
static uint64_t gatefp_digest_glc(void) {
  uint64_t h = GATEFP_SEED;
  unsigned i;
  h = gatefp_mix(h, 0x676c6300u);             /* "glc" */
  if (g_gate_glc_first_ok) {
    for (i = 0; i < 4u; i++) h = gatefp_mix(h, g_gate_glc_first[i]);
  } else {
    h = gatefp_mix(h, 0xFFFFFFFFu);           /* never drew */
  }
  h = gatefp_mix(h, g_gate_glc_maxq);
  h = gatefp_mix(h, g_gate_glc_maxt);
  h = gatefp_mix(h, gatefp_bucket(g_gate_glc_samples));
  h = gatefp_mix(h, gatefp_bucket(g_gate_glc_draws));
  return h;
}
static uint64_t gatefp_digest_vc(void) {
  uint64_t h = GATEFP_SEED;
  unsigned i;
  h = gatefp_mix(h, 0x7663656eu);             /* "vcen" */
  h = gatefp_mix(h, g_gate_vc_n);
  for (i = 0; i < g_gate_vc_n && i < GATEFP_VC_MAX; i++)
    h = gatefp_mix(h, gatefp_bucket(g_gate_vc_counts[i]));
  return h;
}

/* One line, one write (srec_logf is unbuffered and several guest threads log,
 * so a line must not be assembled from several calls). */
static void srec_gatefp_flush(const char *why) {
  uint64_t fp[GATEFP_N];
  unsigned ev[GATEFP_N];
  unsigned i;
  fp[GATEFP_CREATE] = gatefp_digest_create();
  fp[GATEFP_SCO]    = gatefp_digest_sco();
  fp[GATEFP_RCHAIN] = gatefp_digest_rchain();
  fp[GATEFP_GLC]    = gatefp_digest_glc();
  fp[GATEFP_VC]     = gatefp_digest_vc();
  ev[GATEFP_CREATE] = g_gate_create_nev;
  ev[GATEFP_SCO]    = 0;
  for (i = 0; i < GATEFP_SCO_MODS; i++) ev[GATEFP_SCO] += g_gate_sco_n[i];
  ev[GATEFP_RCHAIN] = 0;
  for (i = 0; i < g_gate_rchain_sites && i < GATEFP_RCHAIN_SITES; i++)
    if (g_gate_rchain_hits[i]) ev[GATEFP_RCHAIN]++;
  ev[GATEFP_GLC]    = g_gate_glc_draws;
  ev[GATEFP_VC]     = g_gate_vc_n;
  srec_logf("gate-fp reach=%x create=%08x%08x sco=%08x%08x rchain=%08x%08x "
            "glc=%08x%08x vc=%08x%08x ev=%u,%u,%u,%u,%u why=%s\n",
            (unsigned)g_gate_reach,
            (unsigned)(fp[0] >> 32), (unsigned)fp[0],
            (unsigned)(fp[1] >> 32), (unsigned)fp[1],
            (unsigned)(fp[2] >> 32), (unsigned)fp[2],
            (unsigned)(fp[3] >> 32), (unsigned)fp[3],
            (unsigned)(fp[4] >> 32), (unsigned)fp[4],
            ev[0], ev[1], ev[2], ev[3], ev[4], why);
  g_gate_any_flush = 1;
}

static void srec_gatefp_reach(unsigned stage_bit) {
  unsigned m = 1u << (stage_bit & 31u);
  if (g_gate_reach & m) return;
  g_gate_reach |= m;
  srec_gatefp_flush("stage");
}
static void srec_gatefp_tick(void) {
  if (!srec_gate_fp) return;
  g_gate_frames++;
  if (g_gate_frames >= g_gate_next_flush) {
    g_gate_next_flush = g_gate_frames + 2048u;
    srec_gatefp_flush("periodic");
  }
}
static void srec_gatefp_halt(void) {
  if (g_gate_halt_flushed) return;
  g_gate_halt_flushed = 1;
  srec_gatefp_flush("halt");
}

/* --- gate event recorders (state only; digests are built in flush) -------- */
static void srec_gatefp_create(unsigned branch_bit, unsigned ws_nonzero,
                               unsigned n_events) {
  g_gate_create_branch |= 1u << (branch_bit & 7u);
  g_gate_create_ws = ws_nonzero ? 1u : 0u;
  g_gate_create_nev = n_events;
  srec_gatefp_reach(3);
}
static void srec_gatefp_sco_in(unsigned mod) {
  if (mod < GATEFP_SCO_MODS && g_gate_sco_n[mod] < 0xFFFFFFu)
    g_gate_sco_n[mod]++;
  srec_gatefp_reach(4);
}
static void srec_gatefp_sco_post(unsigned mod, unsigned hit, uint32_t vt) {
  unsigned i;
  if (mod >= GATEFP_SCO_MODS) return;
  if (!hit) {
    if (g_gate_sco_miss[mod] < 0xFFFFFFu) g_gate_sco_miss[mod]++;
    srec_gatefp_reach(4);
    return;
  }
  for (i = 0; i < g_gate_sco_tabn; i++) {
    if (g_gate_sco_tab[i].vt == vt && g_gate_sco_tab[i].mod == mod) {
      if (g_gate_sco_tab[i].n < 0xFFFFu) g_gate_sco_tab[i].n++;
      srec_gatefp_reach(4);
      return;
    }
  }
  if (g_gate_sco_tabn < GATEFP_SCO_TAB) {
    g_gate_sco_tab[g_gate_sco_tabn].vt = vt;
    g_gate_sco_tab[g_gate_sco_tabn].mod = mod;
    g_gate_sco_tab[g_gate_sco_tabn].n = 1u;
    g_gate_sco_tabn++;
  } else {
    g_gate_sco_ovf++;
  }
  srec_gatefp_reach(4);
}
static void srec_gatefp_rchain(unsigned site, unsigned hits) {
  if (site >= GATEFP_RCHAIN_SITES) return;
  g_gate_rchain_hits[site] = hits;
  if (site + 1u > g_gate_rchain_sites) g_gate_rchain_sites = site + 1u;
  srec_gatefp_reach(5);
}
static void srec_gatefp_glc(unsigned ib, unsigned ie, unsigned q, unsigned t) {
  unsigned dq = q - g_gate_glc_prev[2];
  unsigned dt = t - g_gate_glc_prev[3];
  g_gate_glc_samples++;
  if (t > 0u) {
    if (!g_gate_glc_first_ok) {
      g_gate_glc_first_ok = 1u;
      g_gate_glc_first[0] = ib;
      g_gate_glc_first[1] = ie;
      g_gate_glc_first[2] = q;
      g_gate_glc_first[3] = t;
    }
    g_gate_glc_draws++;
    if (dq > g_gate_glc_maxq) g_gate_glc_maxq = dq;
    if (dt > g_gate_glc_maxt) g_gate_glc_maxt = dt;
    srec_gatefp_reach(6);
  }
  g_gate_glc_prev[0] = ib;
  g_gate_glc_prev[1] = ie;
  g_gate_glc_prev[2] = q;
  g_gate_glc_prev[3] = t;
}
static void srec_gatefp_vc(const unsigned *counts, unsigned n) {
  unsigned i;
  for (i = 0; i < n && i < GATEFP_VC_MAX; i++) g_gate_vc_counts[i] = counts[i];
  g_gate_vc_n = n < GATEFP_VC_MAX ? n : GATEFP_VC_MAX;
  srec_gatefp_reach(7);
}
#else  /* !SREC_GATE_FP: call sites compile to nothing */
#define GATEFP(stmt) do { } while (0)
#define srec_gatefp_halt() do { } while (0)
#endif

void srec_set_halt(cpu_t *c, const char *why) {
  srec_halt_reason = why;
  /* a stop caused by a bad jump is always worth the last dispatches: the ring names the
   * block that made the call/return, which tracing-off builds would otherwise lose */
  if (cpu_trace_wanted() || (why && (why[0] == 'u' || why[0] == 'n'))) {
    srec_hist_dump();
    srec_call_ring_dump();
  }
  c->halt = 1;
#if SREC_GATE_FP
  if (srec_gate_fp) srec_gatefp_halt();   /* final fingerprint before the log goes quiet */
#endif
  if (srec_trace) srec_logf("HALT: %s at pc=%x esp=%x\n", why,
                            (unsigned)c->pc, (unsigned)c->esp);
}

/* Virtual clock: the guest's sense of time advances with executed blocks, so
 * its timing-dependent logic is reproducible and independent of host speed. */
int srec_vclock = 0;                 /* 1 = virtual, 0 = wall clock */
uint64_t srec_vclock_us;             /* guest microseconds since start */
unsigned srec_vclock_quantum = 8;    /* blocks per microsecond */
unsigned srec_vclock_step_us = 200;  /* advance per clock query */
static unsigned g_vclock_tick;

uint64_t srec_vclock_now_us(void) { return srec_vclock_us; }


/* ------------------------------------------------------ block recorder ------
 * The device stops making progress after a few seconds and then only renders.
 * Keep the main thread's last 8192 guest blocks in a ring and dump them once,
 * well after the load has stopped: the sequence shows the per-frame loop (and
 * its poll) as it actually runs.  Map the addresses with port/work/addr_map.py.
 */
#define SREC_REC_N 8192u
static uint32_t g_rec[SREC_REC_N];
static unsigned g_rec_pos;
static int g_rec_dumped;

void srec_record_pc(cpu_t *c, uint32_t pc) {
  /* perf-agent: the ring is only read once, by srec_record_dump at frame 600;
   * stop writing it after that (and skip it for worker threads). */
  if (c->tid != 0u || g_rec_dumped) return;
  g_rec[g_rec_pos & (SREC_REC_N - 1u)] = pc;
  g_rec_pos++;
}

/* perf-agent (task-14): stop the per-block record ring without printing the
 * dump (used when the 240-frame debug block is switched off). */
void srec_record_off(void) {
  g_rec_dumped = 1;
}

/* perf-agent (task-14): 240-frame debug block in win_gdi32.c (heap validate /
 * heap report / watchdog rings / thread samples / console-heap watch) and the
 * every-100k-allocs heap report in kernel32.c.  Those walk the guest heap and
 * scan 256 MB for the console, which costs 0.4-0.6 s pauses on the phone.
 * Host: default ON (diagnostic runs), switch off with SREC_FRAME_DIAG=0.
 * Device: default OFF, marker files/srec_frame_diag turns it on (see
 * platform_android.c).  Fault-time heap validation (unmapped/null-pc dump) is
 * NOT affected: it does not go through these two call sites. */
int srec_frame_diag = 1;
/* perf-agent (task-14): the block chain in srec_dispatch.  On by default;
 * SREC_CHAIN=0 (host) or marker files/srec_no_chain (device) falls back to one
 * full dispatcher pass per block (the pre-task-14 behaviour), for A/B and as a
 * safety switch. */
int srec_chain_enabled = 1;

void srec_record_dump(const char *why) {
  unsigned n, i, k;
  uint32_t top_pc[24];
  unsigned top_n[24];
  if (g_rec_dumped) return;
  g_rec_dumped = 1;
  n = g_rec_pos < SREC_REC_N ? g_rec_pos : SREC_REC_N;
  srec_logf("rec: last %u blocks of thread 0 (%s, total %u)\n", n,
            why ? why : "-", g_rec_pos);
  for (i = 0; i < n; i += 16u) {
    unsigned base = (g_rec_pos + SREC_REC_N - n + i) & (SREC_REC_N - 1u);
    unsigned cnt = n - i < 16u ? n - i : 16u;
    uint32_t a[16];
    for (k = 0; k < 16u; k++)
      a[k] = k < cnt ? g_rec[(base + k) & (SREC_REC_N - 1u)] : 0u;
    /* one line per 16 blocks: logcat keeps ~1 MB, and one call per fragment
     * (16 lines) would push the dump out of the buffer. */
    srec_logf("rec %u: %x %x %x %x %x %x %x %x %x %x %x %x %x %x %x %x\n", i,
              (unsigned)a[0], (unsigned)a[1], (unsigned)a[2], (unsigned)a[3],
              (unsigned)a[4], (unsigned)a[5], (unsigned)a[6], (unsigned)a[7],
              (unsigned)a[8], (unsigned)a[9], (unsigned)a[10], (unsigned)a[11],
              (unsigned)a[12], (unsigned)a[13], (unsigned)a[14], (unsigned)a[15]);
  }
  for (i = 0; i < 24u; i++) { top_pc[i] = 0; top_n[i] = 0; }
  for (i = 0; i < n; i++) {
    uint32_t pc = g_rec[(g_rec_pos + SREC_REC_N - n + i) & (SREC_REC_N - 1u)];
    for (k = 0; k < 24u; k++) {
      if (top_pc[k] == pc) { top_n[k]++; break; }
      if (!top_n[k]) { top_pc[k] = pc; top_n[k] = 1; break; }
    }
  }
  srec_logf("rec: hottest blocks:");
  for (i = 0; i < 24u && top_n[i]; i++)
    srec_logf(" %x:%u", (unsigned)top_pc[i], top_n[i]);
  srec_logf("\n");
}

/* Called once per dispatched block: keeps time moving even for code that never
 * reads the clock, but slowly. */
void srec_vclock_advance(void) {
  if (++g_vclock_tick >= srec_vclock_quantum) {
    g_vclock_tick = 0;
    srec_vclock_us++;
  }
}

/* Called on every clock read: keeps time moving for polling code. */
uint64_t srec_vclock_query(void) {
  if (srec_vclock_step_us) srec_vclock_us += srec_vclock_step_us;
  return srec_vclock_us;
}

/* Called when the guest blocks: the time it asked to wait passes instantly, so its own
 * wait loops terminate immediately and the run no longer depends on host speed. */
void srec_vclock_skip(uint64_t us) {
  srec_vclock_us += us ? us : 1u;
}

uint32_t srec_last_guest_pc;   /* for host crash diagnostics */
uint32_t srec_last_guest_esp;
unsigned srec_trace_budget = 4000u;
unsigned srec_trace_import_budget = 4000u;

/* livelock watchdog: identical (pc,esp) this many times in a row */
unsigned srec_spin_limit = 5000000u;
static uint32_t g_spin_pc, g_spin_esp;
static unsigned g_spin_count;

/* per-thread last-block ring: the global history interleaves threads, so a
 * faulting worker's own last blocks are needed to see what made pc=0 */
#define SREC_TTR 64                       /* power of two: hot push uses a mask */
static uint32_t g_ttr_pc[8][SREC_TTR];
static uint32_t g_ttr_esp[8][SREC_TTR];
static unsigned g_ttr_pos[8];
static void srec_ttr_push(unsigned tid, uint32_t pc, uint32_t esp) {
  unsigned t = tid & 7u;
  unsigned k = g_ttr_pos[t] & (SREC_TTR - 1u);
  g_ttr_pc[t][k] = pc;
  g_ttr_esp[t][k] = esp;
  g_ttr_pos[t]++;
}

/* Print a thread's last blocks (used by the heap diagnostic in kernel32.c). */
void srec_ttr_dump(unsigned tid, const char *tag) {
  unsigned t = tid & 7u;
  unsigned n = g_ttr_pos[t] < SREC_TTR ? g_ttr_pos[t] : SREC_TTR;
  srec_logf("  %s thread %u own trail:", tag, t);
  for (unsigned i = 0; i < n; i++) {
    unsigned k = (g_ttr_pos[t] + SREC_TTR - n + i) & (SREC_TTR - 1u);
    srec_logf(" %x/%x", (unsigned)g_ttr_pc[t][k],
              (unsigned)g_ttr_esp[t][k]);
  }
  srec_logf("\n");
}
/* perf-agent: the separate 32-entry global history ring is gone from the hot
 * path (it was a second pc/esp ring next to the per-thread trail).  Fault dumps
 * read the per-thread trail (64 blocks, with esp) instead. */
static void srec_hist_dump(void) {
  srec_logf("-- last blocks per thread (ttr, %u each) --\n", (unsigned)SREC_TTR);
  for (unsigned t = 0; t < 8u; t++)
    if (g_ttr_pos[t]) srec_ttr_dump(t, "ttr");
}

cpu_t srec_cpu_storage;
cpu_t *g_cpu = &srec_cpu_storage;

void *srec_os_alloc(size_t size);
void srec_os_write(const char *s, size_t n);

/* ---------------------------------------------- module+RVA for fault stacks
 * A guest return address is absolute; map it to `module+RVA` so the frame can be
 * looked up in port/srec/out_arm64/<module>.c (the nearest `case 0x...u:` block
 * at or below the address is the enclosing generated function).  Bases come from
 * modules_info.py BASES, which is what the loader maps the images at. */
static void srec_modname(uint32_t a, const char **name, uint32_t *rva) {
  static const struct { uint32_t base; const char *name; } mods[] = {
    { 0x00400000u, "Enclave" },     { 0x10000000u, "MSystem" },
    { 0x12000000u, "MCCDyn" },      { 0x14000000u, "MXR" },
    { 0x16000000u, "GameClasses" }, { 0x18000000u, "GameWorld" },
    { 0x1A000000u, "RndrGL" },      { 0x1C000000u, "RndrD3D8" },
    { 0x30000000u, "binkw32" },
  };
  unsigned i, n = (unsigned)(sizeof mods / sizeof mods[0]);
  *name = "?";
  *rva = a;
  for (i = 0; i < n; i++) {
    if (a >= mods[i].base) { *name = mods[i].name; *rva = a - mods[i].base; }
  }
}

/* Fault-safe read: raw memcpy, never enters guest_fault (a fault handler must
 * not recurse through load32). */
static int srec_fault_rd(cpu_t *c, uint32_t a, uint32_t *out) {
  if ((uint64_t)a + 4u > c->mem_size) return 0;
  memcpy(out, c->mem + a, 4);
  return 1;
}

/* ============== TEMPORARY mesh-index-fault diagnostics (level load) ==============
 * The load dies at pc=0x100BF8B0 (MSystem f_msystem_bf890) reading the dword
 * array at [obj+0xC] as vertex indices: first pair 0x7FFFFFFE/0, and the
 * scaled read wraps to 0xC27A9D14.  The block at 0x42795808 has [0]=0x200 (a
 * count/capacity, not a vtable), [8]=obj+0x260, [0xC]=obj+0x50 - embedded
 * buffers.  These probes answer: (1) is [obj+0xC] ever written (store watch on
 * the block), (2) what object owns the call site (vtable/RTTI), (3) does the
 * rest of the load proceed if the indices are clamped.  Diagnostic only;
 * SREC_MESH_GUARD=1 clamps (measurement), 0 leaves the fault in place. */
#define SREC_MESH_GUARD 0

#define SREC_MW_LO 0x42795808u
#define SREC_MW_LEN 0xB00u
#define SREC_MW_RING 32u
static struct { uint32_t pc, off, val, thr; } g_mw_first[SREC_MW_RING];
static struct { uint32_t pc, off, val, thr; } g_mw_last[SREC_MW_RING];
static unsigned g_mw_cnt, g_mw_firstn, g_mw_lastn;
static unsigned g_mw_hdr, g_mw_idx, g_mw_pts, g_mw_oth;

static void srec_meshw(cpu_t *c, uint32_t a, uint32_t v) {
  uint32_t off = a - SREC_MW_LO;      /* unsigned: a < LO wraps, is rejected */
  unsigned i;
  if (off >= SREC_MW_LEN) return;
  g_mw_cnt++;
  if (off < 0x20u) g_mw_hdr++;
  else if (off < 0x250u) g_mw_idx++;
  else if (off < 0xAA0u) g_mw_pts++;
  else g_mw_oth++;
  if (g_mw_firstn < SREC_MW_RING) {
    i = g_mw_firstn++;
    g_mw_first[i].pc = c->pc;
    g_mw_first[i].off = off;
    g_mw_first[i].val = v;
    g_mw_first[i].thr = srec_current_thread;
  }
  i = g_mw_lastn++ % SREC_MW_RING;
  g_mw_last[i].pc = c->pc;
  g_mw_last[i].off = off;
  g_mw_last[i].val = v;
  g_mw_last[i].thr = srec_current_thread;
}

/* EBP chain walk.  Generated code keeps no native frames, so at a fault the
 * guest's own frame pointers are the only caller evidence that survives; the
 * shadow (call/ret) stack is dumped next to it for the innermost call site.
 * NOTE: this only works where the faulting function's caller keeps EBP as a
 * frame pointer.  Many Starbreeze functions use EBP as a general register (the
 * palette-writer caller `GameWorld 0x180B5570` uses it for the encoder's source
 * argument), so a return-address scan of the guest stack follows it. */
static fn_t srec_hash_lookup(uint32_t pc);   /* defined with the dispatcher */

/* Return-address scan: every guest `call` leaves the address of the next block
 * on the stack, and every block start is in the dispatch table, so a dword that
 * resolves through srec_hash_lookup() is a real frame.  Gives the caller chain
 * where the EBP walk degenerates. */
static void srec_fault_stack_scan(cpu_t *c) {
  uint32_t top = 0x70000000u;            /* guest_stack_top from modules_info */
  uint32_t lo = c->esp & ~3u, a;
  unsigned n = 0;
  if (top > c->mem_size) top = c->mem_size;
  srec_logf("fault stack scan: dwords at or above esp=%x that resolve to a "
            "generated block (outer->inner)\n", (unsigned)c->esp);
  for (a = lo; a + 4u <= top && (a - lo) < 0x400u; a += 4u) {
    uint32_t v = 0;
    const char *mod;
    uint32_t rva;
    if (!srec_fault_rd(c, a, &v)) break;
    if (v < 0x00400000u || (v >= 0x20000000u && v < 0x30000000u) ||
        v >= 0x31000000u)
      continue;
    if (!srec_hash_lookup(v)) continue;
    srec_modname(v, &mod, &rva);
    srec_logf("  scan frame %u: [esp+%02x]=%x  %s+%x\n", n,
              (unsigned)(a - lo), (unsigned)v, mod, (unsigned)rva);
    n++;
    if (n >= 12u) break;
  }
  if (!n) srec_logf("  scan: no return address found within 0x400 bytes\n");
}

/* Last calls into the two GameWorld record writers (16-bit / RGB565 sibling).
 * A ring is enough: what matters is the call that produced the fault. */
#define SREC_PAL_RING 16
static struct {
  uint32_t pc, ret, this_, src, cursor, len;
  unsigned thr;
} g_pal_ring[SREC_PAL_RING];
static unsigned g_pal_pos, g_pal_len;

void srec_pal_note(uint32_t pc, uint32_t ret, uint32_t this_, uint32_t src,
                   uint32_t cursor, uint32_t len, unsigned thr) {
  unsigned i = g_pal_pos++ % SREC_PAL_RING;
  g_pal_ring[i].pc = pc;
  g_pal_ring[i].ret = ret;
  g_pal_ring[i].this_ = this_;
  g_pal_ring[i].src = src;
  g_pal_ring[i].cursor = cursor;
  g_pal_ring[i].len = len;
  g_pal_ring[i].thr = thr;
  if (g_pal_len < SREC_PAL_RING) g_pal_len++;
}

static void srec_pal_ring_dump(void) {
  if (!g_pal_len) {
    srec_logf("palette writer ring: empty (no call seen)\n");
    return;
  }
  srec_logf("-- last %u palette-writer calls (oldest first): pc caller-ret "
            "this src cursor len thr --\n", g_pal_len);
  for (unsigned i = 0; i < g_pal_len; i++) {
    unsigned k = (g_pal_pos + SREC_PAL_RING - g_pal_len + i) % SREC_PAL_RING;
    const char *mod;
    uint32_t rva;
    srec_modname(g_pal_ring[k].ret, &mod, &rva);
    srec_logf("   pal call pc=%x ret=%x (%s+%x) this=%x src=%x cursor=%x "
              "len=%x thr=%u\n", (unsigned)g_pal_ring[k].pc,
              (unsigned)g_pal_ring[k].ret, mod, (unsigned)rva,
              (unsigned)g_pal_ring[k].this_, (unsigned)g_pal_ring[k].src,
              (unsigned)g_pal_ring[k].cursor, (unsigned)g_pal_ring[k].len,
              g_pal_ring[k].thr);
  }
}

/* Entry capture for the MSystem skinning/vertex transform pair (0x100BF890 /
 * 0x100BF9B0).  Their faulting object (eax) is rewritten inside the function, so
 * the register context at the fault no longer names the caller's object; the
 * entry registers do. */
#define SREC_ENTRY_RING 8
static struct {
  uint32_t pc, ret, esp, eax, ecx, edx, ebx, esi, edi;
  unsigned thr;
} g_entry_ring[SREC_ENTRY_RING];
static unsigned g_entry_pos, g_entry_len;

void srec_entry_note(cpu_t *c, uint32_t pc) {
  unsigned i = g_entry_pos++ % SREC_ENTRY_RING;
  uint32_t ret_ = 0;
  srec_fault_rd(c, c->esp, &ret_);
  g_entry_ring[i].pc = pc;
  g_entry_ring[i].ret = ret_;
  g_entry_ring[i].esp = c->esp;
  g_entry_ring[i].eax = c->eax;
  g_entry_ring[i].ecx = c->ecx;
  g_entry_ring[i].edx = c->edx;
  g_entry_ring[i].ebx = c->ebx;
  g_entry_ring[i].esi = c->esi;
  g_entry_ring[i].edi = c->edi;
  g_entry_ring[i].thr = srec_current_thread;
  if (g_entry_len < SREC_ENTRY_RING) g_entry_len++;
}

static void srec_entry_ring_dump(cpu_t *c) {
  if (!g_entry_len) return;
  srec_logf("-- last %u calls into the vertex-transform pair (oldest first) --\n",
            g_entry_len);
  for (unsigned i = 0; i < g_entry_len; i++) {
    unsigned k = (g_entry_pos + SREC_ENTRY_RING - g_entry_len + i) % SREC_ENTRY_RING;
    const char *mod;
    uint32_t rva;
    uint32_t obj = g_entry_ring[k].eax, tgt = 0;
    srec_modname(g_entry_ring[k].ret, &mod, &rva);
    srec_logf("   entry pc=%x ret=%x (%s+%x) eax=%x ecx=%x edx=%x ebx=%x "
              "esi=%x edi=%x esp=%x thr=%u\n", (unsigned)g_entry_ring[k].pc,
              (unsigned)g_entry_ring[k].ret, mod, (unsigned)rva,
              (unsigned)obj, (unsigned)g_entry_ring[k].ecx,
              (unsigned)g_entry_ring[k].edx, (unsigned)g_entry_ring[k].ebx,
              (unsigned)g_entry_ring[k].esi, (unsigned)g_entry_ring[k].edi,
              (unsigned)g_entry_ring[k].esp, g_entry_ring[k].thr);
    if (obj < 0x10000u || (uint64_t)obj + 0x10u > c->mem_size) continue;
    /* object[0] = element count, object[0xc] = first element buffer */
    srec_fault_rd(c, obj, &tgt);
    srec_logf("     obj[%x]=%x obj[8]=%x ", (unsigned)obj, (unsigned)tgt,
              (unsigned)0u);
    {
      uint32_t v = 0;
      if (srec_fault_rd(c, obj + 8u, &v)) srec_logf("(=%x) ", (unsigned)v);
      if (srec_fault_rd(c, obj + 0xCu, &v)) {
        srec_logf("obj[c]=%x", (unsigned)v);
        if (v >= 0x10000u && (uint64_t)v + 0x40u <= c->mem_size) {
          unsigned j;
          srec_logf(" ->");
          for (j = 0; j < 16u; j++) {
            uint32_t w = 0;
            if (!srec_fault_rd(c, v + 4u * j, &w)) break;
            srec_logf(" %x", (unsigned)w);
          }
        }
      }
      srec_logf("\n");
    }
  }
}

/* ---- TEMPORARY mesh-index-fault probes: object registry, call site, dump ---- */
#define SREC_MO_MAX 8u
static struct { uint32_t obj, n, f4, f8, fc; } g_mo[SREC_MO_MAX];
static unsigned g_mo_n;
static uint32_t g_mg_obj;

#define SREC_MC_MAX 4u
static struct {
  uint32_t ebp, cont, cvt, crtti, esi, s0, s18, s1c, s20, tab, this_;
  uint32_t o0, o4, o8, oc;
} g_mc[SREC_MC_MAX];
static unsigned g_mc_n, g_mc_pos;
static unsigned g_mg_bad;
static int g_md_done;

static void srec_mesh_dump(cpu_t *c);

static void srec_mesh_obj_note(cpu_t *c) {
  uint32_t obj = c->eax, v = 0xFFFFFFFFu;
  unsigned i;
  g_mg_obj = obj;
  if (obj < 0x10000u) return;
  for (i = 0; i < g_mo_n; i++)
    if (g_mo[i].obj == obj) return;
  if (g_mo_n >= SREC_MO_MAX) return;
  g_mo[g_mo_n].obj = obj;
  g_mo[g_mo_n].n = srec_fault_rd(c, obj, &v) ? v : 0xFFFFFFFFu;
  g_mo[g_mo_n].f4 = srec_fault_rd(c, obj + 4u, &v) ? v : 0xFFFFFFFFu;
  g_mo[g_mo_n].f8 = srec_fault_rd(c, obj + 8u, &v) ? v : 0xFFFFFFFFu;
  g_mo[g_mo_n].fc = srec_fault_rd(c, obj + 0xCu, &v) ? v : 0xFFFFFFFFu;
  srec_logf("mesh-obj #%u: obj=%x [0]=%x [4]=%x [8]=%x [c]=%x vt_code=%u\n",
            g_mo_n, (unsigned)obj, (unsigned)g_mo[g_mo_n].n,
            (unsigned)g_mo[g_mo_n].f4, (unsigned)g_mo[g_mo_n].f8,
            (unsigned)g_mo[g_mo_n].fc,
            srec_hash_lookup(g_mo[g_mo_n].n) ? 1u : 0u);
  {   /* first four index dwords: proves whether k/bit-reversal is sane */
    uint32_t fc = g_mo[g_mo_n].fc, w[4] = {0, 0, 0, 0};
    unsigned j;
    for (j = 0; j < 4u; j++) srec_fault_rd(c, fc + 4u * j, &w[j]);
    srec_logf("  idx0..3: %x %x %x %x\n", (unsigned)w[0], (unsigned)w[1],
              (unsigned)w[2], (unsigned)w[3]);
  }
  g_mo_n++;
}

/* The call site 0x100D30F6 (block 0x100D30E4): this = [[ebp-0x10] +
 * [esi+0x1C]*4 + 0xC] -> [[that]], arg = [[esi]+edi*4].  Record the owner
 * container, its vtable and its RTTI pointer so the class can be named from the
 * retail module image. */
static void srec_mesh_callsite(cpu_t *c) {
  uint32_t cont = 0, cvt = 0, crtti = 0, s0 = 0, s18 = 0, s1c = 0, s20 = 0;
  uint32_t tab = 0, this_ = 0, o0 = 0, o4 = 0, o8 = 0, oc = 0;
  unsigned i;
  srec_fault_rd(c, c->ebp - 0x10u, &cont);
  if (cont >= 0x10000u) {
    srec_fault_rd(c, cont, &cvt);
    if (cvt >= 0x10000u) srec_fault_rd(c, cvt - 4u, &crtti);
  }
  srec_fault_rd(c, c->esi, &s0);
  srec_fault_rd(c, c->esi + 0x18u, &s18);
  srec_fault_rd(c, c->esi + 0x1Cu, &s1c);
  srec_fault_rd(c, c->esi + 0x20u, &s20);
  if (cont >= 0x10000u && s1c < 0x10000u) {
    srec_fault_rd(c, cont + 0xCu + s1c * 4u, &tab);
    if (tab >= 0x10000u) srec_fault_rd(c, tab, &this_);
    if (this_ >= 0x10000u) {
      srec_fault_rd(c, this_, &o0);
      srec_fault_rd(c, this_ + 4u, &o4);
      srec_fault_rd(c, this_ + 8u, &o8);
      srec_fault_rd(c, this_ + 0xCu, &oc);
    }
  }
  i = g_mc_pos++ % SREC_MC_MAX;
  g_mc[i].ebp = c->ebp;  g_mc[i].cont = cont; g_mc[i].cvt = cvt;
  g_mc[i].crtti = crtti; g_mc[i].esi = c->esi; g_mc[i].s0 = s0;
  g_mc[i].s18 = s18;     g_mc[i].s1c = s1c;   g_mc[i].s20 = s20;
  g_mc[i].tab = tab;     g_mc[i].this_ = this_;
  g_mc[i].o0 = o0; g_mc[i].o4 = o4; g_mc[i].o8 = o8; g_mc[i].oc = oc;
  if (g_mc_n < SREC_MC_MAX) g_mc_n++;
  if (g_mc_pos <= 3u)
    srec_logf("mesh-call #%u: ebp=%x cont=%x vt=%x rtti=%x esi=%x s0=%x "
              "s18=%x s1c=%x s20=%x tab=%x this=%x\n",
              g_mc_pos, (unsigned)c->ebp, (unsigned)cont, (unsigned)cvt,
              (unsigned)crtti, (unsigned)c->esi, (unsigned)s0, (unsigned)s18,
              (unsigned)s1c, (unsigned)s20, (unsigned)tab, (unsigned)this_);
}

static void srec_mesh_dump(cpu_t *c) {
  unsigned i, j;
  if (g_md_done) return;
  g_md_done = 1;
  srec_logf("-- mesh block diagnostics (TEMPORARY probe) --\n");
  srec_logf("mesh-watch [%x,%x): stores=%u hdr=%u idx=%u pts=%u oth=%u\n",
            (unsigned)SREC_MW_LO, (unsigned)(SREC_MW_LO + SREC_MW_LEN),
            g_mw_cnt, g_mw_hdr, g_mw_idx, g_mw_pts, g_mw_oth);
  for (i = 0; i < g_mw_firstn && i < 20u; i++) {
    const char *mod; uint32_t rva;
    srec_modname(g_mw_first[i].pc, &mod, &rva);
    srec_logf("  watch-first %u: pc=%x %s+%x off=%x val=%x thr=%u\n",
              i, (unsigned)g_mw_first[i].pc, mod, (unsigned)rva,
              (unsigned)g_mw_first[i].off, (unsigned)g_mw_first[i].val,
              g_mw_first[i].thr);
  }
  {
    unsigned n = g_mw_lastn < SREC_MW_RING ? g_mw_lastn : SREC_MW_RING;
    for (i = 0; i < n; i++) {
      unsigned k = (g_mw_lastn + SREC_MW_RING - n + i) % SREC_MW_RING;
      const char *mod; uint32_t rva;
      srec_modname(g_mw_last[k].pc, &mod, &rva);
      srec_logf("  watch-last %u: pc=%x %s+%x off=%x val=%x thr=%u\n",
                i, (unsigned)g_mw_last[k].pc, mod, (unsigned)rva,
                (unsigned)g_mw_last[k].off, (unsigned)g_mw_last[k].val,
                g_mw_last[k].thr);
    }
  }
  for (i = 0; i < g_mo_n; i++)
    srec_logf("  mesh-obj kept: obj=%x [0]=%x [4]=%x [8]=%x [c]=%x\n",
              (unsigned)g_mo[i].obj, (unsigned)g_mo[i].n,
              (unsigned)g_mo[i].f4, (unsigned)g_mo[i].f8,
              (unsigned)g_mo[i].fc);
  {
    unsigned n = g_mc_n < SREC_MC_MAX ? g_mc_n : SREC_MC_MAX;
    for (i = 0; i < n; i++) {
      unsigned k = (g_mc_pos + SREC_MC_MAX - n + i) % SREC_MC_MAX;
      srec_logf("  mesh-call kept: cont=%x vt=%x rtti=%x esi=%x s0=%x "
                "s18=%x s1c=%x s20=%x tab=%x this=%x [0]=%x [4]=%x "
                "[8]=%x [c]=%x\n",
                (unsigned)g_mc[k].cont, (unsigned)g_mc[k].cvt,
                (unsigned)g_mc[k].crtti, (unsigned)g_mc[k].esi,
                (unsigned)g_mc[k].s0, (unsigned)g_mc[k].s18,
                (unsigned)g_mc[k].s1c, (unsigned)g_mc[k].s20,
                (unsigned)g_mc[k].tab, (unsigned)g_mc[k].this_,
                (unsigned)g_mc[k].o0, (unsigned)g_mc[k].o4,
                (unsigned)g_mc[k].o8, (unsigned)g_mc[k].oc);
    }
  }
  {
    uint32_t obj = g_mg_obj, v = 0, f8 = 0, fc = 0;
    if (obj < 0x10000u) return;
    srec_logf("mesh-obj header %x (vt_code=%u):\n", (unsigned)obj,
              srec_fault_rd(c, obj, &v) ? (srec_hash_lookup(v) ? 1u : 0u) : 0u);
    for (i = 0; i < 0x60u; i += 0x10u) {
      uint32_t w[4] = {0, 0, 0, 0};
      for (j = 0; j < 4u; j++) srec_fault_rd(c, obj + i + 4u * j, &w[j]);
      srec_logf("  [%02x] %x %x %x %x\n", i, (unsigned)w[0], (unsigned)w[1],
                (unsigned)w[2], (unsigned)w[3]);
    }
    srec_fault_rd(c, obj + 8u, &f8);
    srec_fault_rd(c, obj + 0xCu, &fc);
    srec_logf("mesh-obj [8]=%x buffer:\n", (unsigned)f8);
    for (i = 0; i < 0x80u; i += 0x10u) {
      uint32_t w[4] = {0, 0, 0, 0};
      for (j = 0; j < 4u; j++) srec_fault_rd(c, f8 + i + 4u * j, &w[j]);
      srec_logf("  +%03x %x %x %x %x\n", i, (unsigned)w[0], (unsigned)w[1],
                (unsigned)w[2], (unsigned)w[3]);
    }
    srec_logf("mesh-obj [c]=%x buffer (0x200 bytes):\n", (unsigned)fc);
    for (i = 0; i < 0x200u; i += 0x20u) {
      uint32_t w[8] = {0, 0, 0, 0, 0, 0, 0, 0};
      for (j = 0; j < 8u; j++) srec_fault_rd(c, fc + i + 4u * j, &w[j]);
      srec_logf("  +%03x %x %x %x %x %x %x %x %x\n", i, (unsigned)w[0],
                (unsigned)w[1], (unsigned)w[2], (unsigned)w[3], (unsigned)w[4],
                (unsigned)w[5], (unsigned)w[6], (unsigned)w[7]);
    }
  }
}

/* Loop head of f_msystem_bf890: clamp absurd indices so the rest of the load
 * can be observed (SREC_MESH_GUARD). */
static void srec_mesh_index_guard(cpu_t *c) {
#if SREC_MESH_GUARD
  uint32_t v[4]; unsigned i; int bad = 0;
  for (i = 0; i < 4u; i++) {
    v[i] = 0;
    if (!srec_fault_rd(c, c->esi + i * 4u, &v[i])) bad = 1;
    else if ((v[i] >> 16) != 0u) bad = 1;
  }
  if (!bad) return;
  g_mg_bad++;
  if (g_mg_bad <= 4u || (g_mg_bad & 0x3FFFu) == 0u) {
    srec_logf("mesh-index-guard #%u: obj=%x esi=%x idx=%x %x %x %x eax=%x "
              "edx=%x ecx=%x thr=%u\n", g_mg_bad, (unsigned)g_mg_obj,
              (unsigned)c->esi, (unsigned)v[0], (unsigned)v[1], (unsigned)v[2],
              (unsigned)v[3], (unsigned)c->eax, (unsigned)c->edx,
              (unsigned)c->ecx, srec_current_thread);
    srec_mesh_dump(c);
  }
  for (i = 0; i < 4u; i++) store32(c, c->esi + i * 4u, 0u);
#else
  (void)c;
#endif
}

static void srec_fault_stack(cpu_t *c) {
  uint32_t ebp = c->ebp;
  unsigned i;
  srec_logf("fault ebp-chain: frame: [ebp]=next [ebp+4]=ret (outer->inner)\n");
  for (i = 0; i < 10u; i++) {
    uint32_t next = 0, ret = 0;
    const char *mod;
    uint32_t rva;
    if (ebp < 0x10000u || (uint64_t)ebp + 8u > c->mem_size) {
      srec_logf("  frame %u: ebp=%x unreadable, stop\n", i, (unsigned)ebp);
      break;
    }
    if (!srec_fault_rd(c, ebp, &next) || !srec_fault_rd(c, ebp + 4u, &ret))
      break;
    srec_modname(ret, &mod, &rva);
    srec_logf("  frame %u: ebp=%x next=%x ret=%x  %s+%x\n", i, (unsigned)ebp,
              (unsigned)next, (unsigned)ret, mod, (unsigned)rva);
    /* the caller's pushed arguments sit above the return address */
    if ((uint64_t)ebp + 0x14u <= c->mem_size) {
      uint32_t a0 = 0, a1 = 0, a2 = 0;
      srec_fault_rd(c, ebp + 8u, &a0);
      srec_fault_rd(c, ebp + 0xCu, &a1);
      srec_fault_rd(c, ebp + 0x10u, &a2);
      srec_logf("  frame %u: args [ebp+8]=%x [ebp+c]=%x [ebp+10]=%x\n", i,
                (unsigned)a0, (unsigned)a1, (unsigned)a2);
    }
    /* the stack grows down, so the caller's frame pointer is above ours */
    if (next <= ebp || (uint64_t)next + 8u > c->mem_size) break;
    ebp = next;
  }
  /* innermost pending guest call: the exact call site into the running block */
  {
    unsigned n = srec_shadow_depth();
    srec_logf("fault shadow depth=%u\n", n);
  }
  srec_shadow_dump("fault");
  srec_fault_stack_scan(c);
  srec_pal_ring_dump();
  srec_entry_ring_dump(c);
  srec_mesh_dump(c);
  srec_hist_dump();
}

static int guest_fault(cpu_t *c, uint32_t a, const char *what) {
  /* FAULT CAP (docs/evidence/level_render.md): a single bad pointer used to be
   * re-faulted millions of times (the block keeps running on the worker thread),
   * which once produced ~4.8 GB of log.  Log each unique faulting pc once, then
   * every 100000th repeat at most, and keep halt set so the dispatch returns. */
  static uint32_t seen_pc[32];
  static unsigned n_seen, n_faults;
  static int in_fault;
  unsigned i, known = 0;
  if (in_fault) {          /* a diagnostic read faulted: never recurse */
    srec_halt_reason = what;
    c->halt = 1;
    return 0;
  }
  n_faults++;
  for (i = 0; i < n_seen; i++) {
    if (seen_pc[i] == c->pc) { known = 1; break; }
  }
  if (!known && n_seen < 32u) {
    seen_pc[n_seen++] = c->pc;
    in_fault = 1;
    srec_logf("guest fault (%s) at %x pc=%x (fault #%u, unique pc #%u)\n",
              what, (unsigned)a, (unsigned)c->pc, n_faults, n_seen);
    /* first time this pc faults: dump the register context so the bad pointer
     * can be traced to the field/loader step that produced it. */
    {
      uint32_t this_ = c->ecx;
      uint32_t cur = (this_ >= 0x10000u && this_ < 0x50000000u)
                         ? (uint32_t)load32(c, this_) : 0u;
      srec_logf("guest fault regs: eax=%x ebx=%x ecx=%x edx=%x esi=%x edi=%x "
                "ebp=%x esp=%x ret=%x [ecx]=%x\n", (unsigned)c->eax,
                (unsigned)c->ebx, (unsigned)this_, (unsigned)c->edx,
                (unsigned)c->esi, (unsigned)c->edi, (unsigned)c->ebp,
                (unsigned)c->esp,
                (unsigned)(((uint64_t)c->esp + 4u <= c->mem_size)
                               ? (uint32_t)load32(c, c->esp) : 0u),
                (unsigned)cur);
      /* also dump the object the decoder was called on (eax = this) and the
       * object that looks like its owner: this is where the garbage cursor /
       * size comes from. */
      {
        uint32_t obj = c->eax;
        if (obj >= 0x10000u && obj < 0x50000000u) {
          unsigned k;
          for (k = 0; k < 16u; k++)
            srec_logf("guest fault obj[%02x]=%x\n", 4u * k,
                      (unsigned)(((uint64_t)obj + 4u * k + 4u <= c->mem_size)
                                     ? (uint32_t)load32(c, obj + 4u * k) : 0u));
        }
      }
      /* who called into the faulting block: EBP chain (module+RVA) plus the
       * shadow stack for the exact innermost call site, plus the last
       * dispatches.  The plain `ret=` above is only [esp] and is unreliable. */
      srec_fault_stack(c);
      in_fault = 0;
    }
  } else if ((n_faults % 100000u) == 0u) {
    srec_logf("guest fault (%s) at %x pc=%x (fault #%u, throttled)\n",
              what, (unsigned)a, (unsigned)c->pc, n_faults);
  }
  srec_halt_reason = what;
  c->halt = 1;
  return 0;
}

int32_t load32(cpu_t *c, uint32_t a) {
  uint32_t b;
  if (((uint64_t)a + 4) > c->mem_size) return guest_fault(c, a, "ld32"), 0;
  memcpy(&b, c->mem + a, 4);
  return (int32_t)b;
}
uint16_t load16(cpu_t *c, uint32_t a) {
  uint16_t b;
  if (((uint64_t)a + 2) > c->mem_size) return guest_fault(c, a, "ld16"), 0;
  memcpy(&b, c->mem + a, 2);
  return (uint16_t)b;          /* unsigned: extension is the instruction's job */
}
uint8_t load8(cpu_t *c, uint32_t a) {
  if (a >= c->mem_size) return guest_fault(c, a, "ld8"), 0;
  return (uint8_t)c->mem[a];   /* unsigned: extension is the instruction's job */
}
void store32(cpu_t *c, uint32_t a, uint32_t v) {
  if (((uint64_t)a + 4) > c->mem_size) { guest_fault(c, a, "st32"); return; }
  srec_meshw(c, a, v);                 /* TEMPORARY mesh-fault probe */
  memcpy(c->mem + a, &v, 4);
}
void store16(cpu_t *c, uint32_t a, uint16_t v) {
  if (((uint64_t)a + 2) > c->mem_size) { guest_fault(c, a, "st16"); return; }
  srec_meshw(c, a, v);                 /* TEMPORARY mesh-fault probe */
  memcpy(c->mem + a, &v, 2);
}
void store8(cpu_t *c, uint32_t a, uint8_t v) {
  if (a >= c->mem_size) { guest_fault(c, a, "st8"); return; }
  srec_meshw(c, a, v);                 /* TEMPORARY mesh-fault probe */
  c->mem[a] = v;
}

static uint8_t parity(uint32_t v) {
  uint32_t h = v ^ (v >> 4); h ^= h >> 2; h ^= h >> 1;
  return (uint8_t)((h & 1) ^ 1);
}

void set_flags_result(cpu_t *c, uint32_t a, uint32_t b, uint32_t r, int bits,
                      int op) {
  uint32_t m = bits >= 32 ? 0xFFFFFFFFu : ((1u << bits) - 1u);
  a &= m; b &= m; r &= m;
  switch (op) {
    case OP_F_ADD:
      c->cf = (r < a); c->of = (((a ^ r) & (b ^ r)) >> (bits - 1)) & 1;
      c->af = ((a ^ b ^ r) >> 4) & 1; break;
    case OP_F_SUB:
      /* The translated form of `sbb a,b` computes r = a - (b + CF) itself, but
       * hands only (a,b,r) to this helper, so CF must be derived from the
       * result: for any subtraction a - b - carry_in the borrow-out is exactly
       * (r > a) -- which reduces to the usual (a < b) when carry_in == 0 and is
       * also right when it is 1.  Using (a < b) here silently dropped the
       * borrow across chained `sbb`s, and MCCDyn's MRTC string Compare
       * (0x1200a1de/0x1200a1e0: `sbb eax,eax; sbb eax,-1`) then returned
       * "equal" for a proper prefix instead of "less". */
      c->cf = (r > a); c->of = (((a ^ b) & (a ^ r)) >> (bits - 1)) & 1;
      c->af = ((a ^ b ^ r) >> 4) & 1; break;
    default: /* logic */
      c->cf = 0; c->of = 0; c->af = 0; break;
  }
  c->zf = (r == 0); c->sf = (r >> (bits - 1)) & 1;
  c->pf = parity(r & 0xFF);
}

/* shifts: code 0..6 = rol ror rcl rcr shl shr sar */
/* Shifts and rotates.
 *
 * ISA rules this implements (Intel SDM SHL/SHR/SAR/ROL/ROR/RCL/RCR):
 *  - the count is masked to 5 bits for every operand size (`count &= 31`), and a
 *    masked count of 0 leaves the destination AND the flags unchanged;
 *  - CF is the last bit shifted/rotated out;
 *  - OF is architecturally defined only for a 1-bit shift/rotate; for SHL/SHR it
 *    is MSB(result) XOR CF (SHL) or MSB of the original operand (SHR), for
 *    ROL/RCL it is MSB(result) XOR CF, for ROR/RCR MSB(result) XOR bit MSB-1 of
 *    the result.  For any other count OF is undefined and is left untouched.
 *
 * audit A03 (bit 2) covers the flag authorship fixes below; with the bit set the
 * old code runs unchanged.  The old code had a real UB in the SHL case: for an
 * 8/16-bit operand with count > width it computed `v >> (bits - count)` with a
 * negative (wrapped) shift count, which is undefined in C and therefore differs
 * between the x86-64 host (count & 31) and arm64 (count & 63). */
uint32_t shift_op(cpu_t *c, int code, uint32_t v, uint32_t count, int bits) {
  uint32_t mask = bits >= 32 ? 0xFFFFFFFFu : ((1u << bits) - 1u);
  v &= mask;
  count &= 31;
  if (count == 0) return v;
  switch (code) {
    case 4: { /* shl */
      uint32_t r = (v << count) & mask;
      if (!SREC_AUDIT_OLD(2)) {
        /* CF = the last bit shifted out: bit (width-count) while count < width,
         * bit 0 when count == width, 0 when the whole operand was shifted out. */
        if (count < (uint32_t)bits) c->cf = (v >> (bits - count)) & 1;
        else if (count == (uint32_t)bits) c->cf = v & 1;
        else c->cf = 0;
        if (count == 1) c->of = ((r >> (bits - 1)) ^ c->cf) & 1;
      } else {
        c->cf = (v >> (bits - count)) & 1;
        if (bits == 32) c->of = ((r >> 31) ^ c->cf) & 1;
      }
      c->zf = (r == 0); c->sf = (r >> (bits - 1)) & 1;
      return r; }
    case 5: { /* shr */
      uint32_t r = (v >> count);
      if (!SREC_AUDIT_OLD(2)) {
        /* CF = last bit shifted out (always <= 31 here, and 0 once the operand
         * is exhausted); OF is defined for count == 1 only. */
        c->cf = (v >> (count - 1)) & 1;
        if (count == 1) c->of = (v >> (bits - 1)) & 1;
      } else {
        c->cf = (v >> (count - 1)) & 1;
        if (bits == 32) c->of = (v >> 31) & 1;
      }
      c->zf = (r == 0); c->sf = (r >> (bits - 1)) & 1;
      return r; }
    case 6: { /* sar */
      int32_t sv = bits == 32 ? (int32_t)v
                              : (int32_t)(v << (32 - bits)) >> (32 - bits);
      int32_t r = sv >> count;
      c->cf = (uint32_t)(sv >> (count - 1)) & 1;
      c->zf = (r == 0); c->sf = (uint32_t)r >> 31;
      c->of = 0;
      return (uint32_t)r & mask; }
    case 0: { /* rol */
      count %= bits;
      uint32_t r = count ? (((v << count) | (v >> (bits - count))) & mask) : v;
      c->cf = r & 1;
      /* audit A03: OF is defined for a 1-bit rotate = MSB(result) XOR CF. */
      if (!SREC_AUDIT_OLD(2) && count == 1)
        c->of = ((r >> (bits - 1)) ^ c->cf) & 1;
      return r; }
    case 1: { /* ror */
      count %= bits;
      uint32_t r = count ? (((v >> count) | (v << (bits - count))) & mask) : v;
      c->cf = (r >> (bits - 1)) & 1;
      /* audit A03: OF for a 1-bit rotate = MSB(result) XOR bit MSB-1. */
      if (!SREC_AUDIT_OLD(2) && count == 1)
        c->of = ((r >> (bits - 1)) ^ ((r >> (bits - 2)) & 1)) & 1;
      return r; }
    default: /* rcl/rcr: rotate through carry */
      count %= (bits + 1);
      {
        uint32_t r = v;
        for (uint32_t i = 0; i < count; i++) {
          if (code == 2) { /* rcl */
            uint32_t nc = (r >> (bits - 1)) & 1;
            r = ((r << 1) | c->cf) & mask;
            c->cf = nc;
          } else { /* rcr */
            uint32_t nc = r & 1;
            r = (r >> 1) | (c->cf ? (1u << (bits - 1)) : 0u);
            c->cf = nc;
          }
        }
        /* audit A03: OF for RCL = MSB(result) XOR CF, for RCR = MSB(result)
         * XOR bit MSB-1 of the result.  Known limitation kept deliberately:
         * count % (width+1) == 0 with a non-zero masked count leaves CF as it
         * was (RCL/RCR do not define that case). */
        if (!SREC_AUDIT_OLD(2) && count == 1) {
          if (code == 2) c->of = ((r >> (bits - 1)) ^ c->cf) & 1;
          else c->of = ((r >> (bits - 1)) ^ ((r >> (bits - 2)) & 1)) & 1;
        }
        return r;
      }
  }
}

void sahf_flags(cpu_t *c) {
  uint32_t f = (c->eax >> 8) & 0xFFu;
  c->cf = f & 1; c->pf = (f >> 2) & 1; c->af = (f >> 4) & 1;
  c->zf = (f >> 6) & 1; c->sf = (f >> 7) & 1;
}

void lahf_flags(cpu_t *c) {
  uint32_t f = 2u | (c->cf & 1) | ((c->pf & 1) << 2) | ((c->af & 1) << 4) |
               ((c->zf & 1) << 6) | ((c->sf & 1) << 7);
  c->eax = (c->eax & 0xFFFF00FFu) | (f << 8);
}

/* -------------------------------------------------------------- dispatcher */
extern const srec_fn_entry g_funcs[];
extern const unsigned g_func_count;
/* import thunks live in generated code (imports_gen.c) */
extern const srec_thunk_entry g_thunks[];
extern const unsigned g_thunk_count;

#define SREC_THUNK_LO 0x00E00000u
#define SREC_THUNK_STRIDE 16u

/* Runtime-registered thunks (port/extthunk).  These stay NULL unless that layer
 * is linked *and* it has installed itself, so this file keeps working unchanged
 * for every build that does not use the extension bridge. */
int (*srec_ext_is_thunk)(uint32_t pc);
void (*srec_ext_invoke_thunk)(cpu_t *c, uint32_t pc);

static int dispatch_thunk(cpu_t *cpu, uint32_t pc) {
  unsigned idx;
  if (g_thunk_count == 0) return 0;
  if (pc < SREC_THUNK_LO) return 0;
  /* perf-agent: the import-thunk table is dense with a fixed 16-byte stride
   * (g_thunks[i].addr == SREC_THUNK_LO + 16*i), so the table index is a shift;
   * the old code binary-searched all 451 entries on every call/return. */
  if (pc >= SREC_THUNK_LO + g_thunk_count * SREC_THUNK_STRIDE) return 0;
  idx = (pc - SREC_THUNK_LO) >> 4;
  if (g_thunks[idx].addr != pc) return 0;
  g_thunks[idx].fn(cpu);
  return 1;
}

/* ------------------------------------------------------------------ thunks */
int srec_is_thunk(uint32_t pc) {
  /* perf-agent: O(1) instead of a binary search; called for every guest call
   * (SREC_DO_CALL) and for direct dispatch into the thunk range. */
  if (pc < SREC_THUNK_LO) return 0;
  if (g_thunk_count != 0 &&
      pc < SREC_THUNK_LO + g_thunk_count * SREC_THUNK_STRIDE) {
    unsigned idx = (pc - SREC_THUNK_LO) >> 4;
    return g_thunks[idx].addr == pc;
  }
  /* run-time thunks (port/extthunk) live in their own 0xF00000.. arena */
  if (pc >= 0x00F00000u && pc < 0x01000000u &&
      srec_ext_is_thunk && srec_ext_is_thunk(pc)) return 1;
  return 0;
}

static const char *thunk_name(uint32_t pc);

/* Last import calls: names, return addresses and stack pointers.  A bad jump usually
 * follows one specific call, and the ring names it. */
#define SREC_CALL_RING 16
static struct { uint32_t pc, ret, esp; } g_call_ring[SREC_CALL_RING];
static unsigned g_call_pos, g_call_len;

static void srec_call_ring_push(uint32_t pc, uint32_t ret, uint32_t esp) {
  g_call_ring[g_call_pos].pc = pc;
  g_call_ring[g_call_pos].ret = ret;
  g_call_ring[g_call_pos].esp = esp;
  g_call_pos = (g_call_pos + 1) % SREC_CALL_RING;
  if (g_call_len < SREC_CALL_RING) g_call_len++;
}

static void srec_call_ring_dump(void) {
  srec_logf("-- last %u import calls (oldest first) --\n", g_call_len);
  for (unsigned i = 0; i < g_call_len; i++) {
    unsigned k = (g_call_pos + SREC_CALL_RING - g_call_len + i) % SREC_CALL_RING;
    srec_logf("   call %s ret=%x esp=%x\n", thunk_name(g_call_ring[k].pc),
              (unsigned)g_call_ring[k].ret, (unsigned)g_call_ring[k].esp);
  }
}


/* Which import thunk each guest thread is currently inside (0 = none).  Printed with the trail so
 * a mostly-idle process can be explained: the last shim entered is the one that blocks. */
static uint32_t g_in_thunk[8];
uint32_t srec_cur_pc[8];          /* block each guest thread is executing */
cpu_t *srec_cur_cpu[8];           /* cpu record of each guest thread (for samples) */
unsigned srec_guest_tid[8];       /* host thread id of each guest thread */

void srec_set_thread_tid(unsigned guest, unsigned tid) {
  if (guest < 8u) srec_guest_tid[guest] = tid;
}

int srec_guest_of_tid(unsigned tid) {
  for (unsigned i = 0; i < 8u; i++)
    if (srec_guest_tid[i] && srec_guest_tid[i] == tid) return (int)i;
  return -1;
}
volatile unsigned long long g_walk_count;   /* iterations of the compare loop */

void srec_watchdog_tick(void);


/* ------------------------------------------------------- per-thread call ring
 * The single ring mixed all threads together, and the marker approach was worse: a "state" flag
 * goes stale whenever a shim returns through SEH.  History cannot.
 */
#define RING_N 12
static uint32_t g_ring_pc[8][RING_N];
static uint32_t g_ring_ret[8][RING_N];
static unsigned g_ring_pos[8];

static void ring_push(uint32_t pc, uint32_t ret) {
  unsigned t = srec_current_thread & 7u;
  unsigned i = g_ring_pos[t]++ % RING_N;
  g_ring_pc[t][i] = pc;
  g_ring_ret[t][i] = ret;
}

void srec_watchdog_rings(void) {
  for (unsigned t = 0; t < 8u; t++) {
    if (!g_ring_pos[t]) continue;
    srec_logf("watchdog: thread %u last imports:", t);
    for (unsigned k = 0; k < 5u && k < g_ring_pos[t]; k++) {
      unsigned i = (g_ring_pos[t] + RING_N - 1u - k) % RING_N;
      srec_logf(" %s@%x", thunk_name(g_ring_pc[t][i]), (unsigned)g_ring_ret[t][i]);
    }
    srec_logf("\n");
  }
}

/* Live view of the engine's own console: the full heap scan finds the console
 * text buffer; after that only the 64 KiB page holding it is re-scanned every
 * ~5 s and only NEW error-like lines are logged.  That is how progress (or the
 * next failure) becomes visible without flooding logcat. */
static uint32_t g_console_page;      /* guest address of the watched 64 KiB page */
static char g_console_seen[640][96];
static unsigned g_console_seen_n;

static int console_streq(const char *a, const char *b) {
  while (*a && *a == *b) { a++; b++; }
  return *a == *b;
}

static int console_wanted(const char *s) {
  static const char *keys[] = {"rror",   "nvalid", "texture", "XTC",  "issing",
                               "ailed",  "annot",  "No ",     "not ", "Failed",
                               "oading", "oaded",  "WARNING"};
  for (unsigned k = 0; k < sizeof keys / sizeof keys[0]; k++) {
    const char *p = s;
    while (*p) {
      const char *q = keys[k];
      const char *r = p;
      while (*q && *r == *q) { r++; q++; }
      if (!*q) return 1;
      p++;
    }
  }
  return 0;
}

static void console_scan_page(uint32_t base, uint32_t len, int remember) {
  extern unsigned char *srec_guest_mem;
  extern uint32_t srec_guest_mem_size;
  unsigned char *mem = srec_guest_mem;
  uint32_t memsz = srec_guest_mem_size;
  if ((!mem || !memsz) && g_cpu && g_cpu->mem) {
    mem = g_cpu->mem;
    memsz = g_cpu->mem_size;
  }
  if (!mem || base + len > memsz) return;
  {
    const unsigned char *p = mem + base;
    uint32_t i = 0;
    while (i + 16u < len) {
      if (p[i] >= 32 && p[i] < 127) {
        uint32_t j = i;
        while (j < len && p[j] >= 32 && p[j] < 127) j++;
        if (j - i >= 10u) {
          char buf[96];
          uint32_t n = j - i < sizeof buf - 1 ? j - i : sizeof buf - 1;
          unsigned k;
          for (k = 0; k < n; k++) buf[k] = (char)p[i + k];
          buf[n] = 0;
          /* The console page is recognised by the error/progress keywords, not by
           * length: other heap pages hold environment strings and script builtins
           * ("floor(...)"), which must not capture the watcher. */
          if (console_wanted(buf) ||
              (g_console_page && base == g_console_page && n >= 16u)) {
            int seen = 0;
            for (k = 0; k < g_console_seen_n; k++)
              if (console_streq(g_console_seen[k], buf)) { seen = 1; break; }
            if (!seen && g_console_seen_n < 640u) {
              unsigned m;
              for (m = 0; m + 1 < sizeof g_console_seen[0]; m++) {
                g_console_seen[g_console_seen_n][m] = buf[m];
                if (!buf[m]) break;
              }
              g_console_seen_n++;
              srec_logf("console @%x: %s\n", (unsigned)(base + i), buf);
              /* SREC_ACT_SPAWN mode 2: the client world's precache note marks
               * the end of the level load; fire the spawn experiment then. */
              if (srec_act_spawn == 2) {
                const char *q = buf;
                while (*q) {
                  const char *a = q;
                  const char *b = "Precache_Perform";
                  while (*a && *b && *a == *b) { a++; b++; }
                  if (!*b) { g_act_load_done = 1; break; }
                  q++;
                }
              }
              if (remember && console_wanted(buf) && !g_console_page)
                g_console_page = base;
            }
          }
        }
        i = j;
      } else {
        i++;
      }
    }
  }
}

void srec_console_watch_init(void) {
  static int done;
  if (done) return;
  done = 1;
  srec_logf("console: scanning guest heap for the engine console\n");
  for (uint32_t base = 0x40000000u; base + 0x100000u <= 0x50000000u;
       base += 0x100000u)
    console_scan_page(base, 0x100000u, 1);
  srec_logf("console: watching page 0x%x (%u lines so far)\n",
            (unsigned)g_console_page, g_console_seen_n);
}

void srec_console_watch_tick(void) {
  /* Scan the whole guest heap, not just one page: the console ring can move and
   * the first keyword hit of the initial scan is not necessarily the console
   * buffer.  Only NEW keyword lines are logged, capped, so this stays cheap in
   * output (the scan itself is ~256 MiB every ~5 s, acceptable for a probe).
   * Six ticks cover start-up, the world attempt, the front end and a late stall. */
  static int ticks;
  if (ticks >= 6) return;
  ticks++;
  srec_logf("console: tick %d (scan)\n", ticks);
  for (uint32_t base = 0x40000000u; base + 0x100000u <= 0x50000000u;
       base += 0x100000u)
    console_scan_page(base, 0x100000u, 0);
}

/* ---- old one-shot heap string scan (superseded by the watcher above) ---- */
void srec_heap_strings(const char *why) {
  static int done;
  extern unsigned char *srec_guest_mem;
  extern uint32_t srec_guest_mem_size;
  unsigned char *mem = srec_guest_mem;
  uint32_t memsz = srec_guest_mem_size;
  static const char *keys[] = {"rror", "nvalid", "exture", "XTC", "issing",
                               "ailed", "annot", "No ",    "not ",  "Failed"};
  unsigned hits = 0;
  if ((!mem || !memsz) && g_cpu && g_cpu->mem) {
    mem = g_cpu->mem;                 /* the Android layer keeps it in cpu_t */
    memsz = g_cpu->mem_size;
  }
  if (done || !mem) return;
  done = 1;
  srec_logf("heapstrings: scanning guest heap (%s)\n", why ? why : "-");
  for (uint32_t base = 0x40000000u; base + 0x100000u <= 0x50000000u &&
                                    base + 0x100000u <= memsz;
       base += 0x100000u) {
    const unsigned char *p = mem + base;
    uint32_t i = 0;
    while (i + 16u < 0x100000u) {
      if (p[i] >= 32 && p[i] < 127) {
        uint32_t j = i;
        while (j < 0x100000u && p[j] >= 32 && p[j] < 127) j++;
        if (j - i >= 10u) {
          unsigned k, matched = 0;
          char buf[160];
          uint32_t n = j - i < sizeof buf - 1 ? j - i : sizeof buf - 1;
          for (k = 0; k < n; k++) buf[k] = (char)p[i + k];
          buf[n] = 0;
          for (k = 0; k < sizeof keys / sizeof keys[0]; k++) {
            const char *s = buf, *q;
            while (*s && !matched) {
              q = keys[k];
              while (*q && *s == *q) { s++; q++; }
              if (!*q) matched = 1;
              else s++;
            }
            if (matched) break;
          }
          if (matched && hits < 120u) {
            hits++;
            srec_logf("heapstr @%x: %s\n", (unsigned)(base + i), buf);
          }
        }
        i = j;
      } else {
        i++;
      }
    }
  }
  srec_logf("heapstrings: %u hit(s)\n", hits);
}

/* Sampling hook for the loading-stall probe: where each guest thread is right now.
 * srec_cur_pc is indexed by cpu->tid, so unlike the import ring it is not skewed by
 * the shared srec_current_thread value.  A PC is a block start: map it to f_<module>
 * in port/srec/out_arm64/*.c (every block carries its start address as a comment). */
void srec_thread_sample(void) {
  for (unsigned t = 0; t < 8u; t++) {
    uint32_t pc = srec_cur_pc[t];
    cpu_t *c = srec_cur_cpu[t];
    if (!pc) continue;
    if (g_in_thunk[t])
      srec_logf("sample: thread %u pc=%x in_thunk=%s\n", t, (unsigned)pc,
                thunk_name(g_in_thunk[t]));
    else
      srec_logf("sample: thread %u pc=%x\n", t, (unsigned)pc);
    /* The guest stack is the ground truth for the call chain (the shadow stack
     * is a reconstruction).  Dump the top 512 dwords; the analysis keeps the
     * values that are block starts (port/work/stack_chain.py). */
    if (c && c->mem && c->esp && c->esp < c->mem_size) {
      srec_logf("gstack: thread %u esp=%x words:", t, (unsigned)c->esp);
      for (unsigned k = 0; k < 512u; k += 8u)
        srec_logf(" %x %x %x %x %x %x %x %x",
                  (unsigned)srec_dbg_rd(c, c->esp + 4u * k),
                  (unsigned)srec_dbg_rd(c, c->esp + 4u * (k + 1)),
                  (unsigned)srec_dbg_rd(c, c->esp + 4u * (k + 2)),
                  (unsigned)srec_dbg_rd(c, c->esp + 4u * (k + 3)),
                  (unsigned)srec_dbg_rd(c, c->esp + 4u * (k + 4)),
                  (unsigned)srec_dbg_rd(c, c->esp + 4u * (k + 5)),
                  (unsigned)srec_dbg_rd(c, c->esp + 4u * (k + 6)),
                  (unsigned)srec_dbg_rd(c, c->esp + 4u * (k + 7)));
      srec_logf("\n");
    }
  }
}

void srec_invoke_thunk(cpu_t *c, uint32_t pc) {
  g_in_thunk[c->tid & 7u] = pc;
  ring_push(pc, (uint32_t)load32(c, c->esp));
  srec_call_ring_push(pc, (uint32_t)load32(c, c->esp), c->esp);
  /* run-time thunk: the registered shim runs instead of a generated
   * trampoline, and it pops its own arguments and return address */
  if (srec_ext_invoke_thunk && srec_ext_is_thunk && srec_ext_is_thunk(pc)) {
    srec_ext_invoke_thunk(c, pc);
    /* the ext layer returns by writing cpu->pc itself; pop the shadow entry
     * here too - without this every external-thunk call leaked one shadow
     * entry (the dump showed depth 2135, i.e. the call/ret reconstruction was
     * no longer usable for fault analysis). */
    srec_shadow_pop();
    g_in_thunk[c->tid & 7u] = 0u;
    return;
  }
  /* the shim returns by writing cpu->pc itself, so the shadow entry is popped here */
  srec_shadow_pop();
  if ((srec_trace & 1) && srec_trace_import_budget) {
    srec_trace_import_budget--;
    srec_logf("  call %s (esp=%x ret=%x)\n", thunk_name(pc), (unsigned)c->esp,
              (unsigned)load32(c, c->esp));
  }
  {
    unsigned idx;
    if (pc < SREC_THUNK_LO) { g_in_thunk[c->tid & 7u] = 0u; return; }
    idx = (pc - SREC_THUNK_LO) >> 4;
    if (idx < g_thunk_count && g_thunks[idx].addr == pc) {
      uint64_t pf_th0 = srec_perf_thunk_begin();
      g_thunks[idx].fn(c);
      srec_perf_thunk_end((int)idx, pf_th0);
    }
  }
  g_in_thunk[c->tid & 7u] = 0u;
}

/* ------------------------------------------------------- developer probes
 * Print guest state when the dispatcher reaches selected guest addresses.
 * Bring-up aid for the MRTC object-manager / registry hand-off: it names the
 * registry object each module uses and the value its "SYSTEM" lookup returns.
 * Temporary diagnostic; set SREC_PROBES to 0 to compile it out again (only the
 * runtime unit rebuilds, so build_fast.py stays at ~1 min).
 */
/* #define SREC_PROBES 1 */
#ifdef SREC_PROBES
/* Dump a NUL-terminated guest string, or the raw dword when it is not memory. */
static void srec_probe_str(cpu_t *c, const char *what, uint32_t a) {
  char buf[72];
  unsigned i = 0;
  if (a < 0x1000u || a >= c->mem_size) {
    srec_logf("   %s=%x (not guest memory)\n", what, (unsigned)a);
    return;
  }
  while (i + 1 < sizeof buf) {
    unsigned ch = (unsigned char)load8(c, a + i);
    if (!ch) break;
    buf[i++] = (ch >= 0x20u && ch < 0x7fu) ? (char)ch : '.';
  }
  buf[i] = 0;
  srec_logf("   %s=%x \"%s\"\n", what, (unsigned)a, buf);
}

/* Bounds-checked dword dump of a guest object. */
static int srec_probe_ok(cpu_t *c, uint32_t a, unsigned n) {
  return a >= 0x1000u && a < c->mem_size && n <= c->mem_size - a;
}

static void srec_probe_dump(cpu_t *c, const char *what, uint32_t o, unsigned n) {
  if (!o) { srec_logf("   %s: null\n", what); return; }
  if (!srec_probe_ok(c, o, n)) {
    srec_logf("   %s=%x (not guest memory)\n", what, (unsigned)o);
    return;
  }
  for (unsigned i = 0; i < n; i += 4)
    srec_logf("   %s[%x]=%08x\n", what, i, (unsigned)load32(c, o + i));
}

/* The MRTC ordered map stores its key in an embedded object at node+0xc and
 * hands out the narrow character pointer through vtable slot +0x20, whose body
 * (0x1200b1ca) is:  p = [keyobj+4]; if (!p) 0; if (word[p] & 0xa000) 0; else
 * p+2.  Mirroring that here lets a probe name a node from the log alone. */
static uint32_t srec_probe_key(cpu_t *c, uint32_t node) {
  uint32_t p;
  if (!srec_probe_ok(c, node, 0x20)) return 0;
  p = (uint32_t)load32(c, node + 0x10u);
  if (!srec_probe_ok(c, p, 4)) return 0;
  if ((unsigned)load16(c, p) & 0xa000u) return 0;
  return p + 2u;
}

/* True when a guest C string starts with "SYSTEM" -- the registry key family
 * this investigation cares about, so the map walk probes can stay quiet for
 * every other map user in the engine. */
static int srec_probe_system(cpu_t *c, uint32_t a) {
  if (!srec_probe_ok(c, a, 7)) return 0;
  return (uint32_t)load32(c, a) == 0x54535953u      /* "SYST" */
         && (unsigned)load16(c, a + 4u) == 0x4d45u; /* "EM" */
}

/* Depth-first dump of an MRTC map subtree: child links, parent link and key. */
static void srec_probe_tree(cpu_t *c, uint32_t n, int depth) {
  uint32_t left, right, key;
  if (!n || depth > 6 || !srec_probe_ok(c, n, 0x24)) return;
  left = (uint32_t)load32(c, n + 0x18u);
  right = (uint32_t)load32(c, n + 0x1cu);
  key = srec_probe_key(c, n);
  srec_logf("PROBE   tree[%d] node=%x l=%x r=%x p=%x key=%x\n", depth,
            (unsigned)n, (unsigned)left, (unsigned)right,
            (unsigned)load32(c, n + 0x20u), (unsigned)key);
  if (key) srec_probe_str(c, "        key", key);
  srec_probe_tree(c, left, depth + 1);
  srec_probe_tree(c, right, depth + 1);
}

/* Dump the registry map reachable from a module's object-manager global. */
static void srec_probe_regtree(cpu_t *c, const char *who, uint32_t gm) {
  uint32_t om = (uint32_t)load32(c, gm);
  uint32_t map;
  if (!srec_probe_ok(c, om, 0x24)) {
    srec_logf("   %s: object manager %x unreadable\n", who, (unsigned)om);
    return;
  }
  map = (uint32_t)load32(c, om + 0x1cu);
  srec_logf("   %s: om=%x map=[om+1c]=%x mapkey=%x\n", who, (unsigned)om,
            (unsigned)map, (unsigned)srec_probe_key(c, map));
  if (map) srec_probe_tree(c, map, 0);
}

/* The MRTC object manager globals of one module: {registry, allocator, flag,
 * mutex} live in four consecutive dwords.  Dump them plus the registry's own
 * vtable so the two modules can be compared from the log alone. */
static void srec_probe_om(cpu_t *c, const char *who, uint32_t base) {
  uint32_t reg = (uint32_t)load32(c, base);
  uint32_t alloc = (uint32_t)load32(c, base + 4);
  uint32_t flag = (uint32_t)load32(c, base + 8);
  uint32_t mutex = (uint32_t)load32(c, base + 12);
  srec_logf("   %s: registry=%x allocator=%x flag=%x mutex=%x\n", who,
            (unsigned)reg, (unsigned)alloc, (unsigned)flag, (unsigned)mutex);
  if (reg) {
    uint32_t vt = (uint32_t)load32(c, reg);
    srec_logf("   %s vtable=%x slot+14=%x slot+20=%x\n", who, (unsigned)vt,
              (unsigned)(vt ? load32(c, vt + 0x14u) : 0),
              (unsigned)(vt ? load32(c, vt + 0x20u) : 0));
  }
}

/* Set while the dispatcher is inside the "SYSTEM" registration / lookup, so
 * the very chatty map-walk probes stay silent for every other map user. */
static int srec_probe_arm;

static int srec_probe_wanted(uint32_t pc) {
  switch (pc) {
    case 0x10036271u: /* MSystem: system-list update */
    case 0x40e1f1u:   /* Enclave: CreateObject("CSystemWin32") returned */
    case 0x40e1f8u:   /* Enclave: ... and it was NULL */
    case 0x10023380u: /* MSystem: the CSystemWin32 class factory */
    case 0x10096bc0u: /* MSystem: CSystemWin32 constructor */
    case 0x100371aau: /* MSystem: throw "No system." */
    case 0x1003858eu: /* MSystem: CSystemWin32::GetEnvironment guard */
    case 0x100384feu: /* MSystem: CSystemWin32::GetRegistry guard */
    case 0x100385d1u: /* MSystem: throw "Registry not created." */
    case 0x40e2e4u:   /* Enclave: registry->slot+14("SYSTEM", pSys) */
    case 0x40e30au:   /* Enclave: call [eax+0x24] on esi */
    case 0x40e311u:   /* Enclave: call [edx+0x48] on esi */
    case 0x40e31bu:   /* Enclave: call [eax+0x28] on esi */
    case 0x40e41bu:   /* Enclave: call [eax+0x28] on esi (second group) */
    case 0x40e426u:   /* Enclave: call 0x40cde0 ... */
    case 0x10037090u: /* MSystem: CSystemCore::Create */
    case 0x415ddau:   /* Enclave: MRTC object manager getter                */
    case 0x1000d1fau: /* MSystem: the same getter, MSystem's private copy    */
    case 0x10037105u: /* MSystem Create: back from the getter               */
    case 0x10037116u: /* MSystem Create: back from registry->slot+20(name)  */
    case 0x10037139u: /* MSystem Create: back from the class-create helper  */
    case 0x1003716bu: /* MSystem Create: test the created object            */
    case 0x415f13u:   /* Enclave object manager getter: atoi(env) done      */
    case 0x415fa7u:   /* Enclave object manager getter: attached             */
    case 0x1000d333u: /* MSystem object manager getter: attach path          */
    case 0x1000d3d1u: /* MSystem object manager getter: common tail          */
    case 0x41722au:   /* Enclave _calloc_crt: engine allocator entry         */
    case 0x417255u:   /* Enclave _calloc_crt: back from allocator->Alloc     */
    case 0x45d36cu:   /* Enclave CRT _mtinit                                 */
    case 0x45d38bu:   /* Enclave CRT _mtinit: back from the 0x74-byte calloc */
    case 0x45d3bcu:   /* Enclave CRT _mtinit: failure return                  */
    case 0x45c0f0u:   /* Enclave CRT pow() wrapper entry                      */
    case 0x45c105u:   /* Enclave CRT pow() result                             */
    case 0x45c15fu:   /* Enclave CRT pow(): the fyl2x block                   */
      return 1;
    /* --- MCCDyn MRTC ordered-map ("registry") internals ----------------- */
    case 0x40e2eeu:   /* Enclave: back from registry->slot+14 (insert)        */
    case 0x12016b4au: /* MCCDyn: map insert entry (om vtable +0x14)          */
    case 0x1200c0dau: /* MCCDyn: map find entry   (om vtable +0x20)          */
    case 0x1200be0au: /* MCCDyn: map find walk (recursive)                   */
    case 0x1200be7au: /* MCCDyn: map insert walk (recursive)                 */
    case 0x1200be45u: /* MCCDyn: find walk compare result                    */
    case 0x1200be5au: /* MCCDyn: find walk child slot                        */
    case 0x1200bee7u: /* MCCDyn: insert walk base case (link here)           */
    case 0x1200bef1u: /* MCCDyn: insert walk: back from link                 */
    case 0x1200a16au: /* MCCDyn: Compare(narrow char*, char*)                */
    case 0x1200a3fau: /* MCCDyn: Compare(key object, key object)             */
    case 0x1200a1b6u: /* MCCDyn: Compare: the 2-byte compare loop            */
    case 0x1200a1deu: /* MCCDyn: Compare: sbb eax,eax / sbb eax,-1           */
    case 0x1200a1e3u: /* MCCDyn: Compare: test eax / jge / jle               */
      return 1;
    default: return 0;
  }
}

/* The probe formatter knows only integer conversions, so print an x87 value as
 * the two halves of its IEEE double; `hi lo` reads back with Python's
 * struct.unpack(">II") -> double. */
static void srec_probe_x87(cpu_t *c, const char *what, int n) {
  union { double d; uint32_t u[2]; } u;
  u.d = (double)*x87_st(&c->fpu, n);
  srec_logf("PROBE %s st%d=%08x %08x\n", what, n, (unsigned)u.u[1],
            (unsigned)u.u[0]);
}

static void srec_probe_dump_obj(cpu_t *c, const char *what, uint32_t o) {  if (!o) { srec_logf("PROBE %s: object=0\n", what); return; }
  srec_logf("PROBE %s: object=%x vtable=%x\n", what, (unsigned)o,
            (unsigned)load32(c, o));
  for (unsigned i = 0; i < 0x98u; i += 4)
    srec_logf("PROBE   [obj+%02x]=%08x\n", i, (unsigned)load32(c, o + i));
}

/* a vtable must live in a mapped module */
static int vtt_invalid(uint32_t vt) {
  return !((vt >= 0x400000u && vt < 0x600000u) ||
           (vt >= 0x10000000u && vt < 0x20000000u));
}

static void srec_probe(cpu_t *c, uint32_t pc) {
  if (!srec_probe_wanted(pc)) return;
  srec_logf("PROBE pc=%x eax=%x ebx=%x ecx=%x edx=%x esi=%x edi=%x "
            "ebp=%x esp=%x\n", (unsigned)pc, (unsigned)c->eax,
            (unsigned)c->ebx, (unsigned)c->ecx, (unsigned)c->edx,
            (unsigned)c->esi, (unsigned)c->edi, (unsigned)c->ebp,
            (unsigned)c->esp);
  switch (pc) {
    case 0x10036271u: {
      /* frame update: walks m_Systems and calls list[i]->Update(dt) */
      uint32_t arr = (uint32_t)load32(c, c->esi + 4u);
      uint32_t count = arr ? (uint32_t)load32(c, arr + 4u) : 0u;
      uint32_t data = arr ? (uint32_t)load32(c, arr + 0x18u) : 0u;
      srec_logf("PROBE system list: esi=%x arr=%x count=%u data=%x i=%u\n",
                (unsigned)c->esi, (unsigned)arr, (unsigned)count,
                (unsigned)data, (unsigned)c->edi);
      if (data && count < 64u) {
        for (unsigned i = 0; i < count; i++) {
          uint32_t e = (uint32_t)load32(c, data + i * 4u);
          uint32_t vt = (e && e + 4u < c->mem_size) ? (uint32_t)load32(c, e) : 0u;
          srec_logf("PROBE   [%u] obj=%x vtbl=%x%s\n", i, (unsigned)e,
                    (unsigned)vt,
                    (e < 0x10000u || vtt_invalid(vt)) ? "   <-- NOT A POINTER" : "");
        }
      }
      break;
    }
    case 0x40e2e4u: {
      /* registration: this block runs right after `call 0x415dda`, so eax is
       * the registry the exe will insert into and [esp] are the two arguments
       * of the coming `call [edx+0x14]`. */
      srec_logf("PROBE Enclave registration: registry(eax)=%x vtable=%x "
                "slot+14=%x\n", (unsigned)c->eax,
                (unsigned)(c->eax ? load32(c, c->eax) : 0),
                (unsigned)(c->eax ? load32(c, load32(c, c->eax) + 0x14u) : 0));
      srec_probe_str(c, "arg[esp]  ", (uint32_t)load32(c, c->esp));
      srec_probe_str(c, "arg[esp+4]", (uint32_t)load32(c, c->esp + 4u));
      srec_probe_str(c, "arg[esp+8]", (uint32_t)load32(c, c->esp + 8u));
      srec_probe_om(c, "Enclave.exe [0x49986c]", 0x49986cu);
      srec_probe_regtree(c, "Enclave.exe before insert", 0x49986cu);
      srec_probe_arm = 1;
      break;
    }
    case 0x40e2eeu:
      srec_probe_arm = 0;
      srec_probe_regtree(c, "Enclave.exe after insert", 0x49986cu);
      { /* raw map header: vtable, refcount word, key vtable, children, parent */
        uint32_t om = (uint32_t)load32(c, 0x49986cu);
        uint32_t map = srec_probe_ok(c, om, 0x24)
                           ? (uint32_t)load32(c, om + 0x1cu) : 0;
        srec_probe_dump(c, "map", map, 0x24);
      }
      break;
    case 0x12016b4au: {
      /* registry insert: this=object manager, arg0=object, arg1=name */
      uint32_t map = (uint32_t)load32(c, c->ecx + 0x1cu);
      srec_logf("PROBE MRTC insert: this=%x map=[this+1c]=%x obj=%x name=%x\n",
                (unsigned)c->ecx, (unsigned)map,
                (unsigned)load32(c, c->esp + 4u),
                (unsigned)load32(c, c->esp + 8u));
      srec_probe_str(c, "  insert name", (uint32_t)load32(c, c->esp + 8u));
      srec_probe_tree(c, map, 0);
      break;
    }
    case 0x1200c0dau: {
      /* registry find: this=object manager, arg0=&out, arg1=name */
      uint32_t map = (uint32_t)load32(c, c->ecx + 0x1cu);
      srec_logf("PROBE MRTC find: this=%x map=[this+1c]=%x out=%x name=%x\n",
                (unsigned)c->ecx, (unsigned)map,
                (unsigned)load32(c, c->esp + 4u),
                (unsigned)load32(c, c->esp + 8u));
      srec_probe_str(c, "  find name", (uint32_t)load32(c, c->esp + 8u));
      srec_probe_tree(c, map, 0);
      break;
    }
    case 0x1200be0au:
      /* fall through: the find walk shares the dump below */
    case 0x1200be7au:
      {
        uint32_t key = srec_probe_key(c, c->ecx);
        if (srec_probe_arm || srec_probe_system(c, key)) {
          srec_logf("PROBE   walk: node=%x keyvt=%x l=%x r=%x p=%x key=%x "
                    "arg=%x walkkey=%x\n", (unsigned)c->ecx,
                    (unsigned)load32(c, c->ecx + 0xcu),
                    (unsigned)load32(c, c->ecx + 0x18u),
                    (unsigned)load32(c, c->ecx + 0x1cu),
                    (unsigned)load32(c, c->ecx + 0x20u), (unsigned)key,
                    (unsigned)load32(c, c->esp + 4u),
                    (uint32_t)load32(c, c->esp + 0x1cu));
          if (key) srec_probe_str(c, "        node key", key);
        }
      }
      break;
    case 0x1200be45u:
      if (srec_probe_arm)
        srec_logf("PROBE   walk compare -> eax=%d (0 = equal/found)\n",
                  (int)c->eax);
      break;
    case 0x1200be5au:
      if (srec_probe_arm)
        srec_logf("PROBE   walk next child=%x\n", (unsigned)c->ecx);
      break;
    case 0x1200bee7u:
      if (srec_probe_arm) {
        uint32_t slot = c->ecx;
        uint32_t val = (uint32_t)load32(c, c->esp + 0x1cu);
        uint32_t cur = (uint32_t)load32(c, slot);
        srec_logf("PROBE   insert link: slot=%x *slot=%x newnode=%x\n",
                  (unsigned)slot, (unsigned)cur, (unsigned)val);
        srec_probe_tree(c, val, 0);
      }
      break;
    case 0x1200bef1u:
      if (srec_probe_arm)
        srec_logf("PROBE   insert link done: slot now=%x node->parent=%x\n",
                  (unsigned)load32(c, c->ecx), (unsigned)c->edi);
      break;
    case 0x1200a16au:
      if (srec_probe_arm) {
        srec_probe_str(c, "   Compare(a)", c->ecx);
        srec_probe_str(c, "   Compare(b)", c->edx);
      }
      break;
    case 0x1200a3fau:
      if (srec_probe_arm)
        srec_logf("PROBE   CompareKeys(a=%x b=%x)\n", (unsigned)c->ecx,
                  (unsigned)c->edx);
      break;
    case 0x1200a1b6u:
      if (srec_probe_arm)
        srec_logf("PROBE   cmploop: a=%x b=%x a0=%02x b0=%02x cf=%u zf=%u\n",
                  (unsigned)c->eax, (unsigned)c->esi,
                  (unsigned)(LD8(c, c->eax) & 0xFFu),
                  (unsigned)(LD8(c, c->esi) & 0xFFu),
                  (unsigned)c->cf, (unsigned)c->zf);
      break;
    case 0x1200a1deu:
      if (srec_probe_arm)
        srec_logf("PROBE   sbb#1: eax=%x cf=%u -> eax=-cf\n", (unsigned)c->eax,
                  (unsigned)c->cf);
      break;
    case 0x1200a1e3u:
      if (srec_probe_arm)
        srec_logf("PROBE   sbb#2 done: eax=%x cf=%u zf=%u sf=%u of=%u\n",
                  (unsigned)c->eax, (unsigned)c->cf, (unsigned)c->zf,
                  (unsigned)c->sf, (unsigned)c->of);
      break;
    case 0x415ddau:
      srec_logf("PROBE Enclave object-manager getter entered\n");
      srec_probe_om(c, "Enclave.exe [0x49986c] before", 0x49986cu);
      break;
    case 0x1000d1fau:
      srec_logf("PROBE MSystem object-manager getter entered\n");
      srec_probe_om(c, "MSystem.dll [0x1026edf0] before", 0x1026edf0u);
      break;
    case 0x10037105u:
      /* right after `call 0x1000d1fa`: eax = the object manager MSystem will
       * query for "SYSTEM" */
      srec_logf("PROBE MSystem Create: registry(eax)=%x vtable=%x "
                "slot+20=%x\n", (unsigned)c->eax,
                (unsigned)(c->eax ? load32(c, c->eax) : 0),
                (unsigned)(c->eax ? load32(c, load32(c, c->eax) + 0x20u) : 0));
      srec_probe_str(c, "lookup name", 0x1017aa0cu);
      srec_probe_om(c, "MSystem.dll [0x1026edf0]", 0x1026edf0u);
      srec_probe_om(c, "Enclave.exe [0x49986c]", 0x49986cu);
      srec_probe_regtree(c, "MSystem lookup: registry contents", 0x49986cu);
      srec_probe_arm = 1;
      break;
    case 0x10037116u: {
      /* back from registry->slot+0x20("SYSTEM", &out); [esp+0xc] is the
       * reference-counted pointer the call wrote to the out parameter */
      uint32_t out = (uint32_t)load32(c, c->esp + 0xcu);
      srec_probe_arm = 0;
      srec_logf("PROBE MSystem lookup: ret(eax)=%x out=[esp+0xc]=%x "
                "out_vtable=%x\n", (unsigned)c->eax, (unsigned)out,
                (unsigned)(out ? load32(c, out) : 0));
      srec_probe_str(c, "lookup name", 0x1017aa0cu);
      srec_probe_regtree(c, "MSystem lookup: registry contents after", 0x49986cu);
      break;
    }
    case 0x10037139u:
      srec_logf("PROBE MSystem create-object: ret(eax)=%x "
                "looked-up=[esp+20]=%x\n", (unsigned)c->eax,
                (unsigned)load32(c, c->esp + 0x20u));
      srec_probe_str(c, "arg2", (uint32_t)load32(c, c->esp + 8u));
      break;
    case 0x1003716bu:
      srec_logf("PROBE MSystem Create decision: edi(created)=%x\n",
                (unsigned)c->edi);
      break;
    case 0x40e1f1u: {
      /* the smart pointer at [ebp-0x14] holds the new object */
      uint32_t o = (uint32_t)load32(c, c->ebp - 0x14u);
      srec_probe_dump_obj(c, "CSystemWin32", o);
      break;
    }
    case 0x40e1f8u:
      srec_logf("PROBE CreateObject returned NULL\n");
      break;
    case 0x10096bc0u:
      srec_logf("PROBE CSystemWin32 ctor this=%x\n", (unsigned)c->ecx);
      break;
    case 0x1003858eu:
      srec_logf("PROBE GetEnvironment this(edi)=%x  [this+0x28]=%x\n",
                (unsigned)c->edi,
                (unsigned)load32(c, c->edi + 0x28u));
      break;
    case 0x100384feu:
      srec_logf("PROBE GetRegistry this(esi)=%x  [this+0x28]=%x\n",
                (unsigned)c->esi,
                (unsigned)load32(c, c->esi + 0x28u));
      break;
    case 0x40e30au:
      srec_logf("PROBE esi=%x [esi]=%x slot+24 -> %x\n", (unsigned)c->esi,
                (unsigned)c->eax, (unsigned)load32(c, c->eax + 0x24u));
      break;
    case 0x40e311u:
      srec_logf("PROBE esi=%x vtable=%x slot+48 -> %x\n", (unsigned)c->esi,
                (unsigned)c->edx, (unsigned)load32(c, c->edx + 0x48u));
      break;
    case 0x40e31bu:
    case 0x40e41bu:
      srec_logf("PROBE esi=%x [esi]=%x slot+28 -> %x\n", (unsigned)c->esi,
                (unsigned)c->eax, (unsigned)load32(c, c->eax + 0x28u));
      break;
    case 0x10037090u:
      /* the engine's own registry singleton (Enclave .data 0x499874) versus
       * the MRTCRegistry singleton MSystem uses (0x1026edf8) */
      srec_probe_om(c, "Enclave.exe [0x49986c]", 0x49986cu);
      srec_probe_om(c, "MSystem.dll [0x1026edf0]", 0x1026edf0u);
      break;
    case 0x415f13u:
      /* the environment value is the decimal guest address of the shared
       * object manager; the guest parses it with its own pow()-based atoi, so
       * this is where a wrong parse would show up */
      srec_logf("PROBE Enclave atoi(env): manager(edi)=%x [edi+8]=%x "
                "last(pow)=%x exp=%x\n", (unsigned)c->edi,
                (unsigned)load32(c, c->edi + 8u),
                (unsigned)load32(c, c->esp + 0xcu),
                (unsigned)load32(c, c->esp + 0x10u));
      srec_probe_str(c, "env value", (uint32_t)load32(c, c->esp + 0x18u));
      break;
    case 0x45c0f0u:
      /* CRT pow(eax/x87) wrapper entry: st(0) = exponent, st(1) = base */
      srec_probe_x87(c, "CRT pow exp", 0);
      srec_probe_x87(c, "CRT pow base", 1);
      break;
    case 0x45c15fu:
      /* right before fyl2x */
      srec_probe_x87(c, "CRT pow fyl2x arg", 0);
      srec_probe_x87(c, "CRT pow fyl2x arg", 1);
      break;
    case 0x45c105u:
      srec_probe_x87(c, "CRT pow result", 0);
      break;
    case 0x415fa7u:
      srec_logf("PROBE Enclave attached; storing [0x499874]=1\n");
      srec_probe_om(c, "Enclave.exe [0x49986c] after", 0x49986cu);
      break;
    case 0x1000d333u:
      srec_logf("PROBE MSystem atoi(env): manager(edi)=%x [edi+8]=%x\n",
                (unsigned)c->edi, (unsigned)load32(c, c->edi + 8u));
      break;
    case 0x1000d3d1u:
      srec_probe_om(c, "MSystem.dll [0x1026edf0] after", 0x1026edf0u);
      break;
    case 0x41722au:
      /* the engine redirects the CRT allocator to MRTC's global allocator, so
       * _calloc_crt goes through [0x499870] */
      srec_logf("PROBE _calloc_crt(%u,%u) engine-allocator=%x flag=%x\n",
                (unsigned)load32(c, c->esp + 4u),
                (unsigned)load32(c, c->esp + 8u),
                (unsigned)load32(c, 0x499870u), (unsigned)load32(c, 0x499874u));
      break;
    case 0x417255u: {
      /* eax = allocator->Alloc(size) result, ecx = allocator, esi = size */
      srec_logf("PROBE allocator->Alloc(%u) on %x -> %x\n", (unsigned)c->esi,
                (unsigned)c->ecx, (unsigned)c->eax);
      if (c->ecx) {
        uint32_t vt = (uint32_t)load32(c, c->ecx);
        srec_logf("PROBE   allocator vtable=%x fields:", (unsigned)vt);
        for (unsigned i = 0; i < 0x18u; i += 4)
          srec_logf("%08x ", (unsigned)load32(c, c->ecx + i));
        srec_logf("\n");
        if (vt) {
          srec_logf("PROBE   allocator vtable[0]=%x [4]=%x [8]=%x\n",
                    (unsigned)load32(c, vt),
                    (unsigned)load32(c, vt + 4u),
                    (unsigned)load32(c, vt + 8u));
        }
      }
      break;
    }
    case 0x45d36cu:
      srec_logf("PROBE CRT _mtinit: engine-allocator=%x flag=%x\n",
                (unsigned)load32(c, 0x499870u), (unsigned)load32(c, 0x499874u));
      break;
    case 0x45d38bu:
      srec_logf("PROBE _mtinit first thread-data alloc -> %x\n",
                (unsigned)c->eax);
      break;
    case 0x45d3bcu:
      srec_logf("PROBE _mtinit FAILED (R6016 path)\n");
      break;
    default:
      break;
  }
  if (pc == 0x100371aau || pc == 0x100385d1u) {
    /* throw sites: the guest stack carries the call chain */
    for (unsigned i = 0; i < 0x80u; i += 4)
      srec_logf("PROBE   [esp+%02x]=%08x\n", i, (unsigned)load32(c, c->esp + i));
  }
}
#else
static void srec_probe(cpu_t *c, uint32_t pc) { (void)c; (void)pc; }
#endif

/* ======================================================================== */
/* 10. CRT function accelerators (hand-emulated library routines)           */
/* ======================================================================== */
/* `pow` -- the 2002 CRT's pow keeps every intermediate on the x87 stack, i.e.
 * in 64-bit-mantissa extended precision, and rounds once when the wrapper
 * spills the result back as a double.  This runtime keeps the x87 stack in C
 * `double` (fpu.h: x87_t), so `fyl2x` rounds the exponent y*log2(x) to 53
 * bits; the reconstructed power then lands one ulp *below* the exact integer
 * for several exponents:
 *
 *     (int)pow(10,2) =  99   (99.99999999999999)
 *     (int)pow(10,4) = 9999
 *     (int)pow(10,7) = 9999999
 *     (int)pow(10,8) = 99999999
 *     (int)pow(10,9) = 999999999  (999999999.9999987)
 *
 * MRTC's object-manager hand-off goes through exactly that computation:
 * Mrtc.cpp writes the address of the process-wide object manager with
 * sprintf("%d") into "MRTC_ObjectManagerGlobalAllocator:<pid>" and the next
 * module reads it back with `sum(digit * (int)pow(10, position))`
 * (Enclave.exe 0x415EB0..0x415F0C).  With pow(10,9) one short, the parsed
 * value became 0x500FFFE9 instead of 0x50100000, i.e. 23 bytes *below* the
 * real object manager, so `[objmgr+8]` -- the pointer to the process-wide
 * CDA_MemoryManager -- read as 0 (pre-fix log:
 *   PROBE Enclave atoi(env): manager(edi)=0x500fffe9 [edi+8]=0x0
 *   last(pow)=0x3b9ac9ff).  Enclave.exe's `_calloc_crt` (0x41722A) then calls
 * CDA_MemoryManager::Alloc with a NULL "this" (0x449680 -> MCCDyn
 * 0x12021750), gets 0 back, and the CRT's `_mtinit` raises R6016
 * (_RT_THREAD): "_getptd" could not allocate the 0x74-byte thread-data block.
 *
 * For an integral base and an integral exponent whose exact result fits in
 * 53 bits, integer exponentiation reproduces the 80-bit result exactly, so
 * those calls are answered here without entering the translated CRT.  Every
 * other call (fractional exponents, inexact powers, pow of a non-integral
 * base) falls through to the guest's own pow, i.e. behaves exactly as before.
 *
 * This is a targeted mitigation, not a fix for the underlying fidelity gap:
 * the x87 stack should carry a 64-bit mantissa (80-bit registers) everywhere
 * (see the SREC_X87_LONGDOUBLE note in fpu.h, which is a no-op on the Windows
 * x64 ABI because long double == double there), otherwise log/exp/sin/cos and
 * fyl2x-based code keep rounding intermediates to 53 bits.  Set
 * SREC_HLE_CRT_POW to 0 to reproduce the pre-fix run (R6016).
 *
 * Addresses: the entry of the same MSVC 6 `pow` wrapper in each translated
 * module (pattern `sub esp,0x10; fxch st(1); fstp qword [esp];
 * fst qword [esp+8]; mov eax,[esp+0xc]; call ...`, immediately followed by
 * `add esp,0x10; ret`).  binkw32.dll has no such wrapper. */
#define SREC_HLE_CRT_POW 1
#define SREC_CRT_POW_COUNT 8
#if SREC_HLE_CRT_POW
static const uint32_t g_crt_pow_entries[SREC_CRT_POW_COUNT] = {
  0x45C0F0u,    /* Enclave.exe     */
  0x100E9350u,  /* MSystem.dll     */
  0x12041E20u,  /* MCCDyn.dll      */
  0x140F0FF0u,  /* MXR.dll         */
  0x16178C10u,  /* GameClasses.dll */
  0x18115790u,  /* GameWorld.dll   */
  0x1A061560u,  /* RndrGL.dll      */
  0x1C076B10u,  /* RndrD3D8.dll    */
};

/* a * b, but only when the product is exact in a double (|a*b| <= 2^53). */
static int srec_mul_exact(long long a, long long b, long long *out) {
  const long long lim = 1LL << 53;
  long long ua = a < 0 ? -a : a, ub = b < 0 ? -b : b;
  if (ua != 0 && ub > lim / ua) return 0;
  *out = a * b;
  return 1;
}

/* base^ex for an integral base/exponent, exact only.  Returns 1 and stores the
 * result when the exact value is representable in a double, 0 when the caller
 * has to fall back to the translated CRT. */
static int srec_pow_int_exact(double base, double ex, double *out) {
  if (!(ex >= -1024.0 && ex <= 1024.0)) return 0;
  if ((double)(long long)ex != ex) return 0;
  const double intlim = 9007199254740992.0;         /* 2^53 */
  if (!(base >= -intlim && base <= intlim)) return 0;
  if ((double)(long long)base != base) return 0;    /* integral base only */
  long long b = (long long)base, n = (long long)ex;
  if (n == 0) { *out = 1.0; return 1; }
  if (n < 0) {                    /* only +-1 keep an exact integer power */
    if (b == 1) { *out = 1.0; return 1; }
    if (b == -1) { *out = (n & 1) ? -1.0 : 1.0; return 1; }
    return 0;
  }
  long long r = 1, p = b;
  while (n) {
    if (n & 1) { if (!srec_mul_exact(r, p, &r)) return 0; }
    n >>= 1;
    if (n) { if (!srec_mul_exact(p, p, &p)) return 0; }
  }
  *out = (double)r;
  return 1;
}

static int srec_hle_pow(cpu_t *cpu) {
  srec_fpu_t *f = &cpu->fpu;
  static unsigned logged;
  double r;
  if (f->fdepth < 2) return 0;                 /* not a normal 2-argument call */
  double ex = (double)*x87_st(f, 0);
  double base = (double)*x87_st(f, 1);
  if (!srec_pow_int_exact(base, ex, &r)) return 0;
  if (srec_trace && logged < 8u) {
    logged++;
    srec_logf("CRT pow(%d,%d) = %u exact (x87 double-rounding avoided)\n",
              (int)base, (int)ex, (unsigned)(long long)r);
  }
  *x87_st(f, 1) = (x87_t)r;         /* the result replaces both operands */
  x87_pop(f);
  cpu->pc = (uint32_t)POP32(cpu);   /* cdecl: the caller's return address */
  return 1;
}
#endif /* SREC_HLE_CRT_POW */

/* ---------------------------------------- binkw32's out-of-.text helpers
 * binkw32.dll keeps part of its code in dedicated sections (BINK, BINK16,
 * BINK32, ...) that start *after* ".text" (RVA 0x1000..0xE420).  The
 * recompiler only ever translates a module's ".text" (CfgBuilder.text_range),
 * and `_branch_target` classifies everything else as "foreign", so the two
 * direct calls that leave .text for that section are emitted with the PE's
 * *preferred* image base instead of the load base the port maps it at:
 *
 *   out_host/binkw32.c:  SREC_DO_CALL(cpu, 0x1e006a35u, 0x3000f0c0u)
 *   out_host/binkw32.c:  SREC_DO_CALL(cpu, 0x1e001118u, 0x3000f020u)
 *
 * 0x3000F0C0 is RVA 0xF0C0 (guest 0x1E00F0C0) inside "BINK": binkw32's
 * DllMain initialiser.  Nothing maps at 0x30000000, so the dispatcher used to
 * stop with "dispatch to unmapped code: 0x3000f0c0" in the middle of the
 * module's PROCESS_ATTACH and let the loader treat the truncated DllMain as
 * done.
 *
 * The body (0x1E00F0C0..0x1E00F18B) is a small, self-contained check:
 *
 *   if (fdwReason != DLL_PROCESS_ATTACH) return 1;
 *   g_hinst = hinstDLL;                       -- guest global 0x1E05845C
 *   GetModuleFileNameA(hinstDLL, path, 0x7F);
 *   <strip the file name>;                    -- keep the directory only
 *   GetSystemDirectoryA(sysdir, 0x7F);
 *   if (<path is neither the system nor the temp directory>) return 1;
 *   MessageBoxA(0, "The BinkW32.DLL file is installed in the Windows or "
 *                  "Windows system directory ...", "Bink Error", 0x10);
 *   return 0;
 *
 * The port loads the module from the game directory and never runs the guest's
 * module-path string handling, so the real helper would return 1 (attach ok)
 * here as well; emulate exactly that plus the HINSTANCE store instead of
 * letting the call abort the attach.  Both spellings are recognised: the
 * relocated guest address and the preferred-base literal the generated code
 * currently carries. */
#define SREC_HLE_BINK_DLLMAIN_INIT 1
#if SREC_HLE_BINK_DLLMAIN_INIT
#define SREC_BINK_HINSTANCE_GLOBAL 0x1E05845Cu
static int srec_hle_bink_dllmain(cpu_t *cpu) {
  uint32_t hinst = (uint32_t)load32(cpu, cpu->esp + 4u);   /* arg0 hinstDLL */
  uint32_t reason = (uint32_t)load32(cpu, cpu->esp + 8u);  /* arg1 fdwReason */
  (void)reason;
  /* the original stores the HINSTANCE before doing anything else */
  store32(cpu, SREC_BINK_HINSTANCE_GLOBAL, hinst);
  cpu->eax = 1u;                       /* "attach ok" */
  cpu->pc = (uint32_t)POP32(cpu);      /* ret 0xc: pop the return address ... */
  cpu->esp += 0xcu;                    /* ... and the three arguments        */
  return 1;
}
#endif /* SREC_HLE_BINK_DLLMAIN_INIT */

/* 1 when pc was handled here (cpu->pc is then the guest's return address). */
static 
/* ---------------------------------------------------------- string accelerators
 * The engine's own CRT string loops cost one dispatch per byte; running them natively
 * removes the dominant cost of loading the string tables.
 */
static uint32_t hle_cstr(cpu_t *c, uint32_t a, char *buf, uint32_t cap) {
  uint32_t n = 0;
  while (n + 1 < cap) {
    char ch = (char)load8(c, a + n);
    buf[n] = ch;
    if (!ch) break;
    n++;
  }
  buf[cap - 1] = 0;
  return n;
}

/* the three entries share one prologue: read args, compute, pop, return */
static int srec_hle_str(cpu_t *c, uint32_t pc) {
  uint32_t a0 = (uint32_t)load32(c, c->esp + 4u);
  uint32_t a1 = (uint32_t)load32(c, c->esp + 8u);
  uint32_t ret = (uint32_t)load32(c, c->esp);
  if (pc == 0x10006B00u) {              /* size_t strlen(const char *) */
    uint32_t n = 0;
    while (n < 0x10000000u && load8(c, a0 + n)) n++;
    c->eax = n;
    c->pc = ret;
    c->esp += 4u;                        /* one argument */
    return 1;
  }
  if (pc == 0x10006B1Bu) {              /* char *strstr(const char *, const char *) */
    static char hay[4096], needle[256];
    uint32_t hl, nl, i, j;
    hle_cstr(c, a0, hay, sizeof hay);
    hle_cstr(c, a1, needle, sizeof needle);
    hl = 0; while (hay[hl]) hl++;
    nl = 0; while (needle[nl]) nl++;
    c->eax = 0;
    if (nl <= hl) {
      for (i = 0; i + nl <= hl; i++) {
        for (j = 0; j < nl; j++)
          if (hay[i + j] != needle[j]) break;
        if (j == nl) { c->eax = a0 + i; break; }
      }
    }
    c->pc = ret;
    c->esp += 8u;                        /* two arguments */
    return 1;
  }
  if (pc == 0x10006B80u) {              /* int strcmp(const char *, const char *) */
    uint32_t i = 0;
    for (;;) {
      unsigned char x = (unsigned char)load8(c, a0 + i);
      unsigned char y = (unsigned char)load8(c, a1 + i);
      if (x != y) { c->eax = (uint32_t)((int)x - (int)y); break; }
      if (!x) { c->eax = 0; break; }
      i++;
    }
    c->pc = ret;
    c->esp += 8u;
    return 1;
  }
  return 0;
}


/* ------------------------------------------------------- block lookup table
 * A binary search over g_funcs costs ~19 comparisons per dispatched block; this table
 * (built once) answers the same question in one or two probes.
 */
#define SREC_HASH_BITS 20
#define SREC_HASH_SIZE (1u << SREC_HASH_BITS)
static const char **g_hash;
static int g_hash_ready;

/* perf-agent: direct-mapped block cache in front of the open-addressed table.
 * The table is 8 MB (g_hash) plus 6 MB (g_funcs), so a lookup costs two random
 * memory accesses; the live working set of a frame is only a few thousand
 * blocks, so a 4 MB cache of {pc, fn} answers the hot lookups from one cache
 * line and falls back to the hash table on a miss (which fills the slot). */
#define SREC_FCACHE_BITS 18                /* 2^18 sets x 2 ways = 524288 entries (8 MB):
                                            * the frame touches up to ~390k distinct
                                            * blocks (all 393k generated), so the cache
                                            * must hold a whole frame's working set. */
#define SREC_FCACHE_SETS (1u << SREC_FCACHE_BITS)
typedef struct { uint32_t pc; uint32_t pad; fn_t fn; } srec_fcache_ent;
typedef struct { srec_fcache_ent e[2]; } srec_fcache_set;
static srec_fcache_set *g_fcache;
static int g_fcache_ready;

static void srec_hash_build(void) {
  if (g_hash_ready) return;
  g_hash = (const char **)srec_os_alloc(SREC_HASH_SIZE * sizeof(*g_hash));
  if (!g_hash) return;
  memset((void *)g_hash, 0, SREC_HASH_SIZE * sizeof(*g_hash));
  g_fcache = (srec_fcache_set *)srec_os_alloc(SREC_FCACHE_SETS * sizeof(srec_fcache_set));
  if (g_fcache) {
    memset(g_fcache, 0, SREC_FCACHE_SETS * sizeof(srec_fcache_set));
    g_fcache_ready = 1;
  }
  for (unsigned i = 0; i < g_func_count; i++) {
    uint32_t a = g_funcs[i].addr;
    uint32_t h = (a * 2654435761u) >> (32 - SREC_HASH_BITS);
    while (g_hash[h]) h = (h + 1u) & (SREC_HASH_SIZE - 1u);
    g_hash[h] = (const char *)(uintptr_t)(i + 1u);
  }
  g_hash_ready = 1;
}

static fn_t srec_hash_lookup(uint32_t pc) {
  uint32_t h;
  if (!g_hash_ready) srec_hash_build();
  if (!g_hash_ready) return 0;
  h = (pc * 2654435761u) >> (32 - SREC_HASH_BITS);
  for (;;) {
    const char *slot = g_hash[h];
    uint32_t idx;
    if (!slot) return 0;
    idx = (uint32_t)(uintptr_t)slot - 1u;
    if (g_funcs[idx].addr == pc) {
      fn_t f = g_funcs[idx].fn;
      if (g_fcache_ready) {
        /* 2-way set: keep the most recent block in e[0]; a second hot block
         * mapping to the same set stays in e[1] instead of thrashing. */
        srec_fcache_set *s = &g_fcache[(pc * 2654435761u) >> (32 - SREC_FCACHE_BITS)];
        s->e[1] = s->e[0];
        s->e[0].pc = pc;
        s->e[0].fn = f;
      }
      return f;
    }
    h = (h + 1u) & (SREC_HASH_SIZE - 1u);
  }
}

/* Hot path used by the dispatcher: one direct-mapped probe, slow fallback. */
static inline fn_t srec_lookup_fast(uint32_t pc) {
  if (g_fcache_ready) {
    srec_fcache_set *s = &g_fcache[(pc * 2654435761u) >> (32 - SREC_FCACHE_BITS)];
    uint32_t p0 = s->e[0].pc, p1 = s->e[1].pc;
    /* Branchless 2-way select: a block that lives in e[1] must not turn the
     * e0-vs-e1 test into a 50/50 mispredicting branch (sampling showed that
     * branch as one of the hottest instructions in the dispatcher). */
    if (__builtin_expect(p0 == pc || p1 == pc, 1)) {
      fn_t f0 = s->e[0].fn, f1 = s->e[1].fn;
      return (p0 == pc) ? f0 : f1;
    }
  }
  srec_perf_inc(SREC_PB_LOOKUP_MISS);
  return srec_hash_lookup(pc);
}


/* --------------------------------------------------- stricmp accelerator
 * `MSystem 0x100065FA`: `int stricmp(const char *a = ecx, const char *b = edx)`, register
 * convention, plain `ret`.  Verified to be a call target only (15 sites, no jump targets), so
 * replacing it cannot be reached by fall-through.
 *
 * Every read is bounded: the previous attempt crashed because a non-terminated guest pointer
 * sent the host walk past the end of the 2 GiB guest window.
 */
#ifndef SREC_HLE_STRICMP
#define SREC_HLE_STRICMP 0   /* 1 breaks start-up: not every call site passes two strings */
#endif

#if SREC_HLE_STRICMP
static int srec_guest_cstr_eq_ci(cpu_t *c, uint32_t a, uint32_t b) {
  uint32_t i = 0;
  if (!a || !b) return 0;
  while (i < 4096u && a + i < c->mem_size && b + i < c->mem_size) {
    unsigned char x = (unsigned char)load8(c, a + i);
    unsigned char y = (unsigned char)load8(c, b + i);
    unsigned char xl = (x >= 'A' && x <= 'Z') ? (unsigned char)(x + 32) : x;
    unsigned char yl = (y >= 'A' && y <= 'Z') ? (unsigned char)(y + 32) : y;
    if (xl != yl) return 0;
    if (!x) return 1;
    i++;
  }
  return 0;
}

static int srec_hle_stricmp(cpu_t *cpu, uint32_t pc) {
  uint32_t a, b, i = 0;
  if (pc != 0x100065FAu) return 0;
  a = cpu->ecx;
  b = cpu->edx;
  if (!a && !b) {
    cpu->eax = 0;
  } else if (!a) {
    cpu->eax = (uint32_t)-1;
  } else if (!b) {
    cpu->eax = 1u;
  } else {
    for (;;) {
      unsigned char x, y, xl, yl;
      if (i >= 4096u || a + i >= cpu->mem_size || b + i >= cpu->mem_size) {
        cpu->eax = 0;                    /* unbounded strings: treat as equal, as the
                                          * original would only stop at a NUL anyway */
        break;
      }
      x = (unsigned char)load8(cpu, a + i);
      y = (unsigned char)load8(cpu, b + i);
      xl = (x >= 'A' && x <= 'Z') ? (unsigned char)(x + 32) : x;
      yl = (y >= 'A' && y <= 'Z') ? (unsigned char)(y + 32) : y;
      if (xl != yl) { cpu->eax = (uint32_t)((int)xl - (int)yl); break; }
      if (!x) { cpu->eax = 0; break; }
      i++;
    }
  }
  cpu->pc = (uint32_t)load32(cpu, cpu->esp);
  cpu->esp += 4u;
  (void)srec_guest_cstr_eq_ci;
  return 1;
}
#endif


/* ------------------------------------------------------- dispatch fast path
 * The COM, thunk and HLE checks can only match a handful of addresses, but every dispatched block
 * paid for all of them.  A range test and a 256-byte bitmap make them nearly free, which matters in
 * the start-up name walk (~18 000 blocks/s before this).
 */
static uint8_t g_hle_bits[256];
static int g_hle_ready;
int srec_probes_enabled;

/* TEMPORARY load-phase profiler state (SREC_QUIET_LOAD=1): wall-clock pc
 * samples of every guest thread plus per-thread block-dispatch deltas. */
static unsigned long long g_ld_disp[4];
static unsigned long long g_ld_last[4];
static uint64_t g_ld_next_ms;
extern int srec_quiet_load;
/* TEMPORARY: WDataRes_Models/ReadModel name tracing (SREC_WARNDBG=1). */
extern int srec_warndbg;

/* Per-block diagnostic probes.  The dispatcher carries a very large set of
 * pc-indexed diagnostic chains (trail, psample, wait-loop, GUI-slot scans,
 * client/front-end census, ...); they were written as temporary probes and are
 * evaluated on every dispatched block.  On the host they are cheap enough and
 * the host runs use them, so they default to ON whenever any probe switch is
 * set (SREC_QUIET_LOAD and friends); a plain run (the device) skips them.
 * SREC_HOT_PROBES=0/1 (host) or srec_hot_probes (device marker) forces.
 * NOT gated here: the console-command / cg-menu-fix / start-fix path, which is
 * kept alive by the `pc == 0x10059DC0u` escape in the dispatcher. */
extern int srec_hot_probes;
static int srec_hot_probe_on(void) {
  if (srec_hot_probes < 0) {
    extern int srec_actdbg, srec_act_spawn, srec_act_cnt, srec_quiet_load;
    extern int srec_menu_later, srec_menu_tick, srec_con_invis;
    extern int srec_force_frontend_create, srec_force_srv_slot, srec_gate_fp;
    srec_hot_probes = (srec_quiet_load || srec_warndbg || srec_actdbg ||
                       srec_act_spawn || srec_act_cnt || srec_probes_enabled ||
                       srec_menu_later || srec_menu_tick || srec_con_invis ||
                       srec_force_frontend_create || srec_gate_fp ||
                       srec_force_srv_slot >= 0) ? 1 : 0;
  }
  return srec_hot_probes;
}

static void srec_hle_mark(uint32_t a) { g_hle_bits[(a >> 8) & 0xFFu] = 1; }

void srec_hle_init(void) {
  if (g_hle_ready) return;
  g_hle_ready = 1;
#if SREC_HLE_CRT_POW
  for (unsigned i = 0; i < SREC_CRT_POW_COUNT; i++) srec_hle_mark(g_crt_pow_entries[i]);
#endif
#if SREC_HLE_BINK_DLLMAIN_INIT
  srec_hle_mark(0x1E00F0C0u);
  srec_hle_mark(0x3000F0C0u);
#endif
#if SREC_HLE_STRICMP
  srec_hle_mark(0x100065FAu);
#endif
}


/* Printed from a dedicated host thread, which is the only way to see a blocked guest thread: a
 * thread cannot report on itself while it is inside a shim. */
void srec_watchdog_tick(void) {
  static unsigned long long prev;
  unsigned long long now = g_walk_count;
  srec_logf("watchdog: compare-loop rate %llu iterations/2s\n", now - prev);
  prev = now;
  srec_watchdog_rings();
}

int srec_hle_call(cpu_t *cpu, uint32_t pc) {
  srec_perf_inc(SREC_PB_HLE);
#if SREC_HLE_STRICMP
  if (srec_hle_stricmp(cpu, pc)) return 1;
#endif
#if SREC_HLE_CRT_POW
  for (unsigned i = 0; i < SREC_CRT_POW_COUNT; i++)
    if (pc == g_crt_pow_entries[i]) return srec_hle_pow(cpu);
#endif
#if SREC_HLE_BINK_DLLMAIN_INIT
  if (pc == 0x1E00F0C0u || pc == 0x3000F0C0u)
    return srec_hle_bink_dllmain(cpu);
#endif
  (void)cpu; (void)pc;
  return 0;
}

/* Set by a probe to redirect the guest to another block on the next dispatch
 * (used by the video-failure guard: instead of letting the engine throw
 * "BinkOpen failed on %s" and unwind to main, unwind the function normally). */
static uint32_t g_probe_redirect_pc;

/* ====================================================================== */
/* Loading-gate probe (docs/evidence/loading_gate.md)                     */
/* ====================================================================== */
/* The phone sits on the engine's loading screen (video background + a
 * "Loading" label).  These probes answer *what the screen waits for* without
 * guessing at addresses: they fire on the guest entry points that own the
 * loading state and print, every time, the object address (ecx = `this`) that
 * the condition dereferences plus the fields read from it.  The periodic
 * report gives the trajectory (value per report) instead of a single sample.
 *
 * Entry points (GameWorld, assigned VAs; see loader_state_analysis.md s.2-3):
 *   0x180D0010  CWorld_ClientCore::Precache_GetProgress  (the progress getter)
 *   0x180D0090  CWorld_ClientCore::Precache_Init
 *   0x180D0E90  CWorld_ClientCore::Precache_Perform      (the only phase writer)
 *   0x18095240  CWorldDataCore::AsyncCacheStep           (the *AsyncCache block)
 *   0x180ECB65  CWClient_P3 loading-bar window creation  (GUI side)
 *   0x180C1AC5  CWorld_ServerCore::World_LoadObjects     (world load started)
 *   0x180C0615  CWorld_ServerCore::World_Load            (savegame path)
 *
 * `+0x2C0` phase: 0 idle / 1 init / 2 defs / 3 textures / 4 ... / 5 sounds /
 * >=6 done.  `+0x28C & 2` is Precache_Init's early-out bit: set -> the precache
 * is skipped entirely and GetProgress keeps returning 1.0.  Report these two
 * plus the counters and the two done/total pairs.
 */
static uint32_t g_lg_core, g_lg_cache;
static unsigned g_lg_getprog, g_lg_init, g_lg_perf, g_lg_cachestep;
static unsigned g_lg_bar, g_lg_wloadobj, g_lg_wload;
/* capload-agent (task-8): set when the second Precache_Init fires (the
 * new-game storybook/campaign start); makes the campl-* mixer probes verbose
 * for the short window in which the device guest faults at 0x80000000. */
static int g_campl_window;

static int lg_due(unsigned n) { return n >= 3u && (n % 240u) != 0u; }

static void srec_loadgate_probe(cpu_t *cpu, uint32_t pc) {
  uint32_t this_ = cpu->ecx;

  if (pc == 0x180D0010u) {              /* Precache_GetProgress */
    g_lg_getprog++;
    if (this_) g_lg_core = this_;
    if (!lg_due(g_lg_getprog)) {
      srec_logf("loadgate getprog #%u at=%x +2c0=%d +28c=%x gate2=%d "
                "+2d0=%d p4=%d/%d p5=%d/%d\n",
                g_lg_getprog, (unsigned)this_,
                (int)srec_dbg_rd(cpu, this_ + 0x2C0u),
                (unsigned)srec_dbg_rd(cpu, this_ + 0x28Cu),
                (int)(srec_dbg_rd(cpu, this_ + 0x28Cu) & 2u),
                (int)srec_dbg_rd(cpu, this_ + 0x2D0u),
                (int)srec_dbg_rd(cpu, this_ + 0x2C8u),
                (int)srec_dbg_rd(cpu, this_ + 0x2CCu),
                (int)srec_dbg_rd(cpu, this_ + 0x2D8u),
                (int)srec_dbg_rd(cpu, this_ + 0x2DCu));
    }
    return;
  }
  if (pc == 0x180D0090u) {              /* Precache_Init */
    g_lg_init++;
    if (this_) g_lg_core = this_;
    if (g_lg_init >= 2u && !g_campl_window) {
      g_campl_window = 1;
      srec_logf("campl: new-game window opened at Precache_Init #%u "
                "(core=%x)\n", g_lg_init, (unsigned)this_);
    }
    if (g_lg_init <= 3u) {
      srec_logf("loadgate init #%u at=%x +28c=%x gate2=%d +2c0=%d\n",
                g_lg_init, (unsigned)this_,
                (unsigned)srec_dbg_rd(cpu, this_ + 0x28Cu),
                (int)(srec_dbg_rd(cpu, this_ + 0x28Cu) & 2u),
                (int)srec_dbg_rd(cpu, this_ + 0x2C0u));
    }
    return;
  }
  if (pc == 0x180D0E90u) {              /* Precache_Perform */
    g_lg_perf++;
    if (this_) g_lg_core = this_;
    if (!lg_due(g_lg_perf)) {
      srec_logf("loadgate perform #%u at=%x +2c0=%d +2d0=%d p4=%d/%d "
                "p5=%d/%d\n", g_lg_perf, (unsigned)this_,
                (int)srec_dbg_rd(cpu, this_ + 0x2C0u),
                (int)srec_dbg_rd(cpu, this_ + 0x2D0u),
                (int)srec_dbg_rd(cpu, this_ + 0x2C8u),
                (int)srec_dbg_rd(cpu, this_ + 0x2CCu),
                (int)srec_dbg_rd(cpu, this_ + 0x2D8u),
                (int)srec_dbg_rd(cpu, this_ + 0x2DCu));
    }
    return;
  }
  if (pc == 0x18095240u) {              /* AsyncCacheStep */
    g_lg_cachestep++;
    if (this_) g_lg_cache = this_;
    if (!lg_due(g_lg_cachestep)) {
      srec_logf("loadgate cachestep #%u at=%x inflight(+e0)=%d "
                "cur=[%d %d %d %d %d %d %d]\n", g_lg_cachestep,
                (unsigned)this_,
                (int)srec_dbg_rd(cpu, this_ + 0xE0u),
                (int)srec_dbg_rd(cpu, this_ + 0x90u),
                (int)srec_dbg_rd(cpu, this_ + 0x94u),
                (int)srec_dbg_rd(cpu, this_ + 0x98u),
                (int)srec_dbg_rd(cpu, this_ + 0x9Cu),
                (int)srec_dbg_rd(cpu, this_ + 0xA0u),
                (int)srec_dbg_rd(cpu, this_ + 0xA4u),
                (int)srec_dbg_rd(cpu, this_ + 0xA8u));
    }
    return;
  }
  if (pc == 0x180ECB65u) {
    g_lg_bar++;
    if (g_lg_bar <= 3u)
      srec_logf("loadgate loadbar #%u at=%x (loading-bar window creation)\n",
                g_lg_bar, (unsigned)this_);
    return;
  }
  if (pc == 0x180C1AC5u) {
    g_lg_wloadobj++;
    if (g_lg_wloadobj <= 3u)
      srec_logf("loadgate worldload-objects #%u at=%x (world load STARTED)\n",
                g_lg_wloadobj, (unsigned)this_);
    return;
  }
  if (pc == 0x180C0615u) {
    g_lg_wload++;
    if (g_lg_wload <= 3u)
      srec_logf("loadgate worldload #%u at=%x (savegame path)\n",
                g_lg_wload, (unsigned)this_);
    return;
  }
}

/* Periodic trajectory: one line per report, called from the frame loop.  It
 * prints the *same addresses* the probes captured, so the reader can check that
 * the probe watches the address the getter dereferences. */
void srec_loadstate_report(cpu_t *cpu) {
  uint32_t c = g_lg_core, k = g_lg_cache;
  srec_logf("loadstate: core=%x phase(+2c0)=%d gate2(+28c&2)=%d done(+2d0)=%d "
            "p4=%d/%d p5=%d/%d getprog=%u init=%u perf=%u | cache=%x "
            "inflight(+e0)=%d step=%u | bar=%u wloadobj=%u wload=%u\n",
            (unsigned)c,
            (int)(c ? srec_dbg_rd(cpu, c + 0x2C0u) : 0u),
            (int)(c ? (srec_dbg_rd(cpu, c + 0x28Cu) & 2u) : 0u),
            (int)(c ? srec_dbg_rd(cpu, c + 0x2D0u) : 0u),
            (int)(c ? srec_dbg_rd(cpu, c + 0x2C8u) : 0u),
            (int)(c ? srec_dbg_rd(cpu, c + 0x2CCu) : 0u),
            (int)(c ? srec_dbg_rd(cpu, c + 0x2D8u) : 0u),
            (int)(c ? srec_dbg_rd(cpu, c + 0x2DCu) : 0u),
            g_lg_getprog, g_lg_init, g_lg_perf,
            (unsigned)k,
            (int)(k ? srec_dbg_rd(cpu, k + 0xE0u) : 0u),
            g_lg_cachestep, g_lg_bar, g_lg_wloadobj, g_lg_wload);
}

/* ---- perf-agent: special-address hash for the per-block probe gate ---------
 * Every dispatched block used to pay for the loadgate range test, five pc
 * compares and (when hot probes are off) the probe-gate pc list, which the
 * compiler turned into a binary decision tree.  All of those addresses are
 * known: they are the pc values tested by the loadgate probe and by the probe
 * block gate.  One open-addressed hash answers both in ~2 probes.
 * ADDING A PROBE: append its pc to g_special_pcs[] below.  (The probe body's
 * own `pc == ...` tests are unchanged; the gate only decides whether the body
 * is entered at all.  srec_hot_probe_on() still bypasses the gate entirely.) */
static const uint32_t g_special_pcs[] = {
  0x00404E60u, 0x004067B0u, 0x00409A70u, 0x004374B0u, 0x004374F4u, 0x10059DC0u,
  0x1005A040u, 0x1005A080u, 0x1005A0C3u, 0x1005A0D5u, 0x1005A0E5u, 0x1005A0FFu,
  0x1005DF30u, 0x1005E0A0u, 0x10070B10u, 0x10076EB0u, 0x10076F02u, 0x10076F0Eu,
  0x1007B220u, 0x100BEED0u, 0x100D2060u, 0x100D2200u, 0x100D2430u, 0x100D270Cu,
  0x100D2D80u, 0x100D2E30u, 0x100D3112u, 0x1201283Au, 0x12023010u, 0x12023490u,
  0x14035C50u, 0x1407B54Cu, 0x16053BF0u, 0x16059378u, 0x1614C930u, 0x1614C9B1u,
  /* tex-agent task-16: CXR_SurfaceContext Create / default surface / AddSurfaces */
  0x140266D0u, 0x14026741u, 0x14026D90u, 0x14026E00u,
  0x14026E8Du, 0x14026EB7u, 0x14026F40u, 0x14026FBBu, 0x14026FC8u,
  0x14027029u, 0x140270F6u, 0x18098535u,
  0x1614CBADu, 0x1614CC78u, 0x1614CC80u, 0x16152F17u, 0x18025A35u, 0x1802628Bu,
  0x1803A290u, 0x1803A390u, 0x1803A570u, 0x1803C340u, 0x1803D096u, 0x1803D0BBu,
  0x18095240u, 0x180C0615u, 0x180C1AC5u, 0x180C4C80u, 0x180CA8EBu, 0x180CC10Bu,
  0x180CC173u, 0x180CD37Eu, 0x180D0010u, 0x180D0090u, 0x180D0E90u, 0x180E3C40u,
  0x180E3C60u, 0x180E3C80u, 0x180E3CA0u, 0x180E3CC0u, 0x180E3CE0u, 0x180E42D0u,
  0x180E433Cu, 0x180E69A0u, 0x180EBBD0u, 0x180EC088u, 0x180ECB65u, 0x180F32FAu,
  0x180F3322u, 0x180F3421u, 0x180F536Au, 0x180F6CDAu, 0x180F6EBAu, 0x180F7779u,
  /* perf-agent (task-14): the HLE entry points (CRT pow + bink DllMain init) so
   * the block chain breaks for them too (one hash instead of the per-block
   * g_hle_bits page test; non-HLE blocks on those pages no longer break). */
  0x0045C0F0u, 0x100E9350u, 0x12041E20u, 0x140F0FF0u, 0x16178C10u, 0x18115790u,
  0x1A061560u, 0x1C076B10u, 0x1E00F0C0u, 0x3000F0C0u
  /* capload-agent (task-20): campaign-map hang diagnostics — MSystem wait
   * helper 0x1000620A (+ its loop 0x10006230), dtor 0x10007F7A and the two
   * callers that lead there: 0x1007A9F0 (ctor-path) / 0x1007A830. */
  , 0x1000620Au, 0x1000625Au, 0x1000628Au, 0x10007F7Au, 0x1007A9F0u, 0x1007A830u
};
#define SREC_SPECIAL_BITS 8
#define SREC_SPECIAL_TAB (1u << SREC_SPECIAL_BITS)
static uint32_t g_special_tab[SREC_SPECIAL_TAB];
static int g_special_ready;

static void srec_special_build(void) {
  unsigned i;
  for (i = 0; i < sizeof(g_special_pcs) / sizeof(g_special_pcs[0]); i++) {
    uint32_t pc = g_special_pcs[i];
    uint32_t h = (pc * 2654435761u) >> (32 - SREC_SPECIAL_BITS);
    while (g_special_tab[h]) h = (h + 1u) & (SREC_SPECIAL_TAB - 1u);
    g_special_tab[h] = pc;
  }
  g_special_ready = 1;
}

static inline int srec_special_pc(uint32_t pc) {
  uint32_t h;
  if (!g_special_ready) srec_special_build();
  h = (pc * 2654435761u) >> (32 - SREC_SPECIAL_BITS);
  for (;;) {
    uint32_t v = g_special_tab[h];
    if (v == pc) return 1;
    if (!v) return 0;
    h = (h + 1u) & (SREC_SPECIAL_TAB - 1u);
  }
}

void srec_dispatch(cpu_t *cpu) {
  unsigned my_ttr;
  int chain_blocked;
  extern uint32_t win32_heap_watch_off;
  srec_hle_init();          /* the HLE bitmap must exist before the first block */
  (void)srec_hot_probe_on(); /* resolve the -1 "auto" switch once, outside the loop */
  if (!g_hash_ready) srec_hash_build();
  /* perf-agent: keep this thread's trail position in a local so the per-block
   * bookkeeping no longer has a load -> increment -> store chain on a shared
   * global (sampling showed those chains at ~10% of the dispatcher). */
  my_ttr = g_ttr_pos[cpu->tid & 7u];
  /* perf-agent (task-14): the block-chain fast path runs when none of the
   * dispatcher-only features is active.  All four switches are fixed before
   * the first dispatch (env/marker/startup), so this is decided once. */
  chain_blocked = srec_trace | srec_vclock | srec_hot_probes |
                  (int)win32_heap_watch_off | !srec_chain_enabled;
  for (;;) {
    uint32_t pc = cpu->pc;
    unsigned tid = cpu->tid & 7u;
    int spec;
    /* perf-agent: host-only profiler (SREC_PERF_BUILD + SREC_PROF=1).  pf_t0 is 0
     * and every hook below compiles to nothing when profiling is off. */
    uint64_t pf_t0 = srec_perf_t0();
    uint64_t pf_t1 = 0;
    /* capload-agent (task-8): free-block overwrite watch (SREC_HEAP_WATCH).
     * Called before each guest block; a mismatch names the last block that ran
     * on this thread (and dumps its per-thread trail). */
    { extern int win32_heap_watch_check(cpu_t *c);
      extern uint32_t win32_heap_watch_off;
      if (win32_heap_watch_off) (void)win32_heap_watch_check(cpu); }
    srec_record_pc(cpu, pc);
    if (srec_trace_budget && (srec_trace & 2)) {
      srec_trace_budget--;
      srec_logf("D %x esp=%x\n", (unsigned)pc, (unsigned)cpu->esp);
    }
    if (cpu->halt) { GATEFP(srec_gatefp_halt()); return; }
    if (pc == SREC_HOST_SENTINEL) {
      srec_set_halt(cpu, "host-sentinel");
      return;
    }
    /* loading-gate probe: five GameWorld entry points, one Enclave GUI site.
     * perf-agent: the range test + 5 compares became one special-address hash
     * probe (shared with the probe gate further down). */
    spec = srec_special_pc(pc);
    if (spec) {
      if (pc == 0x180D0010u || pc == 0x180D0090u || pc == 0x180D0E90u ||
          pc == 0x18095240u || pc == 0x180ECB65u ||
          pc == 0x180C1AC5u || pc == 0x180C0615u)
        srec_loadgate_probe(cpu, pc);
    }
    /* the two blocks below can only match a few addresses: cheap guards first */
    if (pc >= 0x00E00000u && pc < 0x00F10000u) {
      if (win_audio_com_dispatch_probe(pc)) {
        win_audio_com_dispatch(cpu, pc);
        if (cpu->halt) return;
        continue;
      }
      if (srec_is_thunk(pc)) {
        srec_invoke_thunk(cpu, pc);
        if (cpu->halt) return;
        continue;
      }
    }
    if (g_hle_bits[(pc >> 8) & 0xFFu] && srec_hle_call(cpu, pc)) {
      if (cpu->halt) return;
      continue;
    }
    if (pc < 0x1000u) {
      srec_logf("dispatch to null-ish pc %x (tid=%u esp=%x lastpc=%x "
                "iat30c=%x thunk27846=%08x%08x)\n", (unsigned)pc,
                (unsigned)cpu->tid, (unsigned)cpu->esp,
                (unsigned)srec_last_guest_pc,
                (unsigned)srec_dbg_rd(cpu, 0x1011c30cu),
                (unsigned)srec_dbg_rd(cpu, 0x10027846u),
                (unsigned)srec_dbg_rd(cpu, 0x1002784au));
      {
        unsigned t = cpu->tid & 7u;
        unsigned n = g_ttr_pos[t] < SREC_TTR ? g_ttr_pos[t] : SREC_TTR;
        srec_logf("  thread %u own trail:", t);
        for (unsigned i = 0; i < n; i++) {
          unsigned k = (g_ttr_pos[t] + SREC_TTR - n + i) % SREC_TTR;
          srec_logf(" %x/%x", (unsigned)g_ttr_pc[t][k],
                    (unsigned)g_ttr_esp[t][k]);
        }
        srec_logf("\n");
      }
      srec_set_halt(cpu, "null-pc");
      return;
    }
    {
      uint64_t pf_l0 = srec_perf_t0();
      fn_t hit = srec_lookup_fast(pc);
      srec_perf_add(SREC_PB_LOOKUP, pf_l0);
      if (!hit) {
        unsigned qq;
        uint32_t edx = cpu->edx;
        const char *where = "other";
        srec_logf("dispatch to unmapped code: %x\n", (unsigned)pc);
        { /* the faulting thread's own last blocks (the global history
           * interleaves threads) */
          unsigned t = cpu->tid & 7u;
          unsigned n = g_ttr_pos[t] < SREC_TTR ? g_ttr_pos[t] : SREC_TTR;
          srec_logf("  unmapped thread %u own trail:", t);
          for (unsigned i = 0; i < n; i++) {
            unsigned k = (g_ttr_pos[t] + SREC_TTR - n + i) % SREC_TTR;
            srec_logf(" %x/%x", (unsigned)g_ttr_pc[t][k],
                      (unsigned)g_ttr_esp[t][k]);
          }
          srec_logf("\n");
          srec_logf("  unmapped regs: eax=%x ebx=%x ecx=%x edx=%x esi=%x "
                    "edi=%x ebp=%x esp=%x tid=%u\n",
                    (unsigned)cpu->eax, (unsigned)cpu->ebx,
                    (unsigned)cpu->ecx, (unsigned)cpu->edx,
                    (unsigned)cpu->esi, (unsigned)cpu->edi,
                    (unsigned)cpu->ebp, (unsigned)cpu->esp,
                    (unsigned)cpu->tid);
        }
        /* --- name the real call site: return address + module/RVA --- */
        {
          uint32_t ret = srec_dbg_rd(cpu, cpu->esp);
          const char *mod = "?";
          if (ret >= 0x18000000u) mod = "GameWorld";
          else if (ret >= 0x16000000u && ret < 0x18100000u) mod = "GameClasses";
          else if (ret >= 0x14000000u && ret < 0x16000000u) mod = "MXR";
          else if (ret >= 0x12000000u && ret < 0x14000000u) mod = "MCCDyn";
          else if (ret >= 0x1A000000u) mod = "RndrGL";
          else if (ret >= 0x10000000u && ret < 0x12000000u) mod = "MSystem";
          else if (ret >= 0x400000u && ret < 0x1800000u) mod = "Enclave";
          srec_logf("  faultsite: pc=%x target=%x ret=%x mod=%s\n",
                    (unsigned)cpu->pc, (unsigned)pc, (unsigned)ret, mod);
        }
        if (edx >= 0x40000000u && edx < 0x50000000u) where = "heap";
        else if (edx >= 0x60000000u && edx < 0x70000000u) where = "stack";
        else if (edx >= 0x10000000u && edx < 0x1C000000u) where = "module";
        srec_logf("  faultobject: edx=%x where=%s [edx]=%x [edx+0xA8]=%x "
                  "[edx+0xAC]=%x [edx+0xB0]=%x\n", (unsigned)edx, where,
                  (unsigned)srec_dbg_rd(cpu, edx),
                  (unsigned)srec_dbg_rd(cpu, edx + 0xA8u),
                  (unsigned)srec_dbg_rd(cpu, edx + 0xACu),
                  (unsigned)srec_dbg_rd(cpu, edx + 0xB0u));
        for (qq = 0; qq < 16u; qq += 8u)
          srec_logf("    edx+%02x: %x %x %x %x %x %x %x %x\n", qq * 4,
                    (unsigned)srec_dbg_rd(cpu, edx + (uint32_t)qq * 4u),
                    (unsigned)srec_dbg_rd(cpu, edx + (uint32_t)(qq + 1) * 4u),
                    (unsigned)srec_dbg_rd(cpu, edx + (uint32_t)(qq + 2) * 4u),
                    (unsigned)srec_dbg_rd(cpu, edx + (uint32_t)(qq + 3) * 4u),
                    (unsigned)srec_dbg_rd(cpu, edx + (uint32_t)(qq + 4) * 4u),
                    (unsigned)srec_dbg_rd(cpu, edx + (uint32_t)(qq + 5) * 4u),
                    (unsigned)srec_dbg_rd(cpu, edx + (uint32_t)(qq + 6) * 4u),
                    (unsigned)srec_dbg_rd(cpu, edx + (uint32_t)(qq + 7) * 4u));
        {   /* exonerate / convict the guest heap allocator first */
          extern int win32_heap_validate_all(void *, const char *);
          win32_heap_validate_all(cpu, "unmapped");
        }
        srec_logf("  regs: eax=%x ebx=%x ecx=%x edx=%x esi=%x edi=%x ebp=%x "
                  "esp=%x\n", (unsigned)cpu->eax, (unsigned)cpu->ebx,
                  (unsigned)cpu->ecx, (unsigned)cpu->edx, (unsigned)cpu->esi,
                  (unsigned)cpu->edi, (unsigned)cpu->ebp, (unsigned)cpu->esp);
        srec_shadow_dump("stall");
        srec_set_halt(cpu, "unmapped");
        return;
      }
      if (srec_hot_probe_on()) {
      if (srec_probes_enabled) srec_probe(cpu, pc);
      /* vertex-transform entry capture (see srec_entry_ring_dump) */
      if (pc == 0x100bf890u || pc == 0x100bf9b0u) srec_entry_note(cpu, pc);
      /* TEMPORARY diag: world model-name path (WDataRes_Models / ReadModel).
       * The empty-name warnings (MODELS\<NULL>.XMD, MODELS\.XMD) come from the
       * world model preload.  At ReadModel's entry and at the file-exists test
       * this dumps the record fields and the composed path, so the field that
       * never got a name can be identified. */
      if (srec_warndbg && (pc == 0x18101b06u || pc == 0x1808d8b6u ||
                           pc == 0x100d0791u)) {
        static int wh;
        char b0[68], b1[68];
        uint32_t ret_ = 0, f0 = 0, f4 = 0, f8 = 0, f12 = 0, f16 = 0;
        int k, n, has = 0, ok;
        b0[0] = b1[0] = 0;
        srec_fault_rd(cpu, cpu->esp, &ret_);
        for (k = 0; k < 2; k++) {
          char *buf = k ? b1 : b0;
          uint32_t p = (uint32_t)load32(cpu, cpu->esp + (k ? 12u : 4u));
          uint32_t strp = p, first = 0;
          if (p < 0x10000u || p >= 0x80000000u) continue;
          if (srec_fault_rd(cpu, p, &first) == 1 &&
              first >= 0x10000u && first < 0x80000000u) strp = first;
          ok = 1;
          for (n = 0; n < 64; n += 4) {
            uint32_t d = 0;
            if (srec_fault_rd(cpu, strp + (uint32_t)n, &d) != 1) { ok = 0; break; }
            for (int b = 0; b < 4; b++) {
              unsigned char ch = (unsigned char)(d >> (8 * b));
              buf[n + b] = (ch >= 0x20 && ch < 0x7f) ? (char)ch : '.';
            }
          }
          if (!ok) continue;
          buf[64] = 0;
          for (n = 0; n + 6 <= 64; n++)
            if (buf[n] == 'M' && buf[n + 1] == 'O' && buf[n + 2] == 'D' &&
                buf[n + 3] == 'E' && buf[n + 4] == 'L' && buf[n + 5] == 'S') {
              has = 1;
              break;
            }
        }
        if ((has || pc == 0x1808d8b6u) && wh < 400) {
          wh++;
          if (srec_fault_rd(cpu, cpu->ecx, &f0) != 1) f0 = 0;
          if (srec_fault_rd(cpu, cpu->ecx + 4u, &f4) != 1) f4 = 0;
          if (srec_fault_rd(cpu, cpu->ecx + 8u, &f8) != 1) f8 = 0;
          if (srec_fault_rd(cpu, cpu->ecx + 12u, &f12) != 1) f12 = 0;
          if (srec_fault_rd(cpu, cpu->ecx + 16u, &f16) != 1) f16 = 0;
          srec_logf("warndbg pc=%x ret=%x ecx=%x esi=%x edi=%x ebp=%x esp=%x\n",
                    (unsigned)pc, (unsigned)ret_, (unsigned)cpu->ecx,
                    (unsigned)cpu->esi, (unsigned)cpu->edi, (unsigned)cpu->ebp,
                    (unsigned)cpu->esp);
          srec_logf("  [ecx]=%x [ecx+4]=%x [ecx+8]=%x [ecx+c]=%x [ecx+10]=%x "
                    "arg1=\"%s\" arg2=\"%s\"\n", (unsigned)f0, (unsigned)f4,
                    (unsigned)f8, (unsigned)f12, (unsigned)f16, b0, b1);
        }
      }
      /* TEMPORARY mesh-index-fault probes (see srec_mesh_dump) */
      if (pc == 0x100bf890u) srec_mesh_obj_note(cpu);
      if (pc == 0x100d30e4u) srec_mesh_callsite(cpu);
      if (pc == 0x100bf8b0u) srec_mesh_index_guard(cpu);
      /* Palette/record writer entry: remember the last few calls.  A ring costs
       * two loads per call and is only read when a fault happens, so it stays in
       * the release build (see docs/evidence/level_render.md).  The 16-bit
       * writers take (ecx=this, [esp+4]=src); [this] is the write cursor and
       * src[1] the record length, exactly what the bound check uses. */
      if (pc == 0x180d68c0u || pc == 0x180d6800u) {
        uint32_t ret_ = 0, src_ = 0, cur_ = 0, len_ = 0;
        srec_fault_rd(cpu, cpu->esp, &ret_);
        srec_fault_rd(cpu, cpu->esp + 4u, &src_);
        srec_fault_rd(cpu, cpu->ecx, &cur_);
        if (src_ >= 0x10000u && (uint64_t)src_ + 2u <= cpu->mem_size)
          len_ = (uint32_t)(uint8_t)load8(cpu, src_ + 1u);
        srec_pal_note(pc, ret_, cpu->ecx, src_, cur_, len_,
                      srec_current_thread);
      }
      }  /* srec_hot_probe_on(): entry/mesh/palette probes */
      /* A probe may want to take over control flow (used by the video-failure
       * guard below: skip the engine's "BinkOpen failed" throw and unwind the
       * function normally).  The redirect is consumed once. */
      if (g_probe_redirect_pc) {
        uint32_t dst = g_probe_redirect_pc;
        g_probe_redirect_pc = 0;
        cpu->pc = dst;
        continue;
      }
      /* perf-agent: the livelock check samples every 32nd block (driven by the
       * trail position, so no extra per-block counter is needed). */
      if ((my_ttr & 31u) == 0u) {
        if (pc == g_spin_pc && cpu->esp == g_spin_esp) {
          if (++g_spin_count > srec_spin_limit) {
            srec_logf("livelock: block %x spinning with unchanged stack\n",
                      (unsigned)pc);
            srec_set_halt(cpu, "livelock");
            return;
          }
        } else {
          g_spin_pc = pc;
          g_spin_esp = cpu->esp;
          g_spin_count = 0;
        }
      }
      { uint64_t pf_r0 = srec_perf_t0();
        unsigned k = my_ttr & (SREC_TTR - 1u);
        srec_last_guest_pc = pc;
        srec_last_guest_esp = cpu->esp;
        g_ttr_pc[tid][k] = pc;
        g_ttr_esp[tid][k] = cpu->esp;
        my_ttr++;
        g_ttr_pos[tid] = my_ttr;
        if (srec_vclock) srec_vclock_advance();
        srec_perf_add(SREC_PB_RECORD, pf_r0); }
      /* The block is skipped when the probes are off, except at:
       *   0x10059DC0  CConsole::ExecuteString - carries the functional
       *               console-inject / cg-menu-fix / start-fix hooks;
       *   0x409A70    XRApp::OnRender entry   - keeps the once-per-frame
       *               gl-census / appstate logs (block runs once per frame);
       *   0x1407B54C  MXR render-chain root   - keeps the `rchain` counter. */
      if (srec_hot_probes || spec) {
        /* Texture-miss diagnostics (tex-agent, hot probes): MXR
         * CXW_SurfaceKeyFrame::InitTextures falls back to SPECIAL_DEFAULT
         * (id 4408) when CTextureContext::GetTextureID returns 0; log the
         * layer name in that case, every CTextureContext::AllocID name, and
         * each texture-context creation. */
        if (pc == 0x14035C50u) {
          static unsigned n_texmiss;
          if (n_texmiss < 80u) {
            uint32_t layer = cpu->esi;
            uint32_t id = srec_dbg_rd(cpu, layer + 0x2cu);
            if (id == 0u || id == 4408u || id == 4409u) {
              char nb[41];
              unsigned i;
              for (i = 0; i < 40u; i++) {
                int ch = srec_dbg_rd(cpu, layer + i) & 0xFF;
                nb[i] = (ch >= 32 && ch < 127) ? (char)ch : '.';
                if (!ch) break;
              }
              nb[i] = 0;
              n_texmiss++;
              srec_logf("texmiss: name=\"%s\" esi=%x edi=%x verbose=%u "
                        "id=%u\n", nb, (unsigned)layer, (unsigned)cpu->edi,
                        (unsigned)(srec_dbg_rd(cpu, cpu->esp + 0x254u) & 0xFFu),
                        (unsigned)id);
            }
          }
        }
        /* WORKAROUND (tex-agent, work/agent_textures_hook.md §2): layers whose
         * material lookup failed (id == 0, e.g. coordsys/Scatter/Invisible
         * stand-ins for missing models) are dropped instead of falling back
         * to SPECIAL_DEFAULT (the RGB squares).  pc 0x14035C50 is InitTextures'
         * "id == 0?" check; the layer is cpu->esi (name +0, id +0x2c) and the
         * keyframe layer list is [this+0xC] ([esp+0x18]+0xC), count at +4. */
        if (pc == 0x14035C50u &&
            (srec_tex_skip_missing || srec_tex_hide_defaultsurf)) {
          static unsigned n_texskip;
          uint32_t layer = cpu->esi;
          uint32_t id = srec_dbg_rd(cpu, layer + 0x2cu);
          int hide = (id == 0u && srec_tex_skip_missing);
          if (!hide && id == 4409u && srec_tex_hide_defaultsurf) {
            /* task-16: SPECIAL_DEFAULTSURF ($$$DEFAULT$$$ surface, XTC 4406)
             * is the 32x32 RGB-bowtie the engine draws for every surface it
             * could not find.  Hide that layer too (RGB squares disappear;
             * missing surfaces become invisible). */
            static const char kDef[] = "SPECIAL_DEFAULTSURF";
            int isdef = 1;
            unsigned j;
            for (j = 0; kDef[j]; j++) {
              if ((srec_dbg_rd(cpu, layer + j) & 0xFFu) !=
                  (unsigned)(unsigned char)kDef[j]) {
                isdef = 0;
                break;
              }
            }
            if (isdef) hide = 1;
          }
          if (hide) {
            uint32_t key = srec_dbg_rd(cpu, cpu->esp + 0x18u);
            uint32_t cont = key ? srec_dbg_rd(cpu, key + 0xcu) : 0u;
            uint32_t cnt = cont ? srec_dbg_rd(cpu, cont + 4u) : 0u;
            if (cont && cnt > 0u && cnt < 256u) {
              uint32_t idx = (uint32_t)cpu->ebx;   /* loop index, 0..cnt-1 */
              if (idx > cnt) idx = cnt;
              srec_dbg_wr(cpu, layer + 0x2cu, 1u);
              srec_dbg_wr(cpu, cont + 4u, idx);
              if (n_texskip < 40u) {
                char nb[33];
                unsigned i;
                for (i = 0; i < 32u; i++) {
                  int ch = srec_dbg_rd(cpu, layer + i) & 0xFF;
                  nb[i] = (ch >= 32 && ch < 127) ? (char)ch : '.';
                  if (!ch) break;
                }
                nb[i] = 0;
                srec_logf("texskip: name=\"%s\" esi=%x key=%x cont=%x "
                          "layers=%u->%u idx=%u\n", nb, (unsigned)layer,
                          (unsigned)key, (unsigned)cont, (unsigned)cnt,
                          (unsigned)idx, (unsigned)idx);
              }
              n_texskip++;
            }
          }
        }
        /* tex-agent task-16: CXR_SurfaceContext (MXR) probe — who loads the
         * global surfaces (surfaces\CompiledSurfaces.xsu)?  PCs (loaded VAs):
         *   0x140266D0  CXR_SurfaceContext::Create entry   (ecx = this, ret)
         *   0x14026741  default $$$DEFAULT$$$ surface created (chunk)
         *   0x14026D90  AddSurfaces stub ("Not implemented." / assert)
         *   0x14026E00  AddSurfaces loader: enumerates *.* -> XSU -> SURFACES,
         *               calls [vt+0x40] per XSU file; ret 8 (1 arg, CStr by
         *               value 8 bytes: try a1/a2 as char*). */
        if (pc == 0x140266D0u || pc == 0x14026741u || pc == 0x14026D90u ||
            pc == 0x14026E00u) {
          static unsigned n_sctx, n_sdef, n_sstub, n_sadd;
          uint32_t ret = srec_dbg_rd(cpu, cpu->esp);
          if (pc == 0x140266D0u) {
            if (n_sctx < 8u)
              srec_logf("surfctx-create #%u this=%x ret=%x a1=%x a2=%x\n",
                        n_sctx, (unsigned)cpu->ecx, (unsigned)ret,
                        (unsigned)srec_dbg_rd(cpu, cpu->esp + 4u),
                        (unsigned)srec_dbg_rd(cpu, cpu->esp + 8u));
            if (n_sctx == 0u) g_surfctx = cpu->ecx;
            n_sctx++;
          } else if (pc == 0x14026741u) {
            if (n_sdef < 8u)
              srec_logf("surf-default #%u this=%x ret=%x\n", n_sdef,
                        (unsigned)cpu->ecx, (unsigned)ret);
            n_sdef++;
          } else if (pc == 0x14026D90u) {
            if (n_sstub < 12u)
              srec_logf("addsurf-stub #%u this=%x ret=%x a1=%x a2=%x\n",
                        n_sstub, (unsigned)cpu->ecx, (unsigned)ret,
                        (unsigned)srec_dbg_rd(cpu, cpu->esp + 4u),
                        (unsigned)srec_dbg_rd(cpu, cpu->esp + 8u));
            n_sstub++;
          } else {
            if (n_sadd < 24u) {
              uint32_t a1 = srec_dbg_rd(cpu, cpu->esp + 4u);
              uint32_t a2 = srec_dbg_rd(cpu, cpu->esp + 8u);
              char pb1[49], pb2[49];
              unsigned k;
              for (k = 0; k < 48u; k++) {
                int ch = srec_dbg_rd(cpu, a1 + k) & 0xFF;
                pb1[k] = (ch >= 32 && ch < 127) ? (char)ch : '.';
                if (!ch) break;
              }
              pb1[k] = 0;
              for (k = 0; k < 48u; k++) {
                int ch = srec_dbg_rd(cpu, a2 + k) & 0xFF;
                pb2[k] = (ch >= 32 && ch < 127) ? (char)ch : '.';
                if (!ch) break;
              }
              pb2[k] = 0;
              srec_logf("addsurf #%u this=%x ret=%x a1=%x a2=%x s1=\"%s\" "
                        "s2=\"%s\"\n", n_sadd, (unsigned)cpu->ecx,
                        (unsigned)ret, (unsigned)a1, (unsigned)a2, pb1, pb2);
            }
            n_sadd++;
          }
        }
        /* tex-agent task-16: AddSurfaces internals — directory enumeration,
         * IsDirectory, recursion, XSU extension compare. */
        if (pc == 0x14026E8Du || pc == 0x14026EB7u || pc == 0x14026F40u ||
            pc == 0x14026FBBu || pc == 0x14026FC8u || pc == 0x14027029u ||
            pc == 0x140270F6u) {
          static unsigned n_ap;
          if (n_ap < 60u) {
            uint32_t rec = cpu->esi;
            if (pc == 0x14026E8Du) {
              srec_logf("addsurf-scan #%u entries=%u\n", n_ap,
                        (unsigned)cpu->eax);
            } else if (pc == 0x14026EB7u) {
              char s0[25], s8[25], s10[25];
              unsigned k;
              for (k = 0; k < 24u; k++) {
                int ch = srec_dbg_rd(cpu, rec + k) & 0xFF;
                s0[k] = (ch >= 32 && ch < 127) ? (char)ch : '.';
                if (!ch) break;
              }
              s0[k] = 0;
              for (k = 0; k < 24u; k++) {
                int ch = srec_dbg_rd(cpu, rec + 8u + k) & 0xFF;
                s8[k] = (ch >= 32 && ch < 127) ? (char)ch : '.';
                if (!ch) break;
              }
              s8[k] = 0;
              for (k = 0; k < 24u; k++) {
                int ch = srec_dbg_rd(cpu, rec + 0x10u + k) & 0xFF;
                s10[k] = (ch >= 32 && ch < 127) ? (char)ch : '.';
                if (!ch) break;
              }
              s10[k] = 0;
              srec_logf("addsurf-ent #%u rec=%x isDir=%u s0=\"%s\" s8=\"%s\" "
                        "s10=\"%s\"\n", n_ap, (unsigned)rec,
                        (unsigned)(cpu->eax & 0xFFu), s0, s8, s10);
            } else if (pc == 0x14026F40u) {
              srec_logf("addsurf-recurse #%u\n", n_ap);
            } else if (pc == 0x14026FBBu) {
              srec_logf("addsurf-file #%u rec=%x\n", n_ap, (unsigned)rec);
            } else if (pc == 0x14026FC8u) {
              char s10[17];
              unsigned k;
              for (k = 0; k < 16u; k++) {
                int ch = srec_dbg_rd(cpu, rec + 0x10u + k) & 0xFF;
                s10[k] = (ch >= 32 && ch < 127) ? (char)ch : '.';
                if (!ch) break;
              }
              s10[k] = 0;
              srec_logf("addsurf-ext #%u rec=%x cmp=%x s10=\"%s\"\n", n_ap,
                        (unsigned)rec, (unsigned)cpu->eax, s10);
            } else if (pc == 0x14027029u) {
              srec_logf("addsurf-xsu #%u hasSURFACES=%u\n", n_ap,
                        (unsigned)(cpu->eax & 0xFFu));
            } else {
              srec_logf("addsurf-otherfile #%u esi=%x\n", n_ap,
                        (unsigned)cpu->esi);
            }
            n_ap++;
          }
        }
        /* tex-agent task-16: CWorldDataCore::Create ScanSurfaces — the
         * "%d surfaces loaded." count: right after `call [ctx_vt+0x20]`
         * (0x10098532) the count is in eax. */
        if (pc == 0x18098535u) {
          static unsigned n_sl;
          if (n_sl < 8u)
            srec_logf("surf-loaded #%u count=%u\n", n_sl, (unsigned)cpu->eax);
          n_sl++;
        }
        if (pc == 0x1005e0a0u) {
          static unsigned n_alloc;
          if (n_alloc < 8u || (n_alloc % 500u) == 0u) {
            uint32_t namep = srec_dbg_rd(cpu, cpu->esp + 0x130u);
            char nb[49];
            unsigned i;
            for (i = 0; i < 48u; i++) {
              int ch = srec_dbg_rd(cpu, namep + i) & 0xFF;
              nb[i] = (ch >= 32 && ch < 127) ? (char)ch : '.';
              if (!ch) break;
            }
            nb[i] = 0;
            srec_logf("texalloc: #%u name=\"%s\" id=%u\n", n_alloc, nb,
                      (unsigned)cpu->esi);
          }
          n_alloc++;
        }
        if (pc == 0x1005df30u)
          srec_logf("tctx-create: this=%x arg1=%u\n", (unsigned)cpu->ecx,
                    (unsigned)srec_dbg_rd(cpu, cpu->esp + 0x120u));
        if (pc == 0x1803c340u) {
          /* P3NewGame stage handler (f_gameworld_3c193), right after the
           * `call 0x18025b00` on [esp+0x30]+0x148: the stage 2->3 (typing)
           * write at 0x1803c352 only happens when eax == 1.  Log the return
           * value to see why the transition is skipped. */
          static unsigned n340;
          extern int srec_hack_stage3;
          uint32_t ob = srec_dbg_rd(cpu, cpu->esp + 0x20u);
          if (srec_hack_stage3 && cpu->eax == 0u && ob &&
              (srec_dbg_rd(cpu, ob + 0x150u) == 2u ||
               srec_dbg_rd(cpu, ob + 0x150u) == 5u)) {
            /* diagnostic workaround: the gate asks the environment for the
             * SYSTEM.TEXTURECONTEXT property, which the front-end does not
             * have; force it to pass so the rest of the NEWGAME flow (typing,
             * Done, campaign choice, cg_newgame) can be exercised.  The same
             * gate guards 5 -> 6 (campaign choice), so force it there too. */
            cpu->eax = 1u;
            srec_logf("P3NG-hack: gate forced to 1 (obj=%x)\n",
                      (unsigned)ob);
          }
          if (n340++ < 120u)
            srec_logf("P3NG-tick: eax=%x obj=%x stage=%x ctx=%x ret=%x\n",
                      (unsigned)cpu->eax, (unsigned)ob,
                      ob ? (unsigned)srec_dbg_rd(cpu, ob + 0x150u) : 0u,
                      (unsigned)srec_dbg_rd(cpu, cpu->esp + 0x30u),
                      (unsigned)srec_dbg_rd(cpu, cpu->esp));
        }
        { static uint32_t p3ng_obj, p3ng_stage, p3ng_name;
          /* P3NewGame window object: the ctor blocks (f_gameworld_3a290 /
           * f_gameworld_3a390, vtable 0x101433CC at 0x1803a3d3) take `this`
           * in ecx; the dtor is f_gameworld_3a570.  Once known, watch the
           * stage (+0x150 = +336) and the name ref (+0x138) every frame to
           * see whether the typing stage is entered and whether the injected
           * 'A' changes the name. */
          if ((pc == 0x1803a290u || pc == 0x1803a390u) && cpu->ecx >= 0x40000000u) {
            p3ng_obj = cpu->ecx;
            srec_logf("P3NG-ctor: pc=%x obj=%x ret=%x tid=%u\n", (unsigned)pc,
                      (unsigned)cpu->ecx,
                      (unsigned)srec_dbg_rd(cpu, cpu->esp), (unsigned)cpu->tid);
          }
          if (pc == 0x1803a570u && cpu->ecx >= 0x40000000u)
            srec_logf("P3NG-dtor: obj=%x stage=%x name=%x\n",
                      (unsigned)cpu->ecx,
                      (unsigned)srec_dbg_rd(cpu, cpu->ecx + 0x150u),
                      (unsigned)srec_dbg_rd(cpu, cpu->ecx + 0x138u));
          if (p3ng_obj && pc == 0x409A70u) {
            uint32_t st = srec_dbg_rd(cpu, p3ng_obj + 0x150u);
            uint32_t nm = srec_dbg_rd(cpu, p3ng_obj + 0x138u);
            if (st != p3ng_stage || nm != p3ng_name) {
              p3ng_stage = st;
              p3ng_name = nm;
              srec_logf("P3NG-state: obj=%x stage(+150)=%x name(+138)=%x "
                        "dW0=%x dW1=%x dW2=%x dW3=%x dW4=%x dW5=%x\n",
                        (unsigned)p3ng_obj, (unsigned)st, (unsigned)nm,
                        nm ? (unsigned)srec_dbg_rd(cpu, nm) : 0u,
                        nm ? (unsigned)srec_dbg_rd(cpu, nm + 4u) : 0u,
                        nm ? (unsigned)srec_dbg_rd(cpu, nm + 8u) : 0u,
                        nm ? (unsigned)srec_dbg_rd(cpu, nm + 0xcu) : 0u,
                        nm ? (unsigned)srec_dbg_rd(cpu, nm + 0x10u) : 0u,
                        nm ? (unsigned)srec_dbg_rd(cpu, nm + 0x14u) : 0u);
              {
                uint32_t c118 = srec_dbg_rd(cpu, p3ng_obj + 0x118u);
                uint32_t c120 = srec_dbg_rd(cpu, p3ng_obj + 0x120u);
                uint32_t v118 = (c118 >= 0x40000000u) ? srec_dbg_rd(cpu, c118) : 0u;
                uint32_t v120 = (c120 >= 0x40000000u) ? srec_dbg_rd(cpu, c120) : 0u;
                srec_logf("P3NG-ctx: +118=%x vt=%x +120=%x vt=%x "
                          "a118+48=%x a118+50=%x a120+48=%x a120+50=%x\n",
                          (unsigned)c118, (unsigned)v118, (unsigned)c120,
                          (unsigned)v120,
                          v118 ? (unsigned)srec_dbg_rd(cpu, v118 + 0x48u) : 0u,
                          v118 ? (unsigned)srec_dbg_rd(cpu, v118 + 0x50u) : 0u,
                          v120 ? (unsigned)srec_dbg_rd(cpu, v120 + 0x48u) : 0u,
                          v120 ? (unsigned)srec_dbg_rd(cpu, v120 + 0x50u) : 0u);
              }
            }
          }
        }
        /* ---- timing-agent (task-7): clock calibration and fade probes ----
         * 0x180F3322 = f_gameworld_f32fa after `ftol(raw*1e-6)` per sample:
         *              eax = raw frequency in MHz (raw = RDTSC/QPC-based Hz).
         * 0x180F3421 = after the median `ftol`: eax = low 32 bits of the
         *              frequency in Hz (3e9 -> 0xB2D05E00, negative; the code
         *              then adds 2^32), ebx = env+0x450.
         * 0x180F6EBA = the lazy env getter (guest 0x100F6EBA): log the
         *              globals [0x101B0330] (env) and [0x101B0338] (inited).
         * 0x180F6CDA / 0x180F536A = the env ctor and its timer-subobject ctor.
         * 0x180F32FA = the calibration function entry (f_gameworld_f32fa).
         * 0x180F7779 = f_gameworld_f776a AFTER `rdtsc` (the whole tail is one
         *              block): ecx = env, eax = rdtsc lo, edx = rdtsc hi; log
         *              the factor [env+0x460] and `rdtsc*factor` in ms next to
         *              the runtime wall clock.
         * 0x18025A35 = fade start (0x10025A10) after `now()`: ST(0) = now,
         *              esi = fade object (+0x28 start is stored next).
         * 0x1802628B = fade update (0x10026260) after `now()`: ST(0) = now,
         *              esi = fade object; log elapsed = (now-[esi+0x28])*2.5*255.
         * 0x1803D096 = P3NewGame tick after the fade update: [esp+0x20] = window
         *              object, [+0x160] fade active, [+0x161] fade done.
         * 0x1803D0BB = the tick's "fade done -> run the +0x118/+0x120 scripts"
         *              path (edi = window object; the Done script executes at
         *              the next call 0x10030FD0). */
        if (pc == 0x180F6EBAu) {
          static unsigned n;
          if (n < 3u)
            srec_logf("T-env: getter [0x181b0330]=%x [0x181b0338]=%x\n",
                      (unsigned)srec_dbg_rd(cpu, 0x181b0330u),
                      (unsigned)srec_dbg_rd(cpu, 0x181b0338u));
          n++;
        }
        if (pc == 0x180F6CDAu) {
          static unsigned n;
          if (n < 3u)
            srec_logf("T-env: ctor this=%x\n", (unsigned)cpu->ecx);
          n++;
        }
        if (pc == 0x180F536Au) {
          static unsigned n;
          if (n < 3u)
            srec_logf("T-env: timer-ctor this=%x\n", (unsigned)cpu->ecx);
          n++;
        }
        if (pc == 0x180F32FAu) {
          static unsigned n;
          if (n < 5u)
            srec_logf("T-cal-enter #%u this=%x os_ms=%u\n", n,
                      (unsigned)cpu->ecx,
                      (unsigned)(srec_os_ticks() / 1000000ull));
          n++;
        }
        if (pc == 0x180F3322u) {
          static unsigned n;
          if (n < 14u)
            srec_logf("T-cal-sample #%u eax=%x (MHz*? raw*1e-6 ftol)\n", n,
                      (unsigned)cpu->eax);
          n++;
        }
        if (pc == 0x180F3421u) {
          static unsigned n;
          if (n < 4u)
            srec_logf("T-cal-median #%u eax=%x ebx=%x\n", n,
                      (unsigned)cpu->eax, (unsigned)cpu->ebx);
          n++;
        }
        if (pc == 0x180F7779u) {
          static unsigned n;
          if (n < 6u || (n % 4000u) == 0u) {
            uint32_t lo = cpu->eax;
            uint32_t hi = cpu->edx;
            double fac = timing_rd_f64(cpu, cpu->ecx + 0x460u);
            double sec = (double)(int64_t)(((uint64_t)hi << 32) | lo) * fac;
            double freq = timing_rd_f64(cpu, cpu->ecx + 0x458u);
            srec_logf("T-clk #%u env=%x freq_hz=%u fac_x1e12=%u "
                      "sec_ms=%u os_ms=%u\n", n, (unsigned)cpu->ecx,
                      (unsigned)freq, (unsigned)(fac * 1e12),
                      timing_sec_ms(sec),
                      (unsigned)(srec_os_ticks() / 1000000ull));
          }
          n++;
        }
        if (pc == 0x18025A35u) {
          double now = (double)X87_ST(0);
          srec_logf("T-fade-start: fade=%x now_ms=%u os_ms=%u\n",
                    (unsigned)cpu->esi, timing_sec_ms(now),
                    (unsigned)(srec_os_ticks() / 1000000ull));
        }
        if (pc == 0x1802628Bu) {
          static unsigned n;
          double now = (double)X87_ST(0);
          double start = timing_rd_f64(cpu, cpu->esi + 0x28u);
          double el = (now - start) * 2.5 * 255.0;
          if (n < 12u || (n % 200u) == 0u)
            srec_logf("T-fade-upd #%u fade=%x now_ms=%u start_ms=%u el=%d "
                      "os_ms=%u\n", n, (unsigned)cpu->esi,
                      timing_sec_ms(now), timing_sec_ms(start),
                      (int)(el > 1e9 ? 1e9 : el),
                      (unsigned)(srec_os_ticks() / 1000000ull));
          n++;
        }
        if (pc == 0x1803D096u) {
          static int last_done = -1;
          static unsigned n;
          uint32_t obj = srec_dbg_rd(cpu, cpu->esp + 0x20u);
          unsigned done = obj ? (srec_dbg_rd(cpu, obj + 0x161u) & 0xFFu) : 0u;
          if ((int)done != last_done || n < 2u) {
            last_done = (int)done;
            srec_logf("T-tick-fade: obj=%x active=%x done=%x os_ms=%u\n",
                      (unsigned)obj,
                      (unsigned)(obj ? (srec_dbg_rd(cpu, obj + 0x160u) & 0xFFu) : 0u),
                      (unsigned)done,
                      (unsigned)(srec_os_ticks() / 1000000ull));
          }
          n++;
        }
        if (pc == 0x1803D0BBu) {
          static unsigned n;
          if (n < 12u)
            srec_logf("T-script-run #%u obj=%x os_ms=%u\n", n,
                      (unsigned)cpu->edi,
                      (unsigned)(srec_os_ticks() / 1000000ull));
          n++;
          /* capload-agent (task-8/task-7): the tick re-ran the two Done scripts
           * every frame while the P3NewGame window outlived the new-game
           * transition (host T-script-run #0..#11 every ~7 ms for ~11 s ->
           * repeated setgamekey/gui_next 11/cg_newgame + script compilation ->
           * heap churn; see work/agent_campaign_load.md §5).  Clear the fade
           * "active" byte (+0x160) of the window here: the current frame still
           * runs both scripts (0x1003D0BB path), the next tick takes the
           * 0x1003D01F early-out (fade inactive) and skips them. */
          if (cpu->edi >= 0x40000000u)
            srec_dbg_wr(cpu, cpu->edi + 0x160u, 0u);
        }
        /* ---- capload-agent (task-8): campaign new-game mixer fault --------
         * Device session 17330: after the P3NewGame Done scripts the new-game
         * storybook (VIDEOS/stl01.xrg: *VIDEO STL01_01 + *SOUND sbnarrator1)
         * starts, the campaign world re-precaches (loadgate init #2),
         * Waves_0.xwc loads, two dsbridge buffers are created (179 ms / 898 ms)
         * and then `guest fault (st32) at 0x80000000 pc=0x100BEED0` halts the
         * guest (the Java renderer-smoke-test checkerboard follows).
         *
         * MSystem 0x100D2D80..0x100D3160 (F2) is the per-channel megamix:
         *   - `[esi]` is the array of channel buffer pointers read at
         *     0x100D2E74 / 0x100D2FF2 / 0x100D30A6 / 0x100D3117;
         *   - at 0x100D3112 it takes buf = [[esi]+ebx*4] and (when the
         *     per-channel flag at [ebp-0x14][ebx] is non-zero) calls
         *     0x100BEED0(buf, ...) which zeroes/mixes it with `rep stosd`;
         * 0x100D2430..0x100D2D7E (F1) prepares the channels: 0x100D270C is
         * the block right after the 0x10070B10 arena alloc, and it stores the
         * returned buffer pointer into the slot [ebx]; 0x100D2200 (ctor) and
         * 0x100D2060 (dtor) create/destroy the 0xC88-byte object.
         * 0x10070B10 returns [arena+0x44] + [arena+0x48] (bump allocator).
         * Healthy guest data pointers live in [0x40000000, 0x80000000)
         * (heap 0x40000000..0x50000000, VA window 0x50000000..0x80000000; the
         * value 0x80000000 is the exclusive end and the fault address).
         * Probes are rate-limited for healthy pointers and log EVERY
         * suspicious value (below 0x40000000 or >= 0x80000000). */
        if (pc == 0x100D2D80u) {
          static unsigned n;
          uint32_t th = cpu->ecx, arr = srec_dbg_rd(cpu, th);
          int arr_ok = (arr >= 0x40000000u && arr < 0x80000000u);
          uint32_t b0 = arr_ok ? srec_dbg_rd(cpu, arr) : 0u;
          uint32_t b1 = arr_ok ? srec_dbg_rd(cpu, arr + 4u) : 0u;
          uint32_t b2 = arr_ok ? srec_dbg_rd(cpu, arr + 8u) : 0u;
          uint32_t b3 = arr_ok ? srec_dbg_rd(cpu, arr + 0xcu) : 0u;
          int bad = !arr_ok || b0 < 0x40000000u || b0 >= 0x80000000u;
          if (n < 10u || bad) {
            uint32_t p40 = srec_dbg_rd(cpu, th + 0x40u);
            uint32_t p68 = srec_dbg_rd(cpu, th + 0x68u);
            srec_logf("campl-mix #%u this=%x [this]=%x b0=%x b1=%x b2=%x "
                      "b3=%x +8=%x "
                      "+18=%x +1c=%x +20=%x +24=%x +28=%x +40=%x +68=%x "
                      "[40+4]=%x [40+68]=%x\n", n, (unsigned)th,
                      (unsigned)arr, (unsigned)b0, (unsigned)b1,
                      (unsigned)b2, (unsigned)b3,
                      (unsigned)srec_dbg_rd(cpu, th + 8u),
                      (unsigned)srec_dbg_rd(cpu, th + 0x18u),
                      (unsigned)srec_dbg_rd(cpu, th + 0x1cu),
                      (unsigned)srec_dbg_rd(cpu, th + 0x20u),
                      (unsigned)srec_dbg_rd(cpu, th + 0x24u),
                      (unsigned)srec_dbg_rd(cpu, th + 0x28u),
                      (unsigned)p40, (unsigned)p68,
                      (unsigned)(p40 >= 0x40000000u ? srec_dbg_rd(cpu, p40 + 4u) : 0u),
                      (unsigned)(p40 >= 0x40000000u ? srec_dbg_rd(cpu, p40 + 0x68u) : 0u));
          }
          n++;
        }
        if (pc == 0x100D2E30u || pc == 0x100D2FF0u || pc == 0x100D3112u) {
          static unsigned n_e30, n_f0, n_112;
          unsigned *pn = (pc == 0x100D2E30u) ? &n_e30 :
                         (pc == 0x100D2FF0u) ? &n_f0 : &n_112;
          uint32_t th = cpu->esi, arr = srec_dbg_rd(cpu, th);
          uint32_t ebx = cpu->ebx;
          int arr_ok = (arr >= 0x40000000u && arr < 0x80000000u);
          uint32_t buf = (arr_ok && ebx < 64u) ? srec_dbg_rd(cpu, arr + ebx * 4u) : 0u;
          int bad = !arr_ok || buf < 0x40000000u || buf >= 0x80000000u;
          if (*pn < 8u || bad) {
            uint32_t flarr = srec_dbg_rd(cpu, cpu->ebp + 0xffffffeCu); /* [ebp-0x14] */
            uint32_t fl = (flarr >= 0x40000000u && flarr < 0x80000000u && ebx < 64u)
                              ? srec_dbg_rd(cpu, flarr + ebx * 4u) : 0u;
            srec_logf("campl-ch%s #%u pc=%x this=%x ebx=%u arr=%x buf=%x "
                      "[esi+8]=%x [esi+18]=%x [esi+1c]=%x [esi+20]=%x "
                      "flagarr([ebp-14])=%x flag=%x [ebp-18]=%x [ebp-10]=%x\n",
                      (pc == 0x100D2E30u) ? "loop" :
                      (pc == 0x100D2FF0u) ? "fade" : "beed",
                      *pn, (unsigned)pc, (unsigned)th, (unsigned)ebx,
                      (unsigned)arr, (unsigned)buf,
                      (unsigned)srec_dbg_rd(cpu, th + 8u),
                      (unsigned)srec_dbg_rd(cpu, th + 0x18u),
                      (unsigned)srec_dbg_rd(cpu, th + 0x1cu),
                      (unsigned)srec_dbg_rd(cpu, th + 0x20u),
                      (unsigned)flarr, (unsigned)fl,
                      (unsigned)srec_dbg_rd(cpu, cpu->ebp + 0xffffffe8u),
                      (unsigned)srec_dbg_rd(cpu, cpu->ebp + 0xfffffff0u));
          }
          (*pn)++;
        }
        if (pc == 0x100BEED0u) {
          static unsigned n;
          uint32_t buf = cpu->ecx;
          int bad = buf < 0x40000000u || buf >= 0x80000000u;
          if (n < 8u || bad)
            srec_logf("campl-beed0 #%u buf=%x edx=%x a1=%x a2=%x a3=%x "
                      "a4=%x ret=%x esp=%x tid=%u\n", n, (unsigned)buf,
                      (unsigned)cpu->edx,
                      (unsigned)srec_dbg_rd(cpu, cpu->esp + 4u),
                      (unsigned)srec_dbg_rd(cpu, cpu->esp + 8u),
                      (unsigned)srec_dbg_rd(cpu, cpu->esp + 0xcu),
                      (unsigned)srec_dbg_rd(cpu, cpu->esp + 0x10u),
                      (unsigned)srec_dbg_rd(cpu, cpu->esp),
                      (unsigned)cpu->esp, (unsigned)srec_current_thread);
          n++;
        }
        if (pc == 0x100D270Cu) {
          static unsigned n;
          uint32_t p = cpu->eax, slot = cpu->ebx, th = cpu->esi;
          int bad = p < 0x40000000u || p >= 0x80000000u;
          if (n < 10u || bad)
            srec_logf("campl-alloc #%u p=%x slot=%x [slot]=%x this=%x "
                      "arena_base(+44)=%x used(+48)=%x cap(+4c)=%x\n", n,
                      (unsigned)p, (unsigned)slot,
                      (unsigned)srec_dbg_rd(cpu, slot),
                      (unsigned)th,
                      (unsigned)srec_dbg_rd(cpu, th + 0x44u),
                      (unsigned)srec_dbg_rd(cpu, th + 0x48u),
                      (unsigned)srec_dbg_rd(cpu, th + 0x4cu));
          n++;
        }
        if (pc == 0x10070B10u) {
          static unsigned n;
          uint32_t th = cpu->ecx, base = srec_dbg_rd(cpu, th + 0x44u),
                   used = srec_dbg_rd(cpu, th + 0x48u),
                   cap = srec_dbg_rd(cpu, th + 0x4cu);
          uint32_t res = base + used;
          int bad = base != 0u && (res < 0x40000000u || res >= 0x80000000u ||
                                   base < 0x40000000u || base >= 0x80000000u);
          if (n < 14u || bad)
            srec_logf("campl-arena #%u this=%x size=%x base(+44)=%x "
                      "used(+48)=%x cap(+4c)=%x res=%x\n", n,
                      (unsigned)th, (unsigned)cpu->edx, (unsigned)base,
                      (unsigned)used, (unsigned)cap, (unsigned)res);
          n++;
        }
        if (pc == 0x100D2200u) {
          static unsigned n;
          if (n < 10u)
            srec_logf("campl-ctor #%u ecx=%x edx=%x [ecx+1c]=%x [edx+1c]=%x\n",
                      n, (unsigned)cpu->ecx, (unsigned)cpu->edx,
                      (unsigned)srec_dbg_rd(cpu, cpu->ecx + 0x1cu),
                      (unsigned)srec_dbg_rd(cpu, cpu->edx + 0x1cu));
          n++;
        }
        if (pc == 0x100D2060u) {
          static unsigned n;
          if (n < 14u)
            srec_logf("campl-dtor #%u obj=%x [0]=%x [8]=%x [18]=%x [1c]=%x "
                      "[20]=%x [24]=%x [40]=%x [44]=%x [48]=%x [4c]=%x\n", n,
                      (unsigned)cpu->ecx,
                      (unsigned)srec_dbg_rd(cpu, cpu->ecx),
                      (unsigned)srec_dbg_rd(cpu, cpu->ecx + 8u),
                      (unsigned)srec_dbg_rd(cpu, cpu->ecx + 0x18u),
                      (unsigned)srec_dbg_rd(cpu, cpu->ecx + 0x1cu),
                      (unsigned)srec_dbg_rd(cpu, cpu->ecx + 0x20u),
                      (unsigned)srec_dbg_rd(cpu, cpu->ecx + 0x24u),
                      (unsigned)srec_dbg_rd(cpu, cpu->ecx + 0x40u),
                      (unsigned)srec_dbg_rd(cpu, cpu->ecx + 0x44u),
                      (unsigned)srec_dbg_rd(cpu, cpu->ecx + 0x48u),
                      (unsigned)srec_dbg_rd(cpu, cpu->ecx + 0x4cu));
          n++;
        }
        if (pc == 0x100D2430u) {
          static unsigned n;
          if (n < 10u)
            srec_logf("campl-prep #%u this=%x [this]=%x +8=%x +18=%x +1c=%x "
                      "+20=%x +24=%x +28=%x +40=%x +44=%x +48=%x +4c=%x "
                      "+68=%x [40+4]=%x [40+68]=%x\n", n, (unsigned)cpu->ecx,
                      (unsigned)srec_dbg_rd(cpu, cpu->ecx),
                      (unsigned)srec_dbg_rd(cpu, cpu->ecx + 8u),
                      (unsigned)srec_dbg_rd(cpu, cpu->ecx + 0x18u),
                      (unsigned)srec_dbg_rd(cpu, cpu->ecx + 0x1cu),
                      (unsigned)srec_dbg_rd(cpu, cpu->ecx + 0x20u),
                      (unsigned)srec_dbg_rd(cpu, cpu->ecx + 0x24u),
                      (unsigned)srec_dbg_rd(cpu, cpu->ecx + 0x28u),
                      (unsigned)srec_dbg_rd(cpu, cpu->ecx + 0x40u),
                      (unsigned)srec_dbg_rd(cpu, cpu->ecx + 0x44u),
                      (unsigned)srec_dbg_rd(cpu, cpu->ecx + 0x48u),
                      (unsigned)srec_dbg_rd(cpu, cpu->ecx + 0x4cu),
                      (unsigned)srec_dbg_rd(cpu, cpu->ecx + 0x68u),
                      (unsigned)(srec_dbg_rd(cpu, cpu->ecx + 0x40u) >= 0x40000000u
                                 ? srec_dbg_rd(cpu, srec_dbg_rd(cpu, cpu->ecx + 0x40u) + 4u) : 0u),
                      (unsigned)(srec_dbg_rd(cpu, cpu->ecx + 0x40u) >= 0x40000000u
                                 ? srec_dbg_rd(cpu, srec_dbg_rd(cpu, cpu->ecx + 0x40u) + 0x68u) : 0u));
          n++;
        }
        /* capload-agent (task-20): campaign-map hang diagnostics.
         * Device 12:15:12: after Gui_Map_01 opens, the main thread hangs in
         * the MSystem wait helper 0x1000620A (loop 0x10006230:
         * LeaveCS(this+8); Sleep(1); EnterCS(this+8)) waiting for
         * [this+0x3c]/[this+0x40] to drain.  Callers: 0x10007F7A (dtor of the
         * wait object) and 0x1007AA2D (f_msystem_7a9f0).  Probe: who enters,
         * on which object, and the counter values (first 12 + any nonzero
         * counters, capped at 90 lines). */
        if (pc == 0x1000620Au) {
          static unsigned n, m;
          uint32_t th = cpu->ecx;
          uint32_t c3c = srec_dbg_rd(cpu, th + 0x3cu);
          uint32_t c40 = srec_dbg_rd(cpu, th + 0x40u);
          if (n < 12u || c3c || c40) {
            if (m < 90u) {
              srec_logf("mapwait-enter #%u tid=%u ret=%x this=%x [3c]=%x "
                        "[40]=%x [44]=%x [48]=%x [4]=%x [esp+4]=%x\n",
                        m, (unsigned)srec_current_thread,
                        (unsigned)srec_dbg_rd(cpu, cpu->esp),
                        (unsigned)th, (unsigned)c3c, (unsigned)c40,
                        (unsigned)srec_dbg_rd(cpu, th + 0x44u),
                        (unsigned)srec_dbg_rd(cpu, th + 0x48u),
                        (unsigned)srec_dbg_rd(cpu, th + 4u),
                        (unsigned)srec_dbg_rd(cpu, cpu->esp + 4u));
              m++;
            }
          }
          n++;
        }
        if (pc == 0x10007F7Au) {
          static unsigned n;
          if (n < 24u)
            srec_logf("mapwait-dtor #%u tid=%u ret=%x this=%x [3c]=%x "
                      "[40]=%x [44]=%x [48]=%x [4]=%x\n", n,
                      (unsigned)srec_current_thread,
                      (unsigned)srec_dbg_rd(cpu, cpu->esp),
                      (unsigned)cpu->ecx,
                      (unsigned)srec_dbg_rd(cpu, cpu->ecx + 0x3cu),
                      (unsigned)srec_dbg_rd(cpu, cpu->ecx + 0x40u),
                      (unsigned)srec_dbg_rd(cpu, cpu->ecx + 0x44u),
                      (unsigned)srec_dbg_rd(cpu, cpu->ecx + 0x48u),
                      (unsigned)srec_dbg_rd(cpu, cpu->ecx + 4u));
          n++;
        }
        if (pc == 0x1007A9F0u) {
          static unsigned n;
          if (n < 16u)
            srec_logf("mapwait-callB #%u tid=%u ret=%x this=%x\n", n,
                      (unsigned)srec_current_thread,
                      (unsigned)srec_dbg_rd(cpu, cpu->esp),
                      (unsigned)cpu->ecx);
          n++;
        }
        if (pc == 0x1007A830u) {
          static unsigned n;
          if (n < 16u)
            srec_logf("mapwait-big #%u tid=%u ret=%x this=%x\n", n,
                      (unsigned)srec_current_thread,
                      (unsigned)srec_dbg_rd(cpu, cpu->esp),
                      (unsigned)cpu->ecx);
          n++;
        }
        if (pc == 0x1000625Au) {
          static unsigned n;
          if (n < 8u)
            srec_logf("mapwait-signal #%u tid=%u ret=%x this=%x [3c]=%x "
                      "[40]=%x [48]=%x\n", n,
                      (unsigned)srec_current_thread,
                      (unsigned)srec_dbg_rd(cpu, cpu->esp),
                      (unsigned)cpu->ecx,
                      (unsigned)srec_dbg_rd(cpu, cpu->ecx + 0x3cu),
                      (unsigned)srec_dbg_rd(cpu, cpu->ecx + 0x40u),
                      (unsigned)srec_dbg_rd(cpu, cpu->ecx + 0x48u));
          n++;
        }
        if (pc == 0x12023010u) {
          /* MCCdyn MFile.cpp CCFile::ConnectStream: clears the provider
           * ([this+0x10]=0, mode [this+0x14]=0) and connects a new stream.
           * Logged to see whether a reconnect/free on one thread races with
           * the streaming thread's CCFile::Seek (the null-pc crash). */
          uint32_t th = cpu->ecx;
          srec_logf("CCFile-Connect: this=%x [this+8]=%x [this+10]=%x "
                    "[this+14]=%x ret=%x tid=%u esp=%x\n", (unsigned)th,
                    (unsigned)srec_dbg_rd(cpu, th + 8u),
                    (unsigned)srec_dbg_rd(cpu, th + 0x10u),
                    (unsigned)srec_dbg_rd(cpu, th + 0x14u),
                    (unsigned)srec_dbg_rd(cpu, cpu->esp),
                    (unsigned)cpu->tid, (unsigned)cpu->esp);
        }
        if (pc == 0x1007b220u) {
          /* MSound_Streaming streamed-voice prepare: log each call with the
           * stream object's size/format fields (the worker crashes right
           * after one of these whenever the spawn's loop sound appears). */
          uint32_t th = cpu->ecx;
          static unsigned b220n;
          if (b220n++ < 6u)
            srec_logf("Stream-b220: ecx=%x arg1=%x arg2=%x arg3=%x ret=%x "
                      "tid=%u esp=%x | +170=%x +174=%x +178=%x +18c=%x "
                      "+10=%x +ec=%x +128=%x\n",
                      (unsigned)th,
                      (unsigned)srec_dbg_rd(cpu, cpu->esp + 4u),
                      (unsigned)srec_dbg_rd(cpu, cpu->esp + 8u),
                      (unsigned)srec_dbg_rd(cpu, cpu->esp + 0xcu),
                      (unsigned)srec_dbg_rd(cpu, cpu->esp),
                      (unsigned)cpu->tid, (unsigned)cpu->esp,
                      (unsigned)srec_dbg_rd(cpu, th + 0x170u),
                      (unsigned)srec_dbg_rd(cpu, th + 0x174u),
                      (unsigned)srec_dbg_rd(cpu, th + 0x178u),
                      (unsigned)srec_dbg_rd(cpu, th + 0x18cu),
                      (unsigned)srec_dbg_rd(cpu, th + 0x10u),
                      (unsigned)srec_dbg_rd(cpu, th + 0xecu),
                      (unsigned)srec_dbg_rd(cpu, th + 0x128u));
        }
        if (pc == 0x12023490u && cpu->tid != 0u) {
          /* CCFile::Seek about to run on the worker thread right before the
           * null-pc crash: log the object it is given. */
          uint32_t th = cpu->ecx;
          uint32_t prov = srec_dbg_rd(cpu, th + 0x10u);
          srec_logf("CCFile-Seek: this=%x mode(+14)=%x prov(+10)=%x "
                    "[prov]=%x [this+8]=%x [this+c]=%x tid=%u esp=%x\n",
                    (unsigned)th, (unsigned)srec_dbg_rd(cpu, th + 0x14u),
                    (unsigned)prov,
                    (unsigned)(prov ? srec_dbg_rd(cpu, prov) : 0u),
                    (unsigned)srec_dbg_rd(cpu, th + 8u),
                    (unsigned)srec_dbg_rd(cpu, th + 0xcu),
                    (unsigned)cpu->tid, (unsigned)cpu->esp);
          if (srec_dbg_rd(cpu, th + 0x14u) == 0u && th)
            srec_watch_ccfile = th;
        }
        if (pc == 0x1201283au && cpu->tid != 0u) {
          uint32_t th = cpu->ecx;
          srec_logf("MCCdyn-close: this=%x ret=%x [this]=%x [this+8]=%x "
                    "[this+10]=%x [this+14]=%x tid=%u esp=%x\n",
                    (unsigned)th, (unsigned)srec_dbg_rd(cpu, cpu->esp),
                    (unsigned)srec_dbg_rd(cpu, th),
                    (unsigned)srec_dbg_rd(cpu, th + 8u),
                    (unsigned)srec_dbg_rd(cpu, th + 0x10u),
                    (unsigned)srec_dbg_rd(cpu, th + 0x14u),
                    (unsigned)cpu->tid, (unsigned)cpu->esp);
        }
        static unsigned long long hb_blocks;
        static uint32_t trail[4][12];
        static unsigned trail_pos[4];
        unsigned th = cpu->tid & 3u;
        trail[th][trail_pos[th]++ % 12u] = pc;
        if (pc == 0x100065FAu) {   /* lookup progress: is the name walk advancing? */
          static unsigned n;
          if ((n++ % 500u) == 0u) {
            char a[28], b[28];
            unsigned i;
            for (i = 0; i + 1 < sizeof a && i < 24u; i++) {
              int ch = load8(cpu, cpu->ecx + i);
              a[i] = (char)ch;
              if (!ch) break;
            }
            a[i] = 0;
            for (i = 0; i + 1 < sizeof b && i < 24u; i++) {
              int ch = load8(cpu, cpu->edx + i);
              b[i] = (char)ch;
              if (!ch) break;
            }
            b[i] = 0;
            srec_logf("lookup progress #%u thread=%u: \"%s\" vs \"%s\"\n", n,
                        srec_current_thread, a, b);
          }
        }
        if (pc == 0x40AF03u) {   /* flip site: object, vtable slot 0x60, thread */
          static unsigned n;
          if ((n++ % 50u) == 0u) {
            uint32_t obj = (uint32_t)load32(cpu, cpu->ebp + 8u);
            uint32_t vt = obj ? (uint32_t)load32(cpu, obj) : 0u;
            srec_logf("flip site #%u: obj=%x vtbl=%x slot60=%x thread=%u\n", n,
                      (unsigned)obj, (unsigned)vt,
                      (unsigned)(vt ? load32(cpu, vt + 0x60u) : 0u),
                      srec_current_thread);
          }
        }
        if (pc == 0x409A76u) {   /* frame fn entry: is the frame function still called? */
          static unsigned n;
          if ((n++ % 200u) == 0u)
            srec_logf("frame fn entry #%u: caller=%x thread=%u esp=%x\n", n,
                      (unsigned)load32(cpu, cpu->esp), srec_current_thread,
                      (unsigned)cpu->esp);
        }
        /* =================== SREC_WAITLOOP_PROBE (temporary) =================
         * The launch thread parks in a Sleep(0.05)-polling loop.  Two such loops
         * exist in MSystem:
         *   0x100C8C90  body: while (!(this->[4] & 2)) { [this+0x10]->vt[0xf8](); Sleep(0.05f); }
         *   0x1008E046  body: while (!(this->[4] & 2)) { (this-0x168)->vt[0x120](); Sleep([this+0x34c]); }
         * [4] bit 0 / bit 1 are read by vtable slots +0x8 / +0xc, and bit 1 is
         * *set* by vtable slot +0x14 = 0x10005D5A ("or dword [ecx+4], 2"), so the
         * loop exits when somebody calls the object's own "signal" method.
         * This probe logs that word every few iterations, who signals it, and
         * where every guest thread currently sits. */
        {
          static uint32_t thpc[4];
          static unsigned long long disp;
          static unsigned long long next_disp;
          static unsigned wl_n[2];
          static unsigned sig_n;
          static uint32_t t0pc, t0esp;
          static uint32_t wl_this[2], wl_f4v[2];
          static unsigned st_n, rd_n, rdok_n;
          unsigned th = cpu->tid & 3u;
          thpc[th] = pc;
          /* TEMPORARY load-phase profiler: one sample every 30 ms (wall clock)
           * with every thread's pc and the blocks each thread dispatched since
           * the previous sample.  A large d0 with psample t0 inside guest code
           * means the loader is CPU-bound in the guest; a near-zero d0 while
           * wall time passes means it is blocked in a shim or in the log
           * writer.  Enabled with SREC_QUIET_LOAD=1. */
          g_ld_disp[th]++;
          if (srec_quiet_load) {
            extern uint64_t os_tick_ms(void);
            uint64_t now_ms = os_tick_ms();
            if (now_ms >= g_ld_next_ms) {
              g_ld_next_ms = now_ms + 30u;
              srec_logf("psample t0=%x t1=%x t2=%x t3=%x "
                        "d0=%u d1=%u d2=%u d3=%u\n",
                        (unsigned)thpc[0], (unsigned)thpc[1],
                        (unsigned)thpc[2], (unsigned)thpc[3],
                        (unsigned)(g_ld_disp[0] - g_ld_last[0]),
                        (unsigned)(g_ld_disp[1] - g_ld_last[1]),
                        (unsigned)(g_ld_disp[2] - g_ld_last[2]),
                        (unsigned)(g_ld_disp[3] - g_ld_last[3]));
              g_ld_last[0] = g_ld_disp[0];
              g_ld_last[1] = g_ld_disp[1];
              g_ld_last[2] = g_ld_disp[2];
              g_ld_last[3] = g_ld_disp[3];
            }
          }
          if (th == 0u) { t0pc = pc; t0esp = cpu->esp; }
          if (++disp >= next_disp) {
            next_disp = disp + 5000000ull;
            srec_logf("t0-sample pc=%x esp=%x stk=%x %x %x %x %x | thpc t1=%x "
                      "t2=%x t3=%x | waits=%u sig=%u reads=%u | wl0=%x/f4=%x "
                      "wl1=%x/f4=%x\n",
                      (unsigned)t0pc, (unsigned)t0esp,
                      (unsigned)srec_dbg_rd(cpu, t0esp),
                      (unsigned)srec_dbg_rd(cpu, t0esp + 4),
                      (unsigned)srec_dbg_rd(cpu, t0esp + 8),
                      (unsigned)srec_dbg_rd(cpu, t0esp + 0xc),
                      (unsigned)srec_dbg_rd(cpu, t0esp + 0x10),
                      (unsigned)thpc[1], (unsigned)thpc[2], (unsigned)thpc[3],
                      wl_n[0] + wl_n[1], sig_n, rd_n,
                      (unsigned)wl_this[0], (unsigned)wl_f4v[0],
                      (unsigned)wl_this[1], (unsigned)wl_f4v[1]);
          }
          if (pc == 0x100C8C90u || pc == 0x100C8CB6u || pc == 0x1008E046u) {
            int k = (pc == 0x1008E046u) ? 1 : 0;
            uint32_t t = cpu->esi;
            uint32_t n = wl_n[k]++;
            wl_this[k] = t;
            wl_f4v[k] = srec_dbg_rd(cpu, t + 4);
            if ((n % 2000u) == 0u) {
              uint32_t f4 = srec_dbg_rd(cpu, t + 4);
              srec_logf("waitloop%d #%u th=%u this=%x vt=%x f4=%x done=%u "
                        "fc=%x [10]=%x pump=%x/%x\n",
                        k, n, (unsigned)th, (unsigned)t,
                        (unsigned)srec_dbg_rd(cpu, t), (unsigned)f4,
                        (unsigned)((f4 >> 1) & 1u),
                        (unsigned)srec_dbg_rd(cpu, t + 0xc),
                        (unsigned)srec_dbg_rd(cpu, t + 0x10),
                        (unsigned)srec_dbg_rd(cpu, 0x1011fcf4u + 0xf8u),
                        (unsigned)srec_dbg_rd(cpu, 0x1011fcb8u + 0x120u));
            }
          }
          if (pc == 0x10005D5Au) {    /* vtable+0x14: flags |= 2 (loop exit) */
            if ((sig_n++ % 4u) == 0u)
              srec_logf("waitloop-signal #%u th=%u this=%x flags=%x\n", sig_n,
                        (unsigned)th, (unsigned)cpu->ecx,
                        (unsigned)srec_dbg_rd(cpu, cpu->ecx + 4));
          }
          /* MCCDyn async stream step (0x10026B80) + the ReadFile wrapper
           * (0x10011B3A): does the loader keep polling a request? */
          if (pc == 0x10026B9Eu) {
            if ((st_n++ % 400u) == 0u)
              srec_logf("stream-step #%u th=%u this=%x req=%x cached=%x want=%x "
                        "reqdone=%x reqoff=%x\n", st_n, (unsigned)th,
                        (unsigned)cpu->esi,
                        (unsigned)srec_dbg_rd(cpu, cpu->esi + 8),
                        (unsigned)srec_dbg_rd(cpu, cpu->esi + 0x10),
                        (unsigned)srec_dbg_rd(cpu, cpu->esi + 0xc),
                        (unsigned)srec_dbg_rd(cpu,
                                              srec_dbg_rd(cpu, cpu->esi + 8) + 0x18),
                        (unsigned)srec_dbg_rd(cpu, cpu->esi + 0x30));
          }
          if (pc == 0x10011C4Bu) {
            rd_n++;
            if (srec_dbg_rd(cpu, cpu->eax) != 0) rdok_n++;
          }
        }
        /* ================= SREC_WAITLOOP_PROBE end ========================== */
        /* =================== SREC_ACTDBG_PROBE (temporary) ==================
         * World-activation hunt (docs/evidence/level_render.md, section
         * "2026-12-01 world activation hunt").  Default off, SREC_ACTDBG=1.
         *
         * A. Engine console traffic, so the engine narrates its own world
         *    load.  GameWorld 0x18101788 is the `ConsoleWriteL` import thunk
         *    (CStr by value at [esp+4]/[esp+8]); 0x1810179A is the
         *    `CConsole::ExecuteString` thunk (same CStr layout).
         * B. The MSystem work-queue thread (thread 1): its loop head
         *    0x1007E106, the worker it calls 0x1007D8A0, the CEvent wait
         *    0x10005ECA (returns 1 = signalled, 0 = timeout), the CEvent
         *    signal 0x10005EFA (PulseEvent) and the job-submit block
         *    0x1007E03E which feeds the queue and signals that event.
         * C. Entry counters for the CWorld_ServerCore world/object chain, so
         *    "is the walker entered at all" is answered directly.
         */
        if (srec_actdbg) {
          static unsigned cons_n, cons_dup;
          static char cons_last[96];
          static unsigned w_n, w_sig, w_to, sig_n, sub_n, pulse_n;
          static unsigned loop_n, work_n;
          static unsigned ent_n[48];
          static const struct { uint32_t va; const char *name; }
          ent_tab[48] = {
            {0x1808D8B6u, "ReadModel"},              /* WDataRes_Models */
            {0x180C1EF5u, "World_Init"},
            {0x180C1065u, "World_Change"},
            {0x180C173Au, "World_Change_game"},
            {0x180C0615u, "World_Load"},
            {0x180C0B07u, "CWorld_Load"},
            {0x180C1AC5u, "World_LoadObjects"},
            {0x180C282Bu, "World_SpawnObjectsFromMap"},
            {0x180BF255u, "World_SpawnObjectsFromXSV"},
            {0x180BF368u, "World_SpawnObjectsFromXSV2"},
            {0x180C0425u, "World_LoadPlayers"},
            {0x180BE7FFu, "World_SetGame"},
            {0x180BC0B6u, "Simulate"},
            {0x180BF085u, "SpawnFromMap_inmem"},
            {0x180B16ACu, "CWorld_Client_factory"},
            {0x180B7B46u, "Object_path1"},
            {0x180B7C15u, "Object_path2"},
            {0x180B7D50u, "Object_path3"},
            {0x160D0720u, "GameClasses_factory"},
            /* server -> client replication / client-world side (added for the
             * "objects created but nothing drawn" question) */
            {0x1809CCD0u, "ObjectMgr_CreateByName"},
            {0x180AE817u, "CreateClientUpdate"},
            {0x180B6119u, "Net_OnMessage"},
            {0x180C4276u, "ClientCore_Register"},
            {0x180C5BB6u, "ClientCore_Create"},
            {0x180C6990u, "ClientCore_World_Init"},
            /* net queue / local-client delivery (added for the replication gap) */
            {0x180B5570u, "Srv_Net_PutMsg"},
            {0x180CD690u, "Net_PutMsg"},
            {0x180CD7A7u, "Net_GetMsg"},
            {0x180CD8A0u, "Net_SetConnection"},
            {0x180CD750u, "Net_Recv_pump"},
            {0x180CDC1Du, "UnpackClientUpdate_consumer"},
            {0x180ADF1Du, "Client_Connect"},
            {0x180B4B70u, "NetMsg_SendToObject"},
            {0x180B4C10u, "NetMsg_SendToClass"},
            {0x180CBFC0u, "ClientCore_Net_OnMessage"},
            {0x180CC980u, "ClientCore_FrameComplete"},
            {0x180C4D60u, "Client_Net_OnMessage"},
            /* render-side object construction (does the client build scene nodes?) */
            {0x1411A43Cu, "MXR_scene_obj_ctor"},
            {0x1A008400u, "RndrGL_obj_ctor"},
            {0x1A040C44u, "RndrGL_flush"},
            {0x1407B54Cu, "MXR_submit"},
            {0x1602BCF0u, "WorldSpawn_OnClientRender"},
            {0x1601F810u, "GetModel_by_index"},
            {0x180C767Du, "Render_EnumerateView"},
            {0u, (const char *)0}
          };
          unsigned k;
          /* ---- A: console traffic ---- */
          if (pc == 0x18101788u || pc == 0x1810179Au) {
            if (cons_n < 700u) {
              uint32_t a0 = srec_dbg_rd(cpu, cpu->esp + 4u);
              uint32_t a1 = srec_dbg_rd(cpu, cpu->esp + 8u);
              uint32_t sp = 0;
              char buf[96];
              int m, printable, same;
              if (a0 >= 0x10000u && a0 < 0x80000000u) {
                uint32_t d0 = srec_dbg_rd(cpu, a0);
                if ((d0 & 0xFFu) >= 0x20u && (d0 & 0xFFu) < 0x7Fu) sp = a0;
                else if (d0 >= 0x10000u && d0 < 0x80000000u) sp = d0;
              }
              if (sp == 0u && a1 >= 0x10000u && a1 < 0x80000000u) {
                uint32_t d1 = srec_dbg_rd(cpu, a1);
                if ((d1 & 0xFFu) >= 0x20u && (d1 & 0xFFu) < 0x7Fu) sp = a1;
                else if (d1 >= 0x10000u && d1 < 0x80000000u) sp = d1;
              }
              printable = 0;
              for (m = 0; m < 88; m++) {
                uint32_t d = sp ? srec_dbg_rd(cpu, sp + (uint32_t)m) : 0u;
                unsigned ch = d & 0xFFu;
                if (sp == 0u || ch == 0u) break;
                buf[m] = (ch >= 0x20u && ch < 0x7Fu) ? (char)ch : '?';
                printable += (ch >= 0x20u && ch < 0x7Fu) ? 1 : 0;
              }
              buf[m] = 0;
              if (sp == 0u && cons_dup < 40u) {
                cons_dup++;
                srec_logf("console-miss #%u th=%u ret=%x a0=%x a1=%x "
                          "[a0]=%x [a1]=%x\n", cons_dup,
                          (unsigned)srec_current_thread,
                          (unsigned)srec_dbg_rd(cpu, cpu->esp),
                          (unsigned)a0, (unsigned)a1,
                          (unsigned)srec_dbg_rd(cpu, a0),
                          (unsigned)srec_dbg_rd(cpu, a1));
              }
              same = (m > 3 && cons_last[0] != 0 &&
                      cons_n > 0u) ? 1 : 0;
              if (same) {
                int q = 0;
                for (k = 0; k < (unsigned)m; k++)
                  if (cons_last[k] != buf[k] || buf[k] == 0) { q = 1; break; }
                same = !q;
              }
              if (m >= 3 && printable >= m - 1) {
                if (same) cons_dup++;
                else {
                  for (k = 0; k < (unsigned)m && k < 95u; k++)
                    cons_last[k] = buf[k];
                  cons_last[m < 95 ? m : 95] = 0;
                  cons_n++;
                  srec_logf("console %s th=%u \"%s\"\n",
                            pc == 0x1810179Au ? "exec" : "out",
                            (unsigned)srec_current_thread, buf);
                }
              }
            }
          }
          /* ---- B: thread-1 work queue (MSystem CEvent / job queue) ---- */
          if (pc == 0x1007E106u) {          /* queue thread loop head */
            uint32_t t = cpu->esi;
            unsigned n = loop_n++;
            if (n < 6u)
              srec_logf("loophead #%u th=%u this=%x vt=%x vt0c=%x ev=%x "
                        "h=%x\n", n, (unsigned)srec_current_thread,
                        (unsigned)t, (unsigned)srec_dbg_rd(cpu, t),
                        (unsigned)srec_dbg_rd(cpu,
                            srec_dbg_rd(cpu, t) + 0xCu),
                        (unsigned)srec_dbg_rd(cpu, t + 0xCCu),
                        (unsigned)srec_dbg_rd(cpu,
                            t + 0xCCu + 8u));
          }
          if (pc == 0x1007D8A0u) {          /* per-iteration worker */
            unsigned n = work_n++;
            if (n < 6u)
              srec_logf("queuework #%u th=%u this=%x n_e8=%x n_d4=%x\n", n,
                        (unsigned)srec_current_thread, (unsigned)cpu->ecx,
                        (unsigned)srec_dbg_rd(cpu, cpu->ecx + 0x2E8u),
                        (unsigned)srec_dbg_rd(cpu, cpu->ecx + 0x2D4u));
          }
          if (pc == 0x10005ECAu) {          /* CEvent::Wait(ms) */
            unsigned n = w_n++;
            if (n < 8u || (n % 4000u) == 0u)
              srec_logf("cevent-wait #%u th=%u ev=%x h=%x ms=%u ret=%x\n", n,
                        (unsigned)srec_current_thread, (unsigned)cpu->ecx,
                        (unsigned)srec_dbg_rd(cpu, cpu->ecx + 8u),
                        (unsigned)srec_dbg_rd(cpu, cpu->esp + 4u),
                        (unsigned)srec_dbg_rd(cpu, cpu->esp));
          }
          if (pc == 0x10005EE3u) {          /* after WaitForSingleObject */
            /* eax == 0 -> WAIT_OBJECT_0 (the event was signalled) */
            if (cpu->eax == 0u) {
              sig_n++;
              if (sig_n < 12u)
                srec_logf("cevent-fired #%u th=%u ev=%x\n", sig_n,
                          (unsigned)srec_current_thread, (unsigned)cpu->ecx);
            } else w_to++;
          }
          if (pc == 0x10005EFAu) {          /* CEvent::Signal -> PulseEvent */
            unsigned n = w_sig++;
            if (n < 12u || (n % 2000u) == 0u)
              srec_logf("cevent-signal #%u th=%u ev=%x h=%x\n", n,
                        (unsigned)srec_current_thread, (unsigned)cpu->ecx,
                        (unsigned)srec_dbg_rd(cpu, cpu->ecx + 8u));
          }
          /* every PulseEvent thunk in the three modules: MSystem 0x10027468
           * (jmp [0x1011C0DC]), GameWorld 0x10101662 (jmp [0x1013F068]),
           * Enclave 0x449044 (jmp [0x4770A0]).  stdcall arg at [esp+4]. */
          if (pc == 0x10027468u || pc == 0x10101662u || pc == 0x449044u) {
            unsigned n = pulse_n++;
            if (n < 30u || (n % 500u) == 0u)
              srec_logf("pulseevent #%u th=%u pc=%x h=%x\n", n,
                        (unsigned)srec_current_thread, (unsigned)pc,
                        (unsigned)srec_dbg_rd(cpu, cpu->esp + 4u));
          }
          if (pc == 0x1007E03Eu) {          /* job submit block */
            unsigned n = sub_n++;
            if (n < 24u || (n % 500u) == 0u)
              srec_logf("jobsubmit #%u th=%u q=%x ebx=%x esi=%x ebp=%x "
                        "n80=%x n84=%x ev=%x\n", n,
                        (unsigned)srec_current_thread, (unsigned)cpu->ecx,
                        (unsigned)cpu->ebx, (unsigned)cpu->esi,
                        (unsigned)cpu->ebp,
                        (unsigned)srec_dbg_rd(cpu, cpu->ecx + 0x80u),
                        (unsigned)srec_dbg_rd(cpu, cpu->ecx + 0x84u),
                        (unsigned)srec_dbg_rd(cpu, cpu->ecx + 0xCCu));
          }
          /* ---- C: world / object chain entry counters ---- */
          for (k = 0; ent_tab[k].va != 0u; k++) {
            if (pc == ent_tab[k].va) {
              unsigned n = ent_n[k]++;
              if (n < 4u || (n % 200u) == 0u)
                srec_logf("enter %s #%u th=%u ecx=%x esp=%x ret=%x\n",
                          ent_tab[k].name, n, (unsigned)srec_current_thread,
                          (unsigned)cpu->ecx, (unsigned)cpu->esp,
                          (unsigned)srec_dbg_rd(cpu, cpu->esp));
              break;
            }
          }
        }
        /* ================= SREC_ACTDBG_PROBE end ========================== */
        /* ================= SREC_ACT_SPAWN triggers (temporary) ============
         * Capture the live CWorld_ServerCore object at the map-load driver's
         * continuation (0x180BF1BD, right after the [esi+0x1FC] call to
         * World_LoadObjects) and, depending on SREC_ACT_SPAWN, call
         * World_SpawnObjectsFromMap once - either immediately or after the
         * level load finished (console marker, see console_scan_page). */
        if (srec_act_spawn) {
          if (pc == 0x180BF1BDu && !g_act_srv_cap) {
            uint32_t srv = cpu->esi;
            uint32_t vt = 0u;
            if (srv >= 0x40000000u && srv < 0x50000000u)
              vt = srec_dbg_rd(cpu, srv);
            g_act_srv_cap = 1;
            g_act_srv = srv;
            srec_logf("actspawn: server at driver return srv=%x vtbl=%x "
                      "slot1f4=%x slot1fc=%x mode=%d th=%u eax=%x\n",
                      (unsigned)srv, (unsigned)vt,
                      (unsigned)(vt ? srec_dbg_rd(cpu, vt + 0x1F4u) : 0u),
                      (unsigned)(vt ? srec_dbg_rd(cpu, vt + 0x1FCu) : 0u),
                      (int)srec_act_spawn, (unsigned)srec_current_thread,
                      (unsigned)cpu->eax);
            if (srec_act_spawn == 1) act_spawn_fire(cpu, "driver-return");
            if (srec_act_spawn == 3) act_spawn_fire(cpu, "driver-return");
          }
          if (srec_act_spawn == 2 && g_act_srv_cap && g_act_load_done &&
              !g_act_spawn_done)
            act_spawn_fire(cpu, "load-complete");
        }
        /* ================= SREC_ACT_SPAWN end ============================= */
        /* ============ SREC_ACT_SPAWN in-walker observation (temporary) ====
         * The natural call of slot +0x1F4 (World_SpawnObjectsFromMap,
         * 0x180BF085) happens from the map-load driver; these blocks look
         * inside its body: the first fragment computes a loop bound from a
         * local, the second compares it (esi = start index, ecx = end index)
         * and the third is the block taken when the loop is skipped. */
        if (srec_act_spawn) {
          static unsigned aw0, aw1, aw2, aw3;
          if (pc == 0x180BF0D5u) {
            uint32_t a = srec_dbg_rd(cpu, cpu->esp + 0x24u);
            uint32_t b = (a >= 0x10000u && a < 0x80000000u)
                             ? srec_dbg_rd(cpu, a + 4u) : 0u;
            unsigned n = aw0++;
            if (n < 8u)
              srec_logf("actwalk D5 #%u th=%u esp=%x [esp24]=%x [+4]=%x "
                        "[esp28]=%x [esp2c]=%x esi=%x ebx=%x\n", n,
                        (unsigned)srec_current_thread, (unsigned)cpu->esp,
                        (unsigned)a, (unsigned)b,
                        (unsigned)srec_dbg_rd(cpu, cpu->esp + 0x28u),
                        (unsigned)srec_dbg_rd(cpu, cpu->esp + 0x2Cu),
                        (unsigned)cpu->esi, (unsigned)cpu->ebx);
          }
          if (pc == 0x180BF0E4u) {      /* loop head: cmp esi, ecx */
            unsigned n = aw1++;
            if (n < 12u)
              srec_logf("actwalk E4 #%u th=%u esi=%x ecx=%x eax=%x ebx=%x\n",
                        n, (unsigned)srec_current_thread, (unsigned)cpu->esi,
                        (unsigned)cpu->ecx, (unsigned)cpu->eax,
                        (unsigned)cpu->ebx);
          }
          if (pc == 0x180BF118u) {      /* loop not entered / after loop */
            unsigned n = aw2++;
            if (n < 12u)
              srec_logf("actwalk 118 #%u th=%u esi=%x ecx=%x\n", n,
                        (unsigned)srec_current_thread, (unsigned)cpu->esi,
                        (unsigned)cpu->ecx);
          }
          if (pc == 0x180BF0FAu || pc == 0x180BF10Fu) {  /* loop body calls */
            unsigned n = aw3++;
            if (n < 12u)
              srec_logf("actwalk body #%u th=%u pc=%x esi=%x ecx=%x edx=%x\n",
                        n, (unsigned)srec_current_thread, (unsigned)pc,
                        (unsigned)cpu->esi, (unsigned)cpu->ecx,
                        (unsigned)cpu->edx);
          }
          /* Per-record object creation (vtable slot +0x2DC = 0x180B7B40):
           * it asks the record for its "CLASSNAME" string via [recordvtbl+0x8C]
           * and jumps to 0x100B7CFD when that returns 0.  Log how many records
           * reach it and whether the class name resolves. */
          if (pc == 0x180B7B40u) {
            static unsigned rc0;
            unsigned n = rc0++;
            if (n < 6u || (n % 10u) == 0u)
              srec_logf("actrec enter #%u th=%u ecx=%x arg1=%x\n", n,
                        (unsigned)srec_current_thread, (unsigned)cpu->ecx,
                        (unsigned)srec_dbg_rd(cpu, cpu->esp + 4u));
          }
          if (pc == 0x180B7B7Cu) {
            static unsigned rn, rfail;
            uint32_t cls = cpu->eax;
            unsigned n = rn++;
            if (cls == 0u) rfail++;
            if (n < 12u) {
              uint32_t cvt = cls ? srec_dbg_rd(cpu, cls) : 0u;
              srec_logf("actrec classname #%u th=%u cls=%x (0 = NOT FOUND) "
                        "cls_vtbl=%x createfn=%x fails=%u\n", n,
                        (unsigned)srec_current_thread, (unsigned)cls,
                        (unsigned)cvt,
                        (unsigned)(cvt ? srec_dbg_rd(cpu, cvt + 0x160u) : 0u),
                        rfail);
            }
          }
          /* Probe 1: result of [classobj+0x160] (the per-class create). */
          if (pc == 0x180B7B93u) {
            static unsigned c0, cnull;
            uint32_t inst = cpu->eax;
            unsigned n = c0++;
            if (inst == 0u) cnull++;
            if (n < 12u || (n % 10u) == 0u)
              srec_logf("actcreate #%u th=%u inst=%x nulls=%u/%u\n", n,
                        (unsigned)srec_current_thread, (unsigned)inst, cnull,
                        c0);
            if (n == 11u)
              srec_logf("actcreate: of the first %u records, %u had a NULL "
                        "instance\n", c0, cnull);
          }
          /* Probe 2: [manager+0x6C](instance) -> the registered object. */
          if (pc == 0x180B7BB9u) {
            static unsigned g0, gnull;
            uint32_t reg = cpu->eax;
            uint32_t mgr = srec_dbg_rd(cpu, cpu->esp + 0x14u);
            unsigned n = g0++;
            if (reg == 0u) gnull++;
            if (n < 12u || (n % 10u) == 0u)
              srec_logf("actregister #%u th=%u mgr=%x mgr_vtbl=%x reg=%x "
                        "nulls=%u/%u mgr_n=%x mgr_n2=%x\n", n,
                        (unsigned)srec_current_thread, (unsigned)mgr,
                        (unsigned)(mgr ? srec_dbg_rd(cpu, mgr) : 0u),
                        (unsigned)reg, gnull, g0,
                        (unsigned)(mgr ? srec_dbg_rd(cpu, mgr + 4u) : 0u),
                        (unsigned)(mgr ? srec_dbg_rd(cpu, mgr + 8u) : 0u));
            if (n == 11u)
              srec_logf("actregister: of the first %u records, %u had a NULL "
                        "registered object\n", g0, gnull);
          }
          /* UnpackClientUpdate abort path: "Invalid object-index, aborting
           * update" - reached right after the [obj+0x18] call at 0x100CDEB2. */
          if (pc == 0x180CDEB5u) {
            static unsigned ab0;
            unsigned n = ab0++;
            if (n < 8u || (n % 64u) == 0u)
              srec_logf("actunpack-abort #%u th=%u eax=%x ebx=%x esi=%x "
                        "edx=%x\n", n, (unsigned)srec_current_thread,
                        (unsigned)cpu->eax, (unsigned)cpu->ebx,
                        (unsigned)cpu->esi, (unsigned)cpu->edx);
          }
          /* CWObject_WorldSpawn::OnClientRender (GameClasses 0x1602BCF0):
           *   model = 0x1601F810(worldcore->[+0x264], (int16)[this+0x142]);
           *   model == 0 -> "No world-model" branch (nothing rendered);
           *   model != 0 -> 0x1602BD64 success path.
           * Log the model index, the lookup result and which branch is taken. */
          if (pc == 0x1602BD3Au) {
            static unsigned w0, wnull;
            uint32_t model = cpu->eax;
            uint32_t obj = cpu->esi;
            unsigned n = w0++;
            if (model == 0u) wnull++;
            if (n < 10u || (n % 128u) == 0u)
              srec_logf("actwsr #%u th=%u obj=%x idx=%d model=%x branch=%s "
                        "nulls=%u/%u core=%x\n", n,
                        (unsigned)srec_current_thread, (unsigned)obj,
                        (int)(int16_t)LD16(cpu, obj + 0x142u),
                        (unsigned)model, model ? "SUCCESS" : "NO-WORLD-MODEL",
                        wnull, w0,
                        (unsigned)srec_dbg_rd(cpu, cpu->edi + 0x264u));
          }
          if (pc == 0x1602BD64u) {
            static unsigned ws0;
            unsigned n = ws0++;
            if (n < 6u || (n % 128u) == 0u)
              srec_logf("actwsr-success #%u th=%u obj=%x model=%x\n", n,
                        (unsigned)srec_current_thread, (unsigned)cpu->esi,
                        (unsigned)cpu->ebp);
          }
          /* Client render-enumeration guard:
           *   180C7326 (outer entry) -> ... -> 180C762E:
           *     100C762E call 0x100F776A            ; now
           *     100C7635 fsub qword [ebp+0x880]     ; now - last
           *     100C763B fcomp qword [0x10140150]   ; interval constant
           *     100C7646 jne 0x100C767B             ; skip when now-last < interval
           *     100C7648 ... enumerate (0x180C767D) ... */
          if (pc == 0x180C7326u) {
            static unsigned e0;
            unsigned n = e0++;
            if (n < 6u || (n % 100u) == 0u)
              srec_logf("actguard entry #%u th=%u ecx=%x ebp=%x esp=%x\n", n,
                        (unsigned)srec_current_thread, (unsigned)cpu->ecx,
                        (unsigned)cpu->ebp, (unsigned)cpu->esp);
          }
          if (pc == 0x180C7633u) {
            static unsigned g0;
            unsigned n = g0++;
            if (n < 10u || (n % 100u) == 0u) {
              uint32_t lastlo = srec_dbg_rd(cpu, cpu->ebp + 0x880u);
              uint32_t lasthi = srec_dbg_rd(cpu, cpu->ebp + 0x884u);
              uint32_t ivlo = srec_dbg_rd(cpu, 0x10140150u);
              uint32_t ivhi = srec_dbg_rd(cpu, 0x10140154u);
              uint64_t lbits = ((uint64_t)lasthi << 32) | lastlo;
              uint64_t ibits = ((uint64_t)ivhi << 32) | ivlo;
              double last, iv;
              memcpy(&last, &lbits, 8);
              memcpy(&iv, &ibits, 8);
              srec_logf("actguard #%u th=%u last=%.6f interval=%.6f (raw %08x%08x "
                        "/ %08x%08x) ebp=%x\n", n,
                        (unsigned)srec_current_thread, last, iv, lasthi, lastlo,
                        ivhi, ivlo, (unsigned)cpu->ebp);
            }
          }
          if (pc == 0x180C7648u) {
            static unsigned en0;
            unsigned n = en0++;
            if (n < 6u || (n % 100u) == 0u)
              srec_logf("actguard ENUMERATE #%u th=%u ebp=%x\n", n,
                        (unsigned)srec_current_thread, (unsigned)cpu->ebp);
          }
          if (pc == 0x180C767Bu) {
            static unsigned sk0;
            unsigned n = sk0++;
            if (n < 6u || (n % 200u) == 0u)
              srec_logf("actguard SKIP #%u th=%u ebp=%x\n", n,
                        (unsigned)srec_current_thread, (unsigned)cpu->ebp);
          }
          /* ================= SREC_ACT_SINGLE (mode 5) ====================
           * Probe discipline: a zero from a probe is unverified until the probe
           * itself is validated, so this run carries a POSITIVE CONTROL
           * (RndrGL_flush 0x1A040C44, measured >2200/150 s before) and
           * CreateClientUpdate (0x180AE817, >2000/150 s).
           * PRE-REGISTERED OUTCOME MEANINGS (fixed before the run):
           *   A  control fires + all six [reg+0x2F0] sites 0
           *        -> the +0x2F0 driver is genuinely never dispatched
           *           (missing call one level up).
           *   B  control fires + some site fires on a receiver whose vtable is
           *        NOT one of the client tables (0x18149xxx)
           *        -> wrong receiver.
           *   C  control fires + a client-table site fires but 0x180C7326
           *        (client Simulate) stays 0
           *        -> the [client+0x320] call inside the nCSim chain is
           *           conditional -> instrument that branch.
           * If the controls are 0 the run is VOID, not a finding. */
          {
            static int single_hdr;
            static unsigned sc_rnd, sc_ccu, sc_sim, sc_chain, sc_call;
            static unsigned s6[5];
            static const uint32_t s6_pc[5] = {
              0x16074C30u, 0x160A9800u, 0x160B387Fu, 0x180B5B81u, 0x180CC490u
            };
            static const char *const s6_name[5] = {
              "gcls_74c30", "gcls_a9800", "gcls_b387f", "gw_b5b81", "gw_cc490"
            };
            int i6;
            if (!single_hdr) {
              single_hdr = 1;
              srec_logf("SINGLE: controls=0x1A040C44(RndrGL_flush) "
                        "0x180AE817(CreateClientUpdate); outcomes A/B/C as "
                        "pre-registered; controls 0 => run VOID\n");
            }
            if (pc == 0x1A040C44u) {
              extern unsigned srec_gl_draws, srec_gl_states, srec_gl_tex_calls,
                  srec_gl_tex_bytes;
              static unsigned pv_draw, pv_state, pv_tb;
              if (sc_rnd < 3u || (sc_rnd % 300u) == 0u) {
                unsigned fd = srec_gl_draws - pv_draw;
                unsigned fs = srec_gl_states - pv_state;
                unsigned fb = srec_gl_tex_bytes - pv_tb;
                pv_draw = srec_gl_draws; pv_state = srec_gl_states;
                pv_tb = srec_gl_tex_bytes;
                srec_logf("single-control RndrGL_flush #%u | perf/300f: draws=%u "
                          "states=%u texbytes=%u (totals draws=%u states=%u "
                          "texcalls=%u texbytes=%u)\n", sc_rnd, fd, fs, fb,
                          srec_gl_draws, srec_gl_states, srec_gl_tex_calls,
                          srec_gl_tex_bytes);
              }
              sc_rnd++;
            }
            if (pc == 0x180AE817u) {
              if (sc_ccu < 3u || (sc_ccu % 300u) == 0u)
                srec_logf("single-control CreateClientUpdate #%u\n", sc_ccu);
              sc_ccu++;
            }
            /* ---- the branch that guards [client+0x320] (client Simulate) --
             * 100CDAE4 test bl,4 ; if set: edi = [esi+0x24]
             * 100CDAEC test edi,edi ; jle 0x100CDB02   <- SKIP if count <= 0
             * 100CDAF0 ebx = edi
             * 100CDAF2 edx = [ebp]; push 1; ecx = ebp; call [edx+0x320] */
            {
              static unsigned br0, tk0, sk0;
              if (pc == 0x180CDAECu) {
                unsigned n = br0++;
                if (n < 10u || (n % 500u) == 0u) {
                  uint32_t esi = cpu->esi;
                  srec_logf("single-branch #%u th=%u edi(count)=%d ebx=%d "
                            "bl=%x esi=%x [esi]=%x [esi+0x24]=%x ebp=%x "
                            "[ebp]=%x -> %s\n", n,
                            (unsigned)srec_current_thread, (int)cpu->edi,
                            (int)cpu->ebx, (unsigned)(cpu->ebx & 0xFFu),
                            (unsigned)esi,
                            (unsigned)((esi >= 0x10000u && esi < 0x80000000u)
                                           ? srec_dbg_rd(cpu, esi) : 0u),
                            (unsigned)((esi >= 0x10000u && esi < 0x80000000u)
                                           ? srec_dbg_rd(cpu, esi + 0x24u) : 0u),
                            (unsigned)cpu->ebp,
                            (unsigned)((cpu->ebp >= 0x10000u &&
                                        cpu->ebp < 0x80000000u)
                                           ? srec_dbg_rd(cpu, cpu->ebp) : 0u),
                            ((int32_t)cpu->edi > 0) ? "CALL" : "SKIP");
                }
              }
              if (pc == 0x180CDAF2u) {
                unsigned n = tk0++;
                if (n < 5u || (n % 300u) == 0u)
                  srec_logf("single-branch-taken #%u th=%u ebx=%d ebp=%x "
                            "call=[ebp]+0x320\n", n,
                            (unsigned)srec_current_thread, (int)cpu->ebx,
                            (unsigned)cpu->ebp);
              }
              if (pc == 0x180CDB02u) {
                unsigned n = sk0++;
                if (n < 5u || (n % 300u) == 0u)
                  srec_logf("single-branch-skip #%u th=%u edi=%d\n", n,
                            (unsigned)srec_current_thread, (int)cpu->edi);
              }
            }
            /* ---- CWObjectUpdateBuffer identity / write-tracking ------------
             * Field +0x24 is zeroed by the ctor 0x180D5830 and by the
             * clear method 0x180D4FB0 (with +0x14=0xB, +0x18..+0x28 = 0), so it
             * behaves like a count/index of a small container, not a flag.
             * PRE-REGISTERED OUTCOMES for this run:
             *   A  append/writer runs on a DIFFERENT buffer instance than the
             *      one the guard tests -> wrong client/receiver.
             *   B  no writer ever runs -> the append path is skipped.
             *   C  a writer runs on the SAME buffer but +0x24 is not the count
             *      (then the real gate is elsewhere in the buffer). */
            {
              static int bufhdr;
              static unsigned bctor, bclr, bget, bw1, bw2, bguard;
              static uint32_t bctor_id[8];
              if (!bufhdr) {
                bufhdr = 1;
                srec_logf("SINGLE-BUF: outcomes A(wrong instance) "
                          "B(no writer) C(+0x24 is not the count); "
                          "controls as before\n");
              }
              if (pc == 0x180D5830u) {
                if (bctor < 8u) bctor_id[bctor] = cpu->ecx;
                unsigned n = bctor++;
                if (n < 8u)
                  srec_logf("single-buf-ctor #%u this=%x th=%u\n", n,
                            (unsigned)cpu->ecx, (unsigned)srec_current_thread);
              }
              if (pc == 0x180D4FB0u) {
                unsigned n = bclr++;
                if (n < 8u || (n % 200u) == 0u)
                  srec_logf("single-buf-clear #%u this=%x [24]=%x th=%u\n", n,
                            (unsigned)cpu->ecx,
                            (unsigned)srec_dbg_rd(cpu, cpu->ecx + 0x24u),
                            (unsigned)srec_current_thread);
              }
              if (pc == 0x180D70F0u) {
                unsigned n = bget++;
                if (n < 8u || (n % 200u) == 0u)
                  srec_logf("single-buf-get #%u this=%x [24]=%x th=%u\n", n,
                            (unsigned)cpu->ecx,
                            (unsigned)srec_dbg_rd(cpu, cpu->ecx + 0x24u),
                            (unsigned)srec_current_thread);
              }
              if (pc == 0x180D77B9u || pc == 0x180D8C60u) {
                static unsigned w0;
                unsigned n = w0++;
                if (n < 10u || (n % 200u) == 0u)
                  srec_logf("single-buf-write #%u pc=%x this=%x [24]=%x "
                            "val=%x th=%u\n", n, (unsigned)pc,
                            (unsigned)cpu->esi,
                            (unsigned)srec_dbg_rd(cpu, cpu->esi + 0x24u),
                            (unsigned)cpu->ebx, (unsigned)srec_current_thread);
              }
              if (pc == 0x180CDAECu) bguard++;
            }
            /* ---- why does the append never run? --------------------------
             * PRE-REGISTERED OUTCOMES (fixed before the run):
             *   (i)   an apply call exists but its caller never runs
             *         -> name the caller and its gate;
             *   (ii)  the apply runs but a kind/state condition skips it
             *         -> name the condition and the value;
             *   (iii) the append target is a different buffer instance than
             *         the guard's 0x42474670 -> A after all. */
            {
              static int wh_hdr;
              static unsigned h1, h2, u1, u2;
              if (!wh_hdr) {
                wh_hdr = 1;
                srec_logf("SINGLE-WHY: outcomes (i) caller never runs "
                          "(ii) kind/state condition (iii) different buffer "
                          "instance; controls as before\n");
              }
              /* client message handlers: what kind arrives, what does it get */
              if (pc == 0x180C4D60u || pc == 0x180CBFC0u) {
                static unsigned m0;
                unsigned n = m0++;
                uint32_t ecx = cpu->ecx, a1 = srec_dbg_rd(cpu, cpu->esp + 4u),
                         a2 = srec_dbg_rd(cpu, cpu->esp + 8u),
                         a3 = srec_dbg_rd(cpu, cpu->esp + 0xCu);
                if (n < 10u)
                  srec_logf("single-msg #%u pc=%x th=%u ecx=%x [ecx]=%x "
                            "args=%x %x %x\n", n, (unsigned)pc,
                            (unsigned)srec_current_thread, (unsigned)ecx,
                            (unsigned)((ecx >= 0x10000u && ecx < 0x80000000u)
                                           ? srec_dbg_rd(cpu, ecx) : 0u),
                            (unsigned)a1, (unsigned)a2, (unsigned)a3);
              }
              /* unpack consumer: log each dispatched sub-call result */
              if (pc == 0x180CDCF4u || pc == 0x180CDD0Au) {
                static unsigned up0;
                unsigned n = up0++;
                if (n < 12u)
                  srec_logf("single-unpack-step #%u pc=%x th=%u eax=%x "
                            "esi=%x edi=%x ebp=%x [ebp]=%x\n", n,
                            (unsigned)pc, (unsigned)srec_current_thread,
                            (unsigned)cpu->eax, (unsigned)cpu->esi,
                            (unsigned)cpu->edi, (unsigned)cpu->ebp,
                            (unsigned)((cpu->ebp >= 0x10000u &&
                                        cpu->ebp < 0x80000000u)
                                           ? srec_dbg_rd(cpu, cpu->ebp) : 0u));
              }
              /* does any of these paths ever see the guard buffer table? */
              if (pc == 0x180CDC1Du || pc == 0x180C4D60u || pc == 0x180CBFC0u) {
                static const uint32_t tb = 0x181495C8u;
                if ((cpu->esi >= 0x10000u && cpu->esi < 0x80000000u &&
                     srec_dbg_rd(cpu, cpu->esi) == tb) ||
                    (cpu->edi >= 0x10000u && cpu->edi < 0x80000000u &&
                     srec_dbg_rd(cpu, cpu->edi) == tb) ||
                    (cpu->eax >= 0x10000u && cpu->eax < 0x80000000u &&
                     srec_dbg_rd(cpu, cpu->eax) == tb)) {
                  if (u2 < 6u)
                    srec_logf("single-why-buffer-seen #%u pc=%x esi=%x edi=%x "
                              "eax=%x\n", u2, (unsigned)pc,
                              (unsigned)cpu->esi, (unsigned)cpu->edi,
                              (unsigned)cpu->eax);
                  u2++;
                }
              }
            }
            /* ---- final: the four candidate buffer methods + handlers ------
             * PRE-REGISTERED OUTCOMES:
             *   (i)   none of the four is ever called and the client message
             *         path never touches a CWObjectUpdateBuffer -> network
             *         apply appends model, apply caller never runs;
             *   (ii)  a method is called but from the render/other path with
             *         a condition -> name it;
             *   (iii) a method is called with the guard's buffer -> append
             *         happens, so the guard's zero is a different field. */
            {
              static int f_hdr;
              static unsigned cm[4], hh;
              static const uint32_t cm_pc[4] = {
                0x180D6090u, 0x180D8060u, 0x180D8180u, 0x180D7DA0u
              };
              static const char *const cm_nm[4] = {
                "d6090", "d8060", "d8180", "d7da0"
              };
              int k4;
              if (!f_hdr) {
                f_hdr = 1;
                srec_logf("SINGLE-FINAL: outcomes (i) never called "
                          "(ii) called from another path (iii) called with the "
                          "guard buffer; controls as before\n");
              }
              for (k4 = 0; k4 < 4; k4++) {
                if (pc == cm_pc[k4]) {
                  unsigned n = cm[k4]++;
                  if (n < 6u || (n % 200u) == 0u)
                    srec_logf("single-cm #%u site=%s th=%u ecx=%x [ecx]=%x "
                              "[ecx+24]=%x arg1=%x\n", n, cm_nm[k4],
                              (unsigned)srec_current_thread, (unsigned)cpu->ecx,
                              (unsigned)((cpu->ecx >= 0x10000u &&
                                          cpu->ecx < 0x80000000u)
                                             ? srec_dbg_rd(cpu, cpu->ecx) : 0u),
                              (unsigned)((cpu->ecx >= 0x10000u &&
                                          cpu->ecx < 0x80000000u)
                                             ? srec_dbg_rd(cpu,
                                                           cpu->ecx + 0x24u)
                                             : 0u),
                              (unsigned)srec_dbg_rd(cpu, cpu->esp + 4u));
                  break;
                }
              }
              if (pc == 0x180CBFC0u || pc == 0x180C4D60u) {
                unsigned n = hh++;
                if (n < 4u)
                  srec_logf("single-handler #%u pc=%x th=%u ecx=%x\n", n,
                            (unsigned)pc, (unsigned)srec_current_thread,
                            (unsigned)cpu->ecx);
              }
            }
            /* ---- retail-guided comparison (raw append / decode count) ----
             * Retail: append GameWorld+0xD4FD0 (port 0x180D4FD0) runs with
             * this = the SAME CWObjectUpdateBuffer the guard drains; cursor
             * [+0x14] advances, raw counter [+0x20] increments, and the
             * decoded count [+0x24] is set later by a plain store in the
             * decode path (inc sites +0x104626/+0x10473C never fire).
             * PRE-REGISTERED OUTCOMES:
             *   P1  append runs on the SAME instance as the guard but
             *       [+0x24] is still 0 at the guard -> decode store missing.
             *   P2  append runs on a DIFFERENT instance -> buffer mapping bug.
             *   P3  append never runs -> its caller chain gate is missing. */
            {
              static int p_hdr;
              static unsigned ap0, inc0, inc1, caller0;
              static uint32_t ap_this[16];
              static unsigned ap_n;
              if (!p_hdr) {
                p_hdr = 1;
                srec_logf("SINGLE-PORT: outcomes P1(decode store missing) "
                          "P2(different instance) P3(append never runs); "
                          "controls as before\n");
              }
              if (pc == 0x180D4FD0u) {
                unsigned n = ap0++;
                uint32_t th = cpu->ecx;
                if (ap_n < 16u) ap_this[ap_n++] = th;
                if (n < 12u || (n % 100u) == 0u)
                  srec_logf("single-append #%u th=%u this=%x [this]=%x "
                            "cur14=%x raw20=%x cnt24=%x arg1=%x arg2=%x\n", n,
                            (unsigned)srec_current_thread, (unsigned)th,
                            (unsigned)((th >= 0x10000u && th < 0x80000000u)
                                           ? srec_dbg_rd(cpu, th) : 0u),
                            (unsigned)((th >= 0x10000u && th < 0x80000000u)
                                           ? srec_dbg_rd(cpu, th + 0x14u) : 0u),
                            (unsigned)((th >= 0x10000u && th < 0x80000000u)
                                           ? srec_dbg_rd(cpu, th + 0x20u) : 0u),
                            (unsigned)((th >= 0x10000u && th < 0x80000000u)
                                           ? srec_dbg_rd(cpu, th + 0x24u) : 0u),
                            (unsigned)srec_dbg_rd(cpu, cpu->esp + 4u),
                            (unsigned)srec_dbg_rd(cpu, cpu->esp + 8u));
              }
              if (pc == 0x180AE7E1u) caller0++;
              if (pc == 0x18104626u) {
                if (inc0 < 6u)
                  srec_logf("single-inc24-a #%u ecx=%x\n", inc0,
                            (unsigned)cpu->ecx);
                inc0++;
              }
              if (pc == 0x1810473Cu) {
                if (inc1 < 6u)
                  srec_logf("single-inc24-b #%u ecx=%x\n", inc1,
                            (unsigned)cpu->ecx);
                inc1++;
              }
            }
            /* ---- SREC_ACT_CNT=1: restore the decoded-update-count store --
             * Retail sets [buffer+0x24] = 1 in the decode path before the
             * guard runs; our port never performs that store, so the guard
             * sees 0 and skips Simulate.  This switch writes the count (and
             * the loaded register) so the branch is taken, proving the gate. */
            if (srec_act_cnt && pc == 0x180CDAECu) {
              static unsigned pcnt;
              uint32_t buf = cpu->esi;
              if (buf >= 0x10000u && buf < 0x80000000u &&
                  srec_dbg_rd(cpu, buf) == 0x181495C8u &&
                  cpu->edi == 0u &&
                  srec_dbg_rd(cpu, buf + 0x14u) > 0xBu) {
                pcnt++;
                srec_dbg_wr(cpu, buf + 0x24u, 1u);
                cpu->edi = 1u;
                if (pcnt < 8u || (pcnt % 200u) == 0u)
                  srec_logf("actcnt: patched buffer %x [+24]=1 (cursor=%x) "
                            "#%u th=%u\n", (unsigned)buf,
                            (unsigned)srec_dbg_rd(cpu, buf + 0x14u), pcnt,
                            (unsigned)srec_current_thread);
              }
            }
            /* ---- Task 2: OnClientRender SUCCESS -> draw submission -------
             * GameClasses 0x1602BCF0 success branch (0x1602BD64):
             *   [edx+0x24](int16[esi+0x14c], int16[esi+0x14e], &[esi+0x184])
             *   then [eax+0x218], 0x10025F60, [edx+0x44], 0x10002610,
             *   [edx+0x14].  Log which of these the success path reaches. */
            {
              static unsigned g1, g2, g3, g4, g5;
              if (pc == 0x1602BD64u) {
                unsigned n = g1++;
                if (n < 8u)
                  srec_logf("colr success-enter #%u obj=%x [obj]=%x edi=%x "
                            "[edi]=%x idx14c=%d idx14e=%d th=%u\n", n,
                            (unsigned)cpu->esi,
                            (unsigned)srec_dbg_rd(cpu, cpu->esi),
                            (unsigned)cpu->edi,
                            (unsigned)((cpu->edi >= 0x10000u &&
                                        cpu->edi < 0x80000000u)
                                           ? srec_dbg_rd(cpu, cpu->edi) : 0u),
                            (int)(int16_t)LD16(cpu, cpu->esi + 0x14Cu),
                            (int)(int16_t)LD16(cpu, cpu->esi + 0x14Eu),
                            (unsigned)srec_current_thread);
              }
              if (pc == 0x1602BD82u) {
                unsigned n = g2++;
                if (n < 8u)
                  srec_logf("colr after-24 #%u ret=%x\n", n,
                            (unsigned)cpu->eax);
              }
              if (pc == 0x1602BDB5u) {
                unsigned n = g3++;
                if (n < 8u)
                  srec_logf("colr at-bdb5 #%u\n", n);
              }
              if (pc == 0x16025F60u) {
                unsigned n = g4++;
                if (n < 6u) srec_logf("colr helper-5f60 #%u ecx=%x\n", n,
                                      (unsigned)cpu->ecx);
              }
              if (pc == 0x16002610u) {
                unsigned n = g5++;
                if (n < 6u) srec_logf("colr helper-2610 #%u ecx=%x\n", n,
                                      (unsigned)cpu->ecx);
              }
            }
            /* ---- buffer ownership / count write-watch --------------------
             * Retail single-player drains TWO client buffers (0x2094D458,
             * 0x20EFDF98).  In the port the guard sees 0x42474670 (count 0)
             * and 0x4237BC88 (count 1).  Watch both counts per frame and at
             * the guard; PRE-REGISTERED OUTCOMES:
             *   (a) the store runs only for the other client (different
             *       class/state) -> decode target / client registration bug;
             *   (b) both get a count but the player's is cleared before the
             *       guard -> ordering bug;
             *   (c) neither gets a natural count -> structural, needs a shim. */
            {
              static int ow_hdr;
              static unsigned ow_tick, ow_last1, ow_last2, ow_prints;
              if (!ow_hdr) {
                ow_hdr = 1;
                srec_logf("SINGLE-OWN: outcomes (a) other client fed "
                          "(b) ordering (c) structural; controls as before\n");
              }
              if (pc == 0x1A040C44u) {
                if ((++ow_tick % 5u) == 0u) {
                  uint32_t c1 = srec_dbg_rd(cpu, 0x42474670u + 0x24u);
                  uint32_t c2 = srec_dbg_rd(cpu, 0x4237BC88u + 0x24u);
                  uint32_t cur1 = srec_dbg_rd(cpu, 0x42474670u + 0x14u);
                  uint32_t raw1 = srec_dbg_rd(cpu, 0x42474670u + 0x20u);
                  if (c1 != ow_last1 || c2 != ow_last2 || ow_prints < 4u) {
                    ow_last1 = c1; ow_last2 = c2; ow_prints++;
                    srec_logf("own-watch frame#%u A(0x42474670) cnt=%x cur=%x "
                              "raw=%x | B(0x4237bc88) cnt=%x\n",
                              ow_tick, (unsigned)c1, (unsigned)cur1,
                              (unsigned)raw1, (unsigned)c2);
                  }
                }
              }
              if (pc == 0x180CDAECu) {
                static unsigned gw;
                if ((gw++ % 50u) == 0u)
                  srec_logf("own-guard #%u esi=%x esi24=%x | fixedA24=%x "
                            "fixedB24=%x\n", gw - 1u, (unsigned)cpu->esi,
                            (unsigned)srec_dbg_rd(cpu, cpu->esi + 0x24u),
                            (unsigned)srec_dbg_rd(cpu, 0x42474670u + 0x24u),
                            (unsigned)srec_dbg_rd(cpu, 0x4237BC88u + 0x24u));
              }
            }
            /* ---- Task 2: OnClientRender SUCCESS -> draw submission -------
             * GameClasses 0x1602BCF0 success branch (0x1602BD64):
             *   [edx+0x24](int16[esi+0x14c], int16[esi+0x14e], &[esi+0x184])
             *   then [eax+0x218], 0x10025F60, [edx+0x44], 0x10002610,
             *   [edx+0x14].  Log which of these the success path reaches. */
            {
              static unsigned g1, g2, g3, g4, g5;
              if (pc == 0x1602BD64u) {
                unsigned n = g1++;
                if (n < 8u)
                  srec_logf("colr success-enter #%u obj=%x [obj]=%x edi=%x "
                            "[edi]=%x idx14c=%d idx14e=%d th=%u\n", n,
                            (unsigned)cpu->esi,
                            (unsigned)srec_dbg_rd(cpu, cpu->esi),
                            (unsigned)cpu->edi,
                            (unsigned)((cpu->edi >= 0x10000u &&
                                        cpu->edi < 0x80000000u)
                                           ? srec_dbg_rd(cpu, cpu->edi) : 0u),
                            (int)(int16_t)LD16(cpu, cpu->esi + 0x14Cu),
                            (int)(int16_t)LD16(cpu, cpu->esi + 0x14Eu),
                            (unsigned)srec_current_thread);
              }
              if (pc == 0x1602BD82u) {
                unsigned n = g2++;
                if (n < 8u)
                  srec_logf("colr after-24 #%u ret=%x\n", n,
                            (unsigned)cpu->eax);
              }
              if (pc == 0x1602BDB5u) {
                unsigned n = g3++;
                if (n < 8u)
                  srec_logf("colr at-bdb5 #%u\n", n);
              }
              if (pc == 0x16025F60u) {
                unsigned n = g4++;
                if (n < 6u) srec_logf("colr helper-5f60 #%u ecx=%x\n", n,
                                      (unsigned)cpu->ecx);
              }
              if (pc == 0x16002610u) {
                unsigned n = g5++;
                if (n < 6u) srec_logf("colr helper-2610 #%u ecx=%x\n", n,
                                      (unsigned)cpu->ecx);
              }
            }
            /* ---- narrow probes: flush object dump + model-index setters ----
             * (1) RndrGL flush 0x1A040C44: dump ecx/esi and 8 dwords of each
             *     so the batch-list pointer/length can be identified.
             * (2) +0x14C/+0x14E writers: which one touches the worldspawn
             *     instance (its vtable is 0x181496D4)? */
            {
              static int nar_hdr;
              static unsigned fl0, is[6];
              static const uint32_t is_pc[6] = {
                0x1601B190u, 0x1601B216u, 0x1601C030u, 0x16025C98u,
                0x160273D6u, 0x16025D88u
              };
              static const char *const is_nm[6] = {
                "1b190", "1b216", "1c030", "25c98", "273d6", "25d88"
              };
              int ki;
              if (!nar_hdr) {
                nar_hdr = 1;
                srec_logf("SINGLE-NARROW: flush object dump + model-index "
                          "setters; worldspawn vtable 0x181496D4\n");
              }
              if (pc == 0x1A040C44u) {
                unsigned n = fl0++;
                if (n < 10u || (n % 500u) == 0u) {
                  uint32_t ecx = cpu->ecx, esi = cpu->esi;
                  int q;
                  srec_logf("flushdump #%u ecx=%x esi=%x\n", n,
                            (unsigned)ecx, (unsigned)esi);
                  if (ecx >= 0x10000u && ecx < 0x80000000u) {
                    srec_logf("  ecx:");
                    for (q = 0; q < 8; q++)
                      srec_logf(" +%x=%x", q * 4,
                                (unsigned)srec_dbg_rd(cpu, ecx + (uint32_t)q * 4u));
                    srec_logf("\n");
                  }
                  if (esi >= 0x10000u && esi < 0x80000000u && esi != ecx) {
                    srec_logf("  esi:");
                    for (q = 0; q < 8; q++)
                      srec_logf(" +%x=%x", q * 4,
                                (unsigned)srec_dbg_rd(cpu, esi + (uint32_t)q * 4u));
                    srec_logf("\n");
                  }
                }
              }
              for (ki = 0; ki < 6; ki++) {
                if (pc == is_pc[ki]) {
                  unsigned n = is[ki]++;
                  uint32_t recv = cpu->esi;
                  uint32_t vt = 0u;
                  if (recv < 0x10000u || recv >= 0x80000000u) {
                    recv = cpu->edi;
                  }
                  if (recv >= 0x10000u && recv < 0x80000000u)
                    vt = srec_dbg_rd(cpu, recv);
                  if (n < 6u || (n % 500u) == 0u)
                    srec_logf("idxset #%u site=%s recv=%x vt=%x %s val=%x\n",
                              n, is_nm[ki], (unsigned)recv, (unsigned)vt,
                              vt == 0x181496D4u ? "WORLDSPAWN" : "",
                              (unsigned)cpu->eax);
                  break;
                }
              }
            }
            /* ---- retail draw chain, port-side link probe -----------------
             * Retail batch path (tris>0): MXR+0x40105 -> MXR+0x40956 ->
             * MXR+0x405C1 -> MXR+0xDC2EA -> RndrGL+0x40C44 (flush) ->
             * RndrGL+0x3DB69 (feeder) -> RndrGL+0x4071B -> glDrawElements. */
            {
              static int ch_hdr;
              static unsigned ch[6];
              static const uint32_t ch_pc[6] = {
                0x14040105u, 0x14040956u, 0x140405C1u, 0x140DC2EAu,
                0x1A03DB69u, 0x1A040707u
              };
              static const char *const ch_nm[6] = {
                "MXR+40105", "MXR+40956", "MXR+405C1", "MXR+DC2EA",
                "RGL+3DB69(feeder)", "RGL+40707(draw-call)"
              };
              int kc;
              if (!ch_hdr) {
                ch_hdr = 1;
                srec_logf("SINGLE-CHAIN: retail draw chain links; controls "
                          "RndrGL flush + CreateClientUpdate\n");
              }
              for (kc = 0; kc < 6; kc++) {
                if (pc == ch_pc[kc]) {
                  unsigned n = ch[kc]++;
                  if (n < 6u || (n % 500u) == 0u)
                    srec_logf("chain #%u %s th=%u ecx=%x esi=%x edi=%x "
                              "eax=%x edx=%x\n", n, ch_nm[kc],
                              (unsigned)srec_current_thread,
                              (unsigned)cpu->ecx, (unsigned)cpu->esi,
                              (unsigned)cpu->edi, (unsigned)cpu->eax,
                              (unsigned)cpu->edx);
                  break;
                }
              }
            }
            /* ---- GameWorld scene pass -> MXR (retail names) ---------------
             * retail driver A: GameWorld+0x22727 <- ... <- GameWorld+0x21647
             *                  <- GameWorld+0xEC6DC
             * retail driver B: GameWorld+0x231DE <- +0x218DA <- +0x2122A
             * both call MXR+0x40105 with the MXR renderer object and a batch
             * list in ecx ([ecx+8] = count 0..3). */
            {
              static int sp_hdr;
              static unsigned sp[7], sp_cnt[4];
              static const uint32_t sp_pc[7] = {
                0x18022727u, 0x18021647u, 0x180EC6DCu, 0x180231DEu,
                0x180218DAu, 0x1802122Au, 0x14040105u
              };
              static const char *const sp_nm[7] = {
                "GW+22727", "GW+21647", "GW+EC6DC", "GW+231DE", "GW+218DA",
                "GW+2122A", "MXR+40105"
              };
              int ks;
              if (!sp_hdr) {
                sp_hdr = 1;
                srec_logf("SINGLE-SCENE: GameWorld scene pass -> MXR; controls "
                          "RndrGL flush + CreateClientUpdate; batch count at "
                          "[ecx+8] on MXR+0x40105\n");
              }
              for (ks = 0; ks < 7; ks++) {
                if (pc == sp_pc[ks]) {
                  unsigned n = sp[ks]++;
                  if (n < 6u || (n % 500u) == 0u) {
                    srec_logf("scene #%u %s th=%u ecx=%x esi=%x edi=%x eax=%x "
                              "edx=%x\n", n, sp_nm[ks],
                              (unsigned)srec_current_thread,
                              (unsigned)cpu->ecx, (unsigned)cpu->esi,
                              (unsigned)cpu->edi, (unsigned)cpu->eax,
                              (unsigned)cpu->edx);
                  }
                  if (ks == 6) {   /* MXR+0x40105: batch count */
                    uint32_t c = cpu->ecx;
                    if (c >= 0x10000u && c < 0x80000000u) {
                      uint32_t cnt = srec_dbg_rd(cpu, c + 8u);
                      if (cnt < 4u) sp_cnt[cnt]++;
                      if (n < 12u)
                        srec_logf("scene-mxr #%u ecx=%x [ecx]=%x [ecx+4]=%x "
                                  "[ecx+8]=%x (batch count)\n", n,
                                  (unsigned)c,
                                  (unsigned)srec_dbg_rd(cpu, c),
                                  (unsigned)srec_dbg_rd(cpu, c + 4u),
                                  (unsigned)cnt);
                    }
                  }
                  break;
                }
              }
            }
            /* ---- full snapshot of the working scene-pass call ------------
             * Captured at the port's 5 good scene-pass hits so the call can
             * be replayed: 8 registers + 32 stack dwords per site. */
            {
              static int sn_hdr;
              static unsigned sn1, sn2;
              int q;
              if (!sn_hdr) {
                sn_hdr = 1;
                srec_logf("SINGLE-SNAP: full register/stack snapshot of the "
                          "scene pass\n");
              }
              if (pc == 0x18022727u) {
                unsigned n = sn1++;
                if (n < 6u) {
                  srec_logf("snap-CALL22727 #%u eax=%x ebx=%x ecx=%x edx=%x "
                            "esi=%x edi=%x ebp=%x esp=%x\n", n,
                            (unsigned)cpu->eax, (unsigned)cpu->ebx,
                            (unsigned)cpu->ecx, (unsigned)cpu->edx,
                            (unsigned)cpu->esi, (unsigned)cpu->edi,
                            (unsigned)cpu->ebp, (unsigned)cpu->esp);
                  for (q = 0; q < 32; q += 8)
                    srec_logf("  stk+%02x: %x %x %x %x %x %x %x %x\n", q * 4,
                              (unsigned)srec_dbg_rd(cpu, cpu->esp + (uint32_t)q * 4u),
                              (unsigned)srec_dbg_rd(cpu, cpu->esp + (uint32_t)(q + 1) * 4u),
                              (unsigned)srec_dbg_rd(cpu, cpu->esp + (uint32_t)(q + 2) * 4u),
                              (unsigned)srec_dbg_rd(cpu, cpu->esp + (uint32_t)(q + 3) * 4u),
                              (unsigned)srec_dbg_rd(cpu, cpu->esp + (uint32_t)(q + 4) * 4u),
                              (unsigned)srec_dbg_rd(cpu, cpu->esp + (uint32_t)(q + 5) * 4u),
                              (unsigned)srec_dbg_rd(cpu, cpu->esp + (uint32_t)(q + 6) * 4u),
                              (unsigned)srec_dbg_rd(cpu, cpu->esp + (uint32_t)(q + 7) * 4u));
                  srec_logf("  crit: [esp]=%x [esp+4]=%x [esp+8]=%x "
                            "[esp+c]=%x [esp+10]=%x\n",
                            (unsigned)srec_dbg_rd(cpu, cpu->esp),
                            (unsigned)srec_dbg_rd(cpu, cpu->esp + 4u),
                            (unsigned)srec_dbg_rd(cpu, cpu->esp + 8u),
                            (unsigned)srec_dbg_rd(cpu, cpu->esp + 0xCu),
                            (unsigned)srec_dbg_rd(cpu, cpu->esp + 0x10u));
                }
              }
              if (pc == 0x18021647u) {
                unsigned n = sn2++;
                if (n < 3u) {
                  srec_logf("snap-CALLER21647 #%u eax=%x ebx=%x ecx=%x edx=%x "
                            "esi=%x edi=%x ebp=%x esp=%x ret=%x\n", n,
                            (unsigned)cpu->eax, (unsigned)cpu->ebx,
                            (unsigned)cpu->ecx, (unsigned)cpu->edx,
                            (unsigned)cpu->esi, (unsigned)cpu->edi,
                            (unsigned)cpu->ebp, (unsigned)cpu->esp,
                            (unsigned)srec_dbg_rd(cpu, cpu->esp));
                  for (q = 0; q < 16; q += 8)
                    srec_logf("  stk+%02x: %x %x %x %x %x %x %x %x\n", q * 4,
                              (unsigned)srec_dbg_rd(cpu, cpu->esp + (uint32_t)q * 4u),
                              (unsigned)srec_dbg_rd(cpu, cpu->esp + (uint32_t)(q + 1) * 4u),
                              (unsigned)srec_dbg_rd(cpu, cpu->esp + (uint32_t)(q + 2) * 4u),
                              (unsigned)srec_dbg_rd(cpu, cpu->esp + (uint32_t)(q + 3) * 4u),
                              (unsigned)srec_dbg_rd(cpu, cpu->esp + (uint32_t)(q + 4) * 4u),
                              (unsigned)srec_dbg_rd(cpu, cpu->esp + (uint32_t)(q + 5) * 4u),
                              (unsigned)srec_dbg_rd(cpu, cpu->esp + (uint32_t)(q + 6) * 4u),
                              (unsigned)srec_dbg_rd(cpu, cpu->esp + (uint32_t)(q + 7) * 4u));
                }
              }
            }
            /* ---- SREC_SCENE_TICK v3: call the scene dispatcher with the
             * engine's OWN object.  Chain (now static, named):
             *   f_gameworld_16D26 -> f_gameworld_16E0D ->
             *     call [obj(vtbl 0x18142A44) + 0x18] = f_gameworld_31CE0
             *     -> chain roots -> MXR+0x40105 -> draw.
             * We capture the live receiver at 0x18031CE0 (ecx) and re-read
             * its vtable each frame; if it is still 0x18142A44 we call it. */
            {
              static int v3_cap, v3_armed;
              static uint32_t v3_obj;
              static unsigned v3_th, v3_n;
              if (srec_scene_tick >= 1 && !v3_cap && pc == 0x18031CE0u) {
                v3_obj = cpu->ecx;
                v3_th = srec_current_thread;
                v3_cap = 1;
                srec_logf("scenetick3: captured dispatcher receiver %x (vtbl "
                          "%x)\n", (unsigned)v3_obj,
                          (unsigned)srec_dbg_rd(cpu, v3_obj));
              }
              if (srec_scene_tick >= 1 && v3_cap && !v3_armed && pc == 0x1A040C44u &&
                  srec_current_thread == v3_th) {
                v3_armed = 1;
                srec_logf("scenetick3: armed (will call 0x18031CE0 per frame "
                          "with object %x)\n", (unsigned)v3_obj);
              }
              if (srec_scene_tick >= 1 && v3_armed && pc == 0x1A040C44u &&
                  (v3_n % 30u) == 0u) {
                srec_logf("scenetick3: state field [obj+0x110]=%x (needs 0/1 "
                          "or 3/4)\n",
                          (unsigned)srec_dbg_rd(cpu, v3_obj + 0x110u));
              }
              if (srec_scene_tick == 1 && v3_armed && pc == 0x1A040C44u &&
                  srec_current_thread == v3_th) {
                uint32_t vt = 0u, r;
                if (v3_obj >= 0x10000u && v3_obj < 0x80000000u)
                  vt = srec_dbg_rd(cpu, v3_obj);
                if (vt == 0x18142A44u) {
                  /* One-shot level/scene ACTIVATE transition: f_gameworld_42FD6
                   * is thiscall (ecx = the scene object) with no stack args
                   * (mov esi,ecx; reads [esi+0x110] and [esi+0x14c]).  Call it
                   * once, after the load has settled, so the ENGINE sets the
                   * state to 3/4 itself - no field forcing. */
                  static int act_once;
                  extern int srec_state4;
                  if (srec_state4 && v3_n >= 60u &&
                      srec_dbg_rd(cpu, v3_obj + 0x110u) != 4u) {
                    /* Keep the object in state 4 every frame: the engine's own
                     * state-4 transition runs, then the dispatcher sees 4. */
                    uint32_t stp = srec_dbg_rd(cpu, v3_obj + 0x110u);
                    uint32_t rp = srec_esicall_guest(cpu, 0x18043645u, v3_obj);
                    if (v3_n < 64u || (v3_n % 120u) == 0u)
                      srec_logf("scenetick3: state4 per-frame (esi=%x) ret=%x "
                                "state %x -> %x\n", (unsigned)v3_obj,
                                (unsigned)rp, (unsigned)stp,
                                (unsigned)srec_dbg_rd(cpu, v3_obj + 0x110u));
                  if (0)
                    srec_logf("syncfields #%u state=%x [14c]=%x [170]=%x "
                              "[14c+4]=%x\n", v3_n,
                              (unsigned)srec_dbg_rd(cpu, v3_obj + 0x110u),
                              (unsigned)srec_dbg_rd(cpu, v3_obj + 0x14Cu),
                              (unsigned)srec_dbg_rd(cpu, v3_obj + 0x170u),
                              (unsigned)srec_dbg_rd(cpu, v3_obj + 0x150u));
                  }
                  if (srec_state4 && !act_once && v3_n >= 60u) {
                    uint32_t st0 = srec_dbg_rd(cpu, v3_obj + 0x110u);
                    uint32_t r2;
                    act_once = 1;
                    r2 = srec_esicall_guest(cpu, 0x18043645u, v3_obj);
                    srec_logf("scenetick3: state4-entry 0x18043645 (esi=%x) "
                              "ret=%x state %x -> %x\n", (unsigned)v3_obj,
                              (unsigned)r2, (unsigned)st0,
                              (unsigned)srec_dbg_rd(cpu, v3_obj + 0x110u));
                  }
                  /* The dispatcher early-exits unless [obj+0x110] is 0/1
                   * (idle paths) or 3/4 (render paths).  Ours sits at 1.
                   * Promote it to 3 - the engine's own render state - so the
                   * 3-branch executes.  Only with SREC_SCENE_TICK=1. */
                  uint32_t st = srec_dbg_rd(cpu, v3_obj + 0x110u);
                  if (st != 3u && st != 4u) {
                    if (v3_n < 3u || (v3_n % 120u) == 0u)
                      srec_logf("scenetick3: promoting [obj+0x110] %x -> 3\n",
                                (unsigned)st);
                    srec_dbg_wr(cpu, v3_obj + 0x110u, 3u);
                  }
                  r = srec_thiscall_guest_n(cpu, 0x18031CE0u, v3_obj, 0, 0u);
                  v3_n++;
                  if (v3_n < 4u || (v3_n % 60u) == 0u)
                    srec_logf("scenetick3: dispatcher call #%u eax=%x\n",
                              v3_n, (unsigned)r);
                } else if (v3_n == 0u) {
                  srec_logf("scenetick3: object %x vtbl now %x - not calling\n",
                            (unsigned)v3_obj, (unsigned)vt);
                }
              }
            }
            /* ---- SREC_SCENE_TICK (v2): replay MXR+0x40105 per frame ------
             * Capture at the working hit: ecx (batch struct), esi, edi, the
             * two stack args and 0x100 bytes of the batch struct.  Replay:
             * copy the struct into a private guest scratch page and call
             * 0x14040105 with the same shape once per frame from the RndrGL
             * flush point (guest render loop, same thread). */
            {
              static int mx_cap, mx_armed, mx_fired, mx_n;
              static uint32_t mx_ecx, mx_esi, mx_edi, mx_a1, mx_a2;
              static uint8_t mx_blob[0x100];
              static unsigned mx_th;
              if (srec_scene_tick == 2 && !mx_cap && pc == 0x14040105u) {
                unsigned q;
                mx_ecx = cpu->ecx; mx_esi = cpu->esi; mx_edi = cpu->edi;
                mx_a1 = srec_dbg_rd(cpu, cpu->esp + 4u);
                mx_a2 = srec_dbg_rd(cpu, cpu->esp + 8u);
                for (q = 0; q < sizeof mx_blob; q++)
                  mx_blob[q] = (uint8_t)(srec_dbg_rd(cpu, mx_ecx + q) & 0xFFu);
                mx_th = srec_current_thread;
                mx_cap = 1;
                srec_logf("scenetick: MXR frame captured ecx=%x esi=%x edi=%x "
                          "a1=%x a2=%x [ecx]=%x [ecx+4]=%x [ecx+8]=%x\n",
                          (unsigned)mx_ecx, (unsigned)mx_esi, (unsigned)mx_edi,
                          (unsigned)mx_a1, (unsigned)mx_a2,
                          (unsigned)srec_dbg_rd(cpu, mx_ecx),
                          (unsigned)srec_dbg_rd(cpu, mx_ecx + 4u),
                          (unsigned)srec_dbg_rd(cpu, mx_ecx + 8u));
              }
              if (srec_scene_tick == 2 && mx_cap &&
                  pc == 0x1A040C44u && srec_current_thread == mx_th) {
                uint32_t scratch = 0x7FFF0000u, args[2], r;
                unsigned q;
                mx_fired = 1;
                for (q = 0; q < sizeof mx_blob; q++)
                  srec_dbg_wr(cpu, scratch + q, mx_blob[q]);
                srec_dbg_wr(cpu, scratch + 4u, mx_a1);
                srec_dbg_wr(cpu, scratch + 8u, mx_a2);
                args[0] = mx_a1; args[1] = mx_a2;
                r = srec_thiscall_guest_n(cpu, 0x14040105u, scratch, args, 2u);
                mx_n++;
                if (mx_n < 4u || (mx_n % 60u) == 0u)
                  srec_logf("scenetick: MXR replay #%u eax=%x scratch=%x\n",
                            mx_n, (unsigned)r, (unsigned)scratch);
              }
            }
            /* ---- SREC_SCENE_TICK: replay the working scene-pass call -----
             * The port runs the scene pass 5 times with a valid MXR batch.
             * We capture its exact register/stack frame at 0x18022727 and
             * re-issue the *same* call once per frame from the RndrGL flush
             * point (the guest render loop, same thread).  Pointer arguments
             * are reused as captured (the objects live for the whole run).
             * Default off: SREC_SCENE_TICK=1. */
            {
              static int st_cap, st_armed, st_fired, st_faults;
              static uint32_t st_reg[7];    /* eax ebx ecx edx esi edi ebp */
              static uint32_t st_args[16];
              static unsigned st_th;
              if (srec_scene_tick == 3 && !st_cap && pc == 0x18022727u) {
                int q;
                st_reg[0] = cpu->eax; st_reg[1] = cpu->ebx; st_reg[2] = cpu->ecx;
                st_reg[3] = cpu->edx; st_reg[4] = cpu->esi; st_reg[5] = cpu->edi;
                st_reg[6] = cpu->ebp;
                for (q = 0; q < 16; q++)
                  st_args[q] = srec_dbg_rd(cpu, cpu->esp + 4u + (uint32_t)q * 4u);
                st_th = srec_current_thread;
                st_cap = 1;
                srec_logf("scenetick: frame captured (%u th) eax=%x ebx=%x "
                          "ecx=%x edx=%x esi=%x edi=%x ebp=%x args=%x %x %x "
                          "%x\n", st_th, (unsigned)st_reg[0], (unsigned)st_reg[1],
                          (unsigned)st_reg[2], (unsigned)st_reg[3],
                          (unsigned)st_reg[4], (unsigned)st_reg[5],
                          (unsigned)st_reg[6], (unsigned)st_args[0],
                          (unsigned)st_args[1], (unsigned)st_args[2],
                          (unsigned)st_args[3]);
              }
              if (srec_scene_tick == 3 && st_cap && !st_armed && pc == 0x1A040C44u &&
                  srec_current_thread == st_th) {
                st_armed = 1;
                srec_logf("scenetick: armed at RndrGL flush, will replay "
                          "0x18022727-style call per frame\n");
              }
              if (srec_scene_tick == 3 && st_armed && !st_fired &&
                  pc == 0x1A040C44u && srec_current_thread == st_th) {
                uint32_t r;
                st_fired = 1;
                /* replay: same ecx/ebx/edx/esi/edi + the captured 16-dword
                 * stack tail as arguments for the driver entry 0x18023040 */
                r = srec_thiscall_guest_n(cpu, 0x18023040u, st_reg[2],
                                          st_args, 16u);
                srec_logf("scenetick: replay returned eax=%x\n", (unsigned)r);
              }
            }
            /* ---- scene-pass orchestration callers ------------------------
             * Both driver chains are called from f_gameworld_26266 and
             * f_gameworld_26636 (the scene/render orchestration).  Count them
             * together with the two chain roots to see whether the port runs
             * the orchestration per frame while the pass stops. */
            {
              static int or_hdr;
              static unsigned orc[4];
              static const uint32_t or_pc[4] = {
                0x18026266u, 0x18026636u, 0x180215B0u, 0x18022440u
              };
              static const char *const or_nm[4] = {
                "orch_26266", "orch_26636", "chain_215b0", "chain_22440"
              };
              int ko;
              if (!or_hdr) {
                or_hdr = 1;
                srec_logf("SINGLE-ORCH: scene orchestration vs chain roots; "
                          "controls RndrGL flush + CreateClientUpdate\n");
              }
              for (ko = 0; ko < 4; ko++) {
                if (pc == or_pc[ko]) {
                  unsigned n = orc[ko]++;
                  if (n < 6u || (n % 500u) == 0u)
                    srec_logf("orch #%u %s th=%u ecx=%x esi=%x edi=%x\n", n,
                              or_nm[ko], (unsigned)srec_current_thread,
                              (unsigned)cpu->ecx, (unsigned)cpu->esi,
                              (unsigned)cpu->edi);
                  break;
                }
              }
            }
            /* ---- thread request table (MSystem CreateThread wrapper) -----
             * 0x10005A96 builds the CreateThread args from its own frame.
             * Log every request: start address, parameter, flags, and the
             * caller return address. */
            {
              static int th_hdr;
              static unsigned thn;
              if (!th_hdr) {
                th_hdr = 1;
                srec_logf("SINGLE-THREADS: every CreateThread request through "
                          "MSystem 0x10005A96 + the shim log; controls as "
                          "before\n");
              }
              if (pc == 0x10005A96u) {
                unsigned n = thn++;
                srec_logf("thread-req #%u ecx=%x edx=%x esi=%x esp=%x "
                          "ret=%x stk=%x %x %x %x %x %x %x\n", n,
                          (unsigned)cpu->ecx, (unsigned)cpu->edx,
                          (unsigned)cpu->esi, (unsigned)cpu->esp,
                          (unsigned)srec_dbg_rd(cpu, cpu->esp),
                          (unsigned)srec_dbg_rd(cpu, cpu->esp + 4u),
                          (unsigned)srec_dbg_rd(cpu, cpu->esp + 8u),
                          (unsigned)srec_dbg_rd(cpu, cpu->esp + 0xCu),
                          (unsigned)srec_dbg_rd(cpu, cpu->esp + 0x10u),
                          (unsigned)srec_dbg_rd(cpu, cpu->esp + 0x14u),
                          (unsigned)srec_dbg_rd(cpu, cpu->esp + 0x18u));
              }
            }
            /* ---- callers of the scene orchestration ----------------------
             * 0x18026260 / 0x18026630 are not exports; GameWorld's own code
             * calls them.  Count each caller to find which one should run per
             * frame and which are load-time only. */
            {
              static int oc_hdr;
              static unsigned oc[8];
              static const uint32_t oc_pc[8] = {
                0x18026990u, 0x18035C33u, 0x180396D3u, 0x1803C60Du,
                0x18059210u, 0x18061F16u, 0x18063520u, 0x18065B26u
              };
              static const char *const oc_nm[8] = {
                "c26990", "c35c33", "c396d3", "c3c60d", "c59210", "c61f16",
                "c63520", "c65b26"
              };
              int kc2;
              if (!oc_hdr) {
                oc_hdr = 1;
                srec_logf("SINGLE-ORCHCALL: callers of the scene orchestration; "
                          "controls RndrGL flush + CreateClientUpdate\n");
              }
              for (kc2 = 0; kc2 < 8; kc2++) {
                if (pc == oc_pc[kc2]) {
                  unsigned n = oc[kc2]++;
                  if (n < 6u || (n % 500u) == 0u)
                    srec_logf("orchcall #%u %s th=%u ecx=%x esi=%x edi=%x\n", n,
                              oc_nm[kc2], (unsigned)srec_current_thread,
                              (unsigned)cpu->ecx, (unsigned)cpu->esi,
                              (unsigned)cpu->edi);
                  break;
                }
              }
            }
            /* ---- who dispatches the scene chain? ------------------------
             * Log the return address (callee's [esp]) at the chain roots and
             * at the MXR entry: the return address names the dispatching call
             * site directly, including for vtable calls. */
            {
              static int rt_hdr;
              static unsigned rt[3];
              static const uint32_t rt_pc[3] = {
                0x180215B0u, 0x18022440u, 0x18022727u
              };
              static const char *const rt_nm[3] = {
                "root_215b0", "root_22440", "call_22727"
              };
              int kr;
              if (!rt_hdr) {
                rt_hdr = 1;
                srec_logf("SINGLE-RET: return address at the scene chain "
                          "entries (names the dispatcher); controls as before\n");
              }
              for (kr = 0; kr < 3; kr++) {
                if (pc == rt_pc[kr]) {
                  unsigned n = rt[kr]++;
                  if (n < 10u)
                    srec_logf("retaddr #%u %s th=%u esp=%x ret=%x ecx=%x "
                              "esi=%x edi=%x\n", n, rt_nm[kr],
                              (unsigned)srec_current_thread,
                              (unsigned)cpu->esp,
                              (unsigned)srec_dbg_rd(cpu, cpu->esp),
                              (unsigned)cpu->ecx, (unsigned)cpu->esi,
                              (unsigned)cpu->edi);
                  break;
                }
              }
            }
            /* ---- last wire: caller + receiver of f_gameworld_31CE0 ------
             * Also count the candidate app-side dispatch blocks and log any
             * receiver whose table is 0x181417C0 (the vtable that holds the
             * scene chain root at +0x5C). */
            {
              static int lw_hdr;
              static unsigned lw[5];
              static const uint32_t lw_pc[5] = {
                0x18031CE0u, 0x409FEAAu, 0x4032D0u, 0x4087E2u, 0x40A167u
              };
              static const char *const lw_nm[5] = {
                "gw31ce0", "encl_9fea", "encl_32d0", "encl_87e2", "encl_a167"
              };
              int kl;
              if (!lw_hdr) {
                lw_hdr = 1;
                srec_logf("SINGLE-LASTWIRE: caller/receiver of f_gameworld_31CE0 "
                          "+ app dispatch blocks; controls as before\n");
              }
              for (kl = 0; kl < 5; kl++) {
                if (pc == lw_pc[kl]) {
                  unsigned n = lw[kl]++;
                  if (n < 8u || (n % 300u) == 0u) {
                    uint32_t ecx = cpu->ecx, edx = cpu->edx;
                    uint32_t te = (ecx >= 0x10000u && ecx < 0x80000000u)
                                      ? srec_dbg_rd(cpu, ecx) : 0u;
                    uint32_t td = (edx >= 0x10000u && edx < 0x80000000u)
                                      ? srec_dbg_rd(cpu, edx) : 0u;
                    srec_logf("lastwire #%u %s th=%u esp=%x ret=%x ecx=%x "
                              "[ecx]=%x edx=%x [edx]=%x %s%s\n", n, lw_nm[kl],
                              (unsigned)srec_current_thread, (unsigned)cpu->esp,
                              (unsigned)srec_dbg_rd(cpu, cpu->esp),
                              (unsigned)ecx, (unsigned)te, (unsigned)edx,
                              (unsigned)td,
                              te == 0x181417C0u ? " *VTBL+5C*" : "",
                              td == 0x181417C0u ? " *VTBL+5C*" : "");
                  }
                  break;
                }
              }
            }
            /* ---- state-transition writers of [scene+0x110] --------------
             * Immediate stores of 3/4 found at 0x1803EC60 (4),
             * 0x18043645 (4) and 0x18043688 (3); the latter two live in the
             * handler f_gameworld_434B9 reached from f_gameworld_42FD6. */
            {
              static int sw_hdr;
              static unsigned sw[4];
              static const uint32_t sw_pc[4] = {
                0x18042FD6u, 0x180434B9u, 0x1803EC60u, 0x18031CE0u
              };
              static const char *const sw_nm[4] = {
                "state_42fd6", "state_434b9", "state_3ec60", "disp_31ce0"
              };
              int ks2;
              if (!sw_hdr) {
                sw_hdr = 1;
                srec_logf("SINGLE-STATESET: writers of [scene+0x110]=3/4; "
                          "controls RndrGL flush + CreateClientUpdate\n");
              }
              for (ks2 = 0; ks2 < 4; ks2++) {
                if (pc == sw_pc[ks2]) {
                  unsigned n = sw[ks2]++;
                  if (n < 6u || (n % 300u) == 0u)
                    srec_logf("stateset #%u %s th=%u ecx=%x [ecx]=%x "
                              "[ecx+0x110]=%x\n", n, sw_nm[ks2],
                              (unsigned)srec_current_thread,
                              (unsigned)cpu->ecx,
                              (unsigned)((cpu->ecx >= 0x10000u &&
                                          cpu->ecx < 0x80000000u)
                                             ? srec_dbg_rd(cpu, cpu->ecx) : 0u),
                              (unsigned)((cpu->ecx >= 0x10000u &&
                                          cpu->ecx < 0x80000000u)
                                             ? srec_dbg_rd(cpu, cpu->ecx + 0x110u)
                                             : 0u));
                  break;
                }
              }
            }
            /* ---- capture the dispatcher-built scene context at the roots --
             * and replay it per frame (SREC_SCENE_TICK=1). */
            {
              static int rc_hdr, rc_got;
              static int load_seen, load_frame, tick_started;
              static unsigned tick_count, tick_us_n;
              static uint64_t tick_us_sum;
              static int tick_skip;
              static uint32_t rc_ctx, rc_esi, rc_edi;
              static uint8_t rc_blob[0x100];
              static unsigned rc_n;
              if (!rc_hdr) {
                rc_hdr = 1;
                srec_logf("SINGLE-CTX: capturing chain-root context; controls "
                          "RndrGL flush + CreateClientUpdate\n");
              }
              /* Load gate: the loading screen closes at ~frame 1260 in our
               * traces (host and device both run 20-45 fps).  Tick only after
               * frame 1400 so the load phase is never starved. */
              if (!load_seen && tick_count >= 1400u) {
                load_seen = 1;
                load_frame = (int)tick_count;
                srec_logf("scenetick: START after load (frame %u)\n",
                          tick_count);
              }
              if (!rc_got && (pc == 0x180215B0u || pc == 0x18022440u)) {
                unsigned q;
                /* Log every early hit's shape (never re-capture), and only
                 * capture the invocation that carries the real scene context:
                 * the good shape is ctx[1] == 0 with ctx[2] a module pointer. */
                rc_ctx = cpu->ecx; rc_esi = cpu->esi; rc_edi = cpu->edi;
                {
                  static unsigned shapes;
                  if (shapes < 8u) {
                    srec_logf("ctx-shape #%u pc=%x ctx=%x esi=%x edi=%x "
                              "c0=%x c1=%x c2=%x c3=%x c4=%x\n", shapes,
                              (unsigned)pc, (unsigned)cpu->ecx,
                              (unsigned)cpu->esi, (unsigned)cpu->edi,
                              (unsigned)srec_dbg_rd(cpu, cpu->ecx),
                              (unsigned)srec_dbg_rd(cpu, cpu->ecx + 4u),
                              (unsigned)srec_dbg_rd(cpu, cpu->ecx + 8u),
                              (unsigned)srec_dbg_rd(cpu, cpu->ecx + 0xCu),
                              (unsigned)srec_dbg_rd(cpu, cpu->ecx + 0x10u));
                    shapes++;
                  }
                  if (!(srec_dbg_rd(cpu, cpu->ecx + 4u) == 0u &&
                        (srec_dbg_rd(cpu, cpu->ecx + 8u) >> 24) == 0x18u)) {
                    /* drifted instance: keep looking, do not capture */
                    goto srec_ctx_skip_capture;
                  }
                }
                for (q = 0; q < sizeof rc_blob; q++)
                  rc_blob[q] = (uint8_t)(srec_dbg_rd(cpu, rc_ctx + q) & 0xFFu);
                rc_got = 1;
                srec_logf("ctx-capture %s ctx=%x esi=%x edi=%x\n",
                          pc == 0x180215B0u ? "root215b0" : "root22440",
                          (unsigned)rc_ctx, (unsigned)rc_esi, (unsigned)rc_edi);
                for (q = 0; q < 0x40; q += 8)
                  srec_logf("  ctx+%02x: %x %x %x %x %x %x %x %x\n", q * 4,
                            (unsigned)srec_dbg_rd(cpu, rc_ctx + (uint32_t)q * 4u),
                            (unsigned)srec_dbg_rd(cpu, rc_ctx + (uint32_t)(q + 1) * 4u),
                            (unsigned)srec_dbg_rd(cpu, rc_ctx + (uint32_t)(q + 2) * 4u),
                            (unsigned)srec_dbg_rd(cpu, rc_ctx + (uint32_t)(q + 3) * 4u),
                            (unsigned)srec_dbg_rd(cpu, rc_ctx + (uint32_t)(q + 4) * 4u),
                            (unsigned)srec_dbg_rd(cpu, rc_ctx + (uint32_t)(q + 5) * 4u),
                            (unsigned)srec_dbg_rd(cpu, rc_ctx + (uint32_t)(q + 6) * 4u),
                            (unsigned)srec_dbg_rd(cpu, rc_ctx + (uint32_t)(q + 7) * 4u));
              }
            srec_ctx_skip_capture: ;
              if (pc == 0x1A040C44u) tick_count++;
              if (0 && srec_scene_tick == 1 && rc_got && pc == 0x1A040C44u &&
                  load_seen && !tick_skip) {
                tick_started = 1;
                /* Replay with the context BY VALUE on the stack (the roots read
                 * [esp+N] up to 0xB0, never [ecx+N]): push 24 dwords from the
                 * captured struct as cdecl arguments, ecx = scratch copy. */
                uint32_t scratch = 0x7FFF0100u, args[64], r1, r2;
                unsigned q;
                static unsigned rep;
                /* The captured context lives on the CALLER'S STACK and is
                 * clobbered after the call returns, so rebuild the argument
                 * vector from the byte copy taken at capture time (rc_blob),
                 * not from live memory. */
                for (q = 0; q < 64u; q++) {
                  unsigned b = (q + 1u) * 4u;
                  args[q] = (uint32_t)rc_blob[b] |
                            ((uint32_t)rc_blob[b + 1u] << 8) |
                            ((uint32_t)rc_blob[b + 2u] << 16) |
                            ((uint32_t)rc_blob[b + 3u] << 24);
                }
                if (rep < 3u)
                  srec_logf("args-pre: rc_ctx=%x a0=%x a1=%x a2=%x a3=%x "
                            "a4=%x a5=%x a6=%x a7=%x\n", (unsigned)rc_ctx,
                            (unsigned)args[0], (unsigned)args[1],
                            (unsigned)args[2], (unsigned)args[3],
                            (unsigned)args[4], (unsigned)args[5],
                            (unsigned)args[6], (unsigned)args[7]);
                for (q = 0; q < 64u; q++)
                  srec_dbg_wr(cpu, scratch + q * 4u, args[q]);
                uint64_t t0 = srec_vclock_now_us();
                {
                  uint32_t p1 = 0u, p2 = 0u;
                  int h1 = 0, h2 = 0;
                  r1 = srec_guest_call_probe(cpu, 0x180215B0u, scratch, args,
                                             64u, &p1, &h1);
                  r2 = srec_guest_call_probe(cpu, 0x18022440u, scratch, args,
                                             64u, &p2, &h2);
                  if (rep < 6u)
                    srec_logf("root-probe: r1=%x pc1=%x h1=%d r2=%x pc2=%x "
                              "h2=%d ctx[110]=%x ctx[114]=%x ctx[118]=%x "
                              "ctx[11c]=%x\n", (unsigned)r1, (unsigned)p1, h1,
                              (unsigned)r2, (unsigned)p2, h2,
                              (unsigned)srec_dbg_rd(cpu, scratch + 0x110u),
                              (unsigned)srec_dbg_rd(cpu, scratch + 0x114u),
                              (unsigned)srec_dbg_rd(cpu, scratch + 0x118u),
                              (unsigned)srec_dbg_rd(cpu, scratch + 0x11Cu));
                }
                rep++;
                {
                  uint64_t dt = srec_vclock_now_us() - t0;
                  tick_us_sum += dt;
                  tick_us_n++;
                  if (dt > 40000u) tick_skip = 1;   /* >40 ms: skip next */
                  if ((rep % 100u) == 0u)
                    srec_logf("scenetick: avg pass %u us (last %u us) "
                              "ticks=%u\n",
                              (unsigned)(tick_us_sum /
                                         (uint64_t)(tick_us_n ? tick_us_n : 1u)),
                              (unsigned)dt, rep);
                }
                if (tick_skip) { tick_skip = 0; }
                if (rep < 4u || (rep % 120u) == 0u)
                  srec_logf("ctx-replay2 #%u r1=%x r2=%x ecx=%x a0=%x a1=%x "
                            "a2=%x\n", rep, (unsigned)r1, (unsigned)r2,
                            (unsigned)scratch, (unsigned)args[0],
                            (unsigned)args[1], (unsigned)args[2]);
              }
            }
            /* ---- loading-screen predicate probe --------------------------
             * 0x180EC9D0 is the loading-screen stage renderer; its caller is
             * the GUI update that decides loading vs gameplay. */
            {
              static int ls_hdr;
              static unsigned lsn;
              if (!ls_hdr) {
                ls_hdr = 1;
                srec_logf("SINGLE-LOADSCR: caller/receiver of the loading-stage "
                          "renderer; controls as before\n");
              }
              if (pc == 0x180EC9D0u) {
                unsigned n = lsn++;
                if (n < 10u || (n % 300u) == 0u) {
                  uint32_t ecx = cpu->ecx;
                  uint32_t vt = (ecx >= 0x10000u && ecx < 0x80000000u)
                                    ? srec_dbg_rd(cpu, ecx) : 0u;
                  srec_logf("loadscr #%u th=%u esp=%x ret=%x ecx=%x vt=%x "
                            "s110=%x s114=%x s118=%x s11c=%x s120=%x\n", n,
                            (unsigned)srec_current_thread, (unsigned)cpu->esp,
                            (unsigned)srec_dbg_rd(cpu, cpu->esp),
                            (unsigned)ecx, (unsigned)vt,
                            (unsigned)srec_dbg_rd(cpu, ecx + 0x110u),
                            (unsigned)srec_dbg_rd(cpu, ecx + 0x114u),
                            (unsigned)srec_dbg_rd(cpu, ecx + 0x118u),
                            (unsigned)srec_dbg_rd(cpu, ecx + 0x11Cu),
                            (unsigned)srec_dbg_rd(cpu, ecx + 0x120u));
                }
                break;
              }
            }
            /* ---- drive the engine's Bink/UI pump per frame ----------------
             * The intro movie (150 frames) is stuck at frame 0 because the
             * engine's pump f_gameworld_11AE55 (0x1811AE55) is called once.
             * Capture its contract, then re-issue it per frame with the
             * engine's own object - the engine itself advances the movie. */
            {
              static int pt_hdr, pt_cap;
              static unsigned pt_calls;
              static uint32_t pt_ecx, pt_esi, pt_edi, pt_a[4], pt_fn;
              if (!pt_hdr) {
                pt_hdr = 1;
                srec_logf("SINGLE-PUMP: capturing video-pump contract and "
                          "driving it per frame; controls as before\n");
              }
              if (!pt_cap && (pc == 0x18011AE0u || pc == 0x1811AE55u)) {
                pt_fn = pc;
                pt_ecx = cpu->ecx; pt_esi = cpu->esi; pt_edi = cpu->edi;
                pt_a[0] = srec_dbg_rd(cpu, cpu->esp + 4u);
                pt_a[1] = srec_dbg_rd(cpu, cpu->esp + 8u);
                pt_a[2] = srec_dbg_rd(cpu, cpu->esp + 0xCu);
                pt_a[3] = srec_dbg_rd(cpu, cpu->esp + 0x10u);
                pt_cap = 1;
                srec_logf("pump-capture fn=%x ecx=%x esi=%x edi=%x ret=%x "
                          "a=%x %x %x %x\n", (unsigned)pt_fn,
                          (unsigned)pt_ecx, (unsigned)pt_esi,
                          (unsigned)pt_edi,
                          (unsigned)srec_dbg_rd(cpu, cpu->esp),
                          (unsigned)pt_a[0], (unsigned)pt_a[1],
                          (unsigned)pt_a[2], (unsigned)pt_a[3]);
              }
              if (srec_scene_tick && pt_cap && pc == 0x1A040C44u) {
                uint32_t r;
                pt_calls++;
                r = srec_thiscall_guest_n(cpu, pt_fn, pt_ecx, pt_a, 2u);
                if (pt_calls < 4u || (pt_calls % 300u) == 0u)
                  srec_logf("pump-tick #%u eax=%x\n", pt_calls, (unsigned)r);
              }
            }
            /* ---- video pump (option 1): capture the engine's video-update
             * call frame (thiscall entry 0x1811ADFC / block 0x1811AE37) and
             * re-issue it once per frame behind SREC_BINK_PUMP. */
            {
              extern int srec_bink_pump;
              static int vp_got, vp_kind;
              static uint32_t vp_ecx, vp_esi, vp_args[4];
              static unsigned vp_calls;
              if (srec_bink_pump && !vp_got) {
                extern int srec_bink_capture(uint32_t *pc, uint32_t *ecx,
                                             uint32_t *esi, uint32_t *edi);
                uint32_t p_pc = 0u, p_ecx = 0u, p_esi = 0u, p_edi = 0u;
                if (srec_bink_capture(&p_pc, &p_ecx, &p_esi, &p_edi)) {
                  vp_kind = 0x1811ADFC;   /* thiscall entry of the video update */
                  vp_ecx = p_esi ? p_esi : p_ecx;  /* object (esi at the call) */
                  vp_args[0] = 0u; vp_args[1] = 0u;
                  vp_esi = p_esi;   /* movie player object */
                  vp_got = 1;
                  srec_logf("videopump: using shim capture pc=%x obj=%x "
                            "(esi=%x edi=%x)\n", (unsigned)p_pc,
                            (unsigned)vp_ecx, (unsigned)p_esi,
                            (unsigned)p_edi);
                }
              }
              if (0 && !vp_got &&
                  (pc == 0x1811ADFCu || pc == 0x1811AE37u)) {
                vp_kind = (int)pc;
                vp_ecx = cpu->ecx;
                vp_args[0] = srec_dbg_rd(cpu, cpu->esp + 4u);
                vp_args[1] = srec_dbg_rd(cpu, cpu->esp + 8u);
                vp_got = 1;
                srec_logf("videopump: captured pc=%x ecx=%x a0=%x a1=%x\n",
                          (unsigned)pc, (unsigned)vp_ecx,
                          (unsigned)vp_args[0], (unsigned)vp_args[1]);
              }
              if (0 && srec_bink_pump && vp_got && pc == 0x1A040C44u) {
                /* Call the video-update ENTRY with the argument its callers
                 * use: `push 2 ; lea ecx,[ebp-8] ; call 0x1011ADFC` - so
                 * arg1 = 2 and ecx = the live video object (captured from the
                 * shim at the engine's own BinkDoFrame call). */
                /* Corrected target: MSystem's video update 0x1011AD70
                 * (SEH prologue, one stack argument at [ebp+8]). */
                extern uint32_t srec_bink_video_ecx;
                static const uint32_t vp_call_args[1] = { 2u };
                uint32_t r = srec_thiscall_guest_n(cpu, 0x1011AD70u,
                                                   srec_bink_video_ecx,
                                                   vp_call_args, 1u);
                vp_calls++;
                if (vp_calls < 4u || (vp_calls % 300u) == 0u)
                  srec_logf("videopump: tick #%u eax=%x\n", vp_calls,
                            (unsigned)r);
              }
            }
            /* ---- correct video pump (oracle contract) -------------------
             * MSystem+0x11AD70 runs once per RENDERED frame with
             *   ecx = video object ([ecx] == 0x10120114) and [esp+4] == 1.
             * Find the object by vtable scan, re-validate each frame. */
            {
              extern int srec_bink_pump;
              static uint32_t vo_cand[8];
              static int vo_n, vo_scanned, vo_frames;
              static unsigned vo_calls;
              if (pc == 0x1A040C44u) vo_frames++;
              if (srec_bink_pump && pc == 0x1A040C44u) {
                if (!vo_scanned && vo_frames > 60) {
                  uint32_t a;
                  vo_scanned = 1;
                  vo_n = 0;
                  for (a = 0x40000000u; a < 0x48000000u && vo_n < 8; a += 4u) {
                    if (srec_dbg_rd(cpu, a) == 0x10120114u)
                      vo_cand[vo_n++] = a;
                  }
                  srec_logf("videopump2: vtable scan found %d candidate(s) "
                            "first=%x\n", vo_n, vo_n ? (unsigned)vo_cand[0] : 0u);
                }
                if (vo_scanned && vo_n > 0) {
                  int k;
                  for (k = 0; k < vo_n; k++) {
                    uint32_t o = vo_cand[k];
                    if (srec_dbg_rd(cpu, o) == 0x10120114u) {
                      static const uint32_t ar[1] = { 1u };
                      uint32_t r = srec_thiscall_guest_n(cpu, 0x1011AD70u, o,
                                                         ar, 1u);
                      vo_calls++;
                      if (vo_calls < 4u || (vo_calls % 300u) == 0u)
                        srec_logf("videopump2: tick #%u obj=%x eax=%x\n",
                                  vo_calls, (unsigned)o, (unsigned)r);
                      break;
                    }
                  }
                }
              }
            }
            /* ---- does the engine's own video path run in our port? -------
             * 0x1011A290 = MSystem video-open helper, 0x1011AD70 = the
             * per-rendered-frame video update (oracle contract). */
            {
              static int vv_hdr;
              extern int srec_bink_pump;
              static unsigned vv_open, vv_upd;
              static uint32_t vv_obj;
              static unsigned vv_drv;
              if (!vv_hdr) {
                vv_hdr = 1;
                srec_logf("SINGLE-VIDPATH: counting MSystem video helper and "
                          "update; controls as before\n");
              }
              if (pc == 0x1011A290u) vv_open++;
              if (pc == 0x1011AD70u && vv_obj == 0u) vv_obj = cpu->ecx;
              if (pc == 0x1011AD70u) {
                vv_upd++;
                if (vv_upd < 6u)
                  srec_logf("vidpath: update #%u ecx=%x [ecx]=%x ret=%x\n",
                            vv_upd, (unsigned)cpu->ecx,
                            (unsigned)srec_dbg_rd(cpu, cpu->ecx),
                            (unsigned)srec_dbg_rd(cpu, cpu->esp));
              }
              /* drive the engine's own video update once per rendered frame
               * with the object the engine itself used (captured above). */
              if (srec_bink_pump && vv_obj != 0u && pc == 0x1A040C44u &&
                  srec_dbg_rd(cpu, vv_obj) == 0x10120114u) {
                static const uint32_t var[1] = { 1u };
                uint32_t ppc = 0u;
                int phalt = 0;
                uint32_t r = srec_guest_call_probe(cpu, 0x1011AD70u, vv_obj,
                                                   var, 1, &ppc, &phalt);
                vv_drv++;
                if (vv_drv < 6u || (vv_drv % 300u) == 0u)
                  srec_logf("videopump3: tick #%u obj=%x eax=%x pc=%x "
                            "halt=%d\n", vv_drv, (unsigned)vv_obj,
                            (unsigned)r, (unsigned)ppc, phalt);
              }
            }
            /* ---- exp-1: classify the unmapped-dispatch fault site --------
             * call [edx+0xac] at 0x100D26E0 (block 0x180D26D1).  Pre-registered
             * branches: junk [edx] -> object not created / UAF; valid vtable +
             * junk slot -> field overwritten or slot/base wrong; wrong known
             * class -> wrong object; expected class + sane slot -> fault
             * elsewhere. */
            {
              static int fx_hdr, fx_n;
              if (!fx_hdr) {
                fx_hdr = 1;
                srec_logf("SINGLE-FAULT: exp-1 fault-site classification; "
                          "controls as before\n");
              }
              if (pc == 0x180D26D1u) {
                unsigned q;
                uint32_t edx = cpu->edx;
                fx_n++;
                srec_logf("fault-site #%u edx=%x [edx]=%x slot=%x "
                          "target=[edx+0xac]=%x\n", fx_n, (unsigned)edx,
                          (unsigned)((edx >= 0x10000u && edx < 0x80000000u)
                                         ? srec_dbg_rd(cpu, edx) : 0u),
                          (unsigned)((edx >= 0x10000u && edx < 0x80000000u)
                                         ? srec_dbg_rd(cpu, edx + 0xA8u) : 0u),
                          (unsigned)((edx >= 0x10000u && edx < 0x80000000u)
                                         ? srec_dbg_rd(cpu, edx + 0xACu) : 0u));
                for (q = 0; q < 16u; q += 8u)
                  srec_logf("  edx+%02x: %x %x %x %x %x %x %x %x\n", q * 4,
                            (unsigned)srec_dbg_rd(cpu, edx + (uint32_t)q * 4u),
                            (unsigned)srec_dbg_rd(cpu, edx + (uint32_t)(q + 1) * 4u),
                            (unsigned)srec_dbg_rd(cpu, edx + (uint32_t)(q + 2) * 4u),
                            (unsigned)srec_dbg_rd(cpu, edx + (uint32_t)(q + 3) * 4u),
                            (unsigned)srec_dbg_rd(cpu, edx + (uint32_t)(q + 4) * 4u),
                            (unsigned)srec_dbg_rd(cpu, edx + (uint32_t)(q + 5) * 4u),
                            (unsigned)srec_dbg_rd(cpu, edx + (uint32_t)(q + 6) * 4u),
                            (unsigned)srec_dbg_rd(cpu, edx + (uint32_t)(q + 7) * 4u));
              }
              (void)fx_n;
            }
            /* ---- static dispatch table check (MSystem+0x11FCF4) ----------
             * Retail: obj at MSystem+0x11FCF4 has [obj]=0x10022250,
             * [obj+0xAC]=0x10090E40 (valid code).  Dump our guest memory once. */
            {
              static int tb_done;
              static unsigned tb_frames;
              if (pc == 0x1A040C44u) tb_frames++;
              if (!tb_done && tb_frames > 3u) {
                unsigned q;
                uint32_t obj = 0x1011FCF4u;
                tb_done = 1;
                srec_logf("mstable: obj=%x [obj]=%x [obj+0xA8]=%x "
                          "[obj+0xAC]=%x [obj+0xB0]=%x\n", (unsigned)obj,
                          (unsigned)srec_dbg_rd(cpu, obj),
                          (unsigned)srec_dbg_rd(cpu, obj + 0xA8u),
                          (unsigned)srec_dbg_rd(cpu, obj + 0xACu),
                          (unsigned)srec_dbg_rd(cpu, obj + 0xB0u));
                for (q = 0; q < 16u; q += 8u)
                  srec_logf("  mstbl+%02x: %x %x %x %x %x %x %x %x\n", q * 4,
                            (unsigned)srec_dbg_rd(cpu, obj + (uint32_t)q * 4u),
                            (unsigned)srec_dbg_rd(cpu, obj + (uint32_t)(q + 1) * 4u),
                            (unsigned)srec_dbg_rd(cpu, obj + (uint32_t)(q + 2) * 4u),
                            (unsigned)srec_dbg_rd(cpu, obj + (uint32_t)(q + 3) * 4u),
                            (unsigned)srec_dbg_rd(cpu, obj + (uint32_t)(q + 4) * 4u),
                            (unsigned)srec_dbg_rd(cpu, obj + (uint32_t)(q + 5) * 4u),
                            (unsigned)srec_dbg_rd(cpu, obj + (uint32_t)(q + 6) * 4u),
                            (unsigned)srec_dbg_rd(cpu, obj + (uint32_t)(q + 7) * 4u));
              }
            }
            /* ---- campaign start probe -----------------------------------
             * f_gameworld_28930 (0x18028930) builds the "initcampaign" command
             * name and sets [esi+0x180] = 1 - the campaign-start entry. */
            {
              static int cp_hdr, cp_n;
              if (!cp_hdr) {
                cp_hdr = 1;
                srec_logf("SINGLE-CAMPAIGN: campaign-start probe; controls as "
                          "before\n");
              }
              if (pc == 0x18028930u) {
                unsigned n = cp_n++;
                srec_logf("campaign-start #%u ecx=%x [ecx+0x180]=%x ret=%x\n",
                          n, (unsigned)cpu->ecx,
                          (unsigned)((cpu->ecx >= 0x10000u &&
                                      cpu->ecx < 0x80000000u)
                                         ? srec_dbg_rd(cpu, cpu->ecx + 0x180u) : 0u),
                          (unsigned)srec_dbg_rd(cpu, cpu->esp));
              }
            }
            /* ---- campaign-flag consumer probe ---------------------------
             * candidate readers of [obj+0x180] (the flag set by 0x18028930). */
            {
              static int cf_hdr;
              static unsigned cf[5];
              static const uint32_t cf_pc[5] = {
                0x18033120u, 0x18033450u, 0x1803A090u, 0x1803B6D6u, 0x180283C0u
              };
              static const char *const cf_nm[5] = {
                "c33120", "c33450", "c3a090", "c3b6d6", "c283c0"
              };
              int k;
              if (!cf_hdr) {
                cf_hdr = 1;
                srec_logf("SINGLE-CAMPAIGN-CONSUMER: readers of [obj+0x180]; "
                          "controls as before\n");
              }
              for (k = 0; k < 5; k++) {
                if (pc == cf_pc[k]) {
                  unsigned n = cf[k]++;
                  if (n < 6u || (n % 300u) == 0u)
                    srec_logf("campaign-consumer #%u %s th=%u ecx=%x "
                              "[ecx+180]=%x esi=%x [esi+180]=%x ebx=%x "
                              "[ebx+180]=%x\n", n, cf_nm[k],
                              (unsigned)srec_current_thread, (unsigned)cpu->ecx,
                              (unsigned)srec_dbg_rd(cpu, cpu->ecx + 0x180u),
                              (unsigned)cpu->esi,
                              (unsigned)srec_dbg_rd(cpu, cpu->esi + 0x180u),
                              (unsigned)cpu->ebx,
                              (unsigned)srec_dbg_rd(cpu, cpu->ebx + 0x180u));
                  break;
                }
              }
            }
            /* ---- campaign pre-checks -----------------------------------
             * (a) dump the class table that holds 0x1003A090 (port table
             *     0x181434E0, slot +0x1C);
             * (b) scan the guest heap for live objects of that class;
             * (c) count threads. */
            {
              static int pc_hdr, pc_done, pc_frames;
              if (!pc_hdr) {
                pc_hdr = 1;
                srec_logf("SINGLE-CAMPAIGN-CHECK: table + heap-class scan; "
                          "controls as before\n");
              }
              if (pc == 0x1A040C44u) pc_frames++;
              if (!pc_done && pc_frames > 5u) {
                uint32_t a;
                unsigned found = 0, shown = 0;
                pc_done = 1;
                srec_logf("camp-table 0x181434E0:");
                for (a = 0; a < 0x30u; a += 4u)
                  srec_logf(" +%x=%x", a,
                            (unsigned)srec_dbg_rd(cpu, 0x181434E0u + a));
                srec_logf("\n");
                for (a = 0x40000000u; a < 0x48000000u; a += 4u) {
                  if (srec_dbg_rd(cpu, a) == 0x181434E0u) {
                    found++;
                    if (shown < 6u) {
                      srec_logf("  campaign-obj #%u at %x: [%x]=%x [+4]=%x "
                                "[+8]=%x [+c]=%x\n", found, (unsigned)a,
                                (unsigned)srec_dbg_rd(cpu, a),
                                (unsigned)srec_dbg_rd(cpu, a + 4u),
                                (unsigned)srec_dbg_rd(cpu, a + 8u),
                                (unsigned)srec_dbg_rd(cpu, a + 0xCu));
                      shown++;
                    }
                  }
                }
                srec_logf("campaign-objs of class 0x181434E0: %u\n", found);
              }
              (void)pc_frames;
            }
            /* ---- retail front-end construction chain -------------------
             * GameWorld 0x28B50 (CWFrontEnd_P3::Create) and its retail callers,
             * plus the app-side entry Enclave 0x37385. */
            {
              static int fe_hdr;
              static unsigned fe[8];
              static const uint32_t fe_pc[8] = {
                0x18028B50u, 0x18028B35u, 0x181358A2u, 0x1809E98Bu,
                0x1812BDA8u, 0x437385u, 0x10E8DF5u, 0x10E8E25u
              };
              static const char *const fe_nm[8] = {
                "gw28b50_CREATE", "gw28b35", "gw1358a2", "gw9e98b",
                "gw12bda8", "encl37385", "msE8DF5", "msE8E25"
              };
              int k;
              if (!fe_hdr) {
                fe_hdr = 1;
                srec_logf("SINGLE-FRONTEND: retail construction chain; "
                          "controls as before\n");
              }
              for (k = 0; k < 8; k++) {
                if (pc == fe_pc[k]) {
                  unsigned n = fe[k]++;
                  if (n < 6u || (n % 200u) == 0u)
                    srec_logf("frontend-chain #%u %s th=%u ecx=%x ret=%x "
                              "a4=%x a8=%x\n", n, fe_nm[k],
                              (unsigned)srec_current_thread,
                              (unsigned)cpu->ecx,
                              (unsigned)srec_dbg_rd(cpu, cpu->esp),
                              (unsigned)srec_dbg_rd(cpu, cpu->esp + 4u),
                              (unsigned)srec_dbg_rd(cpu, cpu->esp + 8u));
                  break;
                }
              }
            }
            if (pc == 0x180C7326u) {
              sc_sim++;
              if (sc_sim < 6u) srec_logf("single-simulate #%u\n", sc_sim);
            }
            if (pc == 0x180CD9B0u || pc == 0x180CDA2Eu) {
              sc_chain++;
              if (sc_chain < 40u)
                srec_logf("ncsim-tick #%u pc=%x th=%u ecx=%x A24=%x B24=%x\n",
                          sc_chain, (unsigned)pc,
                          (unsigned)srec_current_thread, (unsigned)cpu->ecx,
                          (unsigned)srec_dbg_rd(cpu, 0x42474670u + 0x24u),
                          (unsigned)srec_dbg_rd(cpu, 0x4237BC88u + 0x24u));
              if (sc_chain < 8u)
                srec_logf("single-ncsim #%u pc=%x th=%u ecx=%x\n", sc_chain,
                          (unsigned)pc, (unsigned)srec_current_thread,
                          (unsigned)cpu->ecx);
            }
            if (pc == 0x180CDAF2u) {
              sc_call++;
              if (sc_call < 8u)
                srec_logf("single-call320 #%u th=%u ecx=%x esi=%x edi=%x\n",
                          sc_call, (unsigned)srec_current_thread,
                          (unsigned)cpu->ecx, (unsigned)cpu->esi,
                          (unsigned)cpu->edi);
            }
            for (i6 = 0; i6 < 5; i6++) {
              if (pc == s6_pc[i6]) {
                unsigned n = s6[i6]++;
                if (n < 6u || (n % 200u) == 0u) {
                  /* log every candidate receiver and its table */
                  srec_logf("single-2f0 #%u site=%s th=%u eax=%x [eax]=%x "
                            "edx=%x [edx]=%x esi=%x [esi]=%x edi=%x [edi]=%x "
                            "ecx=%x [ecx]=%x\n", n, s6_name[i6],
                            (unsigned)srec_current_thread,
                            (unsigned)cpu->eax,
                            (unsigned)((cpu->eax >= 0x10000u &&
                                        cpu->eax < 0x80000000u)
                                           ? srec_dbg_rd(cpu, cpu->eax) : 0u),
                            (unsigned)cpu->edx,
                            (unsigned)((cpu->edx >= 0x10000u &&
                                        cpu->edx < 0x80000000u)
                                           ? srec_dbg_rd(cpu, cpu->edx) : 0u),
                            (unsigned)cpu->esi,
                            (unsigned)((cpu->esi >= 0x10000u &&
                                        cpu->esi < 0x80000000u)
                                           ? srec_dbg_rd(cpu, cpu->esi) : 0u),
                            (unsigned)cpu->edi,
                            (unsigned)((cpu->edi >= 0x10000u &&
                                        cpu->edi < 0x80000000u)
                                           ? srec_dbg_rd(cpu, cpu->edi) : 0u),
                            (unsigned)cpu->ecx,
                            (unsigned)((cpu->ecx >= 0x10000u &&
                                        cpu->ecx < 0x80000000u)
                                           ? srec_dbg_rd(cpu, cpu->ecx) : 0u));
                }
                break;
              }
            }
          }
          /* Who dispatches slot +0x344 (the client render/wire update entry)?
           * Nine sites call/jmp [reg+0x344]; log the vtable pointer in the
           * base register for each and whether it is 0x181497D8. */
          {
            static unsigned d344[9];
            /* block starts that contain the call [reg+0x344] */
            static const uint32_t d_pc[9] = {
              0x1605235Au, 0x180ADB88u, 0x180C6DC2u, 0x180C7253u, 0x180CDCF4u,
              0x180CE891u, 0x180CEAE1u, 0x180CEC66u, 0x180CF0B9u
            };
            static const char *const d_reg[9] = {
              "blk5a", "blk88", "blkC2", "blk53", "blkF4", "blk91", "blkE1",
              "blk66", "blkB9"
            };
            int di;
            for (di = 0; di < 9; di++) {
              if (pc == d_pc[di]) {
                unsigned n = d344[di]++;
                if (di == 2 || di == 4) {
                  /* the two client-core loops: at block entry esi = the
                   * container object, [esi] = its table, [table+0x344] = callee */
                  uint32_t obj = cpu->esi;
                  uint32_t tbl = (obj >= 0x10000u && obj < 0x80000000u)
                                     ? srec_dbg_rd(cpu, obj) : 0u;
                  uint32_t fn = (tbl >= 0x10000u && tbl < 0x80000000u)
                                     ? srec_dbg_rd(cpu, tbl + 0x344u) : 0u;
                  uint32_t col = (tbl >= 0x10000u && tbl < 0x80000000u &&
                                  tbl >= 4u) ? srec_dbg_rd(cpu, tbl - 4u) : 0u;
                  if ((d344[di] % 500u) == 1u || d344[di] < 20u)
                    srec_logf("actdisp #%u site=%s obj=%x table=%x "
                              "fn344=%x col=%x tbl_is_181497D8=%s\n",
                              n, d_reg[di], (unsigned)obj, (unsigned)tbl,
                              (unsigned)fn, (unsigned)col,
                              tbl == 0x181497D8u ? "YES" : "no");
                }
                if (n < 4u || (n % 200u) == 0u)
                  srec_logf("actd344 #%u site=%s pc=%x th=%u eax=%x edx=%x "
                            "esi=%x edi=%x %s\n", n, d_reg[di],
                            (unsigned)pc, (unsigned)srec_current_thread,
                            (unsigned)cpu->eax, (unsigned)cpu->edx,
                            (unsigned)cpu->esi, (unsigned)cpu->edi,
                            (cpu->eax == 0x181497D8u || cpu->edx == 0x181497D8u ||
                             cpu->esi == 0x181497D8u || cpu->edi == 0x181497D8u)
                                ? "MATCH-181497D8" : "");
                break;
              }
            }
          }
          /* Scene submission: MXR batch submit (rchain #1) and the RndrGL
           * glDrawElements call site (rchain #4) - do they run with data? */
          if (pc == 0x1407B54Cu) {
            static unsigned m0;
            unsigned n = m0++;
            if (n < 8u || (n % 256u) == 0u)
              srec_logf("actmxr #%u th=%u eax=%x ebx=%x ecx=%x edx=%x esi=%x "
                        "edi=%x esp=%x\n", n, (unsigned)srec_current_thread,
                        (unsigned)cpu->eax, (unsigned)cpu->ebx,
                        (unsigned)cpu->ecx, (unsigned)cpu->edx,
                        (unsigned)cpu->esi, (unsigned)cpu->edi,
                        (unsigned)cpu->esp);
          }
          if (pc == 0x1A04071Bu) {
            static unsigned d0;
            unsigned n = d0++;
            srec_logf("actdraw #%u th=%u mode=%u count=%u type=%x idx=%x\n", n,
                      (unsigned)srec_current_thread,
                      (unsigned)srec_dbg_rd(cpu, cpu->esp),
                      (unsigned)srec_dbg_rd(cpu, cpu->esp + 4u),
                      (unsigned)srec_dbg_rd(cpu, cpu->esp + 8u),
                      (unsigned)srec_dbg_rd(cpu, cpu->esp + 0xCu));
            if (n > 40u) { /* keep the log bounded */ }
          }
          /* Detail: what the client's update consumer receives. */
          if (pc == 0x180CDC1Du) {
            static unsigned u0;
            unsigned n = u0++;
            if (n < 10u || (n % 64u) == 0u)
              srec_logf("actupd #%u th=%u eax=%x ecx=%x esp=%x args=%x %x %x "
                        "%x\n", n, (unsigned)srec_current_thread,
                        (unsigned)cpu->eax, (unsigned)cpu->ecx,
                        (unsigned)cpu->esp,
                        (unsigned)srec_dbg_rd(cpu, cpu->esp + 4u),
                        (unsigned)srec_dbg_rd(cpu, cpu->esp + 8u),
                        (unsigned)srec_dbg_rd(cpu, cpu->esp + 0xCu),
                        (unsigned)srec_dbg_rd(cpu, cpu->esp + 0x10u));
          }
          if (pc == 0x180CC980u) {
            static unsigned v0;
            unsigned n = v0++;
            if (n < 10u || (n % 64u) == 0u)
              srec_logf("actframe #%u th=%u eax=%x ecx=%x esp=%x args=%x %x "
                        "%x %x\n", n, (unsigned)srec_current_thread,
                        (unsigned)cpu->eax, (unsigned)cpu->ecx,
                        (unsigned)cpu->esp,
                        (unsigned)srec_dbg_rd(cpu, cpu->esp + 4u),
                        (unsigned)srec_dbg_rd(cpu, cpu->esp + 8u),
                        (unsigned)srec_dbg_rd(cpu, cpu->esp + 0xCu),
                        (unsigned)srec_dbg_rd(cpu, cpu->esp + 0x10u));
          }
          /* Periodic snapshot of the server's object containers, so the list
           * can be watched growing (CListVectorCore: count at +4). */
          if (pc == 0x1007E106u && g_act_srv_cap) {
            static unsigned s0;
            unsigned n = s0++;
            if ((n % 400u) == 0u) {
              uint32_t srv = g_act_srv;
              uint32_t m264 = srec_dbg_rd(cpu, srv + 0x264u);
              uint32_t m1ac = srec_dbg_rd(cpu, srv + 0x1ACu);
              srec_logf("actsnap #%u srv=%x srv[264]=%x n=%x srv[1ac]=%x "
                        "n=%x srv[298]=%x\n", n, (unsigned)srv,
                        (unsigned)m264,
                        (unsigned)(m264 ? srec_dbg_rd(cpu, m264 + 4u) : 0u),
                        (unsigned)m1ac,
                        (unsigned)(m1ac ? srec_dbg_rd(cpu, m1ac + 4u) : 0u),
                        (unsigned)srec_dbg_rd(cpu, srv + 0x298u));
            }
          }
          if (pc == 0x180B7CFDu) {
            static unsigned nf;
            unsigned n = nf++;
            if (n < 6u)
              srec_logf("actrec fail-path #%u th=%u ecx=%x esp=%x\n", n,
                        (unsigned)srec_current_thread, (unsigned)cpu->ecx,
                        (unsigned)cpu->esp);
          }
        }
        /* ============ SREC_ACT_SPAWN in-walker observation end =========== */
        /* Texture-context probe: the device throws "No texture-context
         * available." right after reading the CompiledTextures.xtc header, and
         * then never streams the cache.  These six blocks answer whether MXR's
         * CXR_SurfaceContext::Create ran, succeeded or failed, and whether the
         * SYSTEM.TEXTURECONTEXT lookup happened. */
        {
          static unsigned seen_create, seen_ok, seen_fail, seen_lk_mxr,
              seen_lk_ms, seen_throw;
          if (pc == 0x140268C8u && !seen_create) {
            seen_create = 1;
            srec_logf("tctx: MXR surface-context Create started\n");
          } else if (pc == 0x14026957u && !seen_ok) {
            seen_ok = 1;
            srec_logf("tctx: MXR surface-context Create returned\n");
          } else if (pc == 0x14026916u && !seen_fail) {
            seen_fail = 1;
            srec_logf("tctx: MXR surface-context Create FAILED (throwing)\n");
          } else if (pc == 0x14026A75u && !seen_lk_mxr) {
            seen_lk_mxr = 1;
            srec_logf("tctx: MXR looked up SYSTEM.TEXTURECONTEXT\n");
          } else if (pc == 0x10031386u && !seen_lk_ms) {
            seen_lk_ms = 1;
            srec_logf("tctx: MSystem looked up SYSTEM.TEXTURECONTEXT -> 0x%x\n",
                      (unsigned)srec_dbg_rd(cpu, cpu->esp + 0xCu));
          } else if (pc == 0x1005DB93u && !seen_throw) {
            seen_throw = 1;
            srec_logf("tctx: MSystem is throwing 'No texture-context available.'\n");
          }
            /* ---- app client field probe ([app+0x128]) ---------------------------- */
            {
              static int cl_hdr, cl_sel;
              static unsigned cl_w[4];
              static const uint32_t cl_wpc[4] = {
                0x180111A0u, 0x18018750u, 0x18007F50u, 0x1801C4EEu
              };
              static const char *const cl_nm[4] = {
                "gw111a0", "gw18750", "gw07f50", "gw1c4ee"
              };
              int k;
              if (!cl_hdr) {
                cl_hdr = 1;
                srec_logf("SINGLE-CLIENT: [app+0x128] selector + writer counters\n");
              }
              if (pc == 0x437B1Fu) {
                unsigned n = cl_sel++;
                if (n < 8u || (n % 300u) == 0u)
                  srec_logf("client-sel #%u app=%x [app+128]=%x [app+408]=%x "
                            "ret=%x\n", n, (unsigned)cpu->edi,
                            (unsigned)srec_dbg_rd(cpu, cpu->edi + 0x128u),
                            (unsigned)srec_dbg_rd(cpu, cpu->edi + 0x408u),
                            (unsigned)srec_dbg_rd(cpu, cpu->esp));
              }
              for (k = 0; k < 4; k++) {
                if (pc == cl_wpc[k]) {
                  unsigned n = cl_w[k]++;
                  if (n < 5u || (n % 300u) == 0u)
                    srec_logf("client-writer #%u %s ecx=%x esi=%x "
                              "[ecx+128]=%x [esi+0x128]=%x\n", n, cl_nm[k],
                              (unsigned)cpu->ecx, (unsigned)cpu->esi,
                              (unsigned)srec_dbg_rd(cpu, cpu->ecx + 0x128u),
                              (unsigned)srec_dbg_rd(cpu, cpu->esi + 0x128u));
                  break;
                }
              }
            }
            /* ---- DEVICE client pointer probes ([app+0x128]) ---------------------- */
            {
              static int clp_hdr, clp_ok;
              static unsigned clp_frames, clp_sel, clp_ent;
              static uint32_t clp_last;
              if (!clp_hdr) {
                clp_hdr = 1;
                srec_logf("DEV-CLIENT: app client field + selector probes\n");
              }
              if (pc == 0x409A70u) {
                uint32_t app = cpu->ecx;
                clp_frames++;
                if (app >= 0x40000000u && app < 0x50000000u) {
                  uint32_t cv = srec_dbg_rd(cpu, app + 0x128u);
                  if (!clp_ok) {
                    clp_ok = 1;
                    clp_last = cv;
                    srec_logf("dev-client #0 app=%x client=%x f84=%x fd0=%x\n",
                              (unsigned)app, (unsigned)cv,
                              (unsigned)srec_dbg_rd(cpu, app + 0x84u),
                              (unsigned)srec_dbg_rd(cpu, app + 0xD0u));
                  } else if (cv != clp_last) {
                    srec_logf("dev-client CHANGE f=%u app=%x %x -> %x\n",
                              clp_frames, (unsigned)app, (unsigned)clp_last,
                              (unsigned)cv);
                    clp_last = cv;
                  } else if ((clp_frames % 30u) == 0u) {
                    srec_logf("dev-client poll f=%u app=%x client=%x f84=%x "
                              "fd0=%x\n", clp_frames, (unsigned)app,
                              (unsigned)cv,
                              (unsigned)srec_dbg_rd(cpu, app + 0x84u),
                              (unsigned)srec_dbg_rd(cpu, app + 0xD0u));
                  }
                }
              }
              if (pc == 0x437AA5u) {
                unsigned n = clp_ent++;
                if (n < 6u || (n % 300u) == 0u)
                  srec_logf("dev-client-entry #%u ecx=%x esi=%x edi=%x ret=%x\n",
                            n, (unsigned)cpu->ecx, (unsigned)cpu->esi,
                            (unsigned)cpu->edi,
                            (unsigned)srec_dbg_rd(cpu, cpu->esp));
              }
              if (pc == 0x437B19u) {
                unsigned n = clp_sel++;
                if (n < 10u || (n % 300u) == 0u)
                  srec_logf("dev-client-sel #%u edi=%x client=%x f84=%x\n", n,
                            (unsigned)cpu->edi,
                            (unsigned)srec_dbg_rd(cpu, cpu->edi + 0x128u),
                            (unsigned)srec_dbg_rd(cpu, cpu->edi + 0x84u));
              }
            }
            /* ---- CUTSCENE / CONTROL probes (cutscene-agent, task-3) ------------- */
            {
              /* client = [ [XApp+0x678] + 0x128 ] (HANDOFF 2026-12-14). */
              static uint32_t csg_client;
              static uint32_t csg_app_client;
              static unsigned csg_f;
              if (pc == 0x409A70u) {
                uint32_t app = cpu->ecx;
                if (app >= 0x40000000u && app < 0x50000000u) {
                  uint32_t ctx = srec_dbg_rd(cpu, app + 0x678u);
                  if (ctx >= 0x10000u && ctx < 0x70000000u) {
                    uint32_t cl = srec_dbg_rd(cpu, ctx + 0x128u);
                    if (cl >= 0x10000u && cl < 0x70000000u) csg_app_client = cl;
                  }
                }
              }
              /* Character OnMessage dispatcher GC:10152EE0: after the AI hook
               * esi = message, ebp = character 'this'.  Only cutscene/AI codes. */
              if (pc == 0x16152F17u) {
                unsigned code = srec_dbg_rd(cpu, cpu->esi);
                if (code == 0x1008u || code == 0x1009u || code == 0x100eu ||
                    code == 0x1017u || code == 0x1011u) {
                  srec_logf("csg-msg code=%x p0=%x p0w=%x p1=%x ch=%x f134=%x "
                            "f32c=%x f13c=%x f36c=%x ai=%x\n", code,
                            (unsigned)srec_dbg_rd(cpu, cpu->esi + 4u),
                            (unsigned)srec_dbg_rd(cpu, cpu->esi + 0xCu),
                            (unsigned)srec_dbg_rd(cpu, cpu->esi + 8u),
                            (unsigned)cpu->ebp,
                            (unsigned)srec_dbg_rd(cpu, cpu->ebp + 0x134u),
                            (unsigned)srec_dbg_rd(cpu, cpu->ebp + 0x32cu),
                            (unsigned)srec_dbg_rd(cpu, cpu->ebp + 0x13cu),
                            (unsigned)srec_dbg_rd(cpu, cpu->ebp + 0x36cu),
                            (unsigned)srec_dbg_rd(cpu, cpu->ebp + 0x668u) & 0xFFu);
                }
              }
              /* 0x1009 handler GC:1014C930 (character slot +0xc4):
               * - entry: this=ecx;
               * - 0x1614C9B1: right after the 0x85 "game state" send, eax=reply
               *   (must be 2, else the handler returns 0 and clears nothing);
               * - 0x1614CBAD: test [this+0x134] & 0x4000000 (cutscene camera);
               * - 0x1614CC78 = return 1 (scene ended, bits cleared),
               *   0x1614CC80 = return 0 (rejected). */
              if (pc == 0x1614C930u)
                srec_logf("csg-1009-enter ch=%x f134=%x f32c=%x f13c=%x f36c=%x "
                          "f370=%x f374=%x ai=%x\n", (unsigned)cpu->ecx,
                          (unsigned)srec_dbg_rd(cpu, cpu->ecx + 0x134u),
                          (unsigned)srec_dbg_rd(cpu, cpu->ecx + 0x32cu),
                          (unsigned)srec_dbg_rd(cpu, cpu->ecx + 0x13cu),
                          (unsigned)srec_dbg_rd(cpu, cpu->ecx + 0x36cu),
                          (unsigned)srec_dbg_rd(cpu, cpu->ecx + 0x370u),
                          (unsigned)srec_dbg_rd(cpu, cpu->ecx + 0x374u),
                          (unsigned)srec_dbg_rd(cpu, cpu->ecx + 0x668u) & 0xFFu);
              if (pc == 0x1614C9B1u)
                srec_logf("csg-1009-gamestate eax=%x (2=ok)\n", (unsigned)cpu->eax);
              if (pc == 0x1614CBADu)
                srec_logf("csg-1009-tail ch=%x f134=%x f32c=%x\n",
                          (unsigned)cpu->esi,
                          (unsigned)srec_dbg_rd(cpu, cpu->esi + 0x134u),
                          (unsigned)srec_dbg_rd(cpu, cpu->esi + 0x32cu));
              if (pc == 0x1614CC78u)
                srec_logf("csg-1009 OK ch=%x f134=%x f32c=%x f13c=%x f36c=%x\n",
                          (unsigned)cpu->esi,
                          (unsigned)srec_dbg_rd(cpu, cpu->esi + 0x134u),
                          (unsigned)srec_dbg_rd(cpu, cpu->esi + 0x32cu),
                          (unsigned)srec_dbg_rd(cpu, cpu->esi + 0x13cu),
                          (unsigned)srec_dbg_rd(cpu, cpu->esi + 0x36cu));
              if (pc == 0x1614CC80u)
                srec_logf("csg-1009 REJECT ch=%x f134=%x\n",
                          (unsigned)cpu->esi,
                          (unsigned)srec_dbg_rd(cpu, cpu->esi + 0x134u));
              /* Game object OnMessage 0x85 handler GC:10059378: returns
               * byte [game+0x14c] (the state both 0x1009 and cl_opengamemenu
               * compare with 2). */
              if (pc == 0x16059378u)
                srec_logf("csg-gamestate85 game=%x state=%u\n",
                          (unsigned)cpu->esi,
                          (unsigned)srec_dbg_rd(cpu, cpu->esi + 0x14cu) & 0xFFu);
              /* Game state setter GC:10053BF0: state = byte [esp+4]. */
              if (pc == 0x16053BF0u)
                srec_logf("csg-game-setstate game=%x -> %u\n",
                          (unsigned)cpu->ecx,
                          (unsigned)srec_dbg_rd(cpu, cpu->esp + 4u) & 0xFFu);
              /* ProcessKey = client slot 198 = 0x100EBBD0 (vtable
               * 0x101497FC + 0x318).  msg = 8 dwords; arg1 at [esp+0x3c] is
               * the scancode (1=Esc, 0x1c=Enter).  Returns 1 = input eaten
               * (messagemode at +0x16f0, or an open GUI window:
               * +0x1630==1 && +0x16b4!=0) -> the exe binds never run. */
              if (pc == 0x180EBBD0u) {
                char w1[48], w2[48];
                uint32_t cl = cpu->ecx;
                csg_client = cl;
                srec_dbg_cstr(cpu, cl + 0x171cu, w1, sizeof w1);
                srec_dbg_cstr(cpu, cl + 0x16bcu, w2, sizeof w2);
                srec_logf("csg-pk-enter cl=%x a0=%x a1=%x a2=%x a3=%x a4=%x "
                          "a5=%x f1630=%x f16b4=%x f16f0=%x f290=%x w171c=\"%s\" "
                          "w16bc=\"%s\"\n", (unsigned)cl,
                          (unsigned)srec_dbg_rd(cpu, cpu->esp + 0x38u),
                          (unsigned)srec_dbg_rd(cpu, cpu->esp + 0x3Cu),
                          (unsigned)srec_dbg_rd(cpu, cpu->esp + 0x40u),
                          (unsigned)srec_dbg_rd(cpu, cpu->esp + 0x44u),
                          (unsigned)srec_dbg_rd(cpu, cpu->esp + 0x48u),
                          (unsigned)srec_dbg_rd(cpu, cpu->esp + 0x50u),
                          (unsigned)srec_dbg_rd(cpu, cl + 0x1630u),
                          (unsigned)srec_dbg_rd(cpu, cl + 0x16b4u),
                          (unsigned)srec_dbg_rd(cpu, cl + 0x16f0u),
                          (unsigned)srec_dbg_rd(cpu, cl + 0x290u), w1, w2);
              }
              if (pc == 0x180EC088u)
                srec_logf("csg-pk-exit eax=%x\n", (unsigned)cpu->eax & 0xFFu);
              /* move* client command handlers (Config.mpp bind2 "w" ->
               * "moveforward 1"): vtable +0x4a8..+0x4bc. */
              if (pc == 0x180E3C40u || pc == 0x180E3C60u ||
                  pc == 0x180E3C80u || pc == 0x180E3CA0u ||
                  pc == 0x180E3CC0u || pc == 0x180E3CE0u)
                srec_logf("csg-move pc=%x cl=%x arg=%x f1640=%x\n",
                          (unsigned)pc, (unsigned)cpu->ecx,
                          (unsigned)srec_dbg_rd(cpu, cpu->esp + 4u),
                          (unsigned)srec_dbg_rd(cpu, cpu->ecx + 0x1640u));
              if (pc == 0x180E69A0u)   /* releaseall (ESC bind) */
                srec_logf("csg-releaseall cl=%x\n", (unsigned)cpu->ecx);
              /* cl_opengamemenu (client slot +0x45c = 0x100E42D0): sends 0x85
               * and only opens GAMEMENU if the game state == 2; 0x100C4C80
               * additionally needs client state [client+0x290] == 3. */
              if (pc == 0x180E42D0u)
                srec_logf("csg-opengamemenu cl=%x f290=%x\n",
                          (unsigned)cpu->ecx,
                          (unsigned)srec_dbg_rd(cpu, cpu->ecx + 0x290u));
              if (pc == 0x180E433Cu)
                srec_logf("csg-opengamemenu-85 eax=%x (2=ok)\n",
                          (unsigned)cpu->eax);
              if (pc == 0x180C4C80u)
                srec_logf("csg-GAMEMENU-open cl=%x f290=%x\n",
                          (unsigned)cpu->ecx,
                          (unsigned)srec_dbg_rd(cpu, cpu->ecx + 0x290u));
              /* client+0x290 writers: 0x100CA8EB -> 3, 0x100CC10B -> 1,
               * 0x100CC173 -> 3, 0x100CD37E -> 2 (block entries). */
              if (pc == 0x180CA8EBu || pc == 0x180CC10Bu ||
                  pc == 0x180CC173u || pc == 0x180CD37Eu) {
                uint32_t cl = (pc == 0x180CD37Eu) ? cpu->ebp : cpu->esi;
                unsigned v = (pc == 0x180CC10Bu) ? 1u :
                             (pc == 0x180CD37Eu) ? 2u : 3u;
                srec_logf("csg-client-state pc=%x cl=%x -> %u\n",
                          (unsigned)pc, (unsigned)cl, v);
              }
              /* Snapshot every 120 frames once the client pointer is known. */
              if (pc == 0x409A70u && csg_client) {
                if ((++csg_f % 120u) == 0u) {
                  char w1[48], w2[48];
                  uint32_t cl = csg_client;
                  srec_dbg_cstr(cpu, cl + 0x171cu, w1, sizeof w1);
                  srec_dbg_cstr(cpu, cl + 0x16bcu, w2, sizeof w2);
                  srec_logf("csg-snap f=%u cl=%x cl2=%x f290=%x f1630=%x "
                            "f16b4=%x f16f0=%x f1640=%x w171c=\"%s\" "
                            "w16bc=\"%s\"\n",
                            csg_f, (unsigned)cl, (unsigned)csg_app_client,
                            (unsigned)srec_dbg_rd(cpu, cl + 0x290u),
                            (unsigned)srec_dbg_rd(cpu, cl + 0x1630u),
                            (unsigned)srec_dbg_rd(cpu, cl + 0x16b4u),
                            (unsigned)srec_dbg_rd(cpu, cl + 0x16f0u),
                            (unsigned)srec_dbg_rd(cpu, cl + 0x1640u), w1, w2);
                }
              }
              /* ---- CConsole::ProcessKey (MSystem 0x1005A040): mode, bind lookup */
              if (pc == 0x1005A040u) {
                uint32_t con = cpu->ecx;
                uint32_t lst, cnt, arr;
                unsigned bi;
                srec_logf("csg-ck-enter con=%x a0=%x a1=%x a2=%x a3=%x a4=%x "
                          "a5=%x a6=%x a7=%x a8=%x a9=%x f29=%x f54=%x\n",
                          (unsigned)con,
                          (unsigned)srec_dbg_rd(cpu, cpu->esp + 4u),
                          (unsigned)srec_dbg_rd(cpu, cpu->esp + 8u),
                          (unsigned)srec_dbg_rd(cpu, cpu->esp + 0xCu),
                          (unsigned)srec_dbg_rd(cpu, cpu->esp + 0x10u),
                          (unsigned)srec_dbg_rd(cpu, cpu->esp + 0x14u),
                          (unsigned)srec_dbg_rd(cpu, cpu->esp + 0x18u),
                          (unsigned)srec_dbg_rd(cpu, cpu->esp + 0x1Cu),
                          (unsigned)srec_dbg_rd(cpu, cpu->esp + 0x20u),
                          (unsigned)srec_dbg_rd(cpu, cpu->esp + 0x24u),
                          (unsigned)srec_dbg_rd(cpu, cpu->esp + 0x28u),
                          (unsigned)srec_dbg_rd(cpu, con + 0x29u) & 0xFFu,
                          (unsigned)srec_dbg_rd(cpu, con + 0x54u));
                lst = srec_dbg_rd(cpu, con + 0x64u);
                cnt = (lst >= 0x10000u && lst < 0x70000000u)
                          ? srec_dbg_rd(cpu, lst + 4u) : 0u;
                arr = (lst >= 0x10000u && lst < 0x70000000u)
                          ? srec_dbg_rd(cpu, lst + 0x18u) : 0u;
                srec_logf("csg-ck-binds con=%x list=%x cnt=%u arr=%x\n",
                          (unsigned)con, (unsigned)lst, (unsigned)cnt,
                          (unsigned)arr);
                if (arr >= 0x10000u && arr < 0x70000000u && cnt < 256u) {
                  for (bi = 0; bi < cnt; bi++) {
                    uint32_t rec = arr + bi * 0x118u;
                    uint32_t k = srec_dbg_rd(cpu, rec + 0x110u);
                    if (k == 0x11u || k == 0x1u || k == 0x1cu || k == 0x39u) {
                      char sc[64];
                      srec_dbg_cstr(cpu, rec + 0xb8u, sc, sizeof sc);
                      srec_logf("csg-ck-bind[%u] key=%x rec=%x script=\"%s\"\n",
                                bi, (unsigned)k, (unsigned)rec, sc);
                    }
                  }
                }
              }
              if (pc == 0x1005A080u)
                srec_logf("csg-ck-mode eax=%x (2=in-game)\n", (unsigned)cpu->eax);
              if (pc == 0x1005A0C3u)
                srec_logf("csg-ck-lookup key=%x con=%x\n",
                          (unsigned)srec_dbg_rd(cpu, cpu->ebp + 0xCu),
                          (unsigned)cpu->esi);
              if (pc == 0x1005A0D5u)
                srec_logf("csg-ck-bind1 eax=%x (0=none for key&0x3fff)\n",
                          (unsigned)cpu->eax);
              if (pc == 0x1005A0E5u)
                srec_logf("csg-ck-bind2 eax=%x (0=none for key&0x1ff)\n",
                          (unsigned)cpu->eax);
              if (pc == 0x1005A0FFu)
                srec_logf("csg-ck-after eax=%x edi=%x ebx=%x\n",
                          (unsigned)cpu->eax, (unsigned)cpu->edi,
                          (unsigned)cpu->ebx);
              /* ---- MSystem input poll 0x10076E40: buffered event -> [obj.vt+0x30/34] */
              if (pc == 0x10076EB0u || pc == 0x10076F02u || pc == 0x10076F0Eu) {
                uint32_t inp = cpu->edi;
                uint32_t obj = (inp >= 0x10000u && inp < 0x70000000u)
                                   ? srec_dbg_rd(cpu, inp + 8u) : 0u;
                uint32_t vt = (obj >= 0x10000u && obj < 0x70000000u)
                                  ? srec_dbg_rd(cpu, obj) : 0u;
                srec_logf("csg-dip pc=%x inp=%x obj=%x vt=%x ev=%x data=%x "
                          "cb30=%x cb34=%x\n", (unsigned)pc, (unsigned)inp,
                          (unsigned)obj, (unsigned)vt,
                          (unsigned)srec_dbg_rd(cpu, cpu->esi),
                          (unsigned)srec_dbg_rd(cpu, cpu->esi + 4u),
                          (unsigned)(vt ? srec_dbg_rd(cpu, vt + 0x30u) : 0u),
                          (unsigned)(vt ? srec_dbg_rd(cpu, vt + 0x34u) : 0u));
              }
              /* ---- exe: option_update 0x4067B0 / option_setdefaultbinding 0x404E60 */
              if (pc == 0x4067B0u)
                srec_logf("csg-option_update this=%x\n", (unsigned)cpu->ecx);
              if (pc == 0x404E60u)
                srec_logf("csg-option_setdefaultbinding this=%x\n",
                          (unsigned)cpu->ecx);
              /* exe pump loop 0x4374B0 -> client ProcessKey; 0x4374F4 = return */
              if (pc == 0x4374B0u || pc == 0x4374F4u)
                srec_logf("csg-pump-pk pc=%x eax=%x\n", (unsigned)pc,
                          (unsigned)cpu->eax & 0xFFu);
            }
            /* ---- DEVICE client-construction chain (CGameContextP3) -------------- */
            {
              static int ccc_hdr;
              static unsigned ccc_cf45, ccc_fa45, ccc_fac, ccc_d210, ccc_app;
              if (!ccc_hdr) {
                ccc_hdr = 1;
                srec_logf("DEV-CLIENT-CREATE: chain probes\n");
              }
              if (pc == 0x4097E2u) {
                unsigned n = ccc_app++;
                if (n < 4u || (n % 200u) == 0u)
                  srec_logf("dev-cc app-call #%u app=%x ctx=%x vt=%x\n", n,
                            (unsigned)cpu->esi,
                            (unsigned)srec_dbg_rd(cpu, cpu->esi + 0x678u),
                            (unsigned)srec_dbg_rd(cpu,
                                srec_dbg_rd(cpu, cpu->esi + 0x678u)));
              }
              if (pc == 0x43CF45u) {
                unsigned n = ccc_cf45++;
                if (n < 4u || (n % 200u) == 0u)
                  srec_logf("dev-cc cf45 #%u this=%x ret=%x\n", n,
                            (unsigned)cpu->ecx,
                            (unsigned)srec_dbg_rd(cpu, cpu->esp));
              }
              if (pc == 0x43D210u) {
                unsigned n = ccc_d210++;
                if (n < 4u || (n % 200u) == 0u)
                  srec_logf("dev-cc fa45-call #%u this=%x [128]=%x\n", n,
                            (unsigned)cpu->ecx,
                            (unsigned)srec_dbg_rd(cpu, cpu->ecx + 0x128u));
              }
              if (pc == 0x43D215u) {
                if (ccc_d210 < 8u)
                  srec_logf("dev-cc fa45-ret eax=%x\n", (unsigned)cpu->eax);
              }
              if (pc == 0x435A45u) {
                unsigned n = ccc_fa45++;
                if (n < 4u || (n % 200u) == 0u)
                  srec_logf("dev-cc fa45 #%u this=%x ret=%x [128]=%x\n", n,
                            (unsigned)cpu->ecx,
                            (unsigned)srec_dbg_rd(cpu, cpu->esp),
                            (unsigned)srec_dbg_rd(cpu, cpu->ecx + 0x128u));
              }
              if (pc == 0x435AD0u) {
                unsigned n = ccc_fac++;
                if (n < 4u || (n % 200u) == 0u)
                  srec_logf("dev-cc factory-ret #%u eax=%x this=%x\n", n,
                            (unsigned)cpu->eax,
                            (unsigned)srec_dbg_rd(cpu, cpu->ebp - 0x18u));
              }
              if (pc == 0x45AE6Cu) {
                if (srec_dbg_rd(cpu, cpu->esp) == 0x435AD0u)
                  srec_logf("dev-cc factory #%u ret=%x args=%x %x %x %x %x\n",
                            ccc_fac, (unsigned)srec_dbg_rd(cpu, cpu->esp),
                            (unsigned)srec_dbg_rd(cpu, cpu->esp + 4u),
                            (unsigned)srec_dbg_rd(cpu, cpu->esp + 8u),
                            (unsigned)srec_dbg_rd(cpu, cpu->esp + 0xCu),
                            (unsigned)srec_dbg_rd(cpu, cpu->esp + 0x10u),
                            (unsigned)srec_dbg_rd(cpu, cpu->esp + 0x14u));
              }
              if (pc == 0x435B0Cu && ccc_fac < 8u)
                srec_logf("dev-cc fa45 store ebx=%x this=%x\n",
                          (unsigned)cpu->ebx, (unsigned)cpu->esi);
              {
                static unsigned st_seen[24];
                static const uint32_t st_pc[24] = {
                  0x43CF77u, 0x43CF8Du, 0x43CFADu, 0x43CFD3u, 0x43D01Eu,
                  0x43D021u, 0x43D038u, 0x43D041u, 0x43D05Fu, 0x43D083u,
                  0x43D08Bu, 0x43D091u, 0x43D0B2u, 0x43D0D9u, 0x43D0DBu,
                  0x43D0E6u, 0x43D10Eu, 0x43D136u, 0x43D16Au, 0x43D178u,
                  0x43D17Au, 0x43D180u, 0x43D209u, 0x43D20Eu
                };
                unsigned si;
                for (si = 0; si < 24u; si++) {
                  if (pc == st_pc[si] && !st_seen[si]) {
                    st_seen[si] = 1u;
                    srec_logf("dev-cc stage %x eax=%x ecx=%x edi=%x esi=%x "
                              "flags(z=%u c=%u)\n", (unsigned)pc,
                              (unsigned)cpu->eax, (unsigned)cpu->ecx,
                              (unsigned)cpu->edi, (unsigned)cpu->esi,
                              (unsigned)cpu->zf, (unsigned)cpu->cf);
                  }
                }
              }
            }
            /* ---- DEVICE caller-chain probe (our Create caller) -------------------- */
            {
              static int cc_hdr, cc_done, cc_entry;
              static unsigned cc_n;
              if (!cc_hdr) {
                cc_hdr = 1;
                srec_logf("DEV-CALLER: create caller chain + entry counter\n");
              }
              if (pc == 0x1809EA20u) {
                unsigned n = cc_entry++;
                if (n < 4u || (n % 300u) == 0u)
                  srec_logf("dev-caller-entry #%u ecx=%x ret=%x a4=%x a8=%x "
                            "ac=%x\n", n, (unsigned)cpu->ecx,
                            (unsigned)srec_dbg_rd(cpu, cpu->esp),
                            (unsigned)srec_dbg_rd(cpu, cpu->esp + 4u),
                            (unsigned)srec_dbg_rd(cpu, cpu->esp + 8u),
                            (unsigned)srec_dbg_rd(cpu, cpu->esp + 0xCu));
              }
              if (pc == 0x1809EA6Au && !cc_done) {
                unsigned k;
                cc_n++;
                if (cc_n <= 3u) {
                  for (k = 0; k < 8u; k++) {
                    uint32_t v = srec_dbg_rd(cpu, cpu->esp + k * 4u);
                    const char *m = "?";
                    if (v >= 0x18000000u) m = "GameWorld";
                    else if (v >= 0x16000000u) m = "GameClasses";
                    else if (v >= 0x1A000000u) m = "RndrGL";
                    else if (v >= 0x14000000u) m = "MXR";
                    else if (v >= 0x12000000u) m = "MCCDyn";
                    else if (v >= 0x10000000u) m = "MSystem";
                    else if (v >= 0x400000u && v < 0x1800000u) m = "Enclave";
                    srec_logf("dev-caller-frame #%u esp+%x = %x (%s)\n", cc_n,
                              k * 4u, (unsigned)v, m);
                  }
                  if (cc_n >= 3u) cc_done = 1;
                }
              }
            }
            /* ---- DEVICE front-end construction probes -------------------
             * (1) caller of Create at 0x18028BA9;
             * (2) entry counters for the resolvable retail chain links. */
            {
              static int dv_hdr;
              static unsigned dv_create, dv_link[5];
              static const uint32_t dv_pc[5] = {
                0x18028B50u, 0x18028B35u, 0x181358A2u, 0x1809E98Bu,
                0x1812BDA8u
              };
              static const char *const dv_nm[5] = {
                "gw28b50_CREATE", "gw28b35", "gw1358a2", "gw9e98b",
                "gw12bda8"
              };
              int k;
              if (!dv_hdr) {
                dv_hdr = 1;
                srec_logf("DEV-FRONTEND: create caller + retail chain counters\n");
              }
              if (pc == 0x18028BA9u) {
                unsigned n = dv_create++;
                if (n < 10u || (n % 300u) == 0u) {
                  uint32_t ecx = cpu->ecx;
                  srec_logf("dev-create #%u ret=%x ecx=%x [ecx]=%x t8=%x "
                            "t18=%x\n", n,
                            (unsigned)srec_dbg_rd(cpu, cpu->esp),
                            (unsigned)ecx,
                            (unsigned)((ecx >= 0x10000u && ecx < 0x80000000u)
                                           ? srec_dbg_rd(cpu, ecx) : 0u),
                            (unsigned)((ecx >= 0x10000u && ecx < 0x80000000u)
                                           ? srec_dbg_rd(cpu, ecx + 8u) : 0u),
                            (unsigned)((ecx >= 0x10000u && ecx < 0x80000000u)
                                           ? srec_dbg_rd(cpu, ecx + 0x18u) : 0u));
                }
              }
              for (k = 0; k < 5; k++) {
                if (pc == dv_pc[k]) {
                  unsigned n = dv_link[k]++;
                  if (n < 6u || (n % 300u) == 0u)
                    srec_logf("dev-chain #%u %s th=%u ecx=%x ret=%x\n", n,
                              dv_nm[k], (unsigned)srec_current_thread,
                              (unsigned)cpu->ecx,
                              (unsigned)srec_dbg_rd(cpu, cpu->esp));
                  break;
                }
              }
            }
        }
        /* Script parse error probe: MScript throws "Syntax error in script.
         * (line 1)" while the game starts, and the world never loads.  The throw
         * context is built in the block at 0x10049D8F, where ebx is the parser
         * object.  Dump its surroundings and the guest stack (return addresses),
         * so the failing script and its caller can be identified offline with
         * port/work/addr_map.py. */
        if (pc == 0x10049D8Fu) {
          static unsigned n;
          if (n < 2u) {
            uint32_t this_ = cpu->ebx;
            unsigned k;
            n++;
            srec_logf("scripterr #%u: parser=%x\n", n, (unsigned)this_);
            for (k = 0; k < 64u; k += 8u)
              srec_logf("scripterr: +%03x: %x %x %x %x %x %x %x %x\n",
                        0x200u + 4u * k,
                        (unsigned)srec_dbg_rd(cpu, this_ + 0x200u + 4u * k),
                        (unsigned)srec_dbg_rd(cpu, this_ + 0x204u + 4u * k),
                        (unsigned)srec_dbg_rd(cpu, this_ + 0x208u + 4u * k),
                        (unsigned)srec_dbg_rd(cpu, this_ + 0x20Cu + 4u * k),
                        (unsigned)srec_dbg_rd(cpu, this_ + 0x210u + 4u * k),
                        (unsigned)srec_dbg_rd(cpu, this_ + 0x214u + 4u * k),
                        (unsigned)srec_dbg_rd(cpu, this_ + 0x218u + 4u * k),
                        (unsigned)srec_dbg_rd(cpu, this_ + 0x21Cu + 4u * k));
            /* printable views of the first two dwords in that window, which
             * usually are the current token / line CStr pointers */
            for (k = 0; k < 4u; k++) {
              uint32_t a = srec_dbg_rd(cpu, this_ + 0x200u + 4u * k);
              char buf[81];
              unsigned i;
              for (i = 0; i < 80u; i++) {
                int ch = srec_dbg_rd(cpu, a + i) & 0xFF;
                buf[i] = (ch >= 32 && ch < 127) ? (char)ch : '.';
                if (!ch) break;
              }
              buf[i] = 0;
              srec_logf("scripterr: str@+%03x ptr=%x \"%s\"\n",
                        0x200u + 4u * k, (unsigned)a, buf);
            }
            /* guest stack: return addresses (filtered offline to block starts) */
            for (k = 0; k < 64u; k += 8u)
              srec_logf("scripterr: stk+%03x: %x %x %x %x %x %x %x %x\n",
                        4u * k,
                        (unsigned)srec_dbg_rd(cpu, cpu->esp + 4u * k),
                        (unsigned)srec_dbg_rd(cpu, cpu->esp + 4u * (k + 1)),
                        (unsigned)srec_dbg_rd(cpu, cpu->esp + 4u * (k + 2)),
                        (unsigned)srec_dbg_rd(cpu, cpu->esp + 4u * (k + 3)),
                        (unsigned)srec_dbg_rd(cpu, cpu->esp + 4u * (k + 4)),
                        (unsigned)srec_dbg_rd(cpu, cpu->esp + 4u * (k + 5)),
                        (unsigned)srec_dbg_rd(cpu, cpu->esp + 4u * (k + 6)),
                        (unsigned)srec_dbg_rd(cpu, cpu->esp + 4u * (k + 7)));
          }
        }
        /* CParser::Err entry: remember the parser object ('this' in ecx) so the
         * error block can dump the input text even if the constructor probe was
         * limited to the first instances. */
        {
          static unsigned n_err;
          if ((pc == 0x10049C70u || pc == 0x10049DE0u) && n_err < 40u) {
            unsigned n = ++n_err;
            if (pc == 0x10049C70u) {
              uint32_t ret = srec_dbg_rd(cpu, cpu->esp);
              uint32_t msg = srec_dbg_rd(cpu, cpu->esp + 4u);
              uint32_t pos = srec_dbg_rd(cpu, cpu->esp + 8u);
              uint32_t mode = srec_dbg_rd(cpu, cpu->esp + 0xCu);
              char m[61];
              unsigned i;
              for (i = 0; i < 60u; i++) {
                int ch = srec_dbg_rd(cpu, msg + i) & 0xFF;
                m[i] = (ch >= 32 && ch < 127) ? (char)ch : '.';
                if (!ch) break;
              }
              m[i] = 0;
              srec_logf("err3 #%u: ret=%x parser=%x msg=%x pos=%x off=%d "
                        "mode=%x msgtext=\"%s\"\n", n, (unsigned)ret,
                        (unsigned)cpu->ecx, (unsigned)msg, (unsigned)pos,
                        (int)(pos - srec_dbg_rd(cpu, cpu->ecx + 0xB4u)),
                        (unsigned)mode, m);
            } else {
              srec_logf("err1 #%u: ret=%x parser=%x pos=%x off=%d\n", n,
                        (unsigned)srec_dbg_rd(cpu, cpu->esp),
                        (unsigned)cpu->ecx,
                        (unsigned)srec_dbg_rd(cpu, cpu->esp + 4u),
                        (int)(srec_dbg_rd(cpu, cpu->esp + 4u)
                              - srec_dbg_rd(cpu, cpu->ecx + 0xB4u)));
            }
          }
        }
        /* same slot as before: remember the parser object of a throw */
        /* guest parser object for the current thread: set at CParser::Err
         * entry and at the CParser constructor, read by the error dump */
        static uint32_t g_cparser_this[8];
        if (pc == 0x10049C70u) {
          
          g_cparser_this[cpu->tid & 7u] = cpu->ecx;
        }
        if (pc == 0x10049D8Fu) {
          /* dump the source text of the parser that is reporting the error */
          
          uint32_t p = g_cparser_this[cpu->tid & 7u];
          uint32_t begin = srec_dbg_rd(cpu, p + 0xB4u);
          uint32_t end = srec_dbg_rd(cpu, p + 0xB8u);
          if (begin && end > begin && end - begin < 0x100000u) {
            char head[201];
            unsigned i, hl = 0;
            for (i = 0; i < 200u && i < end - begin; i++) {
              int ch = srec_dbg_rd(cpu, begin + i) & 0xFF;
              head[hl++] = (ch == '\r') ? '|'
                         : (ch == '\n') ? '/'
                         : (ch >= 32 && ch < 127) ? (char)ch : '.';
            }
            head[hl] = 0;
            srec_logf("scripterr: parser=%x text=%x..%x \"%s\"\n",
                      (unsigned)p, (unsigned)begin, (unsigned)end, head);
          }
        }
        /* Parser input probe: the CParser constructor block 0x1004F1AF stores the
         * source buffer at [esi+0xB4] and its end at [esi+0xB8] from the call
         * arguments [ebp+8] (text) and [ebp+0xC] (length).  Logging the text of
         * every parser instance that is constructed shows exactly which script
         * the engine feeds to MScript - the last one before a CParser::Err is the
         * failing input. */
        if (pc == 0x1004F1AFu) {
          static unsigned n;
             /* see the CParser::Err entry probe */
          g_cparser_this[cpu->tid & 7u] = cpu->esi;
          n++;
          if (n <= 16u) {
            uint32_t begin = srec_dbg_rd(cpu, cpu->ebp + 8u);
            uint32_t len = srec_dbg_rd(cpu, cpu->ebp + 0xCu);
            char head[161], tail[81];
            unsigned i, hl = 0, tl = 0;
            srec_logf("script #%u: begin=%x len=%x (end=%x)\n", n,
                      (unsigned)begin, (unsigned)len,
                      (unsigned)(begin + len));
            for (i = 0; i < 160u && i < len; i++) {
              int ch = srec_dbg_rd(cpu, begin + i) & 0xFF;
              head[hl++] = (ch == '\r') ? '|'
                         : (ch == '\n') ? '/'
                         : (ch >= 32 && ch < 127) ? (char)ch : '.';
            }
            head[hl] = 0;
            srec_logf("script head: \"%s\"\n", head);
            if (len > 160u) {
              uint32_t t0 = begin + (len > 80u ? len - 80u : 0u);
              for (i = 0; i < 80u; i++) {
                int ch = srec_dbg_rd(cpu, t0 + i) & 0xFF;
                tail[tl++] = (ch == '\r') ? '|'
                           : (ch == '\n') ? '/'
                           : (ch >= 32 && ch < 127) ? (char)ch : '.';
              }
              tail[tl] = 0;
              srec_logf("script tail: \"%s\"\n", tail);
            }
          } else if ((n & 7u) == 0u && n <= 200u) {
            /* later instances: head only, every eighth, so a long script list
             * cannot flood logcat but the failing one is still visible */
            uint32_t begin = srec_dbg_rd(cpu, cpu->ebp + 8u);
            uint32_t len = srec_dbg_rd(cpu, cpu->ebp + 0xCu);
            char head[81];
            unsigned i;
            for (i = 0; i < 80u && i < len; i++) {
              int ch = srec_dbg_rd(cpu, begin + i) & 0xFF;
              head[i] = (ch == '\r') ? '|'
                      : (ch == '\n') ? '/'
                      : (ch >= 32 && ch < 127) ? (char)ch : '.';
            }
            head[i] = 0;
            srec_logf("script #%u: begin=%x len=%x \"%s\"\n", n,
                      (unsigned)begin, (unsigned)len, head);
          }
        }
        /* CParser::BuildScript entry (0x1004F110): the only reachable caller in
         * game code is GameWorld's CWorld_Server::Script_Compile (0x100BB230),
         * which compiles [this+0x2CC].  Logging the return address names the
         * caller; args are (text, flags, parent) per script_parse_callsites.md.
         * Also tags the console `exec` entry (0x10059260) so the console/script-
         * file path can be excluded. */
        if (pc == 0x1004F110u) {
          static unsigned n;
          n++;
          if (n <= 12u || (n & 7u) == 0u) {
            uint32_t ret = srec_dbg_rd(cpu, cpu->esp);
            uint32_t a1 = srec_dbg_rd(cpu, cpu->esp + 4u);
            uint32_t a2 = srec_dbg_rd(cpu, cpu->esp + 8u);
            uint32_t a3 = srec_dbg_rd(cpu, cpu->esp + 0xCu);
            char head[121];
            unsigned i;
            for (i = 0; i < 120u; i++) {
              int ch = srec_dbg_rd(cpu, a1 + i) & 0xFF;
              head[i] = (ch == '\r') ? '|'
                      : (ch == '\n') ? '/'
                      : (ch >= 32 && ch < 127) ? (char)ch : '.';
              if (!ch) break;
            }
            head[i] = 0;
            /* ecx = the parser; its command registry decides whether the script
             * can parse at all (parser-internals: per-parser registry, commands
             * come from Register(CParser&) overrides - an unregistered parser
             * fails on the very first token, i.e. "line 1"). */
            srec_logf("buildscript #%u: ret=%x parser=%x cmds=%x guard=%x "
                      "text=%x flags=%x parent=%x \"%s\"\n", n, (unsigned)ret,
                      (unsigned)cpu->ecx,
                      (unsigned)srec_dbg_rd(cpu, srec_dbg_rd(cpu, cpu->ecx + 0x2Cu) + 4u),
                      (unsigned)srec_dbg_rd(cpu, cpu->ecx + 0x70u),
                      (unsigned)a1, (unsigned)a2, (unsigned)a3, head);
          }
          GATEFP(srec_gatefp_reach(2));   /* stage: script compile reached */
        }
        if (pc == 0x10059260u) {
          static unsigned n;
          if (n < 8u) {
            srec_logf("console exec #%u: ret=%x arg=%x\n", n + 1u,
                      (unsigned)srec_dbg_rd(cpu, cpu->esp),
                      (unsigned)srec_dbg_rd(cpu, cpu->esp + 4u));
            n++;
          }
        }
        /* Console command registration: Enclave.exe's own subsystem registers its
         * commands through the import thunk 0x4491E2 (RegCommand).  The front end
         * later asks the console to run "initcampaign 1"; if these registrations
         * never happen the compile fails on the first token and ExecuteString
         * silently skips the command (script_compile_outcome.md).  Log the names
         * (the table carries the argument signature, e.g. "initcampaign<i_expr>"). */
        if (pc == 0x4491E2u) {
          static unsigned n;
          uint32_t name = srec_dbg_rd(cpu, cpu->esp + 4u);
          n++;
          if (n <= 80u) {
            char buf[61];
            unsigned i;
            for (i = 0; i < 60u; i++) {
              int ch = srec_dbg_rd(cpu, name + i) & 0xFF;
              buf[i] = (ch >= 32 && ch < 127) ? (char)ch : '.';
              if (!ch) break;
            }
            buf[i] = 0;
            srec_logf("regcommand #%u: name=%x \"%s\" ret=%x arg2=%x\n", n,
                      (unsigned)name, buf,
                      (unsigned)srec_dbg_rd(cpu, cpu->esp),
                      (unsigned)srec_dbg_rd(cpu, cpu->esp + 8u));
          } else if ((n & 63u) == 0u) {
            srec_logf("regcommand #%u\n", n);
          }
        }
        /* CParser::RegCommand (0x1004BBB0) entry: which parser object actually
         * receives the registrations?  ecx = this, [esp+4] = command name.  The
         * failing parse looks up "initcampaign" in the *console* parser
         * 0x4004C880, so this must show the same object or the registrations are
         * going somewhere else. */
        if (pc == 0x1004BBB0u) {
          static unsigned n;
          if (n < 80u) {
            uint32_t nm = srec_dbg_rd(cpu, cpu->esp + 4u);
            char b[41];
            unsigned i;
            n++;
            for (i = 0; i < 40u; i++) {
              int ch = srec_dbg_rd(cpu, nm + i) & 0xFF;
              b[i] = (ch >= 32 && ch < 127) ? (char)ch : '.';
              if (!ch) break;
            }
            b[i] = 0;
            srec_logf("regcmd-in #%u: this=%x reg=%x cls=%x tree2c=%x "
                      "tree30=%x name=\"%s\"\n", n, (unsigned)cpu->ecx,
                      (unsigned)srec_dbg_rd(cpu, cpu->ecx + 0x70u),
                      (unsigned)srec_dbg_rd(cpu, cpu->ecx + 0x3Cu),
                      (unsigned)srec_dbg_rd(cpu, cpu->ecx + 0x2Cu),
                      (unsigned)srec_dbg_rd(cpu, cpu->ecx + 0x30u), b);
          }
        }
        /* Parser production entries: ParseFunction (0x1004E8B0) and ParseCommand
         * (0x1004BDC0).  ecx = CParser (+0xB4 source base, +0xB8 end); the current
         * position is a `char*&` passed down from BuildScript, so [esp+4] is the
         * address holding it.  Logging base/end/pos and a window of the source
         * shows exactly which production ran and how far the parser got - needed
         * when the text is correct but the parse still fails. */
        {
          static unsigned n_pf, n_pc;
          if ((pc == 0x1004E8B0u && n_pf < 12u) ||
              (pc == 0x1004BDC0u && n_pc < 12u)) {
            uint32_t par = cpu->ecx;
            uint32_t base = srec_dbg_rd(cpu, par + 0xB4u);
            uint32_t end = srec_dbg_rd(cpu, par + 0xB8u);
            /* arg1 is a `char const*&` (ParseFunction's export is
             * ?ParseFunction@CParser@@IAEXAAPBDPAX@Z, prologue does
             * `mov eax,[ebp+8]; mov ecx,[ebp+8]; mov edx,[ecx]`), so [esp+4] is
             * the *address* of the cell holding the position.  That cell lives
             * in BuildScript's frame on the guest stack (~0x6FFExxxx), which the
             * old 0x400000..0x20000000 window rejected - the probe then printed
             * a bogus pos=0.  Accept the whole guest address space. */
            uint32_t posref = srec_dbg_rd(cpu, cpu->esp + 4u);
            uint32_t pos = (posref >= 0x10000u && posref < 0x70000000u)
                               ? srec_dbg_rd(cpu, posref) : 0u;
            char buf[101];
            unsigned i;
            if (pc == 0x1004E8B0u) n_pf++; else n_pc++;
            for (i = 0; i < 100u; i++) {
              int ch = srec_dbg_rd(cpu, base + i) & 0xFF;
              buf[i] = (ch == '\r') ? '|' : (ch == '\n') ? '/'
                     : (ch >= 32 && ch < 127) ? (char)ch : '.';
              if (!ch) break;
            }
            buf[i] = 0;
            srec_logf("%s #%u: parser=%x base=%x end=%x pos=%x off=%d "
                      "posref=%x esp=%x text=\"%s\"\n",
                      (pc == 0x1004E8B0u) ? "parsefunc" : "parsecommand",
                      (pc == 0x1004E8B0u) ? n_pf : n_pc, (unsigned)par,
                      (unsigned)base, (unsigned)end, (unsigned)pos,
                      (int)(pos - base), (unsigned)posref, (unsigned)cpu->esp,
                      buf);
          }
        }
        /* Tokenizer position probe: GetNextTerminal (0x1004A1B0) and
         * GetNextWord (0x1004A380) share the prologue; at 0x1004A39B the
         * function has loaded eax = &pos (the char*& argument) and at
         * 0x1004A3C4 edi = the position after skipping whitespace/comments.
         * Logging both shows whether the caller's cell moved and which byte the
         * parser is about to turn into a token. */
        {
          static unsigned n_tok_in, n_tok_ws;
          if ((pc == 0x1004A39Bu || pc == 0x1004A1CBu) && n_tok_in < 24u) {
            uint32_t pref = srec_dbg_rd(cpu, cpu->esp + 8u);   /* arg1 */
            uint32_t p = srec_dbg_rd(cpu, pref);
            char b[41];
            unsigned i;
            n_tok_in++;
            for (i = 0; i < 40u; i++) {
              int ch = srec_dbg_rd(cpu, p + i) & 0xFF;
              b[i] = (ch == '\r') ? '|' : (ch == '\n') ? '/'
                   : (ch >= 32 && ch < 127) ? (char)ch : '.';
              if (!ch) break;
            }
            b[i] = 0;
            srec_logf("tok in #%u: fn=%s parser=%x pref=%x pos=%x base=%x "
                      "end=%x txt=\"%s\"\n", n_tok_in,
                      (pc == 0x1004A39Bu) ? "word" : "term", (unsigned)cpu->ecx,
                      (unsigned)pref, (unsigned)p,
                      (unsigned)srec_dbg_rd(cpu, cpu->ecx + 0xB4u),
                      (unsigned)srec_dbg_rd(cpu, cpu->ecx + 0xB8u), b);
          } else if (pc == 0x1004A3C4u && n_tok_ws < 24u) {
            uint32_t p = cpu->edi;
            char b[25];
            unsigned i;
            n_tok_ws++;
            for (i = 0; i < 24u; i++) {
              int ch = srec_dbg_rd(cpu, p + i) & 0xFF;
              b[i] = (ch == '\r') ? '|' : (ch == '\n') ? '/'
                   : (ch >= 32 && ch < 127) ? (char)ch : '.';
              if (!ch) break;
            }
            b[i] = 0;
            srec_logf("word ws #%u: parser=%x at=%x txt=\"%s\"\n", n_tok_ws,
                      (unsigned)cpu->ecx, (unsigned)p, b);
          }
        }
        /* Executed-block trace inside ParseCommand for the first top-level
         * function only: identifies the exact path taken to the syntax error. */
        {
          static int armed;
          static unsigned n_bb;
          if (pc == 0x1004E8B0u && n_bb == 0u) armed = 1;
          if (armed && n_bb < 260u && pc >= 0x1004BDC0u && pc < 0x1004D620u) {
            n_bb++;
            srec_logf("PBB #%u: pc=%x bl=%x eax=%x ecx=%x edi=%x "
                      "[esp+18]=%x\n", n_bb, (unsigned)pc,
                      (unsigned)(cpu->ebx & 0xFFu), (unsigned)cpu->eax,
                      (unsigned)cpu->ecx, (unsigned)cpu->edi,
                      (unsigned)srec_dbg_rd(cpu, cpu->esp + 0x18u));
          }
        }
        /* memcmp at 0x1004C103: node string vs the parser word buffer.  This is
         * the comparison that decides whether the matched command node's text
         * equals the token; it returned non-zero for "initcampaign". */
        {
          static unsigned n_mc;
          if (pc == 0x1004C108u && n_mc < 8u) {
            uint32_t sa = srec_dbg_rd(cpu, cpu->esp);
            uint32_t sb = srec_dbg_rd(cpu, cpu->esp + 4u);
            unsigned len = srec_dbg_rd(cpu, cpu->esp + 8u);
            char a[41], b[41];
            unsigned i;
            n_mc++;
            for (i = 0; i < 40u; i++) {
              int ch = srec_dbg_rd(cpu, sa + i) & 0xFF;
              a[i] = (ch >= 32 && ch < 127) ? (char)ch : '.';
              if (!ch) break;
            }
            a[i] = 0;
            for (i = 0; i < 40u; i++) {
              int ch = srec_dbg_rd(cpu, sb + i) & 0xFF;
              b[i] = (ch >= 32 && ch < 127) ? (char)ch : '.';
              if (!ch) break;
            }
            b[i] = 0;
            srec_logf("nodecmp #%u: S=%x \"%s\" tokenbuf=%x \"%s\" len=%u "
                      "strncmp=%x (%d)\n",
                      n_mc, (unsigned)sa, a, (unsigned)sb, b, len,
                      (unsigned)cpu->eax, (int)cpu->eax);
          }
        }
        /* Grammar-tree walk inside ParseCommand: at 0x1004C164 a node found by
         * the tree search is compared against the parser's word buffer
         * (this+0xC9) with memcmp(node_text, this+0xC9, strlen(node_text)) at
         * 0x1004C18A.  Logging both sides shows exactly which grammar literal the
         * parser expected vs what it had. */
        {
          static unsigned n_cmp;
          if (pc == 0x1004C18Au && n_cmp < 30u) {
            char a[61], b[61];
            unsigned len = srec_dbg_rd(cpu, cpu->esp + 8u);
            unsigned i;
            n_cmp++;
            for (i = 0; i < 60u; i++) {
              int ch = srec_dbg_rd(cpu, srec_dbg_rd(cpu, cpu->esp) + i) & 0xFF;
              a[i] = (ch >= 32 && ch < 127) ? (char)ch : '.';
              if (!ch) break;
            }
            a[i] = 0;
            for (i = 0; i < 60u; i++) {
              int ch = srec_dbg_rd(cpu, srec_dbg_rd(cpu, cpu->esp + 4u) + i) & 0xFF;
              b[i] = (ch >= 32 && ch < 127) ? (char)ch : '.';
              if (!ch) break;
            }
            b[i] = 0;
            srec_logf("syntaxcmp #%u: len=%u node=\"%s\" wordbuf=\"%s\"\n",
                      n_cmp, len, a, b);
          }
        }
        /* Command-tree search: 0x10053BA0 is vtable+0x1C of the container at
         * parser+0xC, i.e. the ordered-map lookup; [esp+4] = node, [esp+8] = key
         * holder (its CStr is at +4).  Every descent records node key vs search
         * key so a failing lookup shows the search path. */
        {
          static unsigned n_tree;
          if (pc == 0x10053BA0u && n_tree < 40u) {
            uint32_t node = srec_dbg_rd(cpu, cpu->esp + 4u);
            uint32_t key = srec_dbg_rd(cpu, cpu->esp + 8u);
            char nk[49], sk[49];
            n_tree++;
            srec_dbg_cstr(cpu, node + 8u, nk, sizeof nk);
            srec_dbg_cstr(cpu, key + 4u, sk, sizeof sk);
            srec_logf("tree #%u: node=%x keyobj=%x nodekey=\"%s\" "
                      "search=\"%s\"\n", n_tree, (unsigned)node,
                      (unsigned)key, nk, sk);
          }
        }
        /* Where does the guest get the bogus pc 0x1200C59C (mid-instruction in
         * MCCDyn, not a block start)?  Log the stack top so the return address
         * names the caller. */
        if (pc == 0x1200C59Cu) {
          static unsigned n_c59c;
          if (n_c59c++ < 4u)
            srec_logf("pc1200c59c #%u: esp=%x [esp]=%x [esp+4]=%x [esp+8]=%x "
                      "[esp+c]=%x thread=%u\n", n_c59c, (unsigned)cpu->esp,
                      (unsigned)srec_dbg_rd(cpu, cpu->esp),
                      (unsigned)srec_dbg_rd(cpu, cpu->esp + 4u),
                      (unsigned)srec_dbg_rd(cpu, cpu->esp + 8u),
                      (unsigned)srec_dbg_rd(cpu, cpu->esp + 0xCu),
                      srec_current_thread);
        }
        /* ---- activator hunt: which path reaches the front end, and does any  *
         * `call [obj+0x30]` site ever see the CWFrontEnd_P3 object/vtable?     *
         * The 27 sites are the ones found statically in Enclave.exe (13),      *
         * GameWorld (14) ... mapped to their containing block starts via       *
         * func_table.c (block starts are what the dispatcher can observe).     */
        {
          static const uint32_t s_sites[] = {
            0x409332u, 0x409E2Fu, 0x40AD61u, 0x40AE38u, 0x40AF0Bu, 0x4103D7u,
            0x422227u, 0x4279DBu, 0x435ED1u, 0x4386D0u, 0x43A0D0u, 0x449A50u,
            0x449DF5u,
            0x18008FBBu, 0x180125F1u, 0x1801263Cu, 0x18012682u, 0x18013110u,
            0x18013143u, 0x18013177u, 0x1801372Fu, 0x18013762u, 0x18013796u,
            0x1803456Du, 0x1803593Fu, 0x18035BCAu, 0x18038A24u
          };
          static unsigned n_hit[27], n_tot;
          static const uint32_t s_path[] = {
            0x437CC5u, 0x438F29u, 0x4391B8u, 0x43BD52u,   /* start/activate + its callers */
            0x437D76u, 0x43B652u, 0x43D20Eu, 0x43DAA4u,   /* CreateClientGame call sites */
            0x437D95u, 0x437D4Du, 0x434BD5u, 0x43A085u,   /* client world / stream_stop / gui-mgr / world server */
            0x438CCBu, 0x438F5Bu, 0x43BCC4u                /* the three callers of the game start */
          };
          static unsigned n_p[15];
          unsigned k;
          for (k = 0; k < 27u; k++) {
            if (pc == s_sites[k] && n_hit[k] < 3u) {
              uint32_t o0 = cpu->ecx, o1 = cpu->esi;
              uint32_t v0 = (o0 >= 0x40000000u && o0 < 0x50000000u)
                                ? srec_dbg_rd(cpu, o0) : 0u;
              uint32_t v1 = (o1 >= 0x40000000u && o1 < 0x50000000u)
                                ? srec_dbg_rd(cpu, o1) : 0u;
              n_hit[k]++;
              n_tot++;
              srec_logf("slot30 #%u site=%x ecx=%x/[%x] esi=%x/[%x]%s\n", n_tot,
                        (unsigned)pc, (unsigned)o0, (unsigned)v0,
                        (unsigned)o1, (unsigned)v1,
                        (v0 == 0x18141CDCu || v1 == 0x18141CDCu)
                            ? "  *** FRONT-END VTABLE ***" : "");
            }
          }
          for (k = 0; k < 15u; k++) {
            if (pc == s_path[k] && n_p[k] < 4u) {
              uint32_t ctx = cpu->esi;
              n_p[k]++;
              srec_logf("gamepath #%u pc=%x ctx=%x [128]=%x [12c]=%x [124]=%x "
                        "[ec]=%x [e8]=%x [f4]=%x\n", n_p[k], (unsigned)pc,
                        (unsigned)ctx,
                        (unsigned)srec_dbg_rd(cpu, ctx + 0x128u),
                        (unsigned)srec_dbg_rd(cpu, ctx + 0x12Cu),
                        (unsigned)srec_dbg_rd(cpu, ctx + 0x124u),
                        (unsigned)srec_dbg_rd(cpu, ctx + 0xECu),
                        (unsigned)srec_dbg_rd(cpu, ctx + 0xE8u),
                        (unsigned)srec_dbg_rd(cpu, ctx + 0xF4u));
            }
          }
        }
        /* ---- game-type object ([frontEnd+0x44], class ctor 0x10026B40) ----- *
         * `CWFrontEnd_P3::Init` builds it from "TeamDM" right before executing
         * `initcampaign 1`.  Dump its vtable once (after Init returns, block
         * 0x435BD0) and then watch every one of those slot entries: a slot whose
         * function never runs is a candidate for "start the game/level". */
        if (pc == 0x435BD0u && !g_gt_dumped) {
          uint32_t fe = g_fe_obj ? g_fe_obj : srec_dbg_rd(cpu, cpu->esi + 0x128u);
          uint32_t gt = fe ? srec_dbg_rd(cpu, fe + 0x44u) : 0u;
          uint32_t vt = (gt >= 0x40000000u && gt < 0x50000000u)
                            ? srec_dbg_rd(cpu, gt) : 0u;
          unsigned i;
          g_gt_dumped = 1;
          g_gt_obj = gt;
          srec_logf("gametype-obj: fe=%x obj=%x vtable=%x fe44=%x fe48=%x\n",
                    (unsigned)fe, (unsigned)gt, (unsigned)vt,
                    (unsigned)(fe ? srec_dbg_rd(cpu, fe + 0x44u) : 0u),
                    (unsigned)(fe ? srec_dbg_rd(cpu, fe + 0x48u) : 0u));
          for (i = 0; i < 20u; i++) {
            uint32_t s = vt ? srec_dbg_rd(cpu, vt + 4u * i) : 0u;
            g_gt_slot[i] = s;
            srec_logf("gametype-slot +%02x = %x\n", 4u * i, (unsigned)s);
          }
        }
        if (g_gt_dumped) {
          static unsigned n_gs;
          unsigned i;
          for (i = 0; i < 20u; i++) {
            if (g_gt_slot[i] && pc == g_gt_slot[i] && n_gs < 40u) {
              n_gs++;
              srec_logf("gametype-call #%u slot=+%02x fn=%x\n", n_gs, 4u * i,
                        (unsigned)pc);
            }
          }
        }
        /* server-side: the object created in CWorld_Server setup (0x43A085) is
         * kept in the context; log the candidate fields where it can land. */
        if (pc == 0x43A0D0u || pc == 0x43A0E9u) {
          static unsigned n_srv;
          uint32_t ctx = cpu->esi;
          if (n_srv < 6u) {
            uint32_t srv = srec_dbg_rd(cpu, ctx + 0x34u);
            uint32_t svt = (srv >= 0x40000000u && srv < 0x50000000u)
                               ? srec_dbg_rd(cpu, srv) : 0u;
            unsigned i;
            n_srv++;
            srec_logf("server #%u pc=%x ctx=%x [34](CWorld_Server)=%x "
                      "[38]=%x [124]=%x [128]=%x [12c]=%x [130]=%x\n", n_srv,
                      (unsigned)pc, (unsigned)ctx, (unsigned)srv,
                      (unsigned)srec_dbg_rd(cpu, ctx + 0x38u),
                      (unsigned)srec_dbg_rd(cpu, ctx + 0x124u),
                      (unsigned)srec_dbg_rd(cpu, ctx + 0x128u),
                      (unsigned)srec_dbg_rd(cpu, ctx + 0x12Cu),
                      (unsigned)srec_dbg_rd(cpu, ctx + 0x130u));
            /* the server should ask for a client world when a game starts, so its
             * vtable slots name the "start" candidate directly */
            {
              static int dumped;
              if (srv && svt && !dumped) {
                unsigned j;
                dumped = 1;
                srec_logf("server-obj: obj=%x vtable=%x\n", (unsigned)srv,
                          (unsigned)svt);
                for (j = 0; j < 24u; j++) {
                  g_srv_slot[j] = srec_dbg_rd(cpu, svt + 4u * j);
                  srec_logf("server-slot +%02x = %x\n", 4u * j,
                            (unsigned)g_srv_slot[j]);
                }
              }
            }
          }
        }
        /* ---- Track A: the `_Server.XDF` cache decision (GameWorld WServer_World)
         * The name is built at 0x100C0CF5 as "XDF\" + <world> + "_Server.XDF"
         * (strings 0x1018DE70 / 0x1018DE64) and handed to the stream object
         * [this+0x264] (`call [eax+0x44]`).  The decision has three block starts:
         *   0x180C0FBE -> the "cache exists" path, jmp to the continuation
         *   0x180C0FC3 -> logs "Skippng creating of XDF file, because it already
         *                 exists (%s)" (0x1018DEB4) then jmp to the continuation
         *   0x180C0FF5 -> the create path; `call 0x10101B06` returns al and
         *                 `je 0x100C1061` skips on failure
         *   0x180C1065 -> ALL paths converge here: looks up "SYSTEM.CONSOLE"
         *                 and executes the server script anyway.               */
        if (pc == 0x180C0FBEu || pc == 0x180C0FC3u || pc == 0x180C0FF5u ||
            pc == 0x180C1061u || pc == 0x180C1065u) {
          static unsigned n_xdf;
          if (n_xdf < 12u) {
            n_xdf++;
            srec_logf("xdf-path #%u pc=%x this=%x [this+264]=%x\n", n_xdf,
                      (unsigned)pc, (unsigned)cpu->esi,
                      (unsigned)srec_dbg_rd(cpu, cpu->esi + 0x264u));
          }
        }
        /* ---- Track B: watch the 24 server-vtable slots (ctx+0x34 object,
         * vtable 0x18147794).  A slot whose function never runs is a candidate
         * for the server-side "start / create client world" request. */
        if (g_srv_slot[0]) {
          static unsigned n_ss;
          unsigned i;
          for (i = 0; i < 24u; i++) {
            if (g_srv_slot[i] && pc == g_srv_slot[i] && n_ss < 60u) {
              n_ss++;
              srec_logf("server-call #%u slot=+%02x fn=%x\n", n_ss, 4u * i,
                        (unsigned)pc);
            }
          }
        }
        /* ---- GUI per-frame tick hunt (video one-shot) --------------------- *
         * The logo window's texture is built exactly once, so the per-frame GUI
         * update either never runs or never reaches the video widget.  Dump the
         * vtables of the two objects the GUI hangs off - the GUI manager
         * ([frontEnd+0x18]) and the window set ([frontEnd+8]) - and count every
         * execution of each of their slot functions, plus the video widget's
         * BuildInto (MSystem 0x1011AD70). */
        {
          static uint32_t ws_slot[32], gm_slot[32];
          static unsigned ws_calls[32], gm_calls[32];
          static int ws_dumped, gm_dumped;
          static unsigned bi_calls, n_surf;
          unsigned i;
          if (!ws_dumped && g_fe_obj) {
            uint32_t ws = srec_dbg_rd(cpu, g_fe_obj + 8u);
            uint32_t vt = (ws >= 0x40000000u && ws < 0x50000000u)
                              ? srec_dbg_rd(cpu, ws) : 0u;
            if (ws && vt) {
              ws_dumped = 1;
              srec_logf("gui-ws: obj=%x vtable=%x\n", (unsigned)ws, (unsigned)vt);
              for (i = 0; i < 32u; i++) {
                ws_slot[i] = srec_dbg_rd(cpu, vt + 4u * i);
                srec_logf("gui-ws-slot +%02x = %x\n", 4u * i,
                          (unsigned)ws_slot[i]);
              }
            }
          }
          if (!gm_dumped && g_fe_obj) {
            uint32_t gm = srec_dbg_rd(cpu, g_fe_obj + 0x18u);
            uint32_t vt = (gm >= 0x40000000u && gm < 0x50000000u)
                              ? srec_dbg_rd(cpu, gm) : 0u;
            if (gm && vt) {
              gm_dumped = 1;
              srec_logf("gui-gm: obj=%x vtable=%x\n", (unsigned)gm, (unsigned)vt);
              for (i = 0; i < 32u; i++) {
                gm_slot[i] = srec_dbg_rd(cpu, vt + 4u * i);
                srec_logf("gui-gm-slot +%02x = %x\n", 4u * i,
                          (unsigned)gm_slot[i]);
              }
            }
          }
          for (i = 0; i < 32u; i++) {
            if (ws_slot[i] && pc == ws_slot[i]) {
              ws_calls[i]++;
              if (ws_calls[i] == 1u)
                srec_logf("gui-ws-call +%02x fn=%x (first)\n", 4u * i,
                          (unsigned)pc);
            }
            if (gm_slot[i] && pc == gm_slot[i]) {
              gm_calls[i]++;
              if (gm_calls[i] == 1u)
                srec_logf("gui-gm-call +%02x fn=%x (first)\n", 4u * i,
                          (unsigned)pc);
            }
          }
          if (pc == 0x1011AD70u) {
            bi_calls++;
            if (bi_calls <= 3u || (bi_calls % 25u) == 0u)
              srec_logf("video-buildinto #%u: this=%x a1=%x a2=%x a3=%x ret=%x "
                        "esp=%x\n", bi_calls, (unsigned)cpu->ecx,
                        (unsigned)srec_dbg_rd(cpu, cpu->esp + 4u),
                        (unsigned)srec_dbg_rd(cpu, cpu->esp + 8u),
                        (unsigned)srec_dbg_rd(cpu, cpu->esp + 0xCu),
                        (unsigned)srec_dbg_rd(cpu, cpu->esp),
                        (unsigned)cpu->esp);
          }
          /* The app's own GUI manager (app+0x678) is the one OnRender drives
           * every frame; watch its slots to find the per-frame update entry. */
          {
            static uint32_t gm2_slot[32];
            static unsigned gm2_calls[32];
            static int gm2_dumped;
            {
              static int caller_logged;
              if (!caller_logged && pc == 0x409A70u) {
                caller_logged = 1;
                srec_logf("onrender-caller: ecx=%x ret=%x stack=[%x %x %x %x]\n",
                          (unsigned)cpu->ecx,
                          (unsigned)srec_dbg_rd(cpu, cpu->esp),
                          (unsigned)srec_dbg_rd(cpu, cpu->esp + 4u),
                          (unsigned)srec_dbg_rd(cpu, cpu->esp + 8u),
                          (unsigned)srec_dbg_rd(cpu, cpu->esp + 0xCu),
                          (unsigned)srec_dbg_rd(cpu, cpu->esp + 0x10u));
              }
            }
            {
              static int wrap_logged;
              if (!wrap_logged && pc == 0x404D90u) {
                wrap_logged = 1;
                srec_logf("wrapper-caller: ecx=%x ret=%x stack=[%x %x %x %x]\n",
                          (unsigned)cpu->ecx,
                          (unsigned)srec_dbg_rd(cpu, cpu->esp),
                          (unsigned)srec_dbg_rd(cpu, cpu->esp + 4u),
                          (unsigned)srec_dbg_rd(cpu, cpu->esp + 8u),
                          (unsigned)srec_dbg_rd(cpu, cpu->esp + 0xCu),
                          (unsigned)srec_dbg_rd(cpu, cpu->esp + 0x10u));
              }
            }
            {
              static unsigned pump_n;
              if (pc == 0x100977A0u && pump_n < 8u) {
                pump_n++;
                srec_logf("msys-pump #%u: ebp=%x [ebp+8]=%x [ebp+c]=%x "
                          "state18=%x app408=%x\n", pump_n, (unsigned)cpu->ebp,
                          (unsigned)srec_dbg_rd(cpu, cpu->ebp + 8u),
                          (unsigned)srec_dbg_rd(cpu, cpu->ebp + 0xCu),
                          (unsigned)srec_dbg_rd(cpu, cpu->ebp - 0x18u),
                          (unsigned)srec_dbg_rd(cpu, 0x40086CA8u));
              }
            }
            {
              static unsigned pumpd_n;
              if ((pc == 0x100978B9u || pc == 0x100977A0u) && pumpd_n < 30u) {
                pumpd_n++;
                srec_logf("pump-disp #%u: pc=%x ebp=%x m8=%x mc=%x st18=%x "
                          "app408=%x app64c=%x app64d=%x\n",
                          pumpd_n, (unsigned)pc, (unsigned)cpu->ebp,
                          (unsigned)srec_dbg_rd(cpu, cpu->ebp + 8u),
                          (unsigned)srec_dbg_rd(cpu, cpu->ebp + 0xCu),
                          (unsigned)srec_dbg_rd(cpu, cpu->ebp - 0x18u),
                          (unsigned)srec_dbg_rd(cpu, 0x40097E30u + 0x408u),
                          (unsigned)srec_dbg_rd(cpu, 0x40097E30u + 0x64Cu),
                          (unsigned)srec_dbg_rd(cpu, 0x40097E30u + 0x64Du));
              }
            }
            if (pc == 0x409A70u && srec_con_invis) {
              /* app+0x64C is the cached CON_INVISIBLE result; 1 makes the
               * render-mode formula at 0x40A105..0x40A161 pick 0. */
              static int done;
              if (!done) {
                done = 1;
                srec_logf("con-invis: app+0x64C %u -> 0, app+0x64D=%u\n",
                          (unsigned)srec_dbg_rd(cpu, 0x40097E30u + 0x64Cu),
                          (unsigned)srec_dbg_rd(cpu, 0x40097E30u + 0x64Du));
              }
              srec_dbg_wr(cpu, 0x40097E30u + 0x64Cu, 0u);
            }
            {
              /* One-shot dump of the app object (0x40097E30, vtable 0x4779F4)
               * after the render loop has run a while, for a field-by-field diff
               * against the retail process at the main menu. */
              static unsigned app_dump_frames;
              static int app_dumped;
              if (pc == 0x409A70u) {
                if (++app_dump_frames == 90u && !app_dumped) {
                  unsigned o;
                  app_dumped = 1;
                  for (o = 0; o < 0x800u; o += 0x10u)
                    srec_logf("appdump %03x: %08x %08x %08x %08x\n", o,
                              (unsigned)srec_dbg_rd(cpu, 0x40097E30u + o),
                              (unsigned)srec_dbg_rd(cpu, 0x40097E30u + o + 4u),
                              (unsigned)srec_dbg_rd(cpu, 0x40097E30u + o + 8u),
                              (unsigned)srec_dbg_rd(cpu, 0x40097E30u + o + 0xCu));
                }
              }
            }
            {
              /* Change journal over the first 300 rendered frames: which dwords of
               * the app object actually change, and when.  Latching fields (change
               * once at a transition) are the stage candidates. */
              static uint32_t prev[0x800 / 4];
              static unsigned jf, jstarted;
              if (pc == 0x409A70u && jf < 300u) {
                unsigned i;
                jf++;
                for (i = 0; i < sizeof prev / sizeof prev[0]; i++) {
                  uint32_t v = srec_dbg_rd(cpu, 0x40097E30u + i * 4u);
                  if (!jstarted) {
                    prev[i] = v;
                  } else if (v != prev[i]) {
                    srec_logf("appchg f=%u off=%x %x->%x\n", jf, i * 4u,
                              (unsigned)prev[i], (unsigned)v);
                    prev[i] = v;
                  }
                }
                jstarted = 1;
              }
            }
            if (!gm2_dumped && pc == 0x409A70u) {
              uint32_t app = cpu->ecx;
              uint32_t gm2 = (app >= 0x40000000u && app < 0x50000000u)
                                 ? srec_dbg_rd(cpu, app + 0x678u) : 0u;
              uint32_t vt = (gm2 >= 0x40000000u && gm2 < 0x50000000u)
                                ? srec_dbg_rd(cpu, gm2) : 0u;
              if (gm2 && vt) {
                gm2_dumped = 1;
                srec_logf("gui-app-mgr: app=%x obj=%x vtable=%x\n", (unsigned)app,
                          (unsigned)gm2, (unsigned)vt);
                for (i = 0; i < 32u; i++) {
                  gm2_slot[i] = srec_dbg_rd(cpu, vt + 4u * i);
                  srec_logf("gui-app-slot +%02x = %x\n", 4u * i,
                            (unsigned)gm2_slot[i]);
                }
              }
            }
            for (i = 0; i < 32u; i++) {
              if (gm2_slot[i] && pc == gm2_slot[i]) {
                gm2_calls[i]++;
                if (gm2_calls[i] == 1u || (gm2_calls[i] % 200u) == 0u)
                  srec_logf("gui-app-call +%02x fn=%x count=%u\n", 4u * i,
                            (unsigned)pc, gm2_calls[i]);
              }
            }
          }
          (void)ws_calls;
          (void)gm_calls;
          /* Front end's own vtable (CWFrontEnd_P3, 0x18141CDC): which slots run
           * per frame?  A slot that should tick the GUI but never runs is the
           * broken link in cg_menu "LOGO" -> window -> video. */
          {
            static uint32_t fe_slot[32];
            static unsigned fe_calls[32];
            static int fe_dumped;
            if (!fe_dumped && g_fe_obj) {
              uint32_t vt = srec_dbg_rd(cpu, g_fe_obj);
              if (vt >= 0x10000000u && vt < 0x20000000u) {
                fe_dumped = 1;
                srec_logf("gui-fe: obj=%x vtable=%x\n", (unsigned)g_fe_obj,
                          (unsigned)vt);
                for (i = 0; i < 32u; i++) {
                  fe_slot[i] = srec_dbg_rd(cpu, vt + 4u * i);
                  srec_logf("gui-fe-slot +%02x = %x\n", 4u * i,
                            (unsigned)fe_slot[i]);
                }
              }
            }
            for (i = 0; i < 32u; i++) {
              if (fe_slot[i] && pc == fe_slot[i]) {
                fe_calls[i]++;
                if (fe_calls[i] == 1u || (fe_calls[i] % 200u) == 0u)
                  srec_logf("gui-fe-call +%02x fn=%x count=%u\n", 4u * i,
                            (unsigned)pc, fe_calls[i]);
              }
            }
          }
        }
        /* ---- App-stage machine watch (retail start: loading -> movies -> press
         * enter -> menu).  XApp::OnRender entry is 0x409A70; log the stage/state
         * cluster on every change so a stage that never advances is visible. */
        if (pc == 0x409A70u) {
          static uint32_t prev[10];
          static unsigned n_state, n_render;
          uint32_t app = cpu->ecx;
          uint32_t cur[10];
          unsigned i, changed = 0;
          n_render++;
          if (!g_app_first_ms) g_app_first_ms = os_tick_ms();
          { /* iat-watch: the CCFile import slots of MSystem (thunks at
             * 0x10027846..) and the thunk bytes themselves.  The spawn crash
             * jumps to pc=0 from the 0x10027846 thunk; this logs if a slot or
             * the thunk code is modified at run time. */
            static uint32_t prev_slots[16], prev_code[16];
            static int have_watch;
            uint32_t now_slots[16], now_code[16];
            for (int k = 0; k < 16; k++) {
              now_slots[k] = srec_dbg_rd(cpu, 0x1011c300u + (uint32_t)k * 4u);
              now_code[k] = srec_dbg_rd(cpu, 0x10027830u + (uint32_t)k * 4u);
            }
            if (have_watch) {
              for (int k = 0; k < 16; k++) {
                if (now_slots[k] != prev_slots[k])
                  srec_logf("iat-watch: slot %x: %x -> %x\n",
                            0x1011c300u + (uint32_t)k * 4u, prev_slots[k],
                            now_slots[k]);
                if (now_code[k] != prev_code[k])
                  srec_logf("iat-watch: thunk %x: %x -> %x\n",
                            0x10027830u + (uint32_t)k * 4u, prev_code[k],
                            now_code[k]);
              }
            }
            for (int k = 0; k < 16; k++) {
              prev_slots[k] = now_slots[k];
              prev_code[k] = now_code[k];
            }
            have_watch = 1;
          }
          /* MENU-TICK EXPERIMENT: once the front end has a window set, create the
           * engine's menu object with its own factory and call its stage handler
           * once per frame (engine code drives the retail sequence). */
          if (srec_menu_later && !g_menu_later_done && g_fe_obj && g_console_obj) {
            uint32_t ws = srec_dbg_rd(cpu, g_fe_obj + 8u);
            if (ws) {
              /* Window set exists: now issue cg_menu "MENU" through the engine's own
               * console.  ExecuteString takes the CStr BY VALUE INLINE: arg0 = vtable
               * (the engine's CStr vtable seen at 0x1814A8C4), arg1 = data block
               * pointer ({16-bit flags=0, NUL-terminated text}). */
              const char *txt = srec_menu_text[0] ? srec_menu_text
                                                 : "cg_menu \"MENU\"";
              uint32_t scratch = srec_put_guest_text(cpu, txt, (unsigned)strlen(txt));
              uint32_t a[2];
              g_menu_later_done = 1;
              srec_logf("menu-later: ws=%x console=%x text=\"%s\" data=%x "
                        "ws[38]=%x ws[40]=%x ws[4c]=%x\n", (unsigned)ws,
                        (unsigned)g_console_obj, txt, (unsigned)scratch,
                        (unsigned)srec_dbg_rd(cpu, ws + 0x38u),
                        (unsigned)srec_dbg_rd(cpu, ws + 0x40u),
                        (unsigned)srec_dbg_rd(cpu, ws + 0x4Cu));
              if (scratch) {
                uint32_t r;
                a[0] = 0x1814A8C4u;   /* CStr vtable used by ExecuteString callers */
                a[1] = scratch;
                r = srec_thiscall_guest_n(cpu, 0x10059DC0u, g_console_obj, a, 2);
                srec_logf("menu-later: ExecuteString returned %x; ws[38]=%x "
                          "ws[40]=%x ws[4c]=%x\n", (unsigned)r,
                          (unsigned)srec_dbg_rd(cpu, ws + 0x38u),
                          (unsigned)srec_dbg_rd(cpu, ws + 0x40u),
                          (unsigned)srec_dbg_rd(cpu, ws + 0x4Cu));
              }
            }
          }
          /* AUTO-JOIN: after the world has rendered for srec_join_delay_ms,
           * run the join script through the engine console (same CStr-by-value
           * call as menu-later).  Fires once. */
          if (srec_join_cmd[0] && !g_autojoin_done && g_console_obj) {
            /* base: first world frame when a world renders; for retail menu
             * screens (no world, srec_join_any) the first app frame.  Without
             * srec_join_any the join never fires before the world exists
             * (firing during the load puts the script in the loading state
             * where the game commands are not registered yet). */
            uint64_t aj_base = g_rchain_first_ms
                                   ? g_rchain_first_ms
                                   : (srec_join_any ? g_app_first_ms : 0);
            uint64_t aj_now = os_tick_ms();
            unsigned aj_wait = aj_base ? (unsigned)(aj_now - aj_base) : 0u;
            if (aj_base &&
                aj_wait >= (unsigned)(srec_join_delay_ms < 0 ? 0
                                                            : srec_join_delay_ms)) {
              uint32_t aj_txt = srec_put_guest_text(
                  cpu, srec_join_cmd, (unsigned)strlen(srec_join_cmd));
              g_autojoin_done = 1;
              if (srec_join_trace) {
                srec_trace = 1;
                srec_trace_import_budget = 1500000u;
                srec_logf("autojoin: import trace enabled (%u calls)\n",
                          srec_trace_import_budget);
              }
              srec_logf("autojoin: %u ms after first rchain (console=%x) "
                        "script=\"%s\" data=%x\n", aj_wait,
                        (unsigned)g_console_obj, srec_join_cmd,
                        (unsigned)aj_txt);
              if (aj_txt) {
                uint32_t aj_a[2], aj_r;
                aj_a[0] = 0x1814A8C4u;   /* CStr vtable used by ExecuteString */
                aj_a[1] = aj_txt;
                aj_r = srec_thiscall_guest_n(cpu, 0x10059DC0u, g_console_obj,
                                             aj_a, 2);
                srec_logf("autojoin: ExecuteString returned %x\n",
                          (unsigned)aj_r);
              }
            }
          }
          if (srec_menu_tick) {
            g_menu_frames++;
            if (!g_menu_obj && g_fe_obj &&
                srec_dbg_rd(cpu, g_fe_obj + 8u) != 0u && g_menu_frames > 4u) {
              /* Direct construction: operator new(0x188) at 0x100F879A (cdecl,
               * one stack arg), then ctor 0x18031FF0 (thiscall, ecx = block).
               * The factory 0x18032E20 additionally registers through the static
               * 0x101AD5C4 (0x100EF96A / 0x100EF860); try without it first. */
              uint32_t nargs[1];
              uint32_t blk;
              nargs[0] = 0x188u;
              blk = srec_thiscall_guest_n(cpu, 0x180F879A, 0u, nargs, 1);
              srec_logf("menu-tick: operator new(0x188) -> %x\n", (unsigned)blk);
              if (blk >= 0x40000000u && blk < 0x50000000u) {
                srec_thiscall_guest_n(cpu, 0x18031FF0, blk, 0, 0);
                if (srec_dbg_rd(cpu, blk) == 0x18142B7Cu) {
                  uint32_t st15 = 0x15u;
                  g_menu_obj = blk;
                  g_menu_stage = srec_dbg_rd(cpu, blk + 0x118u);
                  srec_logf("menu-tick: ctor OK obj=%x vtbl=%x stage=%x "
                            "ratio=%x\n", (unsigned)blk,
                            (unsigned)srec_dbg_rd(cpu, blk),
                            (unsigned)g_menu_stage,
                            (unsigned)srec_dbg_rd(cpu, blk + 0x170u));
                  /* The retail app starts the sequence by placing the menu in the
                   * first timed stage (0x15 = *VIDEO_BLG, then 0x16 issues
                   * cg_menu "LOGO").  The ctor leaves stage 0, so nudge it once -
                   * this is the state the app supplies, not a code patch. */
                  memcpy((char *)cpu->mem + blk + 0x118u, &st15, 4u);
                  g_menu_stage = 0x15u;
                  srec_logf("menu-tick: stage nudged to 0x15 (first timed stage)\n");
                } else {
                  srec_logf("menu-tick: ctor did not install vt 0x18142B7C "
                            "(got %x) - disabled\n",
                            (unsigned)srec_dbg_rd(cpu, blk));
                  srec_menu_tick = 0;
                }
              } else {
                srec_logf("menu-tick: new failed - disabled\n");
                srec_menu_tick = 0;
              }
            }
            if (g_menu_obj && (g_menu_frames & 1u) == 0u) {
              uint32_t st;
              /* 0x10032230 is the menu class's MESSAGE VIRTUAL: vtable slot
               * +0xFC (0x10142B7C + 0xFC = 0x10142C78 holds 0x10032230), called
               * by the pump as `call [menuObj+0xFC]` (15 such sites in GameWorld).
               * Its guard needs [obj+0x17C] and [obj+0x10C] objects, which the
               * ctor does not create - check them BEFORE delivering anything. */
              uint32_t g17c = srec_dbg_rd(cpu, g_menu_obj + 0x17Cu);
              uint32_t g10c = srec_dbg_rd(cpu, g_menu_obj + 0x10Cu);
              if (g_menu_ticks == 0u)
                srec_logf("menu-tick: guards [17c]=%x [10c]=%x [180]=%x "
                          "vtbl_fc=%x\n", (unsigned)g17c, (unsigned)g10c,
                          (unsigned)srec_dbg_rd(cpu, g_menu_obj + 0x180u),
                          (unsigned)srec_dbg_rd(cpu,
                              srec_dbg_rd(cpu, g_menu_obj) + 0xFCu));
              if (!g17c || !g10c) {
                if (g_menu_ticks == 0u) {
                  srec_logf("menu-tick: guard objects NULL - direct construction "
                            "cannot pass the handler guard; stop patching\n");
                  srec_menu_tick = 0;
                }
              } else {
                uint32_t msg = 0x7FFF0200u;
                char *mm = (char *)cpu->mem;
                uint32_t payload = ((g_menu_ticks & 1u) ? 0x000080E4u : 0x000080E8u);
                uint32_t one[1];
                memcpy(mm + msg, "\x03\x00\x00\x00\x00\x00\x00\x00", 8u);
                memcpy(mm + msg + 8u, &payload, 4u);
                one[0] = msg;
                srec_thiscall_guest_n(cpu, 0x18032230u, g_menu_obj, one, 1);
                g_menu_ticks++;
              }
              st = srec_dbg_rd(cpu, g_menu_obj + 0x118u);
              if (st != g_menu_stage && g_menu_ticks < 400u) {
                srec_logf("menu-tick: stage %x -> %x (tick %u, frame %u) "
                          "ratio=%x\n", (unsigned)g_menu_stage, (unsigned)st,
                          g_menu_ticks, g_menu_frames,
                          (unsigned)srec_dbg_rd(cpu, g_menu_obj + 0x170u));
                g_menu_stage = st;
              }
            }
          }
          cur[0] = srec_dbg_rd(cpu, app + 0x408u);   /* render/stage mode */
          cur[1] = srec_dbg_rd(cpu, app + 0x40Cu);
          cur[2] = srec_dbg_rd(cpu, app + 0x410u);
          cur[3] = srec_dbg_rd(cpu, app + 0x414u);
          cur[4] = srec_dbg_rd(cpu, app + 0x200u);   /* scene */
          cur[5] = srec_dbg_rd(cpu, app + 0x64Cu);
          cur[6] = srec_dbg_rd(cpu, app + 0x650u);
          cur[7] = srec_dbg_rd(cpu, app + 0x678u);   /* CGameContext */
          cur[8] = srec_dbg_rd(cpu, app + 0x67Cu);
          cur[9] = n_render;
          for (i = 0; i < 9u; i++) if (cur[i] != prev[i]) changed = 1;
          if (changed && n_state < 40u) {
            n_state++;
            for (i = 0; i < 9u; i++) prev[i] = cur[i];
            srec_logf("app-stage #%u frame=%u: [408]=%x [40c]=%x [410]=%x "
                      "[414]=%x [200]=%x [64c]=%x [650]=%x [678]=%x [67c]=%x\n",
                      n_state, n_render, (unsigned)cur[0], (unsigned)cur[1],
                      (unsigned)cur[2], (unsigned)cur[3], (unsigned)cur[4],
                      (unsigned)cur[5], (unsigned)cur[6], (unsigned)cur[7],
                      (unsigned)cur[8]);
          }
        }
        /* ---- Pump-surface watch: the 15 `call/jmp [reg+0xFC]` sites in GameWorld
         * (`0x100121EB` ... `0x10028EE8`) are the generic per-object message
         * dispatch; the menu class implements the menu handler at slot +0xFC
         * (vtable 0x10142B7C + 0xFC = 0x10142C78 -> 0x10032230).  Log who runs. */
        {
          static const uint32_t pump_pc[15] = {
            0x180121EBu, 0x1801227Eu, 0x1801230Au, 0x18012436u, 0x180125D1u,
            0x1801286Du, 0x180128C8u, 0x18012CF4u, 0x180130CAu, 0x180136C7u,
            0x18013D45u, 0x18014389u, 0x18026F58u, 0x18026FBBu, 0x18028EE8u
          };
          static unsigned pump_hits[15];
          unsigned i;
          for (i = 0; i < 15u; i++) {
            if (pc == pump_pc[i]) {
              pump_hits[i]++;
              if (pump_hits[i] <= 3u) {
                uint32_t obj = cpu->ecx;
                uint32_t vt = (obj >= 0x40000000u && obj < 0x50000000u)
                                  ? srec_dbg_rd(cpu, obj) : 0u;
                srec_logf("pump-site #%u pc=%x hit=%u obj=%x vtbl=%x "
                          "menuVt=%s\n", i + 1u, (unsigned)pc,
                          pump_hits[i], (unsigned)obj, (unsigned)vt,
                          (vt == 0x18142B7Cu) ? "YES" : "no");
              }
            }
          }
        }
        /* ---- Registry/statics probe: are the four menu factory statics touched?
         * 0x100EF96A is RefCount++ (`mov eax,[ecx+4]; inc; store`), NOT a class
         * registry lookup, so the factories only AddRef these statics.  Dump the
         * statics early and after Init, and log any RefCount++ on them. */
        {
          static const uint32_t st4[4] = { 0x101AD4FCu, 0x101AD530u, 0x101AD5E8u,
                                           0x101AD5C4u };
          static int dumped1, dumped2;
          unsigned i;
          if (pc == 0x180EF96Au) {
            for (i = 0; i < 4u; i++)
              if (cpu->ecx == st4[i])
                srec_logf("statics: RefCount++ on static #%u (%x)\n", i + 1u,
                          (unsigned)cpu->ecx);
          }
          if (!dumped1 && pc == 0x409A70u) {
            dumped1 = 1;
            for (i = 0; i < 4u; i++)
              srec_logf("statics early #%u @%x: [0]=%x [4]=%x [8]=%x [c]=%x\n",
                        i + 1u, (unsigned)st4[i],
                        (unsigned)srec_dbg_rd(cpu, st4[i]),
                        (unsigned)srec_dbg_rd(cpu, st4[i] + 4u),
                        (unsigned)srec_dbg_rd(cpu, st4[i] + 8u),
                        (unsigned)srec_dbg_rd(cpu, st4[i] + 0xCu));
          }
          if (!dumped2 && pc == 0x435BD0u) {
            dumped2 = 1;
            for (i = 0; i < 4u; i++)
              srec_logf("statics late #%u @%x: [0]=%x [4]=%x [8]=%x [c]=%x\n",
                        i + 1u, (unsigned)st4[i],
                        (unsigned)srec_dbg_rd(cpu, st4[i]),
                        (unsigned)srec_dbg_rd(cpu, st4[i] + 4u),
                        (unsigned)srec_dbg_rd(cpu, st4[i] + 8u),
                        (unsigned)srec_dbg_rd(cpu, st4[i] + 0xCu));
          }
        }
        /* ---- Retail menu-driver chain probe (docs/evidence/oracle_menu_driver.md)
         * Retail: Enclave+0x47FE -> 0xE311 call [edx+0x48] (app per-frame virtual)
         *   -> 0x3ADC call 0x43B6A5 (app state) -> 0x3B965 call [edx+0x31C]
         *   (context virtual) -> GameWorld 0x55E03 -> 0x12A519/0x12A569 ->
         *   submit at 0x17769/0x1781E; campaign path submits at 0xC4C39 inside
         *   0xC4B80 (ret 8, by-value CStr); Create is called from 0x9E988
         *   (`call [eax+0x30]`) inside the function at 0x9E940.
         * Each site: first hits + count + ecx/edx/vtable context. */
        {
          static const struct { uint32_t pc; const char *name; } ch[] = {
            { 0x409A70u,   "Enclave app render 0x409A70" },
            { 0x40E311u,   "Enclave app virtual [edx+48] 0x40E311" },
            { 0x43ADC,     "Enclave app state 0x43ADC" },
            { 0x43B6A5u,   "Enclave app-state fn 0x43B6A5" },
            { 0x43B965u,   "Enclave ctx virtual [edx+31C] 0x43B965" },
            { 0x1809E940u, "GameWorld front-end sibling 0x9E940" },
            { 0x18055E03u, "GameWorld 0x55E03" },
            { 0x18055E20u, "GameWorld 0x55E20" },
            { 0x18012A519u,"GameWorld 0x12A519" },
            { 0x18012A569u,"GameWorld 0x12A569" },
            { 0x18017769u, "GameWorld submit 0x17769" },
            { 0x1801781Eu, "GameWorld submit 0x1781E" },
            { 0x180C4B80u, "GameWorld campaign submit fn 0xC4B80" },
            { 0x180C4C39u, "GameWorld campaign submit 0xC4C39" }
          };
          static unsigned ch_hits[14];
          unsigned i;
          for (i = 0; i < 14u; i++) {
            if (pc == ch[i].pc) {
              ch_hits[i]++;
              if (ch_hits[i] <= 2u || (ch_hits[i] % 500u) == 0u) {
                uint32_t ecx = cpu->ecx, edx = cpu->edx;
                uint32_t vt_e = (ecx >= 0x400000u && ecx < 0x50000000u)
                                    ? srec_dbg_rd(cpu, ecx) : 0u;
                uint32_t vt_d = (edx >= 0x400000u && edx < 0x50000000u)
                                    ? srec_dbg_rd(cpu, edx) : 0u;
                srec_logf("chain %-42s hit=%u ecx=%x [ecx]=%x edx=%x [edx]=%x "
                          "ret=%x\n", ch[i].name, ch_hits[i], (unsigned)ecx,
                          (unsigned)vt_e, (unsigned)edx, (unsigned)vt_d,
                          (unsigned)srec_dbg_rd(cpu, cpu->esp));
              }
            }
          }
        }
        /* ---- MENU-LATER experiment: trigger exactly when CWFrontEnd_P3::Create has
         * just built the window set (`create-path #3`, block 0x18028E3F, [fe+8] set),
         * then issue `cg_menu "MENU"` through the engine's own console so the menu
         * command switches windows AFTER they exist (retail order). */
        if (pc == 0x18028E3Fu && srec_menu_later && !g_menu_later_done &&
            g_fe_obj && g_console_obj &&
            srec_dbg_rd(cpu, g_fe_obj + 8u) != 0u) {
          const char *txt = srec_menu_text[0] ? srec_menu_text
                                     : "cg_menu \"MENU\"";
          uint32_t ws = srec_dbg_rd(cpu, g_fe_obj + 8u);
          uint32_t scratch = srec_put_guest_text(cpu, txt, (unsigned)strlen(txt));
          g_menu_later_done = 1;
          srec_logf("menu-later: ws=%x console=%x text=\"%s\" data=%x ws[38]=%x "
                    "ws[40]=%x ws[4c]=%x\n", (unsigned)ws,
                    (unsigned)g_console_obj, txt, (unsigned)scratch,
                    (unsigned)srec_dbg_rd(cpu, ws + 0x38u),
                    (unsigned)srec_dbg_rd(cpu, ws + 0x40u),
                    (unsigned)srec_dbg_rd(cpu, ws + 0x4Cu));
          if (scratch) {
            uint32_t a[2], r;
            a[0] = 0x1814A8C4u;   /* the CStr vtable ExecuteString callers pass */
            a[1] = scratch;
            r = srec_thiscall_guest_n(cpu, 0x10059DC0u, g_console_obj, a, 2);
            srec_logf("menu-later: ExecuteString returned %x; ws[38]=%x ws[40]=%x "
                      "ws[4c]=%x\n", (unsigned)r,
                      (unsigned)srec_dbg_rd(cpu, ws + 0x38u),
                      (unsigned)srec_dbg_rd(cpu, ws + 0x40u),
                      (unsigned)srec_dbg_rd(cpu, ws + 0x4Cu));
          }
        }
        /* ---- Level-render probe (docs/evidence/level_render.md) ------------- *
         * 1) window-set slots already counted by the gui-ws watcher (each fires
         *    once => no per-frame draw); 2) the window object at [ws+0x38]
         *    (vtable 0x1813F628): count its slots; 3) level-start entries:
         *    changemap submit (GameWorld 0x180BD12E) and CWorld_Server create
         *    (Enclave 0x43A085). */
        {
          static uint32_t win_slot[24];
          static unsigned win_hits[24];
          static int win_dumped;
          static unsigned lvl_submit, lvl_srv;
          unsigned i;
          if (!win_dumped && g_fe_obj) {
            uint32_t ws = srec_dbg_rd(cpu, g_fe_obj + 8u);
            uint32_t wo = (ws >= 0x40000000u && ws < 0x50000000u)
                              ? srec_dbg_rd(cpu, ws + 0x38u) : 0u;
            uint32_t vt = (wo >= 0x40000000u && wo < 0x50000000u)
                              ? srec_dbg_rd(cpu, wo) : 0u;
            if (ws && wo && vt) {
              win_dumped = 1;
              srec_logf("level: ws=%x window=%x vtbl=%x\n", (unsigned)ws,
                        (unsigned)wo, (unsigned)vt);
              for (i = 0; i < 24u; i++) {
                win_slot[i] = srec_dbg_rd(cpu, vt + 4u * i);
                srec_logf("level: win-slot +%02x = %x\n", 4u * i,
                          (unsigned)win_slot[i]);
              }
            }
          }
          for (i = 0; i < 24u; i++) {
            if (win_slot[i] && pc == win_slot[i]) {
              win_hits[i]++;
#if SREC_GATE_FP
              if (srec_gate_fp && win_hits[i] == 1u)
                g_gate_win_mask |= 1u << (i & 31u);   /* gate: distinct win slots */
#endif
              if (win_hits[i] == 1u || (win_hits[i] % 300u) == 0u)
                srec_logf("level: win-call +%02x fn=%x count=%u\n", 4u * i,
                          (unsigned)pc, win_hits[i]);
            }
          }
          if (pc == 0x180BD12Eu) {
            lvl_submit++;
            if (lvl_submit <= 3u)
              srec_logf("level: changemap submit #%u ecx=%x ret=%x\n", lvl_submit,
                        (unsigned)cpu->ecx, (unsigned)srec_dbg_rd(cpu, cpu->esp));
          }
          if (pc == 0x43A085u) {
            lvl_srv++;
            if (lvl_srv <= 3u)
              srec_logf("level: CWorld_Server create #%u esi=%x\n", lvl_srv,
                        (unsigned)cpu->esi);
          }
        }
        /* ---- Surface-container probe: the BuildInto caller loops over
         * `[esi+4]` (container) -> `[+0x24]` item array -> item, then
         * `call [eax+0x54]` (BuildInto).  Log the container and item vtables so
         * the present/composite sibling can be named. */
        if (pc == 0x1005F15Fu) {
          static unsigned n_surf;
          uint32_t cont = srec_dbg_rd(cpu, cpu->esi + 4u);
          uint32_t cvt = (cont >= 0x10000u && cont < 0x40000000u)
                             ? srec_dbg_rd(cpu, cont) : 0u;
          uint32_t items = (cvt ? srec_dbg_rd(cpu, cvt + 0x24u) : 0u);
          uint32_t item = 0u, ivt = 0u;
          uint32_t idx = (cpu->edi >= 0u) ? (uint32_t)cpu->edi : 0u;
          n_surf++;
          if (cvt) {
            /* the loop indexes [container+4] -> [+0x24] -> [idx*4] */
            uint32_t arr = srec_dbg_rd(cpu, cont + 4u);
            uint32_t arr2 = arr ? srec_dbg_rd(cpu, arr + 0x24u) : 0u;
            if (arr2) item = srec_dbg_rd(cpu, arr2 + 4u * idx);
            if (item) ivt = srec_dbg_rd(cpu, item);
          }
          srec_logf("surface #%u: holder_esi=%x container=%x cont_vt=%x "
                    "items=%x idx=%u item=%x item_vt=%x\n", n_surf,
                    (unsigned)cpu->esi, (unsigned)cont, (unsigned)cvt,
                    (unsigned)items, (unsigned)idx, (unsigned)item,
                    (unsigned)ivt);
          if (cvt) {
            unsigned k;
            for (k = 0; k < 24u; k++)
              srec_logf("surface: cont-slot +%02x = %x\n", 4u * k,
                        (unsigned)srec_dbg_rd(cpu, cvt + 4u * k));
          }
        }
        /* ---- GL census (docs/evidence/level_render.md): once a second print the
         * renderer's own draw counters, so "does the engine draw 3D at all" is
         * measured rather than assumed. */
        if (pc == 0x409A70u) {
          extern unsigned glc_imm_begin_total, glc_imm_end_total;
          extern unsigned glc_imm_mode_quads, glc_imm_mode_tris;
          static unsigned gl_frames;
          gl_frames++;
          GATEFP(srec_gatefp_tick());      /* gate-fp periodic flush cadence */
          if ((gl_frames % 64u) == 0u) {
            {
              extern unsigned srec_gl_draws, srec_gl_indices;
              srec_logf("gl-census: frame=%u immBegin=%u immEnd=%u quads=%u "
                        "tris=%u draws=%u indices=%u worldtris=%u\n",
                        gl_frames, glc_imm_begin_total, glc_imm_end_total,
                        glc_imm_mode_quads, glc_imm_mode_tris,
                        srec_gl_draws, srec_gl_indices,
                        (srec_gl_indices / 3u));
            }
            GATEFP(srec_gatefp_glc(glc_imm_begin_total, glc_imm_end_total,
                                   glc_imm_mode_quads, glc_imm_mode_tris));
          }
        }
        /* ---- Retail render chain + scene-object census (docs/evidence/level_render.md)
         * chain: MXR 0x1407B54C -> RndrGL 0x1A040C44 (flush) -> 0x1A076245 ->
         *        0x1A04071B (glDrawElements).  Also count live objects by vtable:
         *        RndrGL 0x1A0797F4 (195 in retail) and the MXR scene vtables. */
        {
          static unsigned chain_hits[4];
          static int censused;
          static unsigned n_census;
          unsigned k;
          static unsigned n_bdump;
          static const uint32_t chain[4] = { 0x1407B54Cu, 0x1A040C44u,
                                             0x1A076245u, 0x1A04071Bu };
          /* Scene-builder constructors (vtable-install sites found statically):
           * RndrGL scene ctor 0x1A008400 and its base-init helper 0x1A008160,
           * plus the eight MXR scene-class constructors.  Counting these tells us
           * whether the world->scene population step runs at all. */
          {
            static unsigned b_hits[10];
            static const uint32_t baddrs[10] = {
              0x1A008400u, 0x1A008160u,                    /* RndrGL ctor / helper */
              0x1411A43Cu, 0x1416582Cu, 0x1416564Cu, 0x141654BCu,
              0x1413015Cu, 0x1411A34Cu, 0x141286BCu, 0x1413C90Cu
            };
            unsigned j;
            for (j = 0; j < 10u; j++) {
              if (pc == baddrs[j]) {
                b_hits[j]++;
                if (b_hits[j] <= 3u || (b_hits[j] % 100u) == 0u)
                  srec_logf("scene-builder #%u pc=%x hits=%u\n", j,
                            (unsigned)pc, b_hits[j]);
              }
            }
            if (pc == 0x409A70u && (++n_bdump % 256u) == 0u) {
              srec_logf("scene-builder-counts:");
              for (j = 0; j < 10u; j++)
                srec_logf(" %x=%u", (unsigned)baddrs[j], b_hits[j]);
              srec_logf("\n");
            }
          }
          for (k = 0; k < 4u; k++) {
            if (pc == chain[k]) {
              chain_hits[k]++;
              if (k == 0u) g_world_seen = 1;
              /* first world render: start the auto-join delay clock */
              if (k == 0u && srec_join_cmd[0] && !g_rchain_first_ms)
                g_rchain_first_ms = os_tick_ms();
              GATEFP(srec_gatefp_rchain(k, chain_hits[k]));   /* gate: per-site hits */
              if (chain_hits[k] <= 3u || (chain_hits[k] % 200u) == 0u)
                srec_logf("rchain #%u pc=%x hits=%u\n", k + 1u, (unsigned)pc,
                          chain_hits[k]);
            }
          }
          if (!censused && pc == 0x409A70u && g_fe_obj &&
              srec_dbg_rd(cpu, g_fe_obj + 8u) == 0u) {
            /* gameplay-like state reached (window set NULL as in retail): do the
             * vtable census once over the heap. */
            static const uint32_t vts[9] = {
              0x1A0797F4u,                                   /* RndrGL scene obj */
              0x14114768u, 0x1411566Cu, 0x14115654u, 0x1411563Cu,
              0x14114E80u, 0x14114750u, 0x14114C8Cu, 0x1411502Cu
            };
            unsigned counts[9];
            uint32_t a;
            censused = 1;
            for (k = 0; k < 9u; k++) counts[k] = 0u;
            for (a = 0x40000000u; a < 0x50000000u; a += 4u) {
              uint32_t v = *(uint32_t *)(cpu->mem + a);
              for (k = 0; k < 9u; k++) if (v == vts[k]) counts[k]++;
            }
            n_census++;
            GATEFP(srec_gatefp_vc(counts, 9u));   /* gate: per-vtable live objects */
            srec_logf("vcensus: rndrGL+797F4=%u\n", counts[0]);
            for (k = 1; k < 9u; k++)
              srec_logf("vcensus: mxr+%x=%u\n", (unsigned)(vts[k] - 0x14000000u),
                        counts[k]);
          }
        }
        /* ---- MRTC_SafeCreateObject census (docs/evidence/level_render.md,
         * section "2026-11-30 post-load handler / skipped enumeration").
         *
         * GameClasses.MRTC_SafeCreateObject (file 0x100118AA, port 0x160118AA)
         * is the engine's "create a class by name" entry point:
         *   ecx = class-name char*, [esp] = caller return address,
         *   0x100118CC call 0x10009C2A   -> the MRTC object manager,
         *   0x100118D6 call [edx+8]      -> manager->LookupClass(name),
         *   0x100118DB test esi,esi/jne  -> THE GATE: a NULL lookup throws
         *              "Could not instance object of class %s" (Mrtc.cpp:1633).
         * Counting (name, caller, lookup result) shows whether the world ->
         * object enumeration ran and whether the class registry answered.
         * Default off: set SREC_GATE_PROBE to 1 to measure, then back to 0. */
#ifndef SREC_GATE_PROBE
#define SREC_GATE_PROBE 1
#endif
#if SREC_GATE_PROBE
        {
          /* one entry per module: its own statically linked copy of
           * MRTC_SafeCreateObject (entry) and the block after the manager's
           * LookupClass call (post), found by byte pattern in each image. */
          static const uint32_t sco_ent[7] = {
            0x0041D86Au, 0x1001182Au, 0x1201707Au, 0x1400C20Au,
            0x160118AAu, 0x180FEB3Au, 0x1A05B56Au
          };
          static const uint32_t sco_post[7] = {
            0x0041D899u, 0x10011859u, 0x120170A9u, 0x1400C239u,
            0x160118D9u, 0x180FEB69u, 0x1A05B599u
          };
          static const char *const sco_mod[7] = {
            "Enclave", "MSystem", "MCCDyn", "MXR", "GameClasses",
            "GameWorld", "RndrGL"
          };
          static unsigned sco_n[7], sco_miss[7], sco_frame;
          static unsigned sco_tot, sco_tmiss, sco_dump;
          static char sco_last[48];
          static int sco_at = -1;
          int si;
          for (si = 0; si < 7; si++) {
            if (pc == sco_ent[si]) break;
          }
          if (si < 7) {
            sco_n[si]++;
            sco_tot++;
            sco_at = si;
            GATEFP(srec_gatefp_sco_in((unsigned)si));   /* gate: create-by-name */
            srec_dbg_cstr(cpu, cpu->ecx, sco_last, sizeof sco_last);
            if (!sco_last[0])
              srec_dbg_rawstr(cpu, cpu->ecx, sco_last, sizeof sco_last);
            if (sco_tot <= 80u)
              srec_logf("sco-in #%u mod=%s name=\"%s\" ecx=%x caller=%x\n",
                        sco_tot, sco_mod[si], sco_last, (unsigned)cpu->ecx,
                        (unsigned)srec_dbg_rd(cpu, cpu->esp));
          } else {
            for (si = 0; si < 7; si++) {
              if (pc == sco_post[si]) break;
            }
            if (si < 7) {
              if (sco_at < 0 || sco_at != si) {
                /* no matching entry seen: report raw so the miss is not lost */
                sco_at = si;
                sco_last[0] = 0;
              }
              /* gate: class identity = the vtable of the object LookupClass
               * returned (image-resident, so stable across runs). */
              GATEFP(srec_gatefp_sco_post((unsigned)si, cpu->eax != 0u,
                                          cpu->eax ? srec_dbg_rd(cpu, cpu->eax) : 0u));
              if (cpu->eax == 0u) {
                sco_miss[si]++;
                sco_tmiss++;
                if (sco_tmiss <= 40u)
                  srec_logf("sco-MISS mod=%s name=\"%s\"\n", sco_mod[si],
                            sco_last);
              } else if (sco_tot <= 80u) {
                srec_logf("sco-hit  mod=%s name=\"%s\" class=%x\n",
                          sco_mod[si], sco_last, (unsigned)cpu->eax);
              }
            }
          }
          if (pc == 0x409A70u && (++sco_frame % 128u) == 0u) {
            srec_logf("sco-counts: total=%u miss=%u\n", sco_tot, sco_tmiss);
            for (si = 0; si < 7; si++)
              if (sco_n[si] || sco_miss[si])
                srec_logf("sco-mod %s n=%u miss=%u\n", sco_mod[si],
                          sco_n[si], sco_miss[si]);
          }
          (void)sco_dump;
        }
        /* ---- MCC "window size must be a power of 2" gate
         * (docs/evidence/level_render.md, section "2026-11-30 post-load
         * handler / skipped enumeration").
         *
         * MCCDyn.SetCompress (file 0x1002E6E0, port 0x1202E6E0):
         *   0x1002E74E  mov esi,[edi+8]      ; the datafile's window/block size
         *   0x1002E777  call 0x10019D30      ; al = floor(log2(esi))
         *   0x1002E786  sub esi, 1<<al       ; esi -= 2^floor(log2(esi))
         *   0x1002E788  je 0x1002E7D9        ; == 0 -> power of two, continue
         *   otherwise  : throw "Window size must be a power of 2."
         *                (Mcomp.cpp:1826, throwinfo 0x10068214) -> port 0x1202E79D.
         * Probing the throw-path block names the value that fails. */
        {
          static unsigned n_sc, n_scf;
          if (pc == 0x1202E6E0u || pc == 0x1202E6E6u) {
            n_sc++;
            if (n_sc <= 8u)
              srec_logf("setcomp #%u entry=%x ecx=%x caller=%x\n", n_sc,
                        (unsigned)pc, (unsigned)cpu->ecx,
                        (unsigned)srec_dbg_rd(cpu, cpu->esp));
          }
          if (pc == 0x1202E79Du) {
            n_scf++;
            if (n_scf <= 8u)
              srec_logf("winpow-FAIL #%u esi_rem=%u edi=%x size=[edi+8]=%u "
                        "arg4=%x\n", n_scf, (unsigned)cpu->esi,
                        (unsigned)cpu->edi,
                        (unsigned)srec_dbg_rd(cpu, cpu->edi + 8u),
                        (unsigned)srec_dbg_rd(cpu, cpu->edi + 4u));
          }
          /* WORKAROUND (targeted, exact): the guest computes
           *   al = (int)(ln(size)/ln2 + 0.5)      at 0x1002E767..0x1002E777
           * and our x87 chain yields 11 instead of 12 for size=4096, which makes
           * SetCompress throw "Window size must be a power of 2." and abort the
           * model load.  Here, right after the _ftol call returns, recompute the
           * same quantity with the host FPU from the integer the guest used
           * (esi = [object+8], the block size) - mathematically identical to the
           * retail sequence, so it cannot change correct results. */
          if (pc == 0x1202E77Cu) {
            static unsigned n_fix;
            unsigned sz = (unsigned)cpu->esi;
            int want = 0;
            if (sz != 0u) {
              /* al = round(log2(size)); computed exactly in integers so no libm
               * is needed.  For powers of two this is exactly the guest's
               * (int)(ln(size)/ln2 + 0.5). */
              unsigned k = 0u, sig = sz;
              while (sig > 1u) { sig >>= 1; k++; }
              want = (int)k;
              if (k < 31u) {
                unsigned base = 1u << k;          /* 2^k <= sz */
                unsigned next = base << 1;        /* 2^(k+1) */
                /* round: sz >= sqrt(2)*base -> k+1; compare squared to stay in ints */
                if (next > base && (unsigned long long)sz * sz * 2ull >=
                        (unsigned long long)next * next)
                  want = (int)(k + 1u);
              }
            }
            if ((unsigned)(cpu->eax & 0xFFu) != (unsigned)want) {
              n_fix++;
              if (n_fix <= 8u)
                srec_logf("winpow-fix #%u size=%u guest_al=%u correct_al=%d\n",
                          n_fix, sz, (unsigned)(cpu->eax & 0xFFu), want);
              cpu->eax = (cpu->eax & 0xFFFFFF00u) | ((uint32_t)want & 0xFFu);
            }
          }
          /* The call site itself: the log2 result is still on the x87 stack. */
          if (pc == 0x1202E767u) {   /* fldln2: st0 = x (the log2 argument) */
            static unsigned n_cs;
            double st0 = (double)(*x87_st(&cpu->fpu, 0));
            double st1 = (double)(*x87_st(&cpu->fpu, 1));
            uint64_t a, b;
            memcpy(&a, &st0, 8);
            memcpy(&b, &st1, 8);
            n_cs++;
            if (n_cs <= 8u)
              {
                uint64_t d = (uint64_t)LD64(cpu, (cpu->esp + 0x18u));
                uint64_t k = (uint64_t)LD64(cpu, 0x12062b88u);
                double dd, kk;
                memcpy(&dd, &d, 8);
                memcpy(&kk, &k, 8);
                srec_logf("winpow-callsite #%u st0=%.17g (bits=%llx) st1=%.17g "
                          "(bits=%llx) esi=%u divisor=%.17g add=%.17g\n", n_cs, st0,
                          (unsigned long long)a, st1, (unsigned long long)b,
                          (unsigned)cpu->esi, dd, kk);
              }
          }
          /* what the guest's own floor(log2()) actually produced, and the
           * divisor it used */
          if (pc == 0x1202E77Cu) {
            static unsigned n_f;
            double dv = 0.0;
            uint64_t raw = (uint64_t)LD64(cpu, cpu->esp + 0x18u);
            double st0 = (double)(*x87_st(&cpu->fpu, 0));
            uint64_t st0b;
            memcpy(&st0b, &st0, 8);
            memcpy(&dv, &raw, 8);
            n_f++;
            if (n_f <= 8u)
              srec_logf("winpow-log2 #%u eax(_ftol2)=%d esi=%u div0=%llx "
                        "raw=%llx st0bits=%llx\n", n_f, (int)cpu->eax,
                        (unsigned)cpu->esi, (unsigned long long)dv,
                        (unsigned long long)raw, (unsigned long long)st0b);
          }
        }
#endif
        /* Front-end / console-command path (gamestate_ui_analysis.md):
         *  0x435A45  CGameContext::CreateClientGame (ecx = ctx)
         *            ctx+0xF4 is an **inline** MCC `CStr` (vptr at +0xF4, data
         *            pointer at +0xF8, narrow text at data+2) holding the client
         *            class name; ctx+0x128 = created client game.
         *            0x435AA2 = factory->vtbl+8(name) -> class object,
         *            0x435ACB = 0x45AE6C(0, 0x49348C, 0x48AB8C, 0, classobj)
         *                       -> the new object, stored to ctx+0x128 at 0x435B0C,
         *            0x435BCD = clientGame->vtbl+0x24(CGameContext*) - the call
         *                       that must reach CWFrontEnd_P3::Create,
         *            0x435B1C = failure block: builds
         *                       "Unable to create client-game '%s', GUI unavailable."
         *  0x18028B50 CWFrontEnd_P3::Create (loads GUI\P3Wnd + fonts)
         *  0x18028930 CWFrontEnd_P3::Init   (executes "initcampaign 1")
         *  0x10059B40 CConsole::CompileScript. */
        {
          static unsigned n_create, n_front, n_init, n_b, n_ready, n_s30, n_cre, n_gt,
              n_comp, n_exec, n_res;
          if (pc == 0x435A45u && n_create < 4u) {
            uint32_t ctx = cpu->ecx;
            char nm[49], nm2[49], nm3[49];
            n_create++;
            /* inline CStr at ctx+0xF4: [ctx+0xF4]=vptr, [ctx+0xF8]=data */
            srec_dbg_cstr(cpu, ctx + 0xF4u, nm, sizeof nm);
            srec_dbg_cstr(cpu, ctx + 0x8Cu, nm2, sizeof nm2);
            srec_dbg_cstr(cpu, ctx + 0x12Cu, nm3, sizeof nm3);
            srec_logf("clientgame #%u: ctx=%x client_before=%x classvptr=%x "
                      "classdata=%x name=\"%s\" s8c=\"%s\" s12c=\"%s\"\n",
                      n_create, (unsigned)ctx,
                      (unsigned)srec_dbg_rd(cpu, ctx + 0x128u),
                      (unsigned)srec_dbg_rd(cpu, ctx + 0xF4u),
                      (unsigned)srec_dbg_rd(cpu, ctx + 0xF8u), nm, nm2, nm3);
          } else if (pc == 0x435A88u && n_create < 8u) {
            /* after `if (ctx+0x128) return 1` - i.e. the create really starts */
            srec_logf("clientgame: create starts, ctx=%x\n", (unsigned)cpu->ecx);
          } else if (pc == 0x435B08u && n_b < 12u) {
            /* esi = CGameContext, ebx = the object just produced by 0x45AE6C.
             * Log its runtime vtable so Create's slot (+0x30, link-base
             * 0x10028B50) can be checked against the object actually stored. */
            uint32_t ctx = cpu->esi;
            uint32_t obj = cpu->ebx;
            uint32_t vt = (obj >= 0x40000000u && obj < 0x50000000u)
                              ? srec_dbg_rd(cpu, obj) : 0u;
            n_b++;
            srec_logf("clientgame-store #%u: ctx=%x new=%x stored=%x vtable=%x "
                      "slot24=%x slot30=%x\n", n_b, (unsigned)ctx,
                      (unsigned)obj,
                      (unsigned)srec_dbg_rd(cpu, ctx + 0x128u), (unsigned)vt,
                      (unsigned)(vt ? srec_dbg_rd(cpu, vt + 0x24u) : 0u),
                      (unsigned)(vt ? srec_dbg_rd(cpu, vt + 0x30u) : 0u));
          } else if (pc == 0x435BD0u && srec_force_srv_slot >= 0 && !g_srv_forced
                     && g_fe_obj) {
            /* Track B experiment: call one CWorld_Server vtable slot once, on the
             * live server object, with the argument count its `ret N` demands.
             * Used to find the server-side "start / create client world" slot. */
            uint32_t ctx = g_fe_ctx ? g_fe_ctx : srec_dbg_rd(cpu, cpu->esi + 0x128u);
            uint32_t srv = ctx ? srec_dbg_rd(cpu, ctx + 0x34u) : 0u;
            uint32_t vt = (srv >= 0x40000000u && srv < 0x50000000u)
                              ? srec_dbg_rd(cpu, srv) : 0u;
            uint32_t fn = vt ? srec_dbg_rd(cpu, vt + (uint32_t)srec_force_srv_slot) : 0u;
            unsigned n = srv_slot_nargs(srec_force_srv_slot);
            uint32_t args[4];
            unsigned k;
            g_srv_forced = 1;
            for (k = 0; k < 4u; k++) args[k] = 0;
            srec_logf("force-srv: slot=+%x srv=%x vtbl=%x fn=%x nargs=%u\n",
                      (unsigned)srec_force_srv_slot, (unsigned)srv, (unsigned)vt,
                      (unsigned)fn, n);
            if (fn) {
              uint32_t r = srec_thiscall_guest_n(cpu, fn, srv, args, n);
              srec_logf("force-srv: returned eax=%x  fe[+8]=%x fe[+0x18]=%x "
                        "ctx[34]=%x\n", (unsigned)r,
                        (unsigned)(g_fe_obj ? srec_dbg_rd(cpu, g_fe_obj + 8u) : 0u),
                        (unsigned)(g_fe_obj ? srec_dbg_rd(cpu, g_fe_obj + 0x18u) : 0u),
                        (unsigned)(ctx ? srec_dbg_rd(cpu, ctx + 0x34u) : 0u));
            }
          } else if (pc == 0x435B1Cu && n_b < 20u) {
            n_b++;
            srec_logf("clientgame-FAIL #%u: ctx=%x client=%x -> \"Unable to "
                      "create client-game\" path\n", n_b, (unsigned)cpu->ecx,
                      (unsigned)srec_dbg_rd(cpu, cpu->ecx + 0x128u));
          } else if (pc == 0x435B70u && n_b < 20u) {
            n_b++;
            srec_logf("clientgame-OK #%u: ctx=%x client=%x -> success path\n",
                      n_b, (unsigned)cpu->ecx,
                      (unsigned)srec_dbg_rd(cpu, cpu->ecx + 0x128u));
          } else if (pc == 0x435BC1u && n_b < 24u) {
            /* ecx will be [esi+0x296] (the new client game), and the next block
             * calls its vtbl+0x24 with the CGameContext - the call that has to
             * reach CWFrontEnd_P3::Create.  The 5 stack dwords the engine built
             * for that call are still at [esp]: the two leading ones are the
             * CStr slots (Init's ret 0x14 pops all five), so keep them for the
             * forced Create (which takes 2 dwords, `ret 8`). */
            uint32_t ctx = cpu->esi;
            uint32_t cli = srec_dbg_rd(cpu, ctx + 0x128u);
            uint32_t vt = srec_dbg_rd(cpu, cli);
            char a0[41], a1[41];
            n_b++;
            /* The call frame the engine built for Init: [esp]=push#2,
             * [esp+4]=push#1, [esp+8]/[esp+c]=the two reserved CStr slots,
             * [esp+0x10]=arg that is pushed last (the CGameContext).  Logged as
             * raw dwords because the slot contents are what a future forced
             * `Create(CStr, CStr)` would have to reuse. */
            g_arg0 = srec_dbg_rd(cpu, cpu->esp + 8u);
            g_arg1 = srec_dbg_rd(cpu, cpu->esp + 0xCu);
            srec_logf("clientgame-args: s0=%x s4=%x s8=%x sc=%x s10=%x\n",
                      (unsigned)srec_dbg_rd(cpu, cpu->esp),
                      (unsigned)srec_dbg_rd(cpu, cpu->esp + 4u),
                      (unsigned)g_arg0, (unsigned)g_arg1,
                      (unsigned)srec_dbg_rd(cpu, cpu->esp + 0x10u));
            srec_dbg_cstr(cpu, g_arg0, a0, sizeof a0);
            srec_dbg_cstr(cpu, g_arg1, a1, sizeof a1);
            srec_logf("clientgame-call #%u: ctx=%x client=%x vtbl=%x "
                      "slot24=%x arg0=%x\"%s\" arg1=%x\"%s\" argctx=%x\n",
                      n_b, (unsigned)ctx, (unsigned)cli, (unsigned)vt,
                      (unsigned)srec_dbg_rd(cpu, vt + 0x24u),
                      (unsigned)g_arg0, a0, (unsigned)g_arg1, a1,
                      (unsigned)srec_dbg_rd(cpu, cpu->esp + 0x10u));
          } else if (pc == 0x18028B50u && n_front < 4u) {
            /* CWFrontEnd_P3::Create(CStr name, ???) - `ret 8`, two stack dwords.
             * Its gate (0x10028B7D) is 0x100F2E7A(arg1, 0x101AD38C): a string
             * equality against a .bss constant (zeroed -> the empty string),
             * returning 1 when equal, and 1 makes Create skip the GUI (tail
             * 0x18028E3F instead of the GUI branch 0x18028BA9).  See
             * docs/evidence/round_frontend_gui.md Р’В§7.12. */
            n_front++;
            srec_logf("frontend create #%u: this=%x ret=%x arg1=%x arg2=%x "
                      "[this+8]=%x [this+0x18]=%x [this+0x1e0]=%x\n", n_front,
                      (unsigned)cpu->ecx, (unsigned)srec_dbg_rd(cpu, cpu->esp),
                      (unsigned)srec_dbg_rd(cpu, cpu->esp + 4u),
                      (unsigned)srec_dbg_rd(cpu, cpu->esp + 8u),
                      (unsigned)srec_dbg_rd(cpu, cpu->ecx + 8u),
                      (unsigned)srec_dbg_rd(cpu, cpu->ecx + 0x18u),
                      (unsigned)srec_dbg_rd(cpu, cpu->ecx + 0x1E0u));
          } else if (pc == 0x18028930u && n_init < 4u) {
            n_init++;
            g_fe_obj = cpu->ecx;          /* this = CWFrontEnd_P3 */
            g_fe_ctx = cpu->esi;          /* caller's this = CGameContext */
            srec_logf("frontend init #%u: this=%x [this+8](windowset)=%x "
                      "[this+0x18](guimgr)=%x\n", n_init, (unsigned)cpu->ecx,
                      (unsigned)srec_dbg_rd(cpu, cpu->ecx + 8u),
                      (unsigned)srec_dbg_rd(cpu, cpu->ecx + 0x18u));
          } else if (pc == 0x435BD0u && srec_force_frontend_create
                     && !g_fe_forced && g_fe_obj) {
            /* WORKAROUND: `call [clientGame->vtbl+0x24]` (Init) has just returned
             * at 0x435BCD; invoke `Create` (vtbl+0x30) once, as thiscall. */
            uint32_t ws = srec_dbg_rd(cpu, g_fe_obj + 8u);
            uint32_t gm = srec_dbg_rd(cpu, g_fe_obj + 0x18u);
            uint32_t vt = srec_dbg_rd(cpu, g_fe_obj);
            uint32_t fn = vt ? srec_dbg_rd(cpu, vt + 0x30u) : 0u;
            g_fe_forced = 1;
            srec_logf("force-create: fe=%x ctx=%x vtbl=%x slot30=%x "
                      "windowset=%x guimgr=%x\n", (unsigned)g_fe_obj,
                      (unsigned)g_fe_ctx, (unsigned)vt, (unsigned)fn,
                      (unsigned)ws, (unsigned)gm);
            if (gm && fn) {
              uint32_t args[2];
              uint32_t r;
              args[0] = g_arg0;
              args[1] = g_arg1;
              r = srec_thiscall_guest_n(cpu, fn, g_fe_obj, args, 2u);
              srec_logf("force-create: returned eax=%x windowset=%x "
                        "guimgr=%x\n", (unsigned)r,
                        (unsigned)srec_dbg_rd(cpu, g_fe_obj + 8u),
                        (unsigned)srec_dbg_rd(cpu, g_fe_obj + 0x18u));
            } else {
              srec_logf("force-create: SKIPPED (%s)\n",
                        gm ? "no slot target" : "GUI manager still NULL");
            }
          } else if (pc == 0x40E30Du) {
            /* App loop dispatch: `mov edx,[esi]; call [edx+0x48]` - the call the
             * oracle saw at retail 0xE311; the translated block starts at 0x40E30D.
             * Count every dispatch and log the object, its vtable and the target. */
            uint32_t vt = srec_dbg_rd(cpu, cpu->esi);
            n_loop++;
            g_loop_esi = cpu->esi;
            g_loop_target = vt ? srec_dbg_rd(cpu, vt + 0x48u) : 0u;
            if (n_loop <= 3u || (n_loop % 200u) == 0u)
              srec_logf("loop-dispatch #%u: esi=%x vtable=%x target=[vt+48]=%x\n",
                        n_loop, (unsigned)cpu->esi, (unsigned)vt,
                        (unsigned)g_loop_target);
          } else if ((pc == 0x18028BA9u || pc == 0x18028E3Fu || pc == 0x18028C4Bu)
                     && n_cre < 12u) {
            /* Inside CWFrontEnd_P3::Create: which path does the forced call take?
             *   0x18028BA9 -> the GUI branch ("GUI\P3Wnd" lookup + window create)
             *   0x18028C4B -> past the "Could not create window" test
             *   0x18028E3F -> the common tail (early-out or after the windows) */
            n_cre++;
            srec_logf("create-path #%u: pc=%x this=%x [this+8]=%x [this+0x18]=%x\n",
                      n_cre, (unsigned)pc,
                      (unsigned)(g_fe_obj ? g_fe_obj : cpu->ecx),
                      (unsigned)(g_fe_obj ? srec_dbg_rd(cpu, g_fe_obj + 8u) : 0u),
                      (unsigned)(g_fe_obj ? srec_dbg_rd(cpu, g_fe_obj + 0x18u) : 0u));
            /* gate: branch block taken (bit 1/2/3), window-set pointer role
             * (NULL or not - never its value) and the win-call slot mask
             * folded in srec_gatefp_flush(). */
            GATEFP(srec_gatefp_create((pc == 0x18028BA9u) ? 1u :
                                      (pc == 0x18028C4Bu) ? 2u : 3u,
                                      (g_fe_obj &&
                                       srec_dbg_rd(cpu, g_fe_obj + 8u) != 0u) ? 1u : 0u,
                                      n_cre));
            /* Window-set fields, to diff against the live retail process at the main
             * menu (there: +0x44=0x80 +0x48=0x81 +0x4C="PTH" +0x5C=640 +0x60=480
             * +0x7C=640), i.e. whether the set has a window list of its own. */
            {
              uint32_t ws = g_fe_obj ? srec_dbg_rd(cpu, g_fe_obj + 8u) : 0u;
              if (ws) {
                srec_logf("windowset #%u obj=%x", n_cre, (unsigned)ws);
                for (unsigned o = 0x04u; o <= 0x84u; o += 4u)
                  srec_logf(" +%x=%x", o, (unsigned)srec_dbg_rd(cpu, ws + o));
                srec_logf("\n");
              }
            }
          } else if ((pc == 0x180289FBu || pc == 0x18028A13u) && n_gt < 8u) {
            /* CWFrontEnd_P3::Init builds the game-type object right before it
             * executes `initcampaign 1`:
             *   100289da push "TeamDM" ; CStr ctor
             *   100289f6 call 0x10026B40   -> eax = the game-type object
             *   100289fb mov ebx,eax ; mov eax,[esi+68] ...
             * If the game type is created but never *started*, that is the gate
             * that would eventually call CGameContext's start/activate path. */
            uint32_t gt = cpu->ebx;            /* set at 0x100289fb */
            uint32_t vt = (gt >= 0x40000000u && gt < 0x50000000u)
                              ? srec_dbg_rd(cpu, gt) : 0u;
            n_gt++;
            srec_logf("gametype #%u pc=%x obj=%x vtbl=%x slot14=%x slot18=%x "
                      "slot30=%x [fe+0x44]=%x [fe+0x48]=%x\n", n_gt,
                      (unsigned)pc, (unsigned)gt, (unsigned)vt,
                      (unsigned)(vt ? srec_dbg_rd(cpu, vt + 0x14u) : 0u),
                      (unsigned)(vt ? srec_dbg_rd(cpu, vt + 0x18u) : 0u),
                      (unsigned)(vt ? srec_dbg_rd(cpu, vt + 0x30u) : 0u),
                      (unsigned)(g_fe_obj ? srec_dbg_rd(cpu, g_fe_obj + 0x44u) : 0u),
                      (unsigned)(g_fe_obj ? srec_dbg_rd(cpu, g_fe_obj + 0x48u) : 0u));
          } else if (pc == 0x434BD5u && n_ready < 8u) {
            /* `CGameContext` asks the client game whether it is ready:
             *   mov ecx,[esi+0x128]; mov eax,[ecx]; call [eax+0x28]
             * slot +0x28 of CWFrontEnd_P3 is 0x1009E6D0 = `mov eax,[ecx+8]; ret`
             * i.e. get_WindowSet(); non-null means "Create already ran". */
            uint32_t ctx = cpu->esi;
            uint32_t cli = srec_dbg_rd(cpu, ctx + 0x128u);
            uint32_t vt = cli ? srec_dbg_rd(cpu, cli) : 0u;
            n_ready++;
            srec_logf("frontend-ready #%u: ctx=%x client=%x vtbl=%x "
                      "windowset=%x slot28fn=%x\n", n_ready, (unsigned)ctx,
                      (unsigned)cli, (unsigned)vt,
                      (unsigned)(cli ? srec_dbg_rd(cpu, cli + 8u) : 0u),
                      (unsigned)(vt ? srec_dbg_rd(cpu, vt + 0x28u) : 0u));
          } else if ((pc == 0x435ED1u || pc == 0x4386D0u || pc == 0x43A0D0u)
                     && n_s30 < 12u) {
            /* `call [obj+0x30]` activation sites in CGameContext: log the object
             * and its vtable, so a site that *should* call
             * CWFrontEnd_P3::Create (slot +0x30, vtable 0x18141CDC) is visible. */
            uint32_t obj = cpu->esi;
            uint32_t vt = (obj >= 0x40000000u && obj < 0x50000000u)
                              ? srec_dbg_rd(cpu, obj) : 0u;
            n_s30++;
            srec_logf("slot30-site #%u: pc=%x obj=%x vtable=%x slot28=%x "
                      "slot30=%x\n", n_s30, (unsigned)pc, (unsigned)obj,
                      (unsigned)vt,
                      (unsigned)(vt ? srec_dbg_rd(cpu, vt + 0x28u) : 0u),
                      (unsigned)(vt ? srec_dbg_rd(cpu, vt + 0x30u) : 0u));
          } else if (pc == 0x10059B40u && n_comp < 12u) {
            /* CConsole::CompileScript(out TPtr, CStr text, wrap, retry).
             * The body does `mov eax,[ebp+0xC]; lea ecx,[ebp+0xC];
             * call [eax+0x18]` - the CStr argument is a single dword pointing at
             * an object whose vtable +0x18 yields the characters, so the text is
             * NOT at the argument slot: dump the object's first four dwords and
             * every one of them that looks like a guest pointer.  ecx = console,
             * [console+0x84] = its CParser. */
            uint32_t a4 = srec_dbg_rd(cpu, cpu->esp + 4u);   /* out TPtr   */
            uint32_t cs = srec_dbg_rd(cpu, cpu->esp + 8u);   /* CStr value */
            uint32_t a10 = srec_dbg_rd(cpu, cpu->esp + 0xCu); /* wrap      */
            uint32_t a14 = srec_dbg_rd(cpu, cpu->esp + 0x10u);/* retry     */
            unsigned con = (unsigned)cpu->ecx;
            unsigned par = (unsigned)srec_dbg_rd(cpu, cpu->ecx + 0x84u);
            unsigned k;
            n_comp++;
            {
              /* the CStr ref object: [cs] = vtable, [vtable+0x18] = the method
               * that yields the characters (mapped offline with addr_map) */
              uint32_t vt = srec_dbg_rd(cpu, cs);
              srec_logf("compilescript #%u: ret=%x out=%x cs=%x vt=%x fn18=%x "
                        "wrap=%x retry=%x console=%x parser=%x p2c=%x p30=%x "
                        "p70=%x\n", n_comp,
                        (unsigned)srec_dbg_rd(cpu, cpu->esp), (unsigned)a4,
                        (unsigned)cs, (unsigned)vt,
                        (unsigned)srec_dbg_rd(cpu, vt + 0x18u),
                        (unsigned)a10, (unsigned)a14, con, par,
                        (unsigned)srec_dbg_rd(cpu, par + 0x2Cu),
                        (unsigned)srec_dbg_rd(cpu, par + 0x30u),
                        (unsigned)srec_dbg_rd(cpu, par + 0x70u));
            }
            for (k = 0; k < 8u; k++) {
              uint32_t d = srec_dbg_rd(cpu, cs + 4u * k);
              char buf[61];
              unsigned i;
              if (d < 0x400000u || d >= 0x20000000u) {
                srec_logf("compilescript: cs+%x = %x (not a pointer)\n",
                          4u * k, (unsigned)d);
                continue;
              }
              for (i = 0; i < 60u; i++) {
                int ch = srec_dbg_rd(cpu, d + i) & 0xFF;
                buf[i] = (ch == '\r') ? '|' : (ch == '\n') ? '/'
                       : (ch >= 32 && ch < 127) ? (char)ch : '.';
                if (!ch) break;
              }
              buf[i] = 0;
              srec_logf("compilescript: cs+%x = %x \"%s\"\n", 4u * k,
                        (unsigned)d, buf);
            }

          } else if (pc == 0x10059B40u) {
            /* light: log the script text whenever it mentions our Done
             * scripts (cg_newgame / gui_next), to find who compiles them and
             * in which console. */
            static unsigned n_txt;
            if (n_txt < 40u) {
              uint32_t cs = srec_dbg_rd(cpu, cpu->esp + 8u);
              if (cs >= 0x40000000u) {
                unsigned k2;
                for (k2 = 0; k2 < 8u; k2++) {
                  uint32_t d = srec_dbg_rd(cpu, cs + 4u * k2);
                  char b[121];
                  unsigned i2, j2;
                  int hit = 0;
                  if (d < 0x400000u || d >= 0x20000000u) continue;
                  for (i2 = 0; i2 < 120u; i2++) {
                    int ch = srec_dbg_rd(cpu, d + i2) & 0xFF;
                    b[i2] = (ch >= 32 && ch < 127) ? (char)ch : '.';
                    if (!ch) break;
                  }
                  b[i2] = 0;
                  for (j2 = 0; j2 + 4 < i2; j2++)
                    if ((b[j2] == 'c' && b[j2+1] == 'g' && b[j2+2] == '_' &&
                         b[j2+3] == 'n') ||
                        (b[j2] == 'g' && b[j2+1] == 'u' && b[j2+2] == 'i' &&
                         b[j2+3] == '_')) { hit = 1; break; }
                  if (hit) {
                    n_txt++;
                    srec_logf("compilescript-TXT #%u ret=%x console=%x "
                              "text=\"%s\"\n", n_txt,
                              (unsigned)srec_dbg_rd(cpu, cpu->esp),
                              (unsigned)cpu->ecx, b);
                  }
                }
              }
            }
          } else if (pc == 0x10059DC0u && n_exec < 8u) {
            /* CConsole::ExecuteString(CStr text, ...): ecx = console, [esp+4] is
             * the CStr *value* (a pointer to its ref object - CompileScript does
             * `mov eax,[ebp+0xC]; lea ecx,[ebp+0xC]; call [eax+0x18]`), so dump
             * the object's first dwords and every one that is a guest pointer. */
            uint32_t cs = srec_dbg_rd(cpu, cpu->esp + 4u);
            g_console_obj = cpu->ecx;   /* remembered for SREC_MENU_LATER */
            uint32_t a8 = srec_dbg_rd(cpu, cpu->esp + 8u);
            uint32_t ac = srec_dbg_rd(cpu, cpu->esp + 0xCu);
            unsigned k;
            n_exec++;
            { static int p3ng_patch_done;
              if (!p3ng_patch_done) {
                p3ng_patch_done = 1;
                /* Only for the old menu-only lever (`cg_menu "MENU"`), whose
                 * console never has gui_next.  With the engine's real boot
                 * (`initcampaign 1`, retail-agent 2026-12-18) the campaign
                 * world/client exists and CWClient_P3 registers gui_next, so
                 * the Done script must run unmodified. */
                {
                  const char *sc = srec_console_cmd;
                  unsigned i2;
                  int initcamp = 0;
                  for (i2 = 0; sc[i2]; i2++)
                    if (sc[i2] == 'i' && sc[i2+1] == 'n' && sc[i2+2] == 'i' &&
                        sc[i2+3] == 't' && sc[i2+4] == 'c' &&
                        sc[i2+5] == 'a' && sc[i2+6] == 'm' &&
                        sc[i2+7] == 'p') { initcamp = 1; break; }
                  if (!initcamp) srec_p3ng_gui_next_patch(cpu);
                }
              }
            }
            { static int vt_dumped;
              if (!vt_dumped && cpu->ecx >= 0x400000u &&
                  cpu->ecx < 0x80000000u) {
                uint32_t vt = srec_dbg_rd(cpu, cpu->ecx);
                vt_dumped = 1;
                srec_logf("convt: console=%x vt=%x\n", (unsigned)cpu->ecx,
                          (unsigned)vt);
                for (k = 0; k < 0x20u; k++) {
                  uint32_t m = srec_dbg_rd(cpu, vt + 4u * k);
                  if (m >= 0x10000000u && m < 0x20000000u)
                    srec_logf("convt: vt+%02x = %x\n", 4u * k, (unsigned)m);
                }
              }
            }
            /* Dev lever: replace the text of the FIRST ExecuteString with the
             * command from SREC_CONSOLE_CMD, by rewriting the CStr's data block
             * in place (same object, same vtable -> the engine's own
             * compile+execute path runs it; no synthetic CStr/refcount games).
             * Only replaced when the new text is not longer than the old one,
             * so the original allocation cannot be overrun. */
            /* WORKAROUND (default ON in dev builds): the engine's own flow only
             * ever issues `cg_menu ""` (from CWFrontEnd_P3::Init), which makes
             * CWFrontEnd_P3::Create see an EMPTY name and take its "nothing to
             * do" early-out, so the campaign GUI is never built.  The original
             * engine runs `cg_menu "GameMenu_Campaign"` at that point (oracle
             * capture: ExecuteString ret GameWorld+0xC4C3E, then Create with
             * arg1 = CStr "GameMenu_Campaign", vt GameWorld+0x14A8C4, and the
             * compare helper GameWorld+0xF2E7A sees a non-empty name).  Keep the
             * engine's own timing/path and only fix the empty menu name.
             * Disable with -DSREC_CG_MENU_FIX=0 or SREC_CG_MENU_FIX=0 (host). */
            /* The workaround exists only for the engine's own natural startup
             * script (`initcampaign 1`, whose next command is `cg_menu ""`).
             * When the port injects its own script (host start-fix or Android
             * setStartScript), the GUI name is supplied explicitly and a later
             * `cg_menu ""` is deliberate: in particular the deferred clear
             * emitted by the level-start script must stay empty so the
             * loading screen actually closes. */
            if (srec_cg_menu_fix && !srec_console_cmd[0] &&
                !(srec_start_fix && n_start_fix > 0u) && n_exec_fix < 4u) {
              uint32_t slot = cpu->esp + 4u;
              uint32_t vt = srec_dbg_rd(cpu, slot);
              uint32_t data = srec_dbg_rd(cpu, slot + 4u);
              char old[41];
              unsigned i, oldlen = 0;
              for (i = 0; i < 40u; i++) {
                int ch = srec_dbg_rd(cpu, data + 2u + i) & 0xFF;
                old[i] = (ch >= 32 && ch < 127) ? (char)ch : '.';
                oldlen = i;
                if (!ch) break;
              }
              old[i] = 0;
              /* vtable may be in any module: Enclave.exe (0x47xxxx), MSystem
               * (0x10xxxxxx) or GameWorld (0x1814A8C4) - accept the whole range. */
              if (vt >= 0x400000u && vt < 0x20000000u &&
                  strcmp(old, "cg_menu \"\"") == 0) {
                unsigned idx = (unsigned)srec_cg_menu_idx;
                const char *fixed;
                uint32_t scratch;
                char *m = (char *)cpu->mem;
                if (idx >= sizeof srec_cg_menu_names / sizeof srec_cg_menu_names[0])
                  idx = 0;
                fixed = srec_cg_menu_text[0] ? srec_cg_menu_text
                                            : srec_cg_menu_names[idx];
                n_exec_fix++;
                scratch = srec_put_guest_text(cpu, fixed, (unsigned)strlen(fixed));
                memcpy(m + slot + 4u, &scratch, 4u);
                srec_logf("cg-menu-fix #%u: ExecuteString old=\"%s\" (len %u) "
                          "new=\"%s\" [idx %u] data %x -> %x\n", n_exec_fix, old,
                          oldlen, fixed, idx, (unsigned)data,
                          (unsigned)(scratch + 2u));
              }
            }
            /* DEV WORKAROUND (default ON): give the engine's first script
             * (`initcampaign 1`) the retail menu + level-start commands.  The
             * menu name must be set BEFORE the level start, because
             * CWFrontEnd_P3::Create (called by the level-start path) skips the
             * GUI when its name argument is empty.  Verified combination:
             * `cg_menu "LOGO"; map "csd08"` -> Create takes the GUI branch
             * (0x18028BA9), Sbz1/GUI/P3Wnd.XRG loads, [frontEnd+8] becomes
             * 0x4045e908 and `video: BinkOpen body` opens Videos/Gui_Logo_01.bik.
             *
             * The trailing deferredscript clears that menu once Create has built
             * it (retail ends with the same `cg_menu ""` before the world
             * starts).  Without it the logo/loading screen stays up and its
             * video pump hides the rendered world.  The deferred ExecuteString
             * runs after Create (the log shows buildscript `cg_menu ""` after
             * create-path #3); the cg-menu-fix above is bypassed for injected
             * scripts so it stays empty.  Disable with -DSREC_START_FIX=0 or
             * SREC_START_FIX=0 (host). */
            if (srec_start_fix && !srec_console_cmd[0] && n_start_fix < 1u &&
                srec_cg_menu_idx >= 0) {
              uint32_t slot = cpu->esp + 4u;
              uint32_t vt = srec_dbg_rd(cpu, slot);
              uint32_t data = srec_dbg_rd(cpu, slot + 4u);
              char old[41];
              unsigned i;
              for (i = 0; i < 40u; i++) {
                int ch = srec_dbg_rd(cpu, data + 2u + i) & 0xFF;
                old[i] = (ch >= 32 && ch < 127) ? (char)ch : '.';
                if (!ch) break;
              }
              old[i] = 0;
              if (vt >= 0x400000u && vt < 0x20000000u &&
                  strcmp(old, "initcampaign 1") == 0) {
                /* Verified script (oracle 2026-11-29 16:0x, pos_r12_combo.txt):
                 * `cg_menu "LOGO"; map "csd08"` -> Create GUI branch, P3Wnd.XRG,
                 * [frontEnd+8] = 0x4045e908, video: BinkOpen body Gui_Logo_01.bik.
                 * `initcampaign 1` is DROPPED: with it in front, the campaign
                 * state machine takes over and the map command never starts
                 * (verified in pos_r13_workaround.txt).
                 *
                 * deferredscript deliberately runs after Create so the clear
                 * happens on the built menu (not before it); see
                 * docs/evidence/x87_fmod_fxam.md for the timing measurement. */
                static const char script[] =
                    "cg_menu \"LOGO\"; map \"csd08\"; "
                    "deferredscript \"cg_menu \\\"\\\"\"";
                const char *src = script;
                char buf[96];
                unsigned len = 0;
                uint32_t scratch;
                for (; *src && len + 1u < sizeof buf; src++) buf[len++] = *src;
                buf[len] = 0;
                n_start_fix++;
                scratch = srec_put_guest_text(cpu, buf, len);
                if (scratch) {
                  uint32_t sm = scratch;
                  memcpy((char *)cpu->mem + slot + 4u, &sm, 4u);
                  srec_logf("start-fix #%u: ExecuteString script \"%s\" -> "
                            "\"%s\"\n", n_start_fix, old, buf);
                }
              }
            }
            if (srec_console_cmd[0] && !g_console_injected) {
              /* ExecuteString takes the CStr BY VALUE INLINE on the stack: at
               * ([esp+4] = vtable, [esp+8] = data-block pointer).  Replace only
               * the data pointer (the vtable stays the engine's own) and put a
               * fresh header+text block in scratch stack memory below the current
               * frame -- no allocation, no size limit, no CStr ctor call.  The
               * block layout is what CStr::Length/GetData expect: 16-bit flags
               * (0 = narrow) then the NUL-terminated text. */
              uint32_t slot = cpu->esp + 4u;
              uint32_t vt = srec_dbg_rd(cpu, slot);
              uint32_t olddata = srec_dbg_rd(cpu, slot + 4u);
              uint32_t scratch;
              unsigned n = (unsigned)strlen(srec_console_cmd);
              char oldbuf[41];
              unsigned i;
              g_console_injected = 1;
              for (i = 0; i < 40u; i++) {
                int ch = srec_dbg_rd(cpu, olddata + 2u + i) & 0xFF;
                oldbuf[i] = (ch >= 32 && ch < 127) ? (char)ch : '.';
                if (!ch) break;
              }
              oldbuf[i] = 0;
              srec_logf("console-inject: slot=%x vt=%x olddata=%x old=\"%s\" "
                        "new=\"%s\" scratch=%x\n", (unsigned)slot, (unsigned)vt,
                        (unsigned)olddata, oldbuf, srec_console_cmd,
                        (unsigned)scratch);
              scratch = srec_put_guest_text(cpu, srec_console_cmd, n);
              if (vt >= 0x10000000u && vt < 0x20000000u && scratch) {
                char *m = (char *)cpu->mem;
                memcpy(m + slot + 4u, &scratch, 4u);
                srec_logf("console-inject: wrote %u bytes at %x, slot data now "
                          "%x\n", n, (unsigned)(scratch + 2u),
                          (unsigned)srec_dbg_rd(cpu, slot + 4u));
              } else {
                srec_logf("console-inject: SKIPPED (no vtable/scratch)\n");
              }
            }
            srec_logf("executestring #%u: console=%x cs=%x arg8=%x argC=%x\n",
                      n_exec, (unsigned)cpu->ecx, (unsigned)cs, (unsigned)a8,
                      (unsigned)ac);
            for (k = 0; k < 4u; k++) {
              uint32_t d = srec_dbg_rd(cpu, cs + 4u * k);
              char buf[81];
              unsigned i;
              if (d < 0x400000u || d >= 0x20000000u) {
                srec_logf("executestring: cs+%x = %x (not a pointer)\n",
                          4u * k, (unsigned)d);
                continue;
              }
              for (i = 0; i < 80u; i++) {
                int ch = srec_dbg_rd(cpu, d + i) & 0xFF;
                buf[i] = (ch == '\r') ? '|' : (ch == '\n') ? '/'
                       : (ch >= 32 && ch < 127) ? (char)ch : '.';
                if (!ch) break;
              }
              buf[i] = 0;
              srec_logf("executestring: cs+%x = %x \"%s\"\n", 4u * k,
                        (unsigned)d, buf);
            }

          } else if (pc == 0x10059720u && n_res < 4u) {
            n_res++;
            srec_logf("resolvesimple #%u: ret=%x arg4=%x arg8=%x\n", n_res,
                      (unsigned)srec_dbg_rd(cpu, cpu->esp),
                      (unsigned)srec_dbg_rd(cpu, cpu->esp + 4u),
                      (unsigned)srec_dbg_rd(cpu, cpu->esp + 8u));
          }
        }
        /* Application state of the Enclave front end (XRApp::OnRender entry
         * 0x409A70, `this` in ecx).  `app+0x408` is the app state enum, +0x64C /
         * +0x64D are the menu/console byte flags, +0x650 the console-visible
         * flag (see loader_state_analysis.md 3.1).  Logging on CHANGE shows how
         * the black screen relates to the state machine, which the 5 s frame
         * samples cannot. */
        if (pc == 0x409A70u) {
          static int last_state = -2;
          static unsigned n, logged;
          uint32_t app = cpu->ecx;
          int st = (int)srec_dbg_rd(cpu, app + 0x408u);
          n++;
          /* only trust the pointer if it is a guest heap object with a plausible
           * state; AppState logging must not turn into 85 lines/second */
          if (app >= 0x40000000u && app < 0x50000000u && st >= 0 && st <= 10 &&
              st != last_state && logged < 40u) {
            logged++;
            srec_logf("appstate: %d -> %d flags=%x,%x console=%x call=%u\n",
                      last_state, st,
                      (unsigned)(srec_dbg_rd(cpu, app + 0x64Cu) & 0xFF),
                      (unsigned)(srec_dbg_rd(cpu, app + 0x64Du) & 0xFF),
                      (unsigned)(srec_dbg_rd(cpu, app + 0x650u) & 0xFF),
                      (unsigned)n);
            last_state = st;
          }
        }
        /* Video path counters.  The device build does not link the port's Bink
         * shim, so the engine's 15 Bink imports bind to the *recompiled original
         * decoder* (binkw32 at 0x3000xxxx): that is the path the intro videos
         * will take unless the shim is linked (see
         * docs/evidence/video_path_analysis.md).  These counters show whether the
         * engine reaches the video container at all:
         *   0x10119A00 CreateFromDirectory  0x1011A460 AddVideo
         *   0x1011A1A0 BinkOpen body        0x1011AD70 BuildInto (frame loop) */
        {
          static unsigned c_scan, c_add, c_open, c_build;
          if (pc == 0x10119A00u) {
            if (c_scan++ < 2u)
              srec_logf("video: CreateFromDirectory #%u\n", c_scan);
          } else if (pc == 0x1011A460u) {
            if (c_add++ < 4u || (c_add % 120u) == 0u)
              srec_logf("video: AddVideo #%u\n", c_add);
          } else if (pc == 0x1011A1A0u) {
            if (c_open++ < 8u || (c_open % 120u) == 0u)
              srec_logf("video: BinkOpen body #%u\n", c_open);
          } else if (pc == 0x1011AD70u) {
            if (c_build++ < 8u || (c_build % 240u) == 0u)
              srec_logf("video: BuildInto #%u\n", c_build);
          }
        }
        /* ---- movie geometry / surface probes (video_decode round) ----------
         * `CTextureContainer_Video_Bink` takes the movie size from
         * BinkGetSummary, NOT from the HBINK handle, and creates its destination
         * CImage as pow2(Width) x pow2(Height) (GetTextureDesc 0x1011A700).  A
         * 1x1 destination therefore means the summary dwords at summary+0/+4
         * were 0, i.e. whatever answered BinkGetSummary filled the wrong
         * offsets.  These probes print every value on that path so the shim and
         * the recompiled decoder can be compared directly:
         *   0x1011A1A0 OpenVideo entry       0x1011A290 1st BinkOpen result
         *   0x1011A2C4 2nd BinkOpen result   0x1011A3A3 summary read
         *   0x1011A7C5 CImage::Create done   0x1011AEFE surface for the blit
         *   0x1011AFFE BinkCopyToBuffer done                              */
        {
          static unsigned n_ov, n_r1, n_r2, n_sum, n_img, n_surf, n_cp;
          static uint32_t last_hb;
          if (pc == 0x1011A1A0u) {
            uint32_t mv = cpu->ecx;
            if (n_ov < 12u || (n_ov % 120u) == 0u) {
              n_ov++;
              srec_logf("video: open movie=%x hbink=%x frames=%u name=%x "
                        "entry esp=%x ebp=%x\n",
                        (unsigned)mv, (unsigned)srec_dbg_rd(cpu, mv + 0x18u),
                        (unsigned)srec_dbg_rd(cpu, mv + 0x3cu),
                        (unsigned)srec_dbg_rd(cpu, mv + 8u),
                        (unsigned)cpu->esp, (unsigned)cpu->ebp);
            } else n_ov++;
          } else if (pc == 0x1011A290u) {
            if (n_r1++ < 8u) {
              uint32_t hb = cpu->eax;
              last_hb = hb;
              srec_logf("video: BinkOpen(0x104000) -> %x [hb+0]=%u [hb+4]=%u "
                        "[hb+8]=%u [hb+c]=%u [hb+14]=%u [hb+18]=%u\n",
                        (unsigned)hb, (unsigned)srec_dbg_rd(cpu, hb),
                        (unsigned)srec_dbg_rd(cpu, hb + 4u),
                        (unsigned)srec_dbg_rd(cpu, hb + 8u),
                        (unsigned)srec_dbg_rd(cpu, hb + 0xcu),
                        (unsigned)srec_dbg_rd(cpu, hb + 0x14u),
                        (unsigned)srec_dbg_rd(cpu, hb + 0x18u));
            }
          } else if (pc == 0x1011A2C4u) {
            if (n_r2++ < 8u) {
              uint32_t hb = cpu->eax;
              if (hb) last_hb = hb;
              srec_logf("video: BinkOpen(0x100000) -> %x (retry path) hb=%x\n",
                        (unsigned)cpu->eax, (unsigned)last_hb);
            }
          } else if (pc == 0x1011A3A3u) {
            uint32_t sum = cpu->esp + 0x30u;
            uint32_t hb = srec_dbg_rd(cpu, cpu->esi + 0x18u);
            if (n_sum++ < 8u)
              srec_logf("video: summary sum+0(w)=%u sum+4(h)=%u sum+c=%u "
                        "sum+10=%u sum+14=%u sum+18=%u sum+20(frames)=%u | "
                        "hb=%x hb{0,4,8,c,14,18,2bc,2c0}={%u,%u,%u,%u,%u,%u,%u,%u}\n",
                        (unsigned)srec_dbg_rd(cpu, sum),
                        (unsigned)srec_dbg_rd(cpu, sum + 4u),
                        (unsigned)srec_dbg_rd(cpu, sum + 0xcu),
                        (unsigned)srec_dbg_rd(cpu, sum + 0x10u),
                        (unsigned)srec_dbg_rd(cpu, sum + 0x14u),
                        (unsigned)srec_dbg_rd(cpu, sum + 0x18u),
                        (unsigned)srec_dbg_rd(cpu, sum + 0x20u),
                        (unsigned)hb,
                        (unsigned)srec_dbg_rd(cpu, hb),
                        (unsigned)srec_dbg_rd(cpu, hb + 4u),
                        (unsigned)srec_dbg_rd(cpu, hb + 8u),
                        (unsigned)srec_dbg_rd(cpu, hb + 0xcu),
                        (unsigned)srec_dbg_rd(cpu, hb + 0x14u),
                        (unsigned)srec_dbg_rd(cpu, hb + 0x18u),
                        (unsigned)srec_dbg_rd(cpu, hb + 0x2bcu),
                        (unsigned)srec_dbg_rd(cpu, hb + 0x2c0u));
          } else if (pc == 0x1011A7C5u) {
            uint32_t img = cpu->eax;
            if (n_img++ < 8u)
              srec_logf("video: CImage::Create -> %x img{w=%u h=%u pitch=%u "
                        "fmt=%u extra=%u}\n", (unsigned)img,
                        (unsigned)srec_dbg_rd(cpu, img + 0x10u),
                        (unsigned)srec_dbg_rd(cpu, img + 0x14u),
                        (unsigned)srec_dbg_rd(cpu, img + 0x18u),
                        (unsigned)srec_dbg_rd(cpu, img + 0x1cu),
                        (unsigned)srec_dbg_rd(cpu, img + 0x20u));
          } else if (pc == 0x1011AEFEu) {
            /* CORRECTED 2026-12-01 (2D surface blit round).
             *
             * 0x1011AEFB is `call [eax+0x18]` with this = [ebx] = [[ebp+0xc]]
             * (the CImage) -- see the translated block at 0x1011AEEE.  Its
             * RESULT in eax is the DESTINATION PIXEL BUFFER that the guest
             * pushes as BinkCopyToBuffer's 2nd argument at 0x1011AFF6; it is
             * NOT a descriptor.  The descriptor is the CImage object itself and
             * the guest reads height/pitch/format from it right after this
             * block:
             *   0x1011AF01 mov eax,[ebx]      0x1011AF0C mov edx,[eax+0x14] (height)
             *   0x1011AF03 mov ecx,[eax+0x1c] 0x1011AF09 mov edi,[eax+0x18] (pitch)
             *   ... 0x1011AFF8 call [0x1011c5ec] = BinkCopyToBuffer
             * The old probe read eax+0x14/+0x18/+0x1c, i.e. three dwords of the
             * pixel buffer, and printed them as "h/pitch/fmt": that is exactly
             * the garbage line (0x1F2C14A4/0x2226B065/0x1B1F1063 on the phone,
             * 0xFF0000xx on the host) that made the blit look broken.  The
             * actual blit args were always sane (bink shim logs dest h=512
             * pitch=4096 for the 1024x512 movie destination). */
            uint32_t parg = srec_dbg_rd(cpu, cpu->ebp + 0x0cu);
            uint32_t img = srec_dbg_rd(cpu, parg);
            uint32_t h = srec_dbg_rd(cpu, img + 0x14u);
            uint32_t pitch = srec_dbg_rd(cpu, img + 0x18u);
            uint32_t fmt = srec_dbg_rd(cpu, img + 0x1cu);
            uint32_t dest = cpu->eax;
            if (n_surf++ == 0u)
              srec_logf("surface-gate: pre-registered: (a) violations on the "
                        "descriptor => layout/offset mismatch in the blit shim; "
                        "(b) descriptor sane while the pre-fix line was garbage "
                        "=> wrong base object (this run); (c) control counts 0 "
                        "=> VOID run, no conclusion\n");
            if (n_surf < 8u)
              srec_logf("video: blit surface img=%x dest=%x h(destheight)=%u "
                        "pitch=%u fmt=%u\n", (unsigned)img, (unsigned)dest,
                        (unsigned)h, (unsigned)pitch, (unsigned)fmt);
            srec_sg_descriptor("video:blit-surface", pc, img, h, pitch, fmt);
            srec_sg_buffer("video:blit-surface", pc, dest);
          } else if (pc == 0x1011AFFEu) {
            /* right after BinkCopyToBuffer: the authoritative destination size
             * is in the shim/decoder log line (height/pitch), so only count the
             * rate here (esi is not the movie record at this block).
             * The 3rd copy also prints the positive controls for this run: a
             * zero in any of them means the instrument was never exercised and
             * the run is void (not "no violations"). */
            if (n_cp < 8u || (n_cp % 240u) == 0u) {
              n_cp++;
              srec_logf("video: copy done #%u\n", (unsigned)n_cp);
            } else n_cp++;
            if (n_cp == 3u)
              srec_logf("surface-gate: control frames=%u blit=%u copy=%u "
                        "(all nonzero => run valid)\n", srec_frame_count,
                        (unsigned)n_surf, (unsigned)n_cp);
          }
        }
        /* ---- recompiled binkw32 (the device path) -------------------------
         * The APK does not link port/video, so on the phone every Bink import
         * is the recompiled original decoder.  These probes name what it was
         * asked to open and which error string it published, so a failed
         * BinkOpen (the engine then throws "BinkOpen failed on %s",
         * MTextureContainerBink.cpp:699) can be attributed. */
        {
          static unsigned n_bo, n_err, n_io;
          if (pc == 0x30012380u) {
            if (n_bo++ < 8u) {
              char nm[128];
              uint32_t p = load32(cpu, cpu->esp + 4u);
              unsigned i;
              for (i = 0; i < sizeof nm - 1u; i++) {
                int ch = (p + i < cpu->mem_size) ? load8(cpu, p + i) & 0xFF : 0;
                nm[i] = (ch >= 32 && ch < 127) ? (char)ch : '.';
                if (!ch) break;
              }
              nm[i] = 0;
              srec_logf("binkw32: BinkOpen(\"%s\", flags=%x) #%u\n", nm,
                        (unsigned)load32(cpu, cpu->esp + 8u), n_bo);
            }
          } else if (pc == 0x30011C30u) {      /* BinkSetError(const char*) */
            if (n_err++ < 12u) {
              char nm[160];
              uint32_t p = load32(cpu, cpu->esp + 4u);
              unsigned i;
              for (i = 0; i < sizeof nm - 1u; i++) {
                int ch = (p + i < cpu->mem_size) ? load8(cpu, p + i) & 0xFF : 0;
                nm[i] = (ch >= 32 && ch < 127) ? (char)ch : '.';
                if (!ch) break;
              }
              nm[i] = 0;
              srec_logf("binkw32: BinkSetError(\"%s\")\n", nm);
            }
          } else if (pc == 0x101197C0u) {      /* engine BinkSetIO callback */
            if (n_io++ < 12u)
              srec_logf("video: bink IO cb op=%u arg1=%x arg2=%x arg3=%x\n",
                        (unsigned)load32(cpu, cpu->esp + 4u),
                        (unsigned)load32(cpu, cpu->esp + 8u),
                        (unsigned)load32(cpu, cpu->esp + 0xcu),
                        (unsigned)load32(cpu, cpu->esp + 0x10u));
          } else if (pc == 0x3001245Fu) {      /* BinkOpen: header magic test */
            static unsigned n_magic;
            if (n_magic++ < 8u)
              srec_logf("binkw32: header magic=%x (want 'BIKf'..'BIKi' = "
                        "0x664b4942/0x674b4942/0x684b4942/0x694b4942), "
                        "hdr+0x4(size)=%u hdr+0x8(frames)=%u hdr+0x14(w)=%u "
                        "hdr+0x18(h)=%u hdr+0x1c(fps)=%u\n",
                        (unsigned)load32(cpu, cpu->esp + 0x20u),
                        (unsigned)load32(cpu, cpu->esp + 0x24u),
                        (unsigned)load32(cpu, cpu->esp + 0x28u),
                        (unsigned)load32(cpu, cpu->esp + 0x34u),
                        (unsigned)load32(cpu, cpu->esp + 0x38u),
                        (unsigned)load32(cpu, cpu->esp + 0x3cu));
          } else if (pc == 0x3001248Au) {      /* magic rejected -> error exit */
            static unsigned n_badmagic;
            if (n_badmagic++ < 8u)
              srec_logf("binkw32: REJECTED header magic - BinkOpen returns 0\n");
          } else if (pc == 0x3001248Fu) {      /* header+0xc (file size) test */
            static unsigned n_hdr;
            if (n_hdr++ < 8u)
              srec_logf("binkw32: header+0xc=%u header{frames=%u w=%u h=%u} "
                        "esp=%x\n",
                        (unsigned)load32(cpu, cpu->esp + 0x2cu),
                        (unsigned)load32(cpu, cpu->esp + 0x28u),
                        (unsigned)load32(cpu, cpu->esp + 0x34u),
                        (unsigned)load32(cpu, cpu->esp + 0x38u),
                        (unsigned)cpu->esp);
          }
        }
        /* ---- video failure diagnostics ----------------------------------------
         * OpenVideo (MSystem 0x1011A1A0) throws a CErr at MTextureContainerBink
         * .cpp:699 when both BinkOpen attempts left movie->hbink == 0.  That
         * throw IS the engine's designed error path (the caller catches it), so
         * it must not be intercepted here -- the fix is to make BinkOpen
         * succeed.  Log the failure together with the frame it happened in
         * (measured: frame base at [esp+8], return address at [fb+4]). */
        if (pc == 0x1011A2C4u && srec_dbg_rd(cpu, cpu->esi + 0x18u) == 0) {
          static unsigned n_fail;
          if (n_fail++ < 4u) {
            uint32_t F = cpu->esp;
            uint32_t fb = srec_dbg_rd(cpu, F + 8u);
            srec_logf("video: BinkOpen FAILED for movie=%x (both attempts) - "
                      "the engine will throw MTextureContainerBink.cpp:699 "
                      "from caller %x\n", (unsigned)cpu->esi,
                      (unsigned)srec_dbg_rd(cpu, fb + 4u));
          }
        }
        if (pc == 0x1A0048F0u) {   /* pageflip caller: the guest return address names it */
          static unsigned n;
          if (n < 8u) {
            srec_logf("pageflip caller #%u: ret=%x thread=%u esp=%x\n", n,
                      (unsigned)load32(cpu, cpu->esp), srec_current_thread,
                      (unsigned)cpu->esp);
            n++;
          }
        }
        /* MSVC C++ rethrow resolution inside __CxxFrameHandler (MSystem
         * 0x100EB7AE).  A `throw;` arrives as RaiseException{0xE06D7363, 3,
         * {magic,0,0}} -- info[2]==0 is the rethrow marker -- and the CRT then
         * substitutes the record kept in its per-thread data before matching.
         * These probes name the branch that decides the outcome for each frame:
         *   0x100EB7F6 see info[2]==0        0x100EB801 current exception == 0
         *   0x100EB830 validation failed     0x100EB835 validation passed
         *   0x100EB84E fatal (record is a rethrow too)
         *   0x100EB880 try-block lookup      0x100EB8A2 lookup result
         *   0x100EB8C9 type match call       0x100EB8D1 type match result
         *   0x100EB8EF catch found           0x100EB913/0x100EB921 no catch
         */
        if (pc == 0x100EB7F6u || pc == 0x100EB801u || pc == 0x100EB830u ||
            pc == 0x100EB835u || pc == 0x100EB84Eu || pc == 0x100EB880u ||
            pc == 0x100EB8A2u || pc == 0x100EB8C9u || pc == 0x100EB8D1u ||
            pc == 0x100EB8EFu || pc == 0x100EB913u || pc == 0x100EB921u) {
          static unsigned n;
          if (n < 400u) {
            uint32_t esi = cpu->esi;
            n++;
            srec_logf("CXXFH %x esi=%x rec=[%x %x %x %x] nargs=%x "
                      "eax=%x ptd6c=%x ptd70=%x cur=%u\n",
                      (unsigned)pc, (unsigned)esi,
                      (unsigned)srec_dbg_rd(cpu, esi),
                      (unsigned)srec_dbg_rd(cpu, esi + 0x14u),
                      (unsigned)srec_dbg_rd(cpu, esi + 0x18u),
                      (unsigned)srec_dbg_rd(cpu, esi + 0x1cu),
                      (unsigned)srec_dbg_rd(cpu, esi + 0x10u),
                      (unsigned)cpu->eax,
                      (unsigned)srec_dbg_rd(cpu, cpu->eax + 0x6cu),
                      (unsigned)srec_dbg_rd(cpu, cpu->eax + 0x70u),
                      srec_current_thread);
          }
        }
        if (srec_frame_count == 2u) {
          /* exactly two frames are presented and then the run goes quiet: follow the
           * blocks that follow the last flip, on every thread */
          static unsigned after;
          if (after < 6000u) {
            if ((after % 20u) == 0u)
              srec_logf("postflip: thread=%u pc=%x esp=%x eax=%x ecx=%x\n",
                        srec_current_thread, (unsigned)pc, (unsigned)cpu->esp,
                        (unsigned)cpu->eax, (unsigned)cpu->ecx);
            after++;
          }
        }
        if (th == 0 && (++hb_blocks % 400000ull) == 0ull) {
#if SREC_HEAVY_DIAG
          srec_logf("shadow depth=%u\n", srec_shadow_depth());
          srec_shadow_dump("main");
          srec_logf("main trail:");
          for (unsigned i = 0; i < 12; i++)
            srec_logf(" %x", (unsigned)trail[0][(trail_pos[0] + i) % 12u]);
          srec_logf(" (esp=%x) in_thunk:", (unsigned)cpu->esp);
          for (unsigned t = 0; t < 8u; t++)
            if (g_in_thunk[t])
              srec_logf(" t%u=%s", t, thunk_name(g_in_thunk[t]));
          srec_logf("\n");
#endif
        }
      }
#ifndef SREC_SERIALISE_GUEST
#define SREC_SERIALISE_GUEST 0
#endif
      srec_cur_pc[tid] = pc;
      srec_cur_cpu[tid] = cpu;
#if SREC_HEAVY_DIAG
      if (pc == 0x10061720u) g_path_count++;
#endif
#if SREC_HEAVY_DIAG
      {
        /* every block after flip: bounded, unfiltered trace of the post-flip sequence */
        static unsigned long long after2;
        if (srec_frame_count >= 2u && after2 < 400000ull) {
          if (after2 < 200000ull)
            srec_logf("B %u %x esp=%x\n", cpu->tid, (unsigned)pc,
                      (unsigned)cpu->esp);
          after2++;
        }
      }
#endif
      if (pc == 0x10004691u) {   /* string walk check: is one compare running away? */
        g_walk_count++;
        static uint32_t last_a, last_b;
        static unsigned same;
        uint32_t a = cpu->ecx, b = cpu->edx;
        if (a == last_a && b == last_b) same++;
        else {
          if (same > 2000u) srec_logf("walk: previous pair repeated %u times\n", same);
          last_a = a; last_b = b; same = 0;
        }
        if (same == 600u) {
          char buf[33];
          uint32_t i, nul_a = 0xFFFFFFFFu, nul_b = 0xFFFFFFFFu;
          for (i = 0; i < 65536u && a + i < cpu->mem_size; i++)
            if (load8(cpu, a + i) == 0) { nul_a = i; break; }
          for (i = 0; i < 65536u && b + i < cpu->mem_size; i++)
            if (load8(cpu, b + i) == 0) { nul_b = i; break; }
          for (i = 0; i < 32u; i++) {
            int ch = (a + i < cpu->mem_size) ? load8(cpu, a + i) : 0;
            buf[i] = (char)((ch >= 0x20 && ch < 0x7F) ? ch : '.');
          }
          buf[32] = 0;
          srec_logf("walk: a=%x b=%x repeat=%u nul_a=%u nul_b=%u text=\"%s\"\n",
                    (unsigned)a, (unsigned)b, same, (unsigned)nul_a,
                    (unsigned)nul_b, buf);
        }
      }
#if SREC_SERIALISE_GUEST
      {
        /* one guest block at a time: shared guest state is then touched by one thread only */
        static volatile int guest_lock;
        while (__sync_lock_test_and_set(&guest_lock, 1)) { }
        pf_t1 = srec_perf_pre_hit(pc, tid, pf_t0);
        hit(cpu);
        srec_perf_post_hit(tid, pf_t1);
        __sync_lock_release(&guest_lock);
      }
#else
      pf_t1 = srec_perf_pre_hit(pc, tid, pf_t0);
      hit(cpu);
      srec_perf_post_hit(tid, pf_t1);
#endif
      /* perf-agent (task-14): BLOCK CHAIN.  A generated block ends by writing
       * cpu->pc and returning; the dispatcher then re-ran its whole per-block
       * body (checks, probes, trail, hash lookup) for the next block, which
       * sampling put at ~29% of the clean world frame.  Here the next block is
       * looked up and called directly, and the chain keeps going as long as
       * the target is an ordinary generated block.  Anything that belongs to
       * the dispatcher -- a probe/functional address (srec_special_pc), an HLE
       * entry (g_hle_bits), an import thunk range, a null/host-sentinel pc, a
       * halt, tracing/vclock/hot-probe/heap-watch mode, or a lookup miss --
       * breaks out and the outer loop handles it exactly as before.  All
       * direct jumps, fallthroughs, conditional branches, calls and returns
       * benefit without any translator change. */
      if (!chain_blocked) {
        int rec_on = (!g_rec_dumped && tid == 0u);
        for (;;) {
          uint32_t npc = cpu->pc;
          fn_t nf;
          if (cpu->halt) break;
          if (npc < 0x1000u) break;                 /* null pc / host sentinel */
          if (npc - 0xE00000u < 0x00110000u) break; /* import/ext thunk range */
          /* probes, functional hooks and HLE entry points (HLE pcs are in
           * g_special_pcs; the page bitmap is only used by the dispatcher) */
          if (srec_special_pc(npc)) break;
          nf = srec_lookup_fast(npc);
          if (!nf) break;                           /* unmapped: dispatcher reports */
          /* per-block diagnostics kept for crash trails and the frame-600 ring */
          { unsigned k = my_ttr & (SREC_TTR - 1u);
            srec_last_guest_pc = npc;
            srec_last_guest_esp = cpu->esp;
            g_ttr_pc[tid][k] = npc;
            g_ttr_esp[tid][k] = cpu->esp;
            my_ttr++;
            g_ttr_pos[tid] = my_ttr;
            srec_cur_pc[tid] = npc; }
          if (rec_on) {
            g_rec[g_rec_pos & (SREC_REC_N - 1u)] = npc;
            g_rec_pos++;
          }
          /* livelock check every 32nd chained block (same globals as the
           * dispatcher's check; a chain can spin on a direct self-loop). */
          if ((my_ttr & 31u) == 0u) {
            if (npc == g_spin_pc && cpu->esp == g_spin_esp) {
              if (++g_spin_count > srec_spin_limit) {
                srec_logf("livelock: block %x spinning with unchanged stack\n",
                          (unsigned)npc);
                srec_set_halt(cpu, "livelock");
                break;
              }
            } else {
              g_spin_pc = npc;
              g_spin_esp = cpu->esp;
              g_spin_count = 0;
            }
          }
#ifdef SREC_PERF_BUILD
          if (srec_perf_on) srec_perf_blk[tid]++;
#endif
          nf(cpu);
        }
      }
    }
  }
}

void srec_entry(cpu_t *cpu) {
  srec_hle_init();
  g_cpu = cpu;
  srec_guest_mem = cpu->mem;
  srec_guest_mem_size = cpu->mem_size;
  srec_dispatch(cpu);
}

void srec_run_module(cpu_t *cpu, uint32_t guest_entry) {
  cpu->pc = guest_entry;
  srec_dispatch(cpu);
}

/* ---------------------------------------------------------- misc helpers */
void srec_cpuid(cpu_t *c) {
  /* Report a Pentium-III class CPU: the game only reads vendor/family for
     feature detection and timing heuristics. */
  switch (c->eax) {
    case 0: /* vendor id "GenuineIntel" */
      c->eax = 3;
      c->ebx = 0x756E6547; /* Genu */
      c->edx = 0x49656E69; /* ineI */
      c->ecx = 0x6C65746E; /* ntel */
      break;
    case 1: /* family/model/stepping + feature bits */
      c->eax = 0x000006B1;
      c->ebx = 0;
      c->ecx = 0;
      c->edx = 0x0083FBFF; /* FPU, TSC, MMX, SSE, CMOV... */
      break;
    default:
      c->eax = c->ebx = c->ecx = c->edx = 0;
      break;
  }
}


/* --------------------------------------------------------- shadow call stack
 * Guest `call`/`ret` are macro-level events, so the runtime can record the chain of return
 * addresses cheaply.  A dump answers "who called into this loop?" without a custom probe.
 */
/* One chain per guest thread: sharing one array made the reported depth the sum of all
 * threads, which looked like runaway recursion.  The arrays are declared in
 * srec.h; srec_shadow_push/pop are static inline there (perf-agent) because
 * they run on every guest call/ret. */
uint32_t srec_shadow_ring[SREC_SHADOW_THREADS][SREC_SHADOW_MAX];
unsigned srec_shadow_len[SREC_SHADOW_THREADS];

static unsigned shadow_slot(void) { return srec_current_thread & (SREC_SHADOW_THREADS - 1u); }
unsigned srec_shadow_depth(void) { return srec_shadow_len[shadow_slot()]; }

void srec_shadow_dump(const char *why) {
  unsigned t = shadow_slot();
  unsigned n = srec_shadow_len[t] < SREC_SHADOW_MAX ? srec_shadow_len[t] : SREC_SHADOW_MAX;
  srec_logf("guest call stack (%s, thread %u, depth %u) outer->inner\n",
            why, t, srec_shadow_len[t]);
  /* whole chain, eight per line: a throw happens deep inside the engine and the
   * interesting callers are usually in the middle, which the old outer/inner
   * summary skipped */
  for (unsigned i = 0; i < n; i += 8u) {
    srec_logf("shadow: #%u:", i);
    for (unsigned j = i; j < i + 8u && j < n; j++)
      srec_logf(" %x", (unsigned)srec_shadow_ring[t][j]);
    srec_logf("\n");
  }
}

/* Per-thread shadow call stack for the loading-stall probe: a PC alone says which
 * poll loop a thread is in, its return chain says who called into that loop.  The
 * addresses are guest return addresses: map each to the generated block comment
 * "/* guest 0x..." in port/srec/out_arm64/*.c.  SREC_SHADOW_MAX bounds the depth,
 * so the outermost frames of a deep call may be missing. */
void srec_thread_stacks(void) {
  for (unsigned t = 0; t < SREC_SHADOW_THREADS; t++) {
    unsigned depth = srec_shadow_len[t];
    unsigned n = depth < SREC_SHADOW_MAX ? depth : SREC_SHADOW_MAX;
    if (!depth && !srec_cur_pc[t]) continue;
    if (n == 0) {
      srec_logf("stack: thread %u pc=%x depth=%u\n", t,
                (unsigned)srec_cur_pc[t], depth);
      continue;
    }
    srec_logf("stack: thread %u pc=%x depth=%u frames:", t,
              (unsigned)srec_cur_pc[t], depth);
    for (unsigned i = 0; i + 8 <= n; i += 8u)
      srec_logf(" %x %x %x %x %x %x %x %x", (unsigned)srec_shadow_ring[t][i],
                (unsigned)srec_shadow_ring[t][i + 1], (unsigned)srec_shadow_ring[t][i + 2],
                (unsigned)srec_shadow_ring[t][i + 3], (unsigned)srec_shadow_ring[t][i + 4],
                (unsigned)srec_shadow_ring[t][i + 5], (unsigned)srec_shadow_ring[t][i + 6],
                (unsigned)srec_shadow_ring[t][i + 7]);
    {
      unsigned i = (n / 8u) * 8u;
      if (i < n) {
        srec_logf(" tail:");
        for (; i < n; i++) srec_logf(" %x", (unsigned)srec_shadow_ring[t][i]);
      }
    }
    srec_logf("\n");
  }
}

void srec_rdtsc(cpu_t *c) {
  /* A real TSC counts clock cycles (~3 GHz) and advances by tens of ticks per
   * instruction, so two consecutive reads never coincide.  The nanosecond clock alone does
   * collide, which made the engine's start-up calibration read a frequency of zero and its
   * sound thread spin on a NaN comparison for ever. */
  static uint64_t calls;
  uint64_t ns = srec_os_ticks();
  uint64_t t = ns * 3u + (calls++ * 64u);
  c->eax = (uint32_t)t;
  c->edx = (uint32_t)(t >> 32);
}

/* EFLAGS bits mirrored by the runtime */
uint32_t srec_pushf(cpu_t *c) {
  uint32_t v = 0x2u;                       /* bit 1 is always set */
  v |= c->cf & 1u;
  v |= (c->pf & 1u) << 2;
  v |= (c->af & 1u) << 4;
  v |= (c->zf & 1u) << 6;
  v |= (c->sf & 1u) << 7;
  v |= (c->df & 1u) << 10;
  v |= (c->of & 1u) << 11;
  v |= 0x00003000u;                        /* IOPL 3 */
  v |= 0x00000200u;                        /* IF */
  return v;
}

void srec_popf(cpu_t *c, uint32_t v) {
  c->cf = v & 1u;
  c->pf = (v >> 2) & 1u;
  c->af = (v >> 4) & 1u;
  c->zf = (v >> 6) & 1u;
  c->sf = (v >> 7) & 1u;
  c->df = (v >> 10) & 1u;
  c->of = (v >> 11) & 1u;
}

void srec_flag_op(cpu_t *c, int op) {
  switch (op) {
    case 0: c->df = 0; break;             /* cld */
    case 1: c->df = 1; break;             /* std */
    case 2: c->cf = 0; break;             /* clc */
    case 3: c->cf = 1; break;             /* stc */
    case 4: c->cf = !c->cf; break;        /* cmc */
    default: break;                       /* cli/sti: no interrupt model */
  }
}

/* Resolve a thunk address to "dll!name" for tracing. */
static const char *thunk_name(uint32_t pc) {
  for (unsigned d = 0; d < g_import_table_count; d++) {
    const srec_import_table *t = &g_import_tables[d];
    for (unsigned i = 0; i < t->count; i++) {
      if (SREC_THUNK_LO + (uint32_t)t->descs[i].thunk * SREC_THUNK_STRIDE == pc) {
        static char buf[96];
        const char *nm = t->descs[i].name;
        unsigned k = 0;
        for (const char *s = t->dll; *s && k < 24; s++) buf[k++] = *s;
        buf[k++] = '!';
        if (nm) {
          for (const char *s = nm; *s && k < 92; s++) buf[k++] = *s;
        } else {
          /* ordinal import: the descriptor carries no name */
          const char *o = "ord#";
          for (const char *s = o; *s && k < 92; s++) buf[k++] = *s;
          unsigned ord = t->descs[i].ordinal, dig[6], n = 0;
          do { dig[n++] = ord % 10; ord /= 10; } while (ord && n < 6);
          while (n && k < 92) buf[k++] = (char)('0' + dig[--n]);
        }
        buf[k] = 0;
        return buf;
      }
    }
  }
  return "?";
}


static int cpu_trace_wanted(void) { return srec_trace != 0; }
