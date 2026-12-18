/* Host-only performance profiler: see ../perf.h.
 *
 * Compiled on the host only (build_fast.py -DSREC_PERF_BUILD); the device build
 * never references this file.  Enabled at runtime with SREC_PROF=1.
 *
 * SREC_PROF=1  native RIP sampling + per-thread block counts + import-thunk
 *              timing + x87/SSE helper call counts (low overhead: no rdtsc in
 *              the per-block dispatcher path; the sampler gives the unbiased
 *              attribution of *where* the time goes).
 * SREC_PROF=2  the same plus per-block rdtsc split of dispatcher vs hit(cpu)
 *              (and hash-lookup / bookkeeping parts).  This costs ~2x runtime
 *              on the host, so use it only for the dispatcher breakdown.
 *
 * The sampler thread (SuspendThread + GetThreadContext) writes 12-byte records:
 *   u32 rva (rip - exe image base), u32 t_ms (ms since perf init),
 *   u16 guest tid, u16 ext (1 = outside the exe image: ntdll/kernel32/...).
 * port/work/perf_report.py resolves RVAs against the linker .map.
 */
#include "../perf.h"

#ifdef SREC_PERF_BUILD
#include "srec.h"
#include <stddef.h>

void *memset(void *dst, int c, size_t n);

int srec_perf_on;
int srec_perf_detail;
uint64_t srec_perf_cyc[SREC_PB_MAX];
uint64_t srec_perf_cnt[SREC_PB_MAX];
uint64_t srec_perf_blk[8];
uint64_t srec_perf_disp_t[8];
uint64_t srec_perf_hit_t[8];
uint64_t srec_perf_thunk_cyc[SREC_PERF_NTHUNK];
uint64_t srec_perf_thunk_cnt[SREC_PERF_NTHUNK];
uint64_t srec_perf_ovh;
unsigned srec_perf_tick;

/* kernel32 (linked into the host harness) */
__declspec(dllimport) unsigned long __stdcall GetEnvironmentVariableA(
    const char *, char *, unsigned long);
__declspec(dllimport) unsigned long __stdcall GetCurrentThreadId(void);
__declspec(dllimport) void *__stdcall OpenThread(unsigned long, int, unsigned long);
__declspec(dllimport) unsigned long __stdcall SuspendThread(void *);
__declspec(dllimport) unsigned long __stdcall ResumeThread(void *);
__declspec(dllimport) int __stdcall GetThreadContext(void *, void *);
__declspec(dllimport) void *__stdcall GetModuleHandleA(const char *);
__declspec(dllimport) void *__stdcall CreateFileA(const char *, unsigned, unsigned,
                                                  void *, unsigned, unsigned, void *);
__declspec(dllimport) int __stdcall WriteFile(void *, const void *, unsigned,
                                              unsigned *, void *);
__declspec(dllimport) void __stdcall Sleep(unsigned);

extern unsigned srec_frame_count;
extern unsigned srec_guest_tid[8];

/* x64 CONTEXT prefix up to Rip (0x100 bytes); the full CONTEXT is larger, so
 * the caller supplies a 0x600-byte buffer and only the named fields are read. */
typedef struct {
  unsigned long long P1Home, P2Home, P3Home, P4Home, P5Home, P6Home;
  unsigned long ContextFlags;
  unsigned long MxCsr;
  unsigned short SegCs, SegDs, SegEs, SegFs, SegGs, SegSs;
  unsigned long EFlags;
  unsigned long long Dr0, Dr1, Dr2, Dr3, Dr6, Dr7;
  unsigned long long Rax, Rcx, Rdx, Rbx, Rsp, Rbp, Rsi, Rdi, R8, R9, R10,
      R11, R12, R13, R14, R15, Rip;
} perf_ctx_prefix;

