/* test_win_audio.c -- host test for the Win32 *guest-ABI* audio shims.
 *
 * This links the real win_winmm.c and win_dsound.c against a hand-built fake
 * cpu_t, and checks the two things that are easy to get wrong and fatal in the
 * port:
 *
 *   1. the stdcall contract  -- after every stub, cpu->esp must be
 *      esp_entry + 4 + 4*nargs and cpu->pc must hold the guest return address
 *      (see win32.h);
 *   2. the COM trampoline    -- the IDirectSound8 / IDirectSoundBuffer vtables
 *      must point into the audio COM window, and win_audio_com_dispatch() must
 *      run the method and continue the guest.
 *
 * waveOut is exercised end to end through the *real* engine (the mixer thread
 * runs, consumes the queued PCM and completes the guest WAVEHDR through the
 * done callback), which also proves the cross-thread guest-memory write works.
 */
#include "audio.h"
#include "audio_platform.h"
#include "win32_internal.h"
#include "win_audio_stubs.h"

#include "host_crt.h"

/* ---------------------------------------------------------------------- */
/* check macros                                                           */
/* ---------------------------------------------------------------------- */
static int g_pass;
static int g_fail;

#define CHECK(cond, msg)                                                      \
  do {                                                                        \
    if (cond) { g_pass++; host_printf("  PASS  %s\n", msg); }                  \
    else { g_fail++; host_printf("  FAIL  %s\n", msg); }                       \
  } while (0)

#define CHECKF(cond, fmt, ...)                                                \
  do {                                                                        \
    if (cond) { g_pass++; host_printf("  PASS  " fmt "\n", __VA_ARGS__); }     \
    else { g_fail++; host_printf("  FAIL  " fmt "\n", __VA_ARGS__); }          \
  } while (0)

/* ---------------------------------------------------------------------- */
/* the fake guest                                                         */
/* ---------------------------------------------------------------------- */
#define MEM_SIZE (8u * 1024u * 1024u)
#define STACK_TOP 0x00080000u          /* inside MEM_SIZE                  */
#define RET_ADDR  0x00DEAD00u          /* the "guest" continuation          */
#define HEAP_BASE 0x00100000u          /* pre-reserved for win32_heap_alloc */
#define HEAP_END  0x00700000u

static uint8_t g_mem[MEM_SIZE];
static cpu_t g_vcpu;
static uint32_t g_heap_brk = HEAP_BASE;
static int g_dispatch_calls;

cpu_t *win32_cpu = &g_vcpu;
uint8_t *win32_mem = g_mem;
uint32_t win32_mem_size = MEM_SIZE;
cpu_t *g_cpu = &g_vcpu;     /* srec.h's global, pointed at the fake guest */
int win32_trace_level = 0;

/* ---- the pieces of the Win32 shim the audio stubs call ----------------- */
void win32_logf(const char *fmt, ...) {
  char buf[1024];
  __builtin_va_list ap;
  int n;
  __builtin_va_start(ap, fmt);
  n = audio_vformat(buf, sizeof buf, fmt, ap);
  __builtin_va_end(ap);
  if (n > 0) {
    host_console_write("    | ", 6);
    host_console_write(buf, (unsigned)n);
  }
}

void win32_trace(const char *dll, const char *fn, const char *fmt, ...) {
  char buf[1024];
  __builtin_va_list ap;
  int n;
  if (win32_trace_level < 2) return;
  __builtin_va_start(ap, fmt);
  n = audio_vformat(buf, sizeof buf, fmt, ap);
  __builtin_va_end(ap);
  if (n > 0) {
    host_printf("    [%s!%s] %s", dll, fn, buf);
  }
}

int win32_format(char *buf, unsigned cap, const char *fmt, ...) {
  __builtin_va_list ap;
  int n;
  __builtin_va_start(ap, fmt);
  n = audio_vformat(buf, cap, fmt, ap);
  __builtin_va_end(ap);
  return n;
}

