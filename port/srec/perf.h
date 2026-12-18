/* Host-only performance profiler for the static-recompilation runtime.
 *
 * Enabled at compile time only in the host build (`build_fast.py` adds
 * -DSREC_PERF_BUILD).  On Android / in any build without that macro every
 * entry point below is a no-op macro, so the production code path keeps zero
 * overhead and the device build needs no new source file.
 *
 * Runtime switch: SREC_PROF=1 (host env).  SREC_PROF_SAMPLES=<file> selects
 * the native RIP sample file written by the sampler thread (default
 * port\work\perf_samples.bin).  SREC_PROF=0 / absent = completely off.
 *
 * What is measured (all per ~2 s window and printed as `PERF ...` lines):
 *   - dispatcher overhead vs generated-block time, per guest thread
 *     (rdtsc around the dispatch loop body and around hit(cpu));
 *   - block count per thread (blocks/s, blocks/frame);
 *   - hash lookup and per-block bookkeeping (record/hist/ttr) as parts of the
 *     dispatcher time;
 *   - import-thunk total and per-import (index into g_thunks) time/calls;
 *   - native RIP sampling of the guest threads (written to the sample file,
 *     resolved against the linker map by port/work/perf_report.py);
 *   - x87/SSE helper call counts (fpu.c / fpu_ext.c / fpu_sse.c).
 */
#ifndef SREC_PERF_H
#define SREC_PERF_H

#include <stdint.h>

#ifdef SREC_PERF_BUILD

/* counter / timer buckets */
enum {
  SREC_PB_DISP = 0,     /* dispatcher body, guest tid 0     (includes LOOKUP+RECORD) */
  SREC_PB_HIT,          /* hit(cpu) block execution, tid 0  (includes THUNK/SHADOW)  */
  SREC_PB_DISP_OTH,     /* same for worker threads (tid 1..7), summed */
  SREC_PB_HIT_OTH,
  SREC_PB_LOOKUP,       /* srec_hash_lookup, tid 0 (subset of DISP) */
  SREC_PB_RECORD,       /* hist/ttr/vclock/last-pc bookkeeping (subset of DISP) */
  SREC_PB_THUNK,        /* srec_invoke_thunk total (subset of HIT)  */
  SREC_PB_SHADOW,       /* srec_shadow_push/pop calls (count only)  */
  SREC_PB_HLE,          /* srec_hle_call calls (count only)         */
  SREC_PB_X87_ST,       /* x87_st calls (count only) */
  SREC_PB_X87_PUSH,
  SREC_PB_X87_POP,
  SREC_PB_X87_LD,       /* x87_ld_* */
  SREC_PB_X87_STORE,    /* x87_st_* */
  SREC_PB_X87_CMP,      /* x87_compare / x87_compare_eflags */
  SREC_PB_X87_MISC,     /* fstsw/fxam/setcc/transcendentals */
  SREC_PB_XMM,          /* sse_ / mmx_ / xmm_ helpers */
  SREC_PB_LOOKUP_MISS,  /* dispatcher lookup-cache misses (slow-path calls) */
  SREC_PB_MAX
};

#define SREC_PERF_NTHUNK 512

extern int srec_perf_on;
extern int srec_perf_detail;   /* SREC_PROF=2: per-block rdtsc disp/hit split */
extern uint64_t srec_perf_cyc[SREC_PB_MAX];
extern uint64_t srec_perf_cnt[SREC_PB_MAX];
extern uint64_t srec_perf_blk[8];
extern uint64_t srec_perf_disp_t[8];
extern uint64_t srec_perf_hit_t[8];
extern uint64_t srec_perf_thunk_cyc[SREC_PERF_NTHUNK];
extern uint64_t srec_perf_thunk_cnt[SREC_PERF_NTHUNK];
extern uint64_t srec_perf_ovh;       /* calibrated cycles of one empty rdtsc pair */
extern unsigned srec_perf_tick;

static inline uint64_t srec_perf_tsc(void) {
  uint32_t lo, hi;
  __asm__ __volatile__("rdtsc" : "=a"(lo), "=d"(hi));
  return ((uint64_t)hi << 32) | (uint64_t)lo;
}

/* timestamp if per-block timing is on (SREC_PROF=2), else 0 */
static inline uint64_t srec_perf_t0(void) {
  return (srec_perf_on && srec_perf_detail) ? srec_perf_tsc() : 0ull;
}

/* accumulate one timed region (t0 == 0 when profiling is off) */
static inline void srec_perf_add(int b, uint64_t t0) {
  if (t0) {
    uint64_t d = srec_perf_tsc() - t0;
    srec_perf_cyc[b] += d;
    srec_perf_cnt[b]++;
  }
}

static inline void srec_perf_inc(int b) {
  if (srec_perf_on) srec_perf_cnt[b]++;
}

/* dispatcher hooks: called immediately before / after hit(cpu). */
void srec_perf_maybe_report(uint64_t tsc_now);

static inline uint64_t srec_perf_pre_hit(uint32_t pc, unsigned tid, uint64_t t0) {
  uint64_t t1 = 0;
  (void)pc;
  if (!srec_perf_on) return 0ull;
  tid &= 7u;
  srec_perf_blk[tid]++;
  if (srec_perf_detail) {
    t1 = srec_perf_tsc();
    if (t0) srec_perf_disp_t[tid] += t1 - t0;
  }
  if (tid == 0u && (++srec_perf_tick & 1023u) == 0u)
    srec_perf_maybe_report(0);
  return t1;
}

static inline void srec_perf_post_hit(unsigned tid, uint64_t t1) {
  if (t1) srec_perf_hit_t[tid & 7u] += srec_perf_tsc() - t1;
}

/* import-thunk hook: idx is the g_thunks[] index */
static inline uint64_t srec_perf_thunk_begin(void) {
  return srec_perf_on ? srec_perf_tsc() : 0ull;
}
static inline void srec_perf_thunk_end(int idx, uint64_t t0) {
  if (t0 && srec_perf_on && idx >= 0 && idx < SREC_PERF_NTHUNK) {
    uint64_t d = srec_perf_tsc() - t0;
    srec_perf_cyc[SREC_PB_THUNK] += d;
    srec_perf_thunk_cyc[idx] += d;
    srec_perf_thunk_cnt[idx]++;
    srec_perf_cnt[SREC_PB_THUNK]++;
  }
}

void srec_perf_init(void);          /* called once from mainCRTStartup (env, sampler) */
void srec_perf_dump_frame(const char *why);   /* optional explicit report */

#else /* !SREC_PERF_BUILD: device build, everything compiles away */

#define srec_perf_on 0
#define srec_perf_t0() 0ull
#define srec_perf_add(b, t0) ((void)0)
#define srec_perf_inc(b) ((void)0)
#define srec_perf_pre_hit(pc, tid, t0) 0ull
#define srec_perf_post_hit(tid, t1) ((void)0)
#define srec_perf_thunk_begin() 0ull
#define srec_perf_thunk_end(idx, t0) ((void)0)
#define srec_perf_init() ((void)0)
#define srec_perf_dump_frame(why) ((void)0)

#endif /* SREC_PERF_BUILD */
#endif /* SREC_PERF_H */