#define PERF_THREAD_SUSPEND_RESUME 0x0002u
#define PERF_THREAD_GET_CONTEXT 0x0008u
#define PERF_CONTEXT_CONTROL 0x00100001u
#define PERF_CONTEXT_INTEGER 0x00100002u

#define PERF_REC 12u

/* ------------------------------------------------------------------ state */
static uint64_t g_tsc_hz = 3000000000ull;
static uint64_t g_win_start_ns;
static uint64_t g_next_report_ns;
static uint64_t g_start_ns;
static uint64_t g_prev_cyc[SREC_PB_MAX];
static uint64_t g_prev_cnt[SREC_PB_MAX];
static uint64_t g_prev_blk[8];
static uint64_t g_prev_disp[8];
static uint64_t g_prev_hit[8];
static uint64_t g_prev_thunk_cyc[SREC_PERF_NTHUNK];
static uint64_t g_prev_thunk_cnt[SREC_PERF_NTHUNK];
static unsigned g_prev_frames;

static void *g_exe_base;
static unsigned g_main_tid;
static void *g_sample_file;
static unsigned char g_sbuf[2048 * PERF_REC];
static unsigned g_sbuf_n;

static struct { unsigned tid; void *h; } g_th[8];

static inline unsigned ms_tenths(uint64_t c) {
  double v = (double)c * 10000.0 / (double)g_tsc_hz;
  if (v < 0) v = 0;
  if (v > 4e9) v = 4e9;
  return (unsigned)v;
}

/* ---------------------------------------------------------------- sampler */
static void sampler_flush(void) {
  if (g_sample_file && g_sbuf_n) {
    unsigned wr = 0;
    WriteFile(g_sample_file, g_sbuf, g_sbuf_n * PERF_REC, &wr, 0);
    g_sbuf_n = 0;
  }
}

static void sampler_record(uint32_t rva, unsigned tid, unsigned ext,
                           uint32_t t_ms) {
  unsigned char *p;
  if (!g_sample_file) return;
  p = g_sbuf + g_sbuf_n * PERF_REC;
  p[0] = (unsigned char)rva; p[1] = (unsigned char)(rva >> 8);
  p[2] = (unsigned char)(rva >> 16); p[3] = (unsigned char)(rva >> 24);
  p[4] = (unsigned char)t_ms; p[5] = (unsigned char)(t_ms >> 8);
  p[6] = (unsigned char)(t_ms >> 16); p[7] = (unsigned char)(t_ms >> 24);
  p[8] = (unsigned char)tid; p[9] = (unsigned char)(tid >> 8);
  p[10] = (unsigned char)ext; p[11] = 0;
  g_sbuf_n++;
  if (g_sbuf_n >= 2048u) sampler_flush();
}

static void sampler_one(unsigned tid, unsigned gtid) {
  void *h = 0;
  unsigned i;
  uint32_t t_ms;
  unsigned char ctxbuf[0x600];
  perf_ctx_prefix *ctx = (perf_ctx_prefix *)ctxbuf;
  if (!tid || tid == GetCurrentThreadId()) return;
  for (i = 0; i < 8u; i++)
    if (g_th[i].tid == tid) { h = g_th[i].h; break; }
  if (!h) {
    h = OpenThread(PERF_THREAD_SUSPEND_RESUME | PERF_THREAD_GET_CONTEXT, 0, tid);
    if (!h) return;
    for (i = 0; i < 8u; i++)
      if (!g_th[i].tid) { g_th[i].tid = tid; g_th[i].h = h; break; }
  }
  if (SuspendThread(h) == (unsigned long)-1) return;
  memset(ctxbuf, 0, sizeof ctxbuf);
  ctx->ContextFlags = PERF_CONTEXT_CONTROL | PERF_CONTEXT_INTEGER;
  if (GetThreadContext(h, ctxbuf)) {
    uint64_t rip = (uint64_t)ctx->Rip;
    uint64_t base = (uint64_t)(uintptr_t)g_exe_base;
    t_ms = (uint32_t)((srec_os_ticks() - g_start_ns) / 1000000ull);
    if (rip >= base && rip - base < 0x20000000ull)
      sampler_record((uint32_t)(rip - base), gtid, 0u, t_ms);
    else
      sampler_record((uint32_t)(rip - base), gtid, 1u, t_ms);
  }
  ResumeThread(h);
}