unsigned g_strcpy_out(cpu_t *c, uint32_t addr, char *dst, unsigned cap) {
  unsigned n = 0;
  if (cap == 0) return 0;
  while (n + 1 < cap && addr + n < MEM_SIZE && c->mem[addr + n]) {
    dst[n] = (char)c->mem[addr + n];
    n++;
  }
  dst[n] = 0;
  return n;
}

void g_strcpy_in(cpu_t *c, char *dst_guest, unsigned cap, const char *src) {
  uint32_t base = (uint32_t)(uintptr_t)dst_guest;
  unsigned n = 0;
  if (cap == 0) return;
  while (n + 1 < cap && src[n]) {
    if (base + n < MEM_SIZE) c->mem[base + n] = (uint8_t)src[n];
    n++;
  }
  if (base + n < MEM_SIZE) c->mem[base + n] = 0;
}

uint32_t win32_heap_alloc(cpu_t *c, int32_t heap, uint32_t bytes, int zero) {
  uint32_t p = (g_heap_brk + 15u) & ~15u;
  (void)c; (void)heap;
  if (p + bytes + 16u >= HEAP_END) {
    host_printf("    !! fake guest heap exhausted\n");
    return 0;
  }
  if (zero) memset(g_mem + p, 0, bytes);
  g_heap_brk = p + bytes + 16u;
  return p;
}

int win32_heap_free(cpu_t *c, int32_t heap, uint32_t p) {
  (void)c; (void)heap; (void)p;
  return 1;              /* bump allocator: the test never reuses memory */
}

/* the recompiler's dispatcher: only counts continuations */
void srec_dispatch(cpu_t *c) {
  (void)c;
  g_dispatch_calls++;
}

void srec_logf(const char *fmt, ...) { (void)fmt; }
void srec_set_halt(cpu_t *c, const char *why) {
  (void)c; (void)why;
}

/* ---------------------------------------------------------------------- */
/* guest call helper                                                      */
/* ---------------------------------------------------------------------- */
static int g_esp_ok;
static uint32_t g_ret_seen;

static uint32_t call_stub(void (*fn)(cpu_t *), int nargs, const uint32_t *args) {
  uint32_t base = STACK_TOP - 512u;
  int i;
  g_vcpu.esp = base;
  g_vcpu.pc = 0;
  memset(g_mem + base, 0, 256);
  /* [esp] = return address, [esp+4+4i] = args */
  g_mem[base + 0] = (uint8_t)(RET_ADDR & 0xFF);
  g_mem[base + 1] = (uint8_t)((RET_ADDR >> 8) & 0xFF);
  g_mem[base + 2] = (uint8_t)((RET_ADDR >> 16) & 0xFF);
  g_mem[base + 3] = (uint8_t)((RET_ADDR >> 24) & 0xFF);
  for (i = 0; i < nargs; i++) {
    uint32_t v = args[i];
    uint32_t at = base + 4u + (uint32_t)i * 4u;
    g_mem[at + 0] = (uint8_t)(v & 0xFF);
    g_mem[at + 1] = (uint8_t)((v >> 8) & 0xFF);
    g_mem[at + 2] = (uint8_t)((v >> 16) & 0xFF);
    g_mem[at + 3] = (uint8_t)((v >> 24) & 0xFF);
  }
  g_vcpu.eax = 0xFFFFFFFFu;
  g_vcpu.halt = 0;
  fn(&g_vcpu);
  g_esp_ok = (g_vcpu.esp == base + 4u + 4u * (uint32_t)nargs);
  g_ret_seen = g_vcpu.pc;
  return g_vcpu.eax;
}

