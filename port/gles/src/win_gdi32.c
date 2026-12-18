/* win_gdi32.c -- the 29 gdi32 entry points RndrGL.dll (7) and Enclave.exe /
 * RndrD3D8.dll (12) import, for a port with no GDI.
 *
 * Most of GDI is irrelevant to a GL renderer: the plug-in uses it to pick a
 * pixel format, create a rendering context and blit the odd bitmap.  The
 * interesting five are ChoosePixelFormat / SetPixelFormat / DescribePixelFormat
 * / SwapBuffers and GetDeviceCaps, which are the WGL window plumbing and are
 * bridged to the EGL surface by gl_compat.h's frame API.  Everything else is an
 * honest no-op that returns a plausible value, so the engine's startup code
 * (fonts, brushes, a DIB for the loading screen) keeps running.
 */
#include "win32_internal.h"
#include "gl_compat.h"

/* ---------------------------------------------------------------------- */
/* Handles and per-DC state                                               */
/* ---------------------------------------------------------------------- */
#define GDI_DC_BASE 0x00041000u
#define GDI_OBJ_BASE 0x00090000u

static uint32_t g_next_obj = 1;
static uint32_t g_text_color = 0x00000000u;   /* COLORREF, black */
static uint32_t g_bk_color = 0x00FFFFFFu;     /* white */
static int g_bk_mode;
static int g_text_align;
static int g_stretch_mode;
static int g_pixel_format = 1;
static int g_warn_unsupported;
static uint32_t g_dib_next;
static int g_warn_dib;

static void gdi_ready(cpu_t *cpu) {
  glc_init();
  glc_set_guest_memory(cpu->mem, cpu->mem_size);
}

static uint32_t new_object(void) { return GDI_OBJ_BASE | (g_next_obj++ & 0x0FFF); }

/* ---------------------------------------------------------------------- */
/* Pixel format plumbing (the part that matters)                          */
/* ---------------------------------------------------------------------- */
/* PIXELFORMATDESCRIPTOR, 40 bytes, MSVC layout. */
enum {
  PFD_DOUBLEBUFFER = 0x00000001,
  PFD_DRAW_TO_WINDOW = 0x00000004,
  PFD_DRAW_TO_BITMAP = 0x00000008,
  PFD_SUPPORT_GDI = 0x00000010,
  PFD_SUPPORT_OPENGL = 0x00000020,
  PFD_GENERIC_ACCELERATED = 0x00001000,
  PFD_SWAP_LAYER_BUFFERS = 0x00000800,
  PFD_GENERIC_FORMAT = 0x00000040,
  PFD_NEED_PALETTE = 0x00000080,
  PFD_TYPE_RGBA = 0,
  PFD_MAIN_PLANE = 0
};

static void write_pfd(cpu_t *cpu, uint32_t addr, uint32_t color_bits,
                      uint32_t depth_bits) {
  uint8_t pfd[40];
  if (!g_range(cpu, addr, 40)) return;
  memset(pfd, 0, sizeof pfd);
  pfd[0] = 40;                     /* nSize   */
  pfd[1] = 0;
  pfd[2] = 1;                      /* nVersion */
  pfd[3] = 0;
  {
    uint32_t flags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER |
                     PFD_GENERIC_ACCELERATED;
    memcpy(pfd + 4, &flags, 4);
  }
  pfd[8] = (uint8_t)PFD_TYPE_RGBA;  /* iPixelType */
  pfd[9] = (uint8_t)(color_bits ? color_bits : 32);   /* cColorBits */
  pfd[10] = 8;                      /* cRedBits   */
  pfd[11] = 16;                     /* cRedShift  */
  pfd[12] = 8;                      /* cGreenBits */
  pfd[13] = 8;                      /* cGreenShift*/
  pfd[14] = 8;                      /* cBlueBits  */
  pfd[15] = 0;                      /* cBlueShift */
  pfd[16] = 8;                      /* cAlphaBits */
  pfd[17] = 24;                     /* cAlphaShift*/
  pfd[18] = 0;                      /* cAccumBits */
  pfd[23] = (uint8_t)(depth_bits ? depth_bits : 24);  /* cDepthBits   */
  pfd[24] = 8;                      /* cStencilBits */
  pfd[25] = 0;                      /* cAuxBuffers  */
  pfd[26] = (uint8_t)PFD_MAIN_PLANE;/* iLayerType   */
  pfd[27] = 0;                      /* bReserved    */
  memcpy(cpu->mem + addr, pfd, sizeof pfd);
}