static void sampler_thread(void *arg) {
  unsigned tick = 0;
  (void)arg;
  Sleep(300);
  for (;;) {
    Sleep(1);
    sampler_one(g_main_tid, 0u);
    tick++;
    if ((tick & 3u) == 0u) {
      for (unsigned g = 1u; g < 4u; g++) {
        unsigned t = srec_guest_tid[g];
        if (t) sampler_one(t, g);
      }
    }
    if (g_sbuf_n) sampler_flush();
  }
}

/* ------------------------------------------------------------ calibration */
static void perf_calibrate(void) {
  uint64_t t_ns0, t_ns1, c0, c1;
  unsigned i;
  t_ns0 = srec_os_ticks();
  c0 = srec_perf_tsc();
  do { t_ns1 = srec_os_ticks(); } while (t_ns1 - t_ns0 < 60000000ull);
  c1 = srec_perf_tsc();
  if (t_ns1 > t_ns0 && c1 > c0)
    g_tsc_hz = (uint64_t)((double)(c1 - c0) * 1e9 / (double)(t_ns1 - t_ns0));
  {
    uint64_t best = ~0ull;
    for (i = 0; i < 400u; i++) {
      uint64_t a = srec_perf_tsc();
      uint64_t b = srec_perf_tsc();
      if (b - a < best) best = b - a;
    }
    srec_perf_ovh = best;
  }
}