#define CALL0(fn) call_stub(fn, 0, (const uint32_t *)0)
static uint32_t call1(void (*fn)(cpu_t *), uint32_t a) {
  uint32_t x[1];
  x[0] = a;
  return call_stub(fn, 1, x);
}
static uint32_t call2(void (*fn)(cpu_t *), uint32_t a, uint32_t b) {
  uint32_t x[2];
  x[0] = a; x[1] = b;
  return call_stub(fn, 2, x);
}
static uint32_t call3(void (*fn)(cpu_t *), uint32_t a, uint32_t b, uint32_t c) {
  uint32_t x[3];
  x[0] = a; x[1] = b; x[2] = c;
  return call_stub(fn, 3, x);
}
static uint32_t call4(void (*fn)(cpu_t *), uint32_t a, uint32_t b, uint32_t c,
                      uint32_t d) {
  uint32_t x[4];
  x[0] = a; x[1] = b; x[2] = c; x[3] = d;
  return call_stub(fn, 4, x);
}
static uint32_t call6(void (*fn)(cpu_t *), uint32_t a, uint32_t b, uint32_t c,
                      uint32_t d, uint32_t e, uint32_t f) {
  uint32_t x[6];
  x[0] = a; x[1] = b; x[2] = c; x[3] = d; x[4] = e; x[5] = f;
  return call_stub(fn, 6, x);
}
static uint32_t call8(void (*fn)(cpu_t *), uint32_t a, uint32_t b, uint32_t c,
                      uint32_t d, uint32_t e, uint32_t f, uint32_t g,
                      uint32_t h) {
  uint32_t x[8];
  x[0] = a; x[1] = b; x[2] = c; x[3] = d; x[4] = e; x[5] = f; x[6] = g;
  x[7] = h;
  return call_stub(fn, 8, x);
}

static void put32(uint32_t at, uint32_t v) {
  g_mem[at + 0] = (uint8_t)(v & 0xFF);
  g_mem[at + 1] = (uint8_t)((v >> 8) & 0xFF);
  g_mem[at + 2] = (uint8_t)((v >> 16) & 0xFF);
  g_mem[at + 3] = (uint8_t)((v >> 24) & 0xFF);
}
static uint32_t get32(uint32_t at) {
  return (uint32_t)g_mem[at] | ((uint32_t)g_mem[at + 1] << 8) |
         ((uint32_t)g_mem[at + 2] << 16) | ((uint32_t)g_mem[at + 3] << 24);
}
static void put16(uint32_t at, uint32_t v) {
  g_mem[at + 0] = (uint8_t)(v & 0xFF);
  g_mem[at + 1] = (uint8_t)((v >> 8) & 0xFF);
}
static uint32_t get16(uint32_t at) {
  return (uint32_t)g_mem[at] | ((uint32_t)g_mem[at + 1] << 8);
}

/* ---------------------------------------------------------------------- */
/* winmm                                                                  */
/* ---------------------------------------------------------------------- */
#define G_WFX      0x00010000u     /* WAVEFORMATEX                       */
#define G_HWO      0x00010100u
#define G_WAVEDATA 0x00020000u     /* 32 KiB of PCM                      */
#define G_HDR      0x00030000u
#define G_CAPS     0x00040000u