void win_gdi32_ChoosePixelFormat(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t pfd = WA(cpu, 1);
  uint32_t color_bits = 32, depth_bits = 24;
  gdi_ready(cpu);
  if (g_range(cpu, pfd, 40)) {
    color_bits = cpu->mem[pfd + 9];
    depth_bits = cpu->mem[pfd + 23];
  }
  /* One canonical ES3-renderable format (RGBA8 + D24S8).  Reporting a mismatch
   * would make the plug-in retry formats forever. */
  glc_logf("gdi32: ChoosePixelFormat(%u bpp, %u-bit depth) -> 1 (RGBA8/D24S8)",
           color_bits, depth_bits);
  g_pixel_format = 1;
  WRET(cpu, 2, 1);
}

void win_gdi32_SetPixelFormat(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t hdc = WA(cpu, 0), fmt = WA(cpu, 1), pfd = WA(cpu, 2);
  gdi_ready(cpu);
  g_pixel_format = (int)fmt;
  glc_logf("gdi32: SetPixelFormat(hdc 0x%X, fmt %u, pfd 0x%X)", hdc, fmt, pfd);
  WRET(cpu, 3, TRUE);
}

void win_gdi32_DescribePixelFormat(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t fmt = WA(cpu, 1);
  uint32_t pfd = WA(cpu, 3);
  gdi_ready(cpu);
  if (fmt != 0 && fmt != 1 && fmt != (uint32_t)-1) {
    static int warned;
    glc_warn_once(&warned, "gdi32: DescribePixelFormat(%u) -> format 1", fmt);
  }
  write_pfd(cpu, pfd, 32, 24);
  WRET(cpu, 4, 1);
}

/* SwapBuffers is the frame boundary the engine uses: the GL renderer ends a
 * frame here.  Bridged straight to glc_present(), which swaps the EGL surface
 * when one is current and does nothing headless. */
void win_gdi32_SwapBuffers(struct cpu *cpu) {
  { extern unsigned srec_frame_count; srec_frame_count++; }
  WIN_BEGIN(cpu);
  static unsigned frames;
  static uint32_t t0_ms, t_mark_ms;
  static unsigned mark_frames;
  gdi_ready(cpu);
  glc_present();
  /* Pace matters: a stalled loop and a slow loop both "have frames".  Report the
   * elapsed time and the rate since the previous report, plus the overall average. */
  if (!t0_ms) t0_ms = t_mark_ms = (uint32_t)os_tick_ms();
  frames++;
  if ((frames % 30u) == 0u) {
    uint32_t now = (uint32_t)os_tick_ms();
    uint32_t d = now - t_mark_ms;
    double inst = d ? (double)(frames - mark_frames) * 1000.0 / (double)d : 0.0;
    uint32_t total = now - t0_ms;
    /* logf has no %f: print the rate in tenths of a frame per second */
    unsigned tenths = (unsigned)(inst * 10.0);
    double avg = total ? (double)frames * 1000.0 / (double)total : 0.0;
    unsigned avg_tenths = (unsigned)(avg * 10.0);
    win32_logf("frames=%u t=%u.%03us fps=%u.%u avg=%u.%u", frames,
               total / 1000u, total % 1000u, tenths / 10u, tenths % 10u,
               avg_tenths / 10u, avg_tenths % 10u);
    /* GUI/font probe: cumulative texture-source totals (SREC_GUI_PROBE=1). */
    { extern int srec_gui_probe;
    if (srec_gui_probe) {
      extern unsigned srec_gui_tex_calls, srec_gui_sub_calls;
      extern unsigned srec_gui_copy_calls, srec_gui_dp_calls;
      win32_logf("gui-probe: totals frame=%u tex=%u sub=%u copy=%u dp=%u",
                 frames, srec_gui_tex_calls, srec_gui_sub_calls,
                 srec_gui_copy_calls, srec_gui_dp_calls);
    } }
    /* Loading-gate trajectory (docs/evidence/loading_gate.md): dumps the
     * precache/async-cache state and the world-load counters every ~10 s, so a
     * stuck loading screen shows its values over time, not one sample. */
    {
      extern void srec_loadstate_report(struct cpu *cpu);
      if (frames == 60u || (frames % 600u) == 0u) srec_loadstate_report(cpu);
    }
    t_mark_ms = now;
    mark_frames = frames;
    /* Every ~5 s also say where every guest thread is: the last import each one
     * called names the wait it is blocked in, which is what the loading screen
     * needs when the progress stops but the frame loop keeps running. */
    if ((frames % 240u) == 0u) {
      /* perf-agent (task-14): everything in this block is diagnostic and walks
       * the guest heap (heap validate + heap report + the 256 MB console-heap
       * scan); on the phone that was a 0.4-0.6 s pause every 240 frames.
       * Host default ON (SREC_FRAME_DIAG=0 turns it off); device default OFF
       * (marker files/srec_frame_diag turns it on).  See srec_frame_diag in
       * srec_core.c.  Fault-time heap validation is untouched. */
      {
        extern int srec_frame_diag;
        if (srec_frame_diag) {
          extern void srec_watchdog_rings(void);
          extern void srec_thread_sample(void);
          extern void srec_thread_stacks(void);
          srec_watchdog_rings();
          srec_thread_sample();
          srec_thread_stacks();
          /* Heap integrity every 5 s: the free-list links live in freed blocks'
           * payloads; a guest overflow / write-after-free into one of them used to
           * crash win32_heap_alloc with a wild free-list pointer.  Name it early. */
          { extern int win32_heap_validate_all(void *cpu_p, const char *why);
            win32_heap_validate_all(cpu, "frame-loop"); }
          /* Same 5 s cadence: is the loader waiting for the guest heap? */
          win32_heap_report("frame-loop");
          /* Live engine-console view: new error/progress lines, if any. */
          {
            extern void srec_console_watch_tick(void);
            srec_console_watch_tick();
          }
        }
      }
    }
    if (frames == 600u) {
      /* ~12 s in: the load has long stopped; dump the main thread's last blocks
       * and locate the engine console in guest memory for the watcher. */
      extern void srec_record_dump(const char *why);
      extern void srec_record_off(void);
      extern void srec_console_watch_init(void);
      { extern int srec_frame_diag;
        if (srec_frame_diag) {
          srec_record_dump("frame 600");
          srec_console_watch_init();
        } else {
          srec_record_off();      /* stop the per-block ring without a dump */
        }
      }
    }
  }
  WEND(cpu, 1);
}

