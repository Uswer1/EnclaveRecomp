/* Android platform layer for the recompiled Enclave port.
 *
 * Provides everything the portable runtime needs from the OS:
 *   - a 2 GiB guest address window (mmap, lazily committed),
 *   - logging to logcat,
 *   - file access rooted at the app's external files directory,
 *   - a monotonic clock,
 *   - the guest entry point called from the JNI thread.
 *
 * The recompiled game modules, the PE loader, the Win32 shim and the JIT-free
 * dispatch table are the same C sources the Windows harness uses; only this file
 * and the Java/Kotlin activity differ.
 */
#include <jni.h>
#include <android/log.h>
#include <sys/mman.h>
#include <time.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "srec.h"
#include "loader.h"
#include "imports_gen.h"
#include "win32.h"
#include "win32_internal.h"
#include "win_gl_ext.h"
#include "gl_compat.h"

#define TAG "EnclavePort"
#define GUEST_MEM_SIZE 0x80000000u          /* 2 GiB of guest address space */
#define GUEST_STACK_TOP 0x70000000u
#define GUEST_HEAP_BASE 0x40000000u
#define GUEST_HEAP_SIZE 0x10000000u
#define TEB_BASE 0x00003000u

static char g_root[512];
int srec_hack_stage3;   /* host-parity diagnostic: force the P3NewGame gate */

/* ------------------------------------------------------------- platform */
void srec_os_write(const char *s, size_t n) {
  __android_log_write(ANDROID_LOG_INFO, TAG, s);
}