static void test_winmm(void) {
  uint32_t t0, t1, hr, hwo, frames, flags;
  int slept;

  host_printf("\n[winmm] guest ABI + waveOut emulation\n");

  t0 = CALL0(win_winmm_timeGetTime);
  CHECK(g_esp_ok && g_ret_seen == RET_ADDR, "timeGetTime: stdcall contract");
  host_sleep_ms(35);
  t1 = CALL0(win_winmm_timeGetTime);
  CHECKF(g_esp_ok && t1 > t0, "timeGetTime monotonic: %u -> %u ms", t0, t1);

  hr = CALL0(win_winmm_waveOutGetNumDevs);
  CHECKF(g_esp_ok && hr == 1, "waveOutGetNumDevs = %u (not the argument count)",
         hr);
  hr = call1(win_winmm_timeBeginPeriod, 1);
  CHECK(hr == 0, "timeBeginPeriod -> 0");
  hr = call1(win_winmm_timeEndPeriod, 1);
  CHECK(hr == 0, "timeEndPeriod -> 0");

  /* WAVEFORMATEX: PCM, 2 ch, 22050 Hz, 16 bit */
  put16(G_WFX + 0, 1);
  put16(G_WFX + 2, 2);
  put32(G_WFX + 4, 22050);
  put32(G_WFX + 8, 22050 * 4);
  put16(G_WFX + 12, 4);
  put16(G_WFX + 14, 16);
  put16(G_WFX + 16, 0);

  memset(g_mem + G_CAPS, 0, 64);
  hr = call3(win_winmm_waveOutGetDevCapsA, 0, G_CAPS, 52);
  CHECKF(hr == 0 && get16(G_CAPS + 44) == 2, "waveOutGetDevCapsA: %u ch",
         get16(G_CAPS + 44));

  put32(G_HWO, 0);
  hr = call6(win_winmm_waveOutOpen, G_HWO, 0xFFFFFFFFu /* WAVE_MAPPER */,
             G_WFX, 0, 0, 0);
  hwo = get32(G_HWO);
  CHECKF(g_esp_ok && hr == 0 && hwo == 0x574F0001u,
         "waveOutOpen -> HANDLE %x (hr=%u)", hwo, hr);

  /* a non-PCM format must be refused, not accepted */
  put16(G_WFX + 0, 0x0055);    /* MP3 */
  hr = call6(win_winmm_waveOutOpen, G_HWO, 0xFFFFFFFFu, G_WFX, 0, 0, 0);
  CHECKF(hr == 32u /* WAVERR_BADFORMAT */ || hr == 4u /* ALLOCATED */,
         "waveOutOpen on a non-PCM format refused (hr=%u)", hr);
  put16(G_WFX + 0, 1);

  /* WAVEHDR */
  memset(g_mem + G_HDR, 0, 32);
  put32(G_HDR + 0, G_WAVEDATA);       /* lpData        */
  put32(G_HDR + 4, 32768);            /* dwBufferLength */
  hr = call3(win_winmm_waveOutPrepareHeader, hwo, G_HDR, 32);
  flags = get32(G_HDR + 16);
  CHECKF(hr == 0 && (flags & 0x2u), "waveOutPrepareHeader: flags=0x%x", flags);

  /* fill the buffer with a 440 Hz square-ish tone so the mixer has something */
  {
    unsigned i;
    for (i = 0; i < 32768u / 2u; i++) {
      int16_t v = ((i / 25) & 1) ? 8000 : -8000;
      put16(G_WAVEDATA + i * 2u, (uint32_t)(uint16_t)v);
    }
  }
  hr = call3(win_winmm_waveOutWrite, hwo, G_HDR, 32);
  flags = get32(G_HDR + 16);
  CHECKF(g_esp_ok && hr == 0 && (flags & 0x10u),
         "waveOutWrite: queued, WHDR_INQUEUE set (flags=0x%x)", flags);

  frames = get32(G_HDR + 4) / 4u;      /* stereo 16-bit */
  CHECKF(frames == 8192, "buffer is %u frames", frames);

  /* the mixer thread must consume it and complete the header */
  for (slept = 0; slept < 1500; slept += 10) {
    if (get32(G_HDR + 16) & 0x1u) break;
    host_sleep_ms(10);
  }
  flags = get32(G_HDR + 16);
  CHECKF((flags & 0x1u) && !(flags & 0x10u),
         "WHDR_DONE set by the mixer thread after %d ms (flags=0x%x)", slept,
         flags);

  hr = call3(win_winmm_waveOutUnprepareHeader, hwo, G_HDR, 32);
  CHECKF(hr == 0 && !(get32(G_HDR + 16) & 0x2u),
         "waveOutUnprepareHeader: flags=0x%x", get32(G_HDR + 16));

  hr = call1(win_winmm_waveOutPause, hwo);
  CHECK(hr == 0, "waveOutPause -> 0");
  hr = call1(win_winmm_waveOutRestart, hwo);
  CHECK(hr == 0, "waveOutRestart -> 0");
  hr = call2(win_winmm_waveOutSetVolume, hwo, 0x80008000u);
  CHECK(hr == 0, "waveOutSetVolume -> 0");
  hr = call1(win_winmm_waveOutReset, hwo);
  CHECK(hr == 0, "waveOutReset -> 0");

  /* mci: writes an empty return string and succeeds */
  put32(0x00050000u, 0);
  g_mem[0x00051000u] = 'x';
  hr = call4(win_winmm_mciSendStringA, 0, 0x00051000u, 64, 0);
  CHECKF(hr == 0 && g_mem[0x00051000u] == 0, "mciSendStringA -> %u", hr);

  hr = call1(win_winmm_waveOutClose, hwo);
  CHECKF(g_esp_ok && hr == 0, "waveOutClose -> 0");
}