/* ---------------------------------------------------------------------- */
/* Device capabilities                                                    */
/* ---------------------------------------------------------------------- */
/* GetDeviceCaps indices (wingdi.h) */
enum {
  GDI_HORZRES = 8, GDI_VERTRES = 10, GDI_BITSPIXEL = 12, GDI_PLANES = 14,
  GDI_NUMBRUSHES = 16, GDI_NUMPENS = 18, GDI_NUMFONTS = 22, GDI_NUMCOLORS = 24,
  GDI_RASTERCAPS = 38, GDI_TEXTCAPS = 34, GDI_COLORRES = 108,
  GDI_SIZEPALETTE = 104, GDI_TECHNOLOGY = 2, GDI_DRIVERVERSION = 0
};

void win_gdi32_GetDeviceCaps(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  int index = (int)WA(cpu, 1);
  int w = 1280, h = 720;
  int result = 0;
  gdi_ready(cpu);
  glc_get_surface_size(&w, &h);
  switch (index) {
    case GDI_HORZRES: result = w; break;
    case GDI_VERTRES: result = h; break;
    case GDI_BITSPIXEL: result = 32; break;
    case GDI_PLANES: result = 1; break;
    case GDI_NUMCOLORS: result = -1; break;   /* true colour */
    case GDI_NUMBRUSHES: result = 16; break;
    case GDI_NUMPENS: result = 16; break;
    case GDI_NUMFONTS: result = 8; break;
    case GDI_COLORRES: result = 24; break;
    case GDI_SIZEPALETTE: result = 0; break;
    case GDI_RASTERCAPS: result = 0x0001 | 0x0002 | 0x0008 | 0x2000; break;
    case GDI_TEXTCAPS: result = 0x0001; break;
    case GDI_TECHNOLOGY: result = 1; break;      /* DT_RASDISPLAY */
    case GDI_DRIVERVERSION: result = 0x0400; break;
    /* Port extension: renderer limits that GDI has no slot for. */
    case 0x1000: result = 4096; break;           /* max texture size  */
    case 0x1001: result = 4096; break;           /* max viewport dim   */
    case 0x1002: result = 4; break;              /* texture units      */
    default:
      glc_warn_once(&g_warn_unsupported,
                    "gdi32: GetDeviceCaps(0x%X) -> 0 (not modelled)", index);
      result = 0;
      break;
  }
  WRET(cpu, 2, (uint32_t)result);
}