void *srec_os_alloc(size_t n) {
  void *p = mmap(NULL, n, PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
  return p == MAP_FAILED ? NULL : p;
}

uint64_t srec_os_ticks(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* --------------------------------------------------------- guest memory */
static cpu_t *new_cpu(void) {
  cpu_t *c = (cpu_t *)srec_os_alloc(sizeof(cpu_t));
  if (!c) return NULL;
  memset(c, 0, sizeof(*c));
  c->mem_size = GUEST_MEM_SIZE;
  c->mem_lim4 = c->mem_size - 4u;
  c->mem_lim2 = c->mem_size - 2u;
  c->mem = (uint8_t *)srec_os_alloc(GUEST_MEM_SIZE);
  if (!c->mem) return NULL;
  c->esp = GUEST_STACK_TOP - 0x10000u;
  c->ebp = c->esp;
  c->fs_base = TEB_BASE;
  c->gs_base = 0;
  /* Windows' loader starts every thread with TEB->ExceptionList = END_OF_CHAIN
   * (0xFFFFFFFF).  The guest's outermost __try pushes that value as its "next",
   * so a zeroed TEB makes the end of the chain look like a corrupt pointer 0. */
  *(uint32_t *)(c->mem + TEB_BASE) = 0xFFFFFFFFu;
  x87_init(&c->fpu);
  c->fpu.fcw = 0x037F;
  return c;
}

/* ---------------------------------------------------------------- files
 * The game asks for paths like "Sbz1\\Worlds\\X.xw"; they are served from the
 * app's private data directory, where the installer step unpacks the assets.
 */
static int android_read_file(const char *name, const uint8_t **data,
                             uint32_t *size, void *user) {
  (void)user;
  char path[1024];
  snprintf(path, sizeof path, "%s/%s", g_root, name);
  for (char *p = path; *p; p++) {
    if (*p == '\\') *p = '/';
  }
  FILE *f = fopen(path, "rb");
  if (!f) {
    /* engine DLLs live in the Sbz1 data directory */
    snprintf(path, sizeof path, "%s/Sbz1/%s", g_root, name);
    f = fopen(path, "rb");
    if (!f) return -1;
  }
  fseek(f, 0, SEEK_END);
  long n = ftell(f);
  fseek(f, 0, SEEK_SET);
  uint8_t *buf = (uint8_t *)srec_os_alloc((size_t)n);
  if (!buf) { fclose(f); return -1; }
  size_t got = fread(buf, 1, (size_t)n, f);
  fclose(f);
  *data = buf;
  *size = (uint32_t)got;
  return got == (size_t)n ? 0 : -1;
}

/* -------------------------------------------------------- guest -> host */
static uint32_t android_guest_call(cpu_t *cpu, uint32_t guest_fn,
                                   const uint32_t *args, unsigned nargs) {
  uint32_t saved_esp = cpu->esp, saved_pc = cpu->pc;
  uint32_t sp = cpu->esp;
  for (unsigned i = 0; i < nargs; i++) { sp -= 4; store32(cpu, sp, args[i]); }
  sp -= 4;
  store32(cpu, sp, SREC_HOST_SENTINEL);
  cpu->esp = sp;
  cpu->pc = guest_fn;
  srec_dispatch(cpu);
  /* "host-sentinel" is the normal end of every host-initiated call; anything
   * else means the guest really stopped inside it (unmapped code, null pc, a
   * failed unwind).  Clearing those silently turned a fatal engine error into
   * "keep going in a corrupt state", which is how a C++ throw used to vanish. */
  if (cpu->halt && srec_halt_reason &&
      strcmp(srec_halt_reason, "host-sentinel") != 0)
    __android_log_print(ANDROID_LOG_WARN, TAG,
                        "guest call to 0x%x halted inside (pc=0x%x reason=%s)",
                        (unsigned)guest_fn, (unsigned)cpu->pc,
                        srec_halt_reason);
  uint32_t result = cpu->eax;
  cpu->esp = saved_esp;
  cpu->pc = saved_pc;
  cpu->halt = 0;
  return result;
}

/* Guest threads share the guest address space, but they must NOT share the TEB.
 * The TEB holds the exception-registration chain at fs:[0] and every guest
 * __try pushes a node onto it, so with one shared TEB a worker's registration
 * stays linked while the main thread throws.  The device log showed exactly
 * that: a throw on the main stack (esp=0x6ffee218) walked a frame at
 * 0x6fb93d34, which lies in a worker's stack range (workers start at
 * 0x6fc00000 and grow down), so the engine's __CxxFrameHandler was handed a
 * frame that was not its own, read a foreign FuncInfo and jumped to pc=0.
 *
 * Windows gives every thread its own TEB; so does this.  The same number also
 * separates the per-thread SEH scratch slots, which are indexed by cpu->tid
 * (without it every Android guest thread had tid 0 and they shared slots). */
static void android_thread_body(cpu_t *parent, uint32_t start, uint32_t param) {
  static unsigned thread_ids;            /* main thread is 0, workers 1..N */
  cpu_t *t = (cpu_t *)srec_os_alloc(sizeof(cpu_t));
  if (!t) return;
  memcpy(t, parent, sizeof(cpu_t));
  { /* Disjoint 2 MB stacks below the main thread's stack.  The old formula
     * (GUEST_STACK_TOP - 0x400000 - (param*7919 & 0xFFFFF)) put the workers
     * only a hash apart; the host had the same design with ~0x700 bytes
     * between the threads, and the sound-streaming thread's SEH/return slots
     * were overwritten by the other thread's frames (the spawn crash). */
    static unsigned thread_slot;
    unsigned slot = __sync_fetch_and_add(&thread_slot, 1u);
    t->esp = 0x6f000000u - slot * 0x200000u - 0x1000u;
  }
  t->halt = 0;
  {
    extern void srec_set_thread_tid(unsigned, unsigned);
    srec_current_thread = 1u + __sync_fetch_and_add(&thread_ids, 1u);
    t->tid = srec_current_thread;
    srec_set_thread_tid(srec_current_thread, os_thread_self_id());
  }
  {
    uint32_t teb = TEB_BASE + 0x1000u * (1u + (t->tid & 7u));
    if (teb + 0x1000u < t->mem_size) {
      memcpy(t->mem + teb, t->mem + TEB_BASE, 0x1000u);
      *(uint32_t *)(t->mem + teb) = 0xFFFFFFFFu;  /* fs:[0]: empty chain */
      t->fs_base = teb;
    } else {
      __android_log_print(ANDROID_LOG_ERROR, TAG,
                          "thread %u: TEB 0x%x outside guest memory",
                          (unsigned)t->tid, (unsigned)teb);
    }
  }
  __android_log_print(ANDROID_LOG_INFO, TAG,
                      "guest thread %u start: entry=0x%x param=0x%x teb=0x%x",
                      (unsigned)t->tid, (unsigned)start, (unsigned)param,
                      (unsigned)t->fs_base);
  uint32_t args[1] = { param };
  android_guest_call(t, start, args, 1);
  __android_log_print(ANDROID_LOG_INFO, TAG,
                      "guest thread %u finished: halt=%d reason=%s pc=0x%x",
                      (unsigned)t->tid, (int)t->halt, srec_halt_reason,
                      (unsigned)t->pc);
}

/* ------------------------------------------------------------------ JNI */
static int g_running;

JNIEXPORT jboolean JNICALL
Java_org_enclave_port_EnclaveNative_start(JNIEnv *env, jclass cls, jstring root) {
  (void)cls;
  const char *r = (*env)->GetStringUTFChars(env, root, NULL);
  snprintf(g_root, sizeof g_root, "%s", r);
  (*env)->ReleaseStringUTFChars(env, root, r);
  __android_log_print(ANDROID_LOG_INFO, TAG, "asset root: %s", g_root);

  /* Per-block diagnostic probes (the dispatcher's pc-indexed probe chains).
   * Off by default: they were the dominant cost of the old runtime (host A/B:
   * Iellon 1.8 -> 22 fps).  Touch files/srec_hot_probes (the app files dir is
   * the parent of the game root) for a diagnostic run; the functional
   * console-inject / cg-menu-fix / start-fix hooks are kept either way. */
  {
    extern int srec_hot_probes;
    char mp[700];
    FILE *mf;
    snprintf(mp, sizeof mp, "%s/../srec_hot_probes", g_root);
    mf = fopen(mp, "rb");
    if (!mf) {
      snprintf(mp, sizeof mp, "%s/srec_hot_probes", g_root);
      mf = fopen(mp, "rb");
    }
    if (mf) {
      fclose(mf);
      srec_hot_probes = 1;
      __android_log_print(ANDROID_LOG_INFO, TAG,
                          "hot probes: marker srec_hot_probes -> ON");
    } else {
      srec_hot_probes = 0;
    }
  }
  /* DirectSound call trace (win_dsound_head.c): 95 % of the in-game logcat
   * and a real per-call cost now that the world is fast.  Off by default;
   * files/srec_dsound_trace turns it on for an audio-path audit. */
  {
    extern int win32_dsound_trace;
    char mp[700];
    FILE *mf;
    snprintf(mp, sizeof mp, "%s/../srec_dsound_trace", g_root);
    mf = fopen(mp, "rb");
    if (!mf) {
      snprintf(mp, sizeof mp, "%s/srec_dsound_trace", g_root);
      mf = fopen(mp, "rb");
    }
    if (mf) {
      fclose(mf);
      win32_dsound_trace = 1;
      __android_log_print(ANDROID_LOG_INFO, TAG,
                          "dsound trace: marker srec_dsound_trace -> ON");
    } else {
      win32_dsound_trace = 0;
    }
  }
  /* perf-agent (task-14): 240-frame debug block in win_gdi32.c (heap validate /
   * heap report / watchdog / thread samples / 256 MB console-heap scan) plus the
   * every-100k-allocs heap report: diagnostic only, 0.4-0.6 s pauses on the
   * phone.  Off by default; touch files/srec_frame_diag for a diagnostic run
   * (fault-time heap validation stays on regardless). */
  {
    extern int srec_frame_diag;
    char mp[700];
    FILE *mf;
    snprintf(mp, sizeof mp, "%s/../srec_frame_diag", g_root);
    mf = fopen(mp, "rb");
    if (!mf) {
      snprintf(mp, sizeof mp, "%s/srec_frame_diag", g_root);
      mf = fopen(mp, "rb");
    }
    if (mf) {
      fclose(mf);
      srec_frame_diag = 1;
      __android_log_print(ANDROID_LOG_INFO, TAG,
                          "frame-diag: marker srec_frame_diag -> ON");
    } else {
      srec_frame_diag = 0;
    }
  }
  /* perf-agent (task-14): safety/A-B switches for the block chain and the GL
   * client-array fast path (both ON by default; markers files/srec_no_chain and
   * files/srec_no_gl_fast turn them off). */
  {
    extern int srec_chain_enabled, srec_gl_fast;
    const char *names[2] = {"srec_no_chain", "srec_no_gl_fast"};
    int *flags[2] = {&srec_chain_enabled, &srec_gl_fast};
    int i;
    srec_chain_enabled = 1;
    srec_gl_fast = 1;
    for (i = 0; i < 2; i++) {
      char mp[700];
      FILE *mf;
      snprintf(mp, sizeof mp, "%s/../%s", g_root, names[i]);
      mf = fopen(mp, "rb");
      if (!mf) {
        snprintf(mp, sizeof mp, "%s/%s", g_root, names[i]);
        mf = fopen(mp, "rb");
      }
      if (mf) {
        fclose(mf);
        *flags[i] = 0;
        __android_log_print(ANDROID_LOG_INFO, TAG,
                            "perf: marker %s -> OFF", names[i]);
      }
    }
  }
  /* Auto-join after the level world starts: touch files/srec_autojoin to have
   * the runtime run the join script through the engine console ~2.5 s after
   * the first world frame, so a level started by the bare `map` command enters
   * gameplay instead of sitting at the pre-game character-select screen.
   * `cmd2 spectator, 0; cmd joingame` is the "Начать игру" button script
   * (Sbz1/Gui/P3Inv0.xrg, selectclass window) minus its obsolete trailing
   * `cl_toggleinv` (a no-op).  Off by default. */
  {
    extern char srec_join_cmd[256];
    char mp[700];
    FILE *mf;
    snprintf(mp, sizeof mp, "%s/../srec_autojoin", g_root);
    mf = fopen(mp, "rb");
    if (!mf) {
      snprintf(mp, sizeof mp, "%s/srec_autojoin", g_root);
      mf = fopen(mp, "rb");
    }
    if (mf) {
      fclose(mf);
      snprintf(srec_join_cmd, sizeof srec_join_cmd, "%s",
               "cmd2 spectator, 0; cmd joingame");
      __android_log_print(ANDROID_LOG_INFO, TAG,
                          "autojoin: marker srec_autojoin -> \"%s\"",
                          srec_join_cmd);
    }
  }
  /* Diagnostic: touch files/srec_hack_stage3 to force the P3NewGame stage
   * 2->3 / 5->6 gate (the front-end has no SYSTEM.TEXTURECONTEXT property);
   * lets the retail NEWGAME name entry and campaign choice run on the
   * device.  Same switch as the host's SREC_HACK_STAGE3=1. */
  {
    char mp[700];
    FILE *mf;
    snprintf(mp, sizeof mp, "%s/../srec_hack_stage3", g_root);
    mf = fopen(mp, "rb");
    if (!mf) {
      snprintf(mp, sizeof mp, "%s/srec_hack_stage3", g_root);
      mf = fopen(mp, "rb");
    }
    if (mf) {
      fclose(mf);
      srec_hack_stage3 = 1;
      __android_log_print(ANDROID_LOG_INFO, TAG,
                          "diag: marker srec_hack_stage3 -> P3NewGame gate "
                          "forced");
    }
  }

  cpu_t *cpu = new_cpu();
  if (!cpu) {
    __android_log_print(ANDROID_LOG_ERROR, TAG, "cannot map guest memory");
    return JNI_FALSE;
  }
  g_cpu = cpu;
  /* 1 = imports only, 2 = also every dispatch; the device build stays quiet
   * because logcat writes dominate the runtime */
  srec_trace = 0;   /* logging dominates the device runtime */
  srec_trace_budget = 0;
  srec_trace_import_budget = 0u;

  win32_init(cpu, GUEST_HEAP_BASE, GUEST_HEAP_SIZE);
  win32_set_root(g_root);
  win32_set_guest_call(android_guest_call);
  win32_set_thread_body(android_thread_body);

  /* Start the audio layer.  The engine is DirectSound-only: it never calls
   * waveOutOpen / mciSendString, so neither audio_init() nor the DirectSound
   * bridge would ever run and the game would be silent (device 2026-12-15:
   * audio_flinger showed no AAudio stream from the app).  Opening the mixer +
   * AAudio stream here and installing the bridge makes every
   * IDirectSoundBuffer the engine plays audible. */
  {
    extern int audio_init(int, int);
    extern void audio_dsbridge_install(void);
    int arc = audio_init(48000, 2);
    audio_dsbridge_install();
    __android_log_print(ANDROID_LOG_INFO, TAG,
                        "audio: audio_init(48000,2) -> %d, dsbridge installed", arc);
  }

  if (srec_load_all(cpu, android_read_file, NULL) != 0) {
    __android_log_print(ANDROID_LOG_ERROR, TAG, "module load failed");
    return JNI_FALSE;
  }
  /* run-time guest thunks: the entry points returned by
   * wglGetProcAddress must be guest-callable addresses */
  winext_gl_init(cpu);
  uint32_t entry = srec_game_entry();
  __android_log_print(ANDROID_LOG_INFO, TAG, "entry = 0x%x", (unsigned)entry);

  /* the EGL context lives on the UI thread; bind it to this one */
  {
    extern int gles_make_current_here(void);
    /* the surface is created by the UI thread, possibly after this thread starts */
    for (int i = 0; i < 500 && !gles_make_current_here(); i++) {
      struct timespec ts = {0, 10 * 1000 * 1000};   /* 10 ms */
      nanosleep(&ts, 0);
    }
    if (gles_make_current_here())
      __android_log_print(ANDROID_LOG_INFO, TAG,
                          "EGL context bound to the game thread");
    else
      __android_log_print(ANDROID_LOG_WARN, TAG,
                          "no EGL surface yet: rendering stays headless");
  }
  cpu->pc = entry;
  cpu->esp -= 4;
  store32(cpu, cpu->esp, SREC_HOST_SENTINEL);
  g_running = 1;
  srec_dispatch(cpu);
  g_running = 0;
  __android_log_print(ANDROID_LOG_INFO, TAG, "guest halted: pc=0x%x reason=%s",
                      (unsigned)cpu->pc, srec_halt_reason);
  if (win32_exit_requested) {
    /* the engine gave up during bring-up: return to Java so it can show the
     * diagnostic scene instead of dying with the process */
    __android_log_print(ANDROID_LOG_WARN, TAG,
                        "guest requested exit(%d) -- returning to Java",
                        win32_exit_code);
    return JNI_FALSE;
  }
  return JNI_TRUE;
}

/* Port menu -> guest start lever.  The recompiled runtime already has the
 * console-injection lever: when srec_console_cmd is non-empty, the text of the
 * FIRST CConsole::ExecuteString call is replaced by it, so the engine's own
 * compile+execute path runs `cg_menu "LOGO"; map "<world>"` and starts the
 * chosen level instead of the built-in default.  On Windows host_main.c fills
 * that buffer from SREC_CONSOLE_CMD; Android has no environment, so the Java
 * launcher hands the script over here.  This only writes the existing global -
 * the guest runtime's render/input code is untouched. */
JNIEXPORT void JNICALL
Java_org_enclave_port_EnclaveNative_setStartScript(JNIEnv *env, jclass cls,
                                                   jstring script) {
  extern char srec_console_cmd[2048];
  const char *s;
  (void)cls;
  srec_console_cmd[0] = 0;
  if (!script) return;
  s = (*env)->GetStringUTFChars(env, script, NULL);
  if (!s) return;
  snprintf(srec_console_cmd, sizeof srec_console_cmd, "%s", s);
  (*env)->ReleaseStringUTFChars(env, script, s);
  __android_log_print(ANDROID_LOG_INFO, TAG, "start-script: \"%s\"",
                      srec_console_cmd);
}

JNIEXPORT jboolean JNICALL
Java_org_enclave_port_EnclaveNative_isRunning(JNIEnv *env, jclass cls) {
  (void)env; (void)cls;
  return g_running ? JNI_TRUE : JNI_FALSE;
}

/* Framebuffer-capture directory (docs/evidence/fb_capture.md).  The GLES
 * backend reads the EGL default framebuffer at present and writes fb_<n>.png /
 * fb_<n>.ppm; only Java can name the app's storage (getFilesDir()), and the
 * native side needs an absolute path it may fopen().  Called from
 * MainActivity.onCreate, before the engine starts, so the first present
 * already knows where to write.  `run-as org.enclave.port` reads that
 * directory, which is how the captures come off the phone. */
JNIEXPORT void JNICALL
Java_org_enclave_port_EnclaveNative_setCaptureDir(JNIEnv *env, jclass cls,
                                                  jstring dir) {
  const char *s;
  (void)cls;
  if (!dir) return;
  s = (*env)->GetStringUTFChars(env, dir, NULL);
  if (!s) return;
  glc_set_capture_dir(s);
  __android_log_print(ANDROID_LOG_INFO, TAG, "fb-capture: files dir %s", s);
  (*env)->ReleaseStringUTFChars(env, dir, s);
}