/* ---------------------------------------------------------------------- */
/* dsound                                                                 */
/* ---------------------------------------------------------------------- */
#define G_PPDS      0x00060000u
#define G_IID       0x00060100u
#define G_OUT       0x00060200u
#define G_DSCAPS    0x00060300u
#define G_DSDESC    0x00060400u
#define G_BUF       0x00060500u
#define G_LOCKDATA  0x00060600u
#define G_WFX2      0x00060700u
#define G_STATUS    0x00060800u

static uint32_t g_ds8;
static uint32_t g_dsb;

static void test_dsound(void) {
  uint32_t hr, vtbl, buf, args[8];
  uint32_t com_base, buf_base;
  int i;

  host_printf("\n[dsound] DirectSoundCreate8 + COM vtables\n");

  hr = call3(win_dsound_ord_11, 0, G_PPDS, 0);
  g_ds8 = get32(G_PPDS);
  CHECKF(g_esp_ok && hr == 0 && g_ds8 != 0,
         "DirectSoundCreate8 -> IDirectSound8 at %x (hr=%u)", g_ds8, hr);

  vtbl = get32(g_ds8);
  com_base = win_dsound_com_base();
  buf_base = win_dsound_buffer_base();
  CHECKF(vtbl != 0, "object vtable pointer = %x", vtbl);
  {
    int in_window = 1;
    for (i = 0; i < 12; i++) {
      uint32_t m = get32(vtbl + (uint32_t)i * 4u);
      if (m < com_base || m >= com_base + 12u * 16u) in_window = 0;
    }
    CHECKF(in_window, "all 12 IDirectSound8 slots point into %x (+12*16)",
           com_base);
  }

  /* QueryInterface(IID_IUnknown) through the *COM dispatch* path -- this is
   * exactly what the guest does after `call [edx + 0]`. */
  for (i = 0; i < 16; i++) g_mem[G_IID + (unsigned)i] = 0;
  put32(G_OUT, 0);
  {
    uint32_t base = STACK_TOP - 512u;
    uint32_t method = get32(vtbl + 0);
    g_vcpu.esp = base;
    put32(base + 0, RET_ADDR);      /* return address            */
    put32(base + 4, g_ds8);         /* this                      */
    put32(base + 8, G_IID);         /* riid                      */
    put32(base + 12, G_OUT);        /* ppvObject                 */
    g_dispatch_calls = 0;
    hr = win_audio_com_dispatch(&g_vcpu, method);
    CHECKF(hr == 1 && g_vcpu.eax == 0 && get32(G_OUT) == g_ds8,
           "COM dispatch QueryInterface(IUnknown): handled=%u hr=%u this=%x",
           hr, g_vcpu.eax, get32(G_OUT));
    CHECKF(g_vcpu.esp == base + 16u && g_vcpu.pc == RET_ADDR,
           "COM dispatch popped 3 args + return (esp=%x pc=%x)", g_vcpu.esp,
           g_vcpu.pc);
    CHECKF(g_dispatch_calls == 1, "COM dispatch continued the guest once");
  }

  put32(G_DSCAPS, 96);
  {
    /* GetCaps via the COM dispatch path (slot 4) */
    uint32_t base = STACK_TOP - 512u;
    uint32_t method = get32(vtbl + 4u * 4u);   /* GetCaps is slot 4 */
    g_vcpu.esp = base;
    put32(base + 0, RET_ADDR);
    put32(base + 4, g_ds8);
    put32(base + 8, G_DSCAPS);
    win_audio_com_dispatch(&g_vcpu, method);
    CHECKF(g_vcpu.eax == 0 && get32(G_DSCAPS + 8) == 8000 &&
               get32(G_DSCAPS + 12) == 96000,
           "IDirectSound8::GetCaps -> %u, rates %u..%u", g_vcpu.eax,
           get32(G_DSCAPS + 8), get32(G_DSCAPS + 12));
  }
  {
    uint32_t base = STACK_TOP - 512u;
    uint32_t method = get32(vtbl + 6u * 4u);   /* SetCooperativeLevel */
    g_vcpu.esp = base;
    put32(base + 0, RET_ADDR);
    put32(base + 4, g_ds8);
    put32(base + 8, 0x1234u);                  /* hwnd */
    put32(base + 12, 2u);                      /* DSSCL_PRIORITY */
    win_audio_com_dispatch(&g_vcpu, method);
    CHECKF(g_vcpu.eax == 0, "IDirectSound8::SetCooperativeLevel -> %u",
           g_vcpu.eax);
  }

  /* CreateSoundBuffer: DSBUFFERDESC {dwSize,dwFlags,dwBufferBytes,dwReserved,
   * lpwfxFormat} */
  put16(G_WFX2 + 0, 1);
  put16(G_WFX2 + 2, 2);
  put32(G_WFX2 + 4, 22050);
  put32(G_WFX2 + 8, 22050 * 4);
  put16(G_WFX2 + 12, 4);
  put16(G_WFX2 + 14, 16);
  put16(G_WFX2 + 16, 0);
  put32(G_DSDESC + 0, 20);
  put32(G_DSDESC + 4, 0x00000080u /* DSBCAPS_CTRLVOLUME */);
  put32(G_DSDESC + 8, 4096);
  put32(G_DSDESC + 12, 0);
  put32(G_DSDESC + 16, G_WFX2);
  put32(G_BUF, 0);
  {
    uint32_t base = STACK_TOP - 512u;
    uint32_t method = get32(vtbl + 3u * 4u);      /* CreateSoundBuffer */
    g_vcpu.esp = base;
    put32(base + 0, RET_ADDR);
    put32(base + 4, g_ds8);
    put32(base + 8, G_DSDESC);
    put32(base + 12, G_BUF);
    put32(base + 16, 0);
    win_audio_com_dispatch(&g_vcpu, method);
    hr = g_vcpu.eax;
  }
  buf = get32(G_BUF);
  CHECKF(hr == 0 && buf != 0, "IDirectSound8::CreateSoundBuffer -> %x (hr=%u)",
         buf, hr);
  if (!buf) return;
  g_dsb = buf;
  {
    uint32_t bvtbl = get32(buf);
    uint32_t base = STACK_TOP - 512u;
    int in_window = 1;
    for (i = 0; i < 20; i++) {
      uint32_t m = get32(bvtbl + (uint32_t)i * 4u);
      if (m < buf_base || m >= buf_base + 20u * 16u) in_window = 0;
    }
    CHECKF(in_window, "all 20 IDirectSoundBuffer slots point into %x", buf_base);

    /* Lock -> real guest memory; write through it and read it back */
    put32(G_OUT + 0, 0);
    put32(G_OUT + 4, 0);
    put32(G_OUT + 8, 0);
    put32(G_OUT + 12, 0);
    g_vcpu.esp = base;
    put32(base + 0, RET_ADDR);
    put32(base + 4, buf);              /* this      */
    put32(base + 8, 0);                /* dwOffset  */
    put32(base + 12, 1024);            /* dwBytes   */
    put32(base + 16, G_OUT + 0);       /* ppvAudio1 */
    put32(base + 20, G_OUT + 4);       /* pdwBytes1 */
    put32(base + 24, G_OUT + 8);       /* ppvAudio2 */
    put32(base + 28, G_OUT + 12);      /* pdwBytes2 */
    put32(base + 32, 0);               /* flags     */
    win_audio_com_dispatch(&g_vcpu, get32(bvtbl + 11u * 4u));
    hr = g_vcpu.eax;
    {
      uint32_t p1 = get32(G_OUT + 0), b1 = get32(G_OUT + 4);
      uint32_t p2 = get32(G_OUT + 8), b2 = get32(G_OUT + 12);
      CHECKF(hr == 0 && p1 >= HEAP_BASE && b1 == 1024 && p2 == 0 && b2 == 0,
             "IDirectSoundBuffer::Lock -> %x+%u (hr=%u)", p1, b1, hr);
      if (p1 >= HEAP_BASE && p1 + 16 < MEM_SIZE) {
        memset(g_mem + p1, 0xAB, 16);
        CHECKF(g_mem[p1] == 0xAB && g_mem[p1 + 15] == 0xAB,
               "Locked region is writable guest memory");
      }
      g_vcpu.esp = base;
      put32(base + 0, RET_ADDR);
      put32(base + 4, buf);
      put32(base + 8, p1);
      put32(base + 12, 1024);
      put32(base + 16, 0);
      put32(base + 20, 0);
      win_audio_com_dispatch(&g_vcpu, get32(bvtbl + 19u * 4u));
      CHECKF(g_vcpu.eax == 0, "IDirectSoundBuffer::Unlock -> %u", g_vcpu.eax);
    }
  }
  {
    uint32_t bvtbl = get32(buf);
    uint32_t base = STACK_TOP - 512u;
    /* GetFormat */
    memset(g_mem + G_OUT, 0, 32);
    g_vcpu.esp = base;
    put32(base + 0, RET_ADDR);
    put32(base + 4, buf);
    put32(base + 8, G_OUT);
    put32(base + 12, 18);
    put32(base + 16, G_OUT + 20);
    win_audio_com_dispatch(&g_vcpu, get32(bvtbl + 5u * 4u));
    CHECKF(g_vcpu.eax == 0 && get16(G_OUT + 2) == 2 &&
               get32(G_OUT + 4) == 22050 && get16(G_OUT + 14) == 16,
           "IDirectSoundBuffer::GetFormat -> %u Hz, %u ch, %u bit",
           get32(G_OUT + 4), get16(G_OUT + 2), get16(G_OUT + 14));
    /* Play(0,0,DSBPLAY_LOOPING) then GetStatus */
    g_vcpu.esp = base;
    put32(base + 0, RET_ADDR);
    put32(base + 4, buf);
    put32(base + 8, 0);
    put32(base + 12, 0);
    put32(base + 16, 1);
    win_audio_com_dispatch(&g_vcpu, get32(bvtbl + 12u * 4u));
    CHECKF(g_vcpu.eax == 0, "IDirectSoundBuffer::Play -> %u", g_vcpu.eax);
    put32(G_STATUS, 0);
    g_vcpu.esp = base;
    put32(base + 0, RET_ADDR);
    put32(base + 4, buf);
    put32(base + 8, G_STATUS);
    win_audio_com_dispatch(&g_vcpu, get32(bvtbl + 9u * 4u));
    CHECKF(get32(G_STATUS) & 0x1u, "IDirectSoundBuffer::GetStatus = 0x%x",
           get32(G_STATUS));
    /* Stop */
    g_vcpu.esp = base;
    put32(base + 0, RET_ADDR);
    put32(base + 4, buf);
    win_audio_com_dispatch(&g_vcpu, get32(bvtbl + 18u * 4u));
    CHECKF(g_vcpu.eax == 0, "IDirectSoundBuffer::Stop -> %u", g_vcpu.eax);
    /* SetVolume / GetVolume round-trip */
    g_vcpu.esp = base;
    put32(base + 0, RET_ADDR);
    put32(base + 4, buf);
    put32(base + 8, (uint32_t)-1000);
    win_audio_com_dispatch(&g_vcpu, get32(bvtbl + 15u * 4u));
    put32(G_STATUS, 0);
    g_vcpu.esp = base;
    put32(base + 0, RET_ADDR);
    put32(base + 4, buf);
    put32(base + 8, G_STATUS);
    win_audio_com_dispatch(&g_vcpu, get32(bvtbl + 6u * 4u));
    CHECKF(get32(G_STATUS) == (uint32_t)-1000,
           "IDirectSoundBuffer volume round-trip = %d", (int)get32(G_STATUS));
  }
  /* DuplicateSoundBuffer */
  {
    uint32_t vtbl2 = get32(g_ds8);
    uint32_t base = STACK_TOP - 512u;
    put32(G_OUT, 0);
    g_vcpu.esp = base;
    put32(base + 0, RET_ADDR);
    put32(base + 4, g_ds8);
    put32(base + 8, buf);
    put32(base + 12, G_OUT);
    win_audio_com_dispatch(&g_vcpu, get32(vtbl2 + 5u * 4u));
    CHECKF(g_vcpu.eax == 0 && get32(G_OUT) != 0 && get32(G_OUT) != buf,
           "IDirectSound8::DuplicateSoundBuffer -> %x", get32(G_OUT));
  }
  /* Release both interfaces.  QueryInterface(IUnknown) above added one
   * reference to the IDirectSound8, so the first Release must report 1. */
  {
    uint32_t vtbl2 = get32(g_ds8);
    uint32_t base = STACK_TOP - 512u;
    g_vcpu.esp = base;
    put32(base + 0, RET_ADDR);
    put32(base + 4, buf);
    win_audio_com_dispatch(&g_vcpu, get32(get32(buf) + 2u * 4u));
    CHECKF(g_vcpu.eax == 0, "IDirectSoundBuffer::Release -> %u", g_vcpu.eax);
    g_vcpu.esp = base;
    put32(base + 0, RET_ADDR);
    put32(base + 4, g_ds8);
    win_audio_com_dispatch(&g_vcpu, get32(vtbl2 + 2u * 4u));
    CHECKF(g_vcpu.eax == 1, "IDirectSound8::Release (after QueryInterface) "
                            "-> refcount %u", g_vcpu.eax);
    g_vcpu.esp = base;
    put32(base + 0, RET_ADDR);
    put32(base + 4, g_ds8);
    win_audio_com_dispatch(&g_vcpu, get32(vtbl2 + 2u * 4u));
    CHECKF(g_vcpu.eax == 0, "IDirectSound8::Release -> refcount %u",
           g_vcpu.eax);
  }
}

/* ---------------------------------------------------------------------- */
int enclave_test_main(void) {
  memset(g_mem, 0, sizeof g_mem);
  memset(&g_vcpu, 0, sizeof g_vcpu);
  g_vcpu.mem = g_mem;
  g_vcpu.mem_size = MEM_SIZE;

  host_printf("Enclave Win32 audio shim host test (winmm + dsound)\n");
  host_printf("=================================================\n");
  test_winmm();
  test_dsound();
  audio_shutdown();

  host_printf("\n=================================================\n");
  host_printf("%d passed, %d failed\n", g_pass, g_fail);
  host_printf("%s\n", g_fail == 0 ? "PASS" : "FAIL");
  return g_fail == 0 ? 0 : 1;
}