/* ---------------------------------------------------------------------- */
/* GDI objects: fonts, brushes, bitmaps, DCs                              */
/* ---------------------------------------------------------------------- */
void win_gdi32_CreateFontA(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  gdi_ready(cpu);
  WRET(cpu, 14, new_object());
}

void win_gdi32_CreateFontIndirectA(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  gdi_ready(cpu);
  WRET(cpu, 1, new_object());
}

void win_gdi32_CreateSolidBrush(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  gdi_ready(cpu);
  WRET(cpu, 1, new_object());
}

void win_gdi32_CreateCompatibleBitmap(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  gdi_ready(cpu);
  WRET(cpu, 3, new_object());
}

void win_gdi32_CreateCompatibleDC(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  gdi_ready(cpu);
  WRET(cpu, 1, GDI_DC_BASE | (g_next_obj++ & 0x0FFFu));
}

void win_gdi32_DeleteDC(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  gdi_ready(cpu);
  WRET(cpu, 1, TRUE);
}

void win_gdi32_DeleteObject(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  gdi_ready(cpu);
  WRET(cpu, 1, TRUE);
}

void win_gdi32_SelectObject(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  gdi_ready(cpu);
  WRET(cpu, 2, new_object());       /* "previous object", unused by the game */
}

/* GetObjectA(h, cb, out): LOGFONT / BITMAP / DIBSECTION fills. */
void win_gdi32_GetObjectA(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t cb = WA(cpu, 1), out = WA(cpu, 2);
  uint32_t n;
  gdi_ready(cpu);
  if (!out || cb == 0) { WRET(cpu, 3, 0); return; }
  n = cb;
  if (n > 92) n = 92;
  if (g_range(cpu, out, n)) {
    memset(cpu->mem + out, 0, n);
    if (n >= 32) {
      /* A LOGFONT with a usable face name beats an all-zero struct. */
      static const char face[] = "Arial";
      memcpy(cpu->mem + out + n - 32, face, sizeof face);
      /* lfHeight = -12 */
      g_st32(cpu, out, (uint32_t)(int32_t)-12);
    }
  }
  WRET(cpu, 3, n);
}

/* ---------------------------------------------------------------------- */
/* Text and blitting (no-ops that keep the caller happy)                  */
/* ---------------------------------------------------------------------- */
void win_gdi32_TextOutW(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  gdi_ready(cpu);
  WRET(cpu, 5, TRUE);
}

void win_gdi32_GetTextExtentPoint32W(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t str = WA(cpu, 1), count = WA(cpu, 2), out = WA(cpu, 3);
  SIZE sz;
  gdi_ready(cpu);
  /* 8 px per WCHAR, 16 px high: only used to lay out debug text. */
  sz.cx = (LONG)count * 8;
  sz.cy = 16;
  if (out && g_range(cpu, out, (uint32_t)sizeof sz))
    memcpy(cpu->mem + out, &sz, sizeof sz);
  (void)str;
  WRET(cpu, 4, TRUE);
}

void win_gdi32_SetTextColor(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t prev = g_text_color;
  gdi_ready(cpu);
  g_text_color = WA(cpu, 1) & 0x00FFFFFFu;
  WRET(cpu, 2, prev);
}

void win_gdi32_SetBkColor(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t prev = g_bk_color;
  gdi_ready(cpu);
  g_bk_color = WA(cpu, 1) & 0x00FFFFFFu;
  WRET(cpu, 2, prev);
}

void win_gdi32_SetBkMode(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  int prev = g_bk_mode;
  gdi_ready(cpu);
  g_bk_mode = (int)WA(cpu, 1);
  WRET(cpu, 2, (uint32_t)prev);
}

void win_gdi32_SetTextAlign(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  int prev = g_text_align;
  gdi_ready(cpu);
  g_text_align = (int)WA(cpu, 1);
  WRET(cpu, 2, (uint32_t)prev);
}

void win_gdi32_SetStretchBltMode(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  int prev = g_stretch_mode;
  gdi_ready(cpu);
  g_stretch_mode = (int)WA(cpu, 1);
  WRET(cpu, 2, (uint32_t)prev);
}

void win_gdi32_Rectangle(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  gdi_ready(cpu);
  WRET(cpu, 5, TRUE);
}