/* ----------------------------------------------------------------- report */
static void report_window(void) {
  uint64_t now_ns = srec_os_ticks();
  uint64_t dt_ns = now_ns - g_win_start_ns;
  unsigned frames = srec_frame_count;
  unsigned dfr = frames - g_prev_frames;
  double dt_ms = (double)dt_ns / 1e6;
  uint64_t dcnt[SREC_PB_MAX];
  uint64_t dblk[8], ddisp[8], dhit[8];
  unsigned i;
  uint64_t ovh = srec_perf_ovh;
  double fps = dt_ms > 0.0 ? (double)dfr * 1000.0 / dt_ms : 0.0;
  uint64_t nb0, nbw = 0;
  uint64_t disp0 = 0, hit0 = 0, dispw = 0, hitw = 0;
  uint64_t look = 0, rec = 0, thunk;

  if (dt_ns < 500000000ull) return;
  for (i = 0; i < SREC_PB_MAX; i++) {
    dcnt[i] = srec_perf_cnt[i] - g_prev_cnt[i];
    g_prev_cnt[i] = srec_perf_cnt[i];
  }
  for (i = 0; i < 8u; i++) {
    dblk[i] = srec_perf_blk[i] - g_prev_blk[i];
    ddisp[i] = srec_perf_disp_t[i] - g_prev_disp[i];
    dhit[i] = srec_perf_hit_t[i] - g_prev_hit[i];
    g_prev_blk[i] = srec_perf_blk[i];
    g_prev_disp[i] = srec_perf_disp_t[i];
    g_prev_hit[i] = srec_perf_hit_t[i];
  }
  nb0 = dblk[0];
  for (i = 1u; i < 8u; i++) nbw += dblk[i];
  /* subtract the calibrated rdtsc-pair overhead from the rdtsc-timed regions */
  if (srec_perf_detail) {
    uint64_t c0 = 3ull * ovh * nb0, cw = ovh * nbw;
    disp0 = ddisp[0] > c0 ? ddisp[0] - c0 : 0;
    hit0 = dhit[0] > ovh * nb0 ? dhit[0] - ovh * nb0 : 0;
    for (i = 1u; i < 8u; i++) {
      dispw += ddisp[i] > ovh * dblk[i] ? ddisp[i] - ovh * dblk[i] : 0;
      hitw += dhit[i] > ovh * dblk[i] ? dhit[i] - ovh * dblk[i] : 0;
    }
    look = srec_perf_cyc[SREC_PB_LOOKUP] > g_prev_cyc[SREC_PB_LOOKUP]
               ? srec_perf_cyc[SREC_PB_LOOKUP] - g_prev_cyc[SREC_PB_LOOKUP] : 0;
    look = look > ovh * nb0 ? look - ovh * nb0 : 0;
    rec = srec_perf_cyc[SREC_PB_RECORD] > g_prev_cyc[SREC_PB_RECORD]
              ? srec_perf_cyc[SREC_PB_RECORD] - g_prev_cyc[SREC_PB_RECORD] : 0;
    rec = rec > ovh * nb0 ? rec - ovh * nb0 : 0;
    (void)cw;
  }
  g_prev_cyc[SREC_PB_LOOKUP] = srec_perf_cyc[SREC_PB_LOOKUP];
  g_prev_cyc[SREC_PB_RECORD] = srec_perf_cyc[SREC_PB_RECORD];
  thunk = srec_perf_cyc[SREC_PB_THUNK] > g_prev_cyc[SREC_PB_THUNK]
              ? srec_perf_cyc[SREC_PB_THUNK] - g_prev_cyc[SREC_PB_THUNK] : 0;
  g_prev_cyc[SREC_PB_THUNK] = srec_perf_cyc[SREC_PB_THUNK];
  if (thunk > ovh * dcnt[SREC_PB_THUNK]) thunk -= ovh * dcnt[SREC_PB_THUNK];
  else thunk = 0;

  {
    unsigned sf = dfr ? dfr : 1u;
    unsigned rel = (unsigned)((now_ns - g_start_ns) / 1000000000ull);
    unsigned rel_f = (unsigned)(((now_ns - g_start_ns) / 1000000ull) % 1000u);
    unsigned fps10 = (unsigned)(fps * 10.0);
    unsigned wall10 = (unsigned)(dt_ms / ((dfr ? dfr : 1u) * 10.0)); /* x10? */
    unsigned blkfr = (unsigned)(nb0 / sf);
    unsigned blkfrw = (unsigned)(nbw / sf);
    unsigned blks = dt_ms > 0.0 ? (unsigned)((double)nb0 * 1000.0 / dt_ms) : 0;
    unsigned th_ms10 = ms_tenths(thunk / sf);
    srec_logf("PERF rel=%u.%03u dt_ms=%u fr=%u fps=%u.%u blk0_s=%u blk0_fr=%u "
              "blk_w_fr=%u thunk_fr=%u.%u thunk_n_fr=%u\n",
              rel, rel_f, (unsigned)(dt_ms + 0.5), dfr, fps10 / 10u, fps10 % 10u,
              blks, blkfr, blkfrw, th_ms10 / 10u, th_ms10 % 10u,
              (unsigned)((dcnt[SREC_PB_THUNK] + sf / 2u) / sf));
    if (srec_perf_detail) {
      unsigned d0 = ms_tenths(disp0 / sf), h0 = ms_tenths(hit0 / sf);
      unsigned w0 = ms_tenths((dispw + hitw) / sf);
      unsigned l0 = ms_tenths(look / sf), r0 = ms_tenths(rec / sf);
      unsigned th0 = ms_tenths(thunk / sf);
      unsigned total_dh = (disp0 + hit0) ? (unsigned)(1000.0 * (double)hit0 /
                                                      (double)(disp0 + hit0)) : 0;
      unsigned thpct = hit0 ? (unsigned)(1000.0 * (double)thunk / (double)hit0) : 0;
      unsigned guest_pct = dt_ns ? (unsigned)(1000.0 * ((double)(disp0 + hit0 + dispw + hitw) /
                                                        ((double)dt_ns * (double)g_tsc_hz / 1e9))) : 0;
      srec_logf("PERF-DETAIL ms/fr: wall=%u.%u disp0=%u.%u hit0=%u.%u workers=%u.%u "
                "| look=%u.%u rec=%u.%u thunk=%u.%u | guest_of_wall=%u.%u%% "
                "hit_of_dispatch=%u.%u%% thunk_of_hit=%u.%u%%\n",
                (unsigned)(dt_ms / sf) / 10u, (unsigned)(dt_ms / sf) % 10u,
                d0 / 10u, d0 % 10u, h0 / 10u, h0 % 10u, w0 / 10u, w0 % 10u,
                l0 / 10u, l0 % 10u, r0 / 10u, r0 % 10u, th0 / 10u, th0 % 10u,
                guest_pct / 10u, guest_pct % 10u,
                total_dh / 10u, total_dh % 10u, thpct / 10u, thpct % 10u);
    }
    srec_logf("PERF-CNT /fr: shadow=%u hle=%u x87st=%u push=%u pop=%u ld=%u "
              "store=%u cmp=%u misc=%u xmm=%u lkmiss=%u | /s: shadow=%u x87st=%u x87ld=%u xmm=%u\n",
              (unsigned)(dcnt[SREC_PB_SHADOW] / sf), (unsigned)(dcnt[SREC_PB_HLE] / sf),
              (unsigned)(dcnt[SREC_PB_X87_ST] / sf), (unsigned)(dcnt[SREC_PB_X87_PUSH] / sf),
              (unsigned)(dcnt[SREC_PB_X87_POP] / sf), (unsigned)(dcnt[SREC_PB_X87_LD] / sf),
              (unsigned)(dcnt[SREC_PB_X87_STORE] / sf), (unsigned)(dcnt[SREC_PB_X87_CMP] / sf),
              (unsigned)(dcnt[SREC_PB_X87_MISC] / sf), (unsigned)(dcnt[SREC_PB_XMM] / sf),
              (unsigned)(dcnt[SREC_PB_LOOKUP_MISS] / sf),
              dt_ms > 0.0 ? (unsigned)((double)dcnt[SREC_PB_SHADOW] * 1000.0 / dt_ms) : 0u,
              dt_ms > 0.0 ? (unsigned)((double)dcnt[SREC_PB_X87_ST] * 1000.0 / dt_ms) : 0u,
              dt_ms > 0.0 ? (unsigned)((double)dcnt[SREC_PB_X87_LD] * 1000.0 / dt_ms) : 0u,
              dt_ms > 0.0 ? (unsigned)((double)dcnt[SREC_PB_XMM] * 1000.0 / dt_ms) : 0u);
  }
  /* top import thunks in this window */
  {
    unsigned top = 10u;
    unsigned chosen[10];
    uint64_t topv[10];
    for (i = 0; i < top; i++) { chosen[i] = 0xFFFFFFFFu; topv[i] = 0; }
    for (i = 0; i < SREC_PERF_NTHUNK; i++) {
      uint64_t v = srec_perf_thunk_cyc[i] - g_prev_thunk_cyc[i];
      unsigned k;
      if (!v) continue;
      for (k = 0; k < top; k++) {
        if (v > topv[k]) {
          for (unsigned j = top - 1u; j > k; j--) { topv[j] = topv[j - 1u]; chosen[j] = chosen[j - 1u]; }
          topv[k] = v; chosen[k] = i;
          break;
        }
      }
    }
    srec_logf("PERF-THUNK fr=%u:", dfr);
    for (i = 0; i < top && chosen[i] != 0xFFFFFFFFu; i++) {
      uint64_t v = srec_perf_thunk_cyc[chosen[i]] - g_prev_thunk_cyc[chosen[i]];
      unsigned t = ms_tenths(dfr ? v / (uint64_t)dfr : 0);
      unsigned n = (unsigned)(srec_perf_thunk_cnt[chosen[i]] -
                              g_prev_thunk_cnt[chosen[i]]);
      srec_logf(" %u=%u.%u/%u", chosen[i], t / 10u, t % 10u,
                dfr ? (n + dfr / 2u) / dfr : n);
    }
    srec_logf("\n");
    for (i = 0; i < SREC_PERF_NTHUNK; i++) {
      g_prev_thunk_cyc[i] = srec_perf_thunk_cyc[i];
      g_prev_thunk_cnt[i] = srec_perf_thunk_cnt[i];
    }
  }
  g_win_start_ns = now_ns;
  g_prev_frames = frames;
  g_next_report_ns = now_ns + 2000000000ull;
}

