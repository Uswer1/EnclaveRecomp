/* surface_gate.h -- plausibility gate for guest surface descriptors.
 *
 * WHY
 *   Every 2D blit/upload shim consumes geometry taken out of a guest object:
 *   height, pitch, pixel format, and the pixel pointer itself.  A wrong field
 *   offset, a struct-layout mismatch or a pointer to the wrong object does not
 *   fault -- it silently yields plausible-looking garbage (the round that
 *   produced this file logged h=0x1F2C14A4 pitch=0x2226B065 fmt=0x1B1F1063
 *   from a *pixel buffer* that the shim believed was a CImage) and the engine
 *   then presents a random rectangle.  The gate turns that class of bug into
 *   one log line that names the field, its value and the call site, so the
 *   next round starts from the violation instead of from a screenshot.
 *
 * MEASURED CONTRACT (MSystem.dll `CTextureContainer_Video_Bink::BuildInto`)
 *   The guest descriptor (CImage) is `[[ebp+0xc]]`, i.e. the object reached by
 *   `mov eax,[ebx]` at 0x1011AF01, and the guest reads:
 *       +0x14  height (rows)            -> pushed as BinkCopyToBuffer destheight
 *       +0x18  pitch  (bytes per row)   -> pushed as destpitch
 *       +0x1c  pixel format (small enum)-> switch at 0x1011AF03 selects the
 *                                           Bink surface type (1..5)
 *   A real movie destination is 1024x512 with pitch 4096, format 5
 *   (`bink shim: BinkCopyToBuffer ... dest h=512 pitch=4096 (w=1024)`).
 *
 * USAGE (log only -- never aborts, one line per violation, bounded per site)
 *   #include "surface_gate.h"                -- port/win32/include is on the
 *                                            -- include path of every layer
 *   srec_sg_descriptor("video:blit", pc, img, h, pitch, fmt);
 *   srec_sg_copy("bink:copy", pc, dest, pitch, height, bpp, flags);
 *   srec_sg_buffer("bink:copy", pc, dest);
 *
 *   Compile out with -DSREC_SURFACE_GATE=0.  A violation reads
 *       surface-gate: video:blit height=0x1f2c14a4 bad (want 1..2048) pc=1011aefe img=404a81c4
 *
 * WHY THIS LIVES IN win32/include
 *   The Win32/GL/video shims and srec_core.c all see this directory on both
 *   the Windows harness and the APK (target_include_directories in the frozen
 *   CMakeLists), so one header covers every layer without a link dependency.
 */
#ifndef SREC_SURFACE_GATE_H
#define SREC_SURFACE_GATE_H

#include <stdint.h>

#ifndef SREC_SURFACE_GATE
#define SREC_SURFACE_GATE 1
#endif

/* Guest heap window: the port's arena/heap objects (CImage, CTexture, handles)
 * are allocated here (observed 0x40338c50, 0x404a81c4, 0x4040cb70).  Modules
 * live at 0x10000000/0x18000000/0x30000000 and the registry at 0x50000000+,
 * so anything outside this window is not a descriptor. */
#ifndef SREC_SG_HEAP_LO
#define SREC_SG_HEAP_LO 0x40000000u
#endif
#ifndef SREC_SG_HEAP_HI
#define SREC_SG_HEAP_HI 0x80000000u
#endif

#define SREC_SG_SITES 8u
#define SREC_SG_PER_SITE 6u

void srec_logf(const char *fmt, ...);

#if SREC_SURFACE_GATE
typedef struct {
  const char *site;   /* pointer identity: string literals of one TU */
  unsigned reported;
} srec_sg_slot;

static srec_sg_slot srec_sg_slots[SREC_SG_SITES];

/* Bounded reporting: at most SREC_SG_PER_SITE lines per site, SREC_SG_SITES
 * distinct sites, then silence (a flood would hide the first, useful line). */
static void srec_sg_emit(const char *site, uint32_t pc, uint32_t obj,
                         const char *field, uint32_t value, const char *why) {
  unsigned i, freeslot = SREC_SG_SITES;
  for (i = 0; i < SREC_SG_SITES; i++) {
    if (srec_sg_slots[i].site == site) {
      if (srec_sg_slots[i].reported >= SREC_SG_PER_SITE) return;
      srec_sg_slots[i].reported++;
      srec_logf("surface-gate: %s %s=%x bad (%s) pc=%x img=%x\n", site, field,
                (unsigned)value, why, (unsigned)pc, (unsigned)obj);
      return;
    }
    if (!srec_sg_slots[i].site && freeslot == SREC_SG_SITES) freeslot = i;
  }
  if (freeslot == SREC_SG_SITES) return;
  srec_sg_slots[freeslot].site = site;
  srec_sg_slots[freeslot].reported = 1;
  srec_logf("surface-gate: %s %s=%x bad (%s) pc=%x img=%x\n", site, field,
            (unsigned)value, why, (unsigned)pc, (unsigned)obj);
}