void win_gdi32_BitBlt(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  gdi_ready(cpu);
  WRET(cpu, 9, TRUE);
}

void win_gdi32_StretchBlt(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  gdi_ready(cpu);
  WRET(cpu, 11, TRUE);
}

void win_gdi32_SetPixel(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t color = WA(cpu, 3);
  gdi_ready(cpu);
  WRET(cpu, 4, color);
}

void win_gdi32_GetPixel(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  gdi_ready(cpu);
  WRET(cpu, 3, 0xFFFFFFFFu);        /* CLR_INVALID */
}

/* ---------------------------------------------------------------------- */
/* DIBs                                                                   */
/* ---------------------------------------------------------------------- */
/* CreateDIBSection(hdc, bmi, usage, bits, section, offset): hand back guest
 * memory for the pixels so the caller can write into it; the port only uses
 * this for software cursor/loading images. */
void win_gdi32_CreateDIBSection(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t bmi = WA(cpu, 1), usage = WA(cpu, 2), bits_out = WA(cpu, 3);
  uint32_t width = 0, height = 0, bpp = 32, bytes, base;
  gdi_ready(cpu);
  if (g_range(cpu, bmi, 40)) {
    width = g_ld32(cpu, bmi + 4);
    height = g_ld32(cpu, bmi + 8);
    bpp = g_ld16(cpu, bmi + 14);
    if ((int32_t)height < 0) height = (uint32_t)(-(int32_t)height);
  }
  if (!width || !height) { width = 64; height = 64; }
  if (bpp < 8 || bpp > 32) bpp = 32;
  bytes = width * height * (bpp / 8);
  if (bytes == 0 || bytes > 64u * 1024u * 1024u) {
    glc_warn_once(&g_warn_dib, "gdi32: CreateDIBSection(%ux%u %ubpp) refused",
                  width, height, bpp);
    WRET(cpu, 6, 0);
  }
  base = g_dib_next;
  if (!base) {
    base = win32_va_alloc(cpu, 0, 1u << 22,
                          MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    g_dib_next = base;
  }
  if (!base || !g_range(cpu, base, bytes)) {
    glc_warn_once(&g_warn_dib, "gdi32: CreateDIBSection out of guest memory");
    WRET(cpu, 6, 0);
  }
  memset(cpu->mem + base, 0, bytes);
  if (bits_out && g_range(cpu, bits_out, 4)) g_st32(cpu, bits_out, base);
  (void)usage;
  WRET(cpu, 6, new_object());
}

/* GetDIBits(hdc, hbm, start, lines, bits, bmi, usage) */
void win_gdi32_GetDIBits(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t lines = WA(cpu, 3), bits = WA(cpu, 4), bmi = WA(cpu, 5);
  gdi_ready(cpu);
  if (bmi && g_range(cpu, bmi, 40)) {
    uint32_t width = g_ld32(cpu, bmi + 4);
    uint32_t bpp = g_ld16(cpu, bmi + 14);
    uint32_t want;
    if (bpp < 8 || bpp > 32) bpp = 32;
    want = width * lines * (bpp / 8);
    if (bits && want && g_range(cpu, bits, want)) memset(cpu->mem + bits, 0, want);
    /* BI_RGB, no compression */
    g_st32(cpu, bmi + 16, 0);
    g_st32(cpu, bmi + 20, want);
  }
  WRET(cpu, 7, lines);
}

/* ---------------------------------------------------------------------- */
/* Gamma ramps                                                            */
/* ---------------------------------------------------------------------- */
void win_gdi32_SetDeviceGammaRamp(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  gdi_ready(cpu);
  /* A real ramp would need the platform's display API; the engine only uses
   * this for the brightness slider, so accept and ignore. */
  WRET(cpu, 2, TRUE);
}

void win_gdi32_GetDeviceGammaRamp(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t ramp = WA(cpu, 1);
  int i;
  gdi_ready(cpu);
  if (ramp && g_range(cpu, ramp, 3 * 256 * 2)) {
    uint16_t *p = (uint16_t *)(void *)(cpu->mem + ramp);
    for (i = 0; i < 3 * 256; i++) p[i] = (uint16_t)(i & 0xFF ? (i & 0xFF) * 257 : 0);
    for (i = 0; i < 256; i++) {
      p[i] = (uint16_t)(i * 257);
      p[256 + i] = (uint16_t)(i * 257);
      p[512 + i] = (uint16_t)(i * 257);
    }
  }
  WRET(cpu, 2, TRUE);
}