void srec_perf_maybe_report(uint64_t tsc_now) {
  uint64_t ns;
  (void)tsc_now;
  if (!srec_perf_on) return;
  ns = srec_os_ticks();
  if (ns < g_next_report_ns) return;
  report_window();
}

/* ------------------------------------------------------------------- init */
void srec_perf_init(void) {
  char b[16];
  char path[260];
  unsigned long n;
  unsigned i;
  n = GetEnvironmentVariableA("SREC_PROF", b, sizeof b);
  if (!(n > 0 && b[0] && b[0] != '0')) return;
  srec_perf_on = 1;
  srec_perf_detail = (b[0] == '2') ? 1 : 0;
  g_exe_base = GetModuleHandleA(0);
  g_main_tid = GetCurrentThreadId();
  perf_calibrate();
  g_win_start_ns = srec_os_ticks();
  g_start_ns = g_win_start_ns;
  g_next_report_ns = g_win_start_ns + 2000000000ull;
  g_prev_frames = srec_frame_count;
  for (i = 0; i < SREC_PERF_NTHUNK; i++) {
    g_prev_thunk_cyc[i] = srec_perf_thunk_cyc[i];
    g_prev_thunk_cnt[i] = srec_perf_thunk_cnt[i];
  }
  n = GetEnvironmentVariableA("SREC_PROF_SAMPLES", path, sizeof path);
  if (!(n > 0)) {
    const char *def = "port\\work\\perf_samples.bin";
    unsigned k = 0;
    while (def[k] && k < sizeof path - 1u) { path[k] = def[k]; k++; }
    path[k] = 0;
  }
  g_sample_file = CreateFileA(path, 0x40000000u /*GENERIC_WRITE*/, 1u /*share read*/,
                              0, 2u /*CREATE_ALWAYS*/, 0x80u, 0);
  if (g_sample_file && g_sample_file != (void *)-1) {
    unsigned char hdr[16];
    unsigned wr = 0;
    for (i = 0; i < 16u; i++) hdr[i] = 0;
    hdr[0] = 'S'; hdr[1] = 'R'; hdr[2] = 'E'; hdr[3] = 'C';
    hdr[4] = 'P'; hdr[5] = 'F'; hdr[6] = 'S'; hdr[7] = '2';
    WriteFile(g_sample_file, hdr, 16u, &wr, 0);
  } else {
    g_sample_file = 0;
  }
  srec_logf("PERF: on mode=%d tsc_hz=%u ovh=%u exe_base=%x samples=%s\n",
            srec_perf_detail ? 2 : 1, (unsigned)g_tsc_hz,
            (unsigned)srec_perf_ovh, (unsigned)(uintptr_t)g_exe_base,
            g_sample_file ? path : "(none)");
  { extern int os_thread_start(void (*fn)(void *), void *arg, int prio);
    os_thread_start(sampler_thread, 0, 0); }
}

void srec_perf_dump_frame(const char *why) {
  (void)why;
  if (srec_perf_on) report_window();
}

#else  /* !SREC_PERF_BUILD */
typedef int srec_perf_unused_t;
#endif