static int srec_sg_in_heap(uint32_t p) {
  return p >= SREC_SG_HEAP_LO && p < SREC_SG_HEAP_HI;
}

/* A pixel buffer the shim is about to write through: non-null, inside the heap
 * window.  (Descriptor pointers get the stricter aligned check below.) */
static void srec_sg_buffer(const char *site, uint32_t pc, uint32_t buf) {
  if (!buf) {
    srec_sg_emit(site, pc, buf, "buffer", 0, "null pixel buffer");
  } else if (!srec_sg_in_heap(buf)) {
    srec_sg_emit(site, pc, buf, "buffer", buf, "outside guest heap window");
  }
}

/* The descriptor itself: aligned, in the heap window.  Reported before the
 * field checks so a wrong base object is not mistaken for wrong fields. */
static int srec_sg_object(const char *site, uint32_t pc, uint32_t img) {
  if (!img) {
    srec_sg_emit(site, pc, img, "img", 0, "null descriptor");
    return 0;
  }
  if (img & 3u) {
    srec_sg_emit(site, pc, img, "img", img, "not dword aligned");
    return 0;
  }
  if (!srec_sg_in_heap(img)) {
    srec_sg_emit(site, pc, img, "img", img, "outside guest heap window");
    return 0;
  }
  return 1;
}

/* Descriptor fields (CImage): height/pitch/format.  bpp is 0 when unknown. */
static int srec_sg_descriptor(const char *site, uint32_t pc, uint32_t img,
                              uint32_t height, uint32_t pitch, uint32_t fmt) {
  int ok = srec_sg_object(site, pc, img);
  if (height < 1u || height > 2048u) {
    srec_sg_emit(site, pc, img, "height", height, "want 1..2048");
    ok = 0;
  }
  if (pitch < 256u || pitch > 16384u || (pitch & 1u)) {
    srec_sg_emit(site, pc, img, "pitch", pitch, "want even 256..16384");
    ok = 0;
  }
  if (fmt < 1u || fmt > 64u) {
    srec_sg_emit(site, pc, img, "format", fmt, "not a known pixel format");
    ok = 0;
  }
  return ok;
}

/* Plain 2D dimensions of an upload/blit (glDrawPixels, glTexImage2D, ...):
 * the engine's surfaces are at most 2048 a side; zero or 0x1F2C14A4-class
 * values are a wrong offset, not a big surface. */
static int srec_sg_dims(const char *site, uint32_t pc, const char *what,
                        uint32_t w, uint32_t h) {
  int ok = 1;
  if (w < 1u || w > 2048u) {
    srec_sg_emit(site, pc, w, what, w, "width want 1..2048");
    ok = 0;
  }
  if (h < 1u || h > 2048u) {
    srec_sg_emit(site, pc, w, what, h, "height want 1..2048");
    ok = 0;
  }
  return ok;
}

/* Explicit-argument blit entry points (BinkCopyToBuffer, glDrawPixels, ...).
 * flags is the Bink surface-type word when bpp != 0, else 0. */static int srec_sg_copy(const char *site, uint32_t pc, uint32_t dest,
                        uint32_t pitch, uint32_t height, unsigned bpp,
                        uint32_t flags) {
  int ok = 1;
  srec_sg_buffer(site, pc, dest);
  if (height < 1u || height > 2048u) {
    srec_sg_emit(site, pc, dest, "destheight", height, "want 1..2048");
    ok = 0;
  }
  if (pitch < 256u || pitch > 16384u || (pitch & 1u)) {
    srec_sg_emit(site, pc, dest, "destpitch", pitch, "want even 256..16384");
    ok = 0;
  }
  if (bpp && (pitch % bpp)) {
    srec_sg_emit(site, pc, dest, "destpitch", pitch, "not a multiple of bpp");
    ok = 0;
  }
  if (flags && (flags & 0xFFu) == 0u) {
    srec_sg_emit(site, pc, dest, "flags", flags, "surface type 0");
    ok = 0;
  }
  return ok;
}
#else  /* SREC_SURFACE_GATE */
static void srec_sg_buffer(const char *s, uint32_t p, uint32_t b) { (void)s; (void)p; (void)b; }
static int srec_sg_object(const char *s, uint32_t p, uint32_t i) { (void)s; (void)p; return i != 0; }
static int srec_sg_dims(const char *s, uint32_t p, const char *w, uint32_t a,
                        uint32_t b) {
  (void)s; (void)p; (void)w; (void)a; (void)b; return 1;
}
static int srec_sg_descriptor(const char *s, uint32_t p, uint32_t i, uint32_t h,
                              uint32_t pi, uint32_t f) {
  (void)s; (void)p; (void)i; (void)h; (void)pi; (void)f; return 1;
}
static int srec_sg_copy(const char *s, uint32_t p, uint32_t d, uint32_t pi,
                        uint32_t h, unsigned b, uint32_t f) {
  (void)s; (void)p; (void)d; (void)pi; (void)h; (void)b; (void)f; return 1;
}
#endif /* SREC_SURFACE_GATE */

#endif /* SREC_SURFACE_GATE_H */
