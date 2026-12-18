/* test_shim.c -- exercise the real Win32 stubs through the stdcall contract.
 *
 * The main test (test_gl.c) checks the compatibility layer through its own API.
 * This file checks the *other* half: that `win_opengl32_*` / `win_gdi32_*` read
 * their arguments at the right stack offsets, keep 8-byte (double) arguments
 * straight, and pop exactly `4 + 4*nslots` bytes while setting cpu->pc to the
 * return address -- the contract in port/win32/include/win32.h.
 *
 * It builds a fake cpu_t over a flat guest memory, pushes a return address plus
 * the arguments exactly as SREC_CALL_NATIVE does, calls the stub, and asserts the
 * ABI and the observed effect.  The win32 shim's own unit test does the same for
 * kernel32/user32 ("abi: every stub restored esp and set pc to the return
 * address"); this is the graphics-side equivalent.
 */
#include "win32_internal.h"
#include "srec.h"
#include "gl_compat.h"
#include "win_gles.h"

/* ---------------------------------------------------------------------- */
/* The little bit of the Win32 shim the graphics stubs link against        */
/* ---------------------------------------------------------------------- */
int win32_trace_level;
static int g_log_lines;

void win32_logf(const char *fmt, ...) {
  (void)fmt;
  g_log_lines++;
}

void win32_trace(const char *dll, const char *fn, const char *fmt, ...) {
  (void)dll; (void)fn; (void)fmt;
}

unsigned g_strcpy_out(cpu_t *cpu, uint32_t addr, char *dst, unsigned cap) {
  unsigned i = 0;
  if (cap == 0) return 0;
  while (i + 1 < cap) {
    char c = (char)g_ld8(cpu, addr + i);
    dst[i] = c;
    if (!c) return i;
    i++;
  }
  dst[i] = 0;
  return i;
}

/* dst is a guest address in this shim (see win32_internal.h). */
void g_strcpy_in(cpu_t *cpu, char *dst, unsigned cap, const char *src) {
  uint32_t a = (uint32_t)(uintptr_t)dst;
  uint32_t i = 0;
  if (!cap) return;
  while (src[i] && i + 1 < cap) {
    g_st8(cpu, a + i, (uint8_t)src[i]);
    i++;
  }
  g_st8(cpu, a + i, 0);
}

unsigned g_wstrcpy_out(cpu_t *cpu, uint32_t addr, WCHAR *dst, unsigned cap) {
  (void)cpu; (void)addr;
  if (cap) dst[0] = 0;
  return 0;
}

/* The stubs allocate one guest scratch page for returned strings. */
#define SHIM_SCRATCH 0x00080000u
uint32_t win32_va_alloc(cpu_t *cpu, uint32_t addr, uint32_t size,
                        uint32_t type, uint32_t protect) {
  (void)cpu; (void)addr; (void)size; (void)type; (void)protect;
  return SHIM_SCRATCH;
}

/* ---------------------------------------------------------------------- */
/* Fake CPU                                                                */
/* ---------------------------------------------------------------------- */
#define TEST_MEM_SIZE 0x00100000u
#define TEST_STACK 0x00001000u
#define TEST_RET 0x00ABCDEFu

static uint8_t g_mem[TEST_MEM_SIZE];
static cpu_t g_test_cpu;

/* srec.h declares these; the layer's test only needs the 32-bit ones. */
int32_t load32(cpu_t *c, uint32_t a) {
  int32_t v = 0;
  if (a + 4 <= c->mem_size) memcpy(&v, c->mem + a, 4);
  return v;
}
int16_t load16(cpu_t *c, uint32_t a) {
  int16_t v = 0;
  if (a + 2 <= c->mem_size) memcpy(&v, c->mem + a, 2);
  return v;
}
int8_t load8(cpu_t *c, uint32_t a) {
  return (a < c->mem_size) ? (int8_t)c->mem[a] : 0;
}
void store32(cpu_t *c, uint32_t a, uint32_t v) {
  if (a + 4 <= c->mem_size) memcpy(c->mem + a, &v, 4);
}
void store16(cpu_t *c, uint32_t a, uint16_t v) {
  if (a + 2 <= c->mem_size) memcpy(c->mem + a, &v, 2);
}
void store8(cpu_t *c, uint32_t a, uint8_t v) {
  if (a < c->mem_size) c->mem[a] = v;
}

/* ---------------------------------------------------------------------- */
/* Harness                                                                */
/* ---------------------------------------------------------------------- */
extern void test_check_public(int ok, const char *what);   /* test_gl.c */

static void reset_cpu(void) {
  memset(&g_test_cpu, 0, sizeof g_test_cpu);
  g_test_cpu.mem = g_mem;
  g_test_cpu.mem_size = TEST_MEM_SIZE;
  g_test_cpu.esp = TEST_STACK + 0x400;      /* room below for the argument pushes */
  g_test_cpu.pc = 0;
}

/* Push a return address and `nslots` dwords, call the stub, verify the ABI.
 * Returns the stub's eax (undefined for a void stub). */
static uint32_t call_stub(void (*fn)(cpu_t *), const uint32_t *args,
                          unsigned nslots, int *abi_ok) {
  uint32_t sp = TEST_STACK;
  unsigned i;
  for (i = 0; i < nslots; i++) store32(&g_test_cpu, sp + 4 + 4 * i, args[i]);
  store32(&g_test_cpu, sp, TEST_RET);
  g_test_cpu.esp = sp;
  g_test_cpu.pc = 0;
  fn(&g_test_cpu);
  if (abi_ok) {
    *abi_ok = (g_test_cpu.esp == sp + 4 + 4 * nslots) && (g_test_cpu.pc == TEST_RET);
  }
  return g_test_cpu.eax;
}

static uint32_t f2u(float f) {
  uint32_t u;
  memcpy(&u, &f, 4);
  return u;
}

static uint32_t d2u_lo(double d) {
  uint64_t u;
  memcpy(&u, &d, 8);
  return (uint32_t)(u & 0xFFFFFFFFu);
}

static uint32_t d2u_hi(double d) {
  uint64_t u;
  memcpy(&u, &d, 8);
  return (uint32_t)(u >> 32);
}

/* ---------------------------------------------------------------------- */
/* Checks                                                                 */
/* ---------------------------------------------------------------------- */
#define CHECK(cond, what) test_check_public((cond) ? 1 : 0, (what))

void shim_test(void) {
  int abi = 0;
  uint32_t a[16];

  reset_cpu();
  glc_set_guest_memory(g_mem, TEST_MEM_SIZE);

  /* --- 0 arguments, void return ------------------------------------- */
  glc_flush_batch();
  abi = 0;
  call_stub(win_opengl32_glLoadIdentity, a, 0, &abi);
  CHECK(abi, "shim: glLoadIdentity (0 args) restores esp and sets pc");

  /* --- 1 int argument ---------------------------------------------- */
  abi = 0;
  a[0] = GL_DEPTH_TEST;
  call_stub(win_opengl32_glEnable, a, 1, &abi);
  CHECK(abi, "shim: glEnable (1 arg) restores esp and sets pc");
  CHECK(glc_is_enabled(GL_DEPTH_TEST), "shim: glEnable really enabled the cap");
  call_stub(win_opengl32_glDisable, a, 1, &abi);

  /* --- floats ------------------------------------------------------- */
  glc_matrix_mode(GL_MODELVIEW);
  glc_load_identity();
  abi = 0;
  a[0] = f2u(1.0f); a[1] = f2u(2.0f); a[2] = f2u(3.0f);
  call_stub(win_opengl32_glTranslatef, a, 3, &abi);
  CHECK(abi, "shim: glTranslatef (3 float args) restores esp and sets pc");
  {
    float m[16];
    glc_get_matrix(GL_MODELVIEW, m);
    CHECK((m[12] > 0.999f && m[12] < 1.001f) && (m[13] > 1.999f && m[13] < 2.001f),
          "shim: glTranslatef moved the matrix to (1,2,3)");
  }

  /* --- 4 floats ----------------------------------------------------- */
  abi = 0;
  a[0] = f2u(0.25f); a[1] = f2u(0.5f); a[2] = f2u(0.75f); a[3] = f2u(1.0f);
  call_stub(win_opengl32_glColor4f, a, 4, &abi);
  CHECK(abi, "shim: glColor4f (4 args) restores esp and sets pc");
  CHECK(glc_st.cur_color[0] > 0.24f && glc_st.cur_color[0] < 0.26f,
        "shim: glColor4f reached the state shadow");

  /* --- doubles (two stack slots each) ------------------------------- */
  glc_matrix_mode(GL_PROJECTION);
  glc_load_identity();
  a[0] = d2u_lo(-1.0); a[1] = d2u_hi(-1.0);
  a[2] = d2u_lo(1.0);  a[3] = d2u_hi(1.0);
  a[4] = d2u_lo(-1.0); a[5] = d2u_hi(-1.0);
  a[6] = d2u_lo(1.0);  a[7] = d2u_hi(1.0);
  a[8] = d2u_lo(1.0);  a[9] = d2u_hi(1.0);
  a[10] = d2u_lo(10.0); a[11] = d2u_hi(10.0);
  abi = 0;
  call_stub(win_opengl32_glFrustum, a, 12, &abi);
  CHECK(abi, "shim: glFrustum (6 doubles = 12 slots) restores esp and sets pc");
  {
    float p[16];
    glc_get_matrix(GL_PROJECTION, p);
    CHECK((p[10] > -1.223f && p[10] < -1.221f) && (p[11] == -1.0f) &&
              (p[14] > -2.223f && p[14] < -2.221f),
          "shim: glFrustum parsed six doubles into the projection matrix");
  }

  /* --- one pointer argument ----------------------------------------- */
  {
    static const float identity[16] = {1, 0, 0, 0, 0, 1, 0, 0,
                                       0, 0, 1, 0, 0, 0, 0, 1};
    memcpy(g_mem + 0x200, identity, sizeof identity);
    abi = 0;
    a[0] = 0x200;
    call_stub(win_opengl32_glLoadMatrixf, a, 1, &abi);
    CHECK(abi, "shim: glLoadMatrixf (guest pointer) restores esp and sets pc");
  }

  /* --- immediate mode end to end ------------------------------------ */
  glc_matrix_reset();
  glc_state_reset();
  glc_flush_batch();
  abi = 0;
  a[0] = GL_QUADS;
  call_stub(win_opengl32_glBegin, a, 1, &abi);
  CHECK(abi, "shim: glBegin (1 arg) restores esp and sets pc");
  CHECK(glc_in_begin(), "shim: glBegin put the accumulator in begin state");
  {
    struct { float x, y, z; } quad[4] = {{0, 0, 0}, {1, 0, 0}, {1, 1, 0}, {0, 1, 0}};
    int i;
    for (i = 0; i < 4; i++) {
      a[0] = f2u(quad[i].x);
      a[1] = f2u(quad[i].y);
      a[2] = f2u(quad[i].z);
      call_stub(win_opengl32_glVertex3f, a, 3, &abi);
      if (!abi) break;
    }
    CHECK(abi, "shim: glVertex3f (3 floats) restores esp and sets pc x4");
  }
  call_stub(win_opengl32_glEnd, a, 0, &abi);
  CHECK(abi, "shim: glEnd (0 args) restores esp and sets pc");
  CHECK(glc_batch_vertex_count() == 6,
        "shim: a QUAD submitted through the guest ABI expands to 6 vertices");
  {
    const glc_vertex *v = glc_test_last_batch(&abi);
    glc_flush_batch();
    v = glc_test_last_batch(&abi);
    CHECK(v != NULL && abi == 6,
          "shim: the batch reached the backend as 6 triangles-vertices");
    if (v && abi == 6) {
      CHECK(v[3].px > -0.001f && v[3].px < 0.001f && v[4].px > 0.999f &&
                v[4].px < 1.001f && v[5].py > 0.999f && v[5].py < 1.001f,
            "shim: quad winding survives the guest-to-GPU path");
    }
  }

  /* --- 9 arguments with a guest pointer ----------------------------- */
  {
    uint32_t ids[1] = {0};
    a[0] = 1;                     /* n */
    a[1] = 0x300;                 /* guest ids out */
    abi = 0;
    call_stub(win_opengl32_glGenTextures, a, 2, &abi);
    CHECK(abi, "shim: glGenTextures (2 args) restores esp and sets pc");
    ids[0] = (uint32_t)load32(&g_test_cpu, 0x300);
    CHECK(ids[0] != 0, "shim: glGenTextures wrote a texture id to guest memory");

    memset(g_mem + 0x400, 0x5A, 16 * 16 * 4);
    abi = 0;
    a[0] = GL_TEXTURE_2D; a[1] = 0; a[2] = GL_RGBA;
    a[3] = 16; a[4] = 16; a[5] = 0; a[6] = GL_RGBA;
    a[7] = GL_UNSIGNED_BYTE; a[8] = 0x400;
    a[1] = 0;                                           /* level 0 */
    {
      uint32_t bind_args[2];
      bind_args[0] = GL_TEXTURE_2D;
      bind_args[1] = ids[0];
      call_stub(win_opengl32_glBindTexture, bind_args, 2, &abi);
      CHECK(abi, "shim: glBindTexture (2 args) restores esp and sets pc");
    }
    abi = 0;
    call_stub(win_opengl32_glTexImage2D, a, 9, &abi);
    CHECK(abi, "shim: glTexImage2D (9 args) restores esp and sets pc");
  }

  /* --- return values ----------------------------------------------- */
  abi = 0;
  a[0] = 0;
  {
    uint32_t r = call_stub(win_opengl32_glGetError, a, 0, &abi);
    CHECK(abi && r == 0, "shim: glGetError returns GL_NO_ERROR");
  }
  {
    uint32_t r;
    a[0] = GL_VERSION;
    r = call_stub(win_opengl32_glGetString, a, 1, &abi);
    CHECK(abi, "shim: glGetString (1 arg) restores esp and sets pc");
    CHECK(r == SHIM_SCRATCH, "shim: glGetString returns the guest scratch address");
    {
      char buf[64];
      unsigned i;
      for (i = 0; i + 1 < sizeof buf; i++) buf[i] = (char)load8(&g_test_cpu, r + i);
      buf[sizeof buf - 1] = 0;
      CHECK(buf[0] == '1' && buf[1] == '.', "shim: GL_VERSION starts with \"1.\"");
    }
  }
  {
    uint32_t r;
    a[0] = 0x00000000u;           /* whatever HDC */
    a[1] = 0;                     /* NULL PFD */
    r = call_stub(win_gdi32_ChoosePixelFormat, a, 2, &abi);
    CHECK(abi && r == 1, "shim: ChoosePixelFormat returns format 1");
  }
  {
    uint32_t r;
    a[0] = 0x00041000u;           /* hdc   */
    a[1] = 1;                     /* iFormat */
    a[2] = 40;                    /* nBytes  */
    a[3] = 0x500;                 /* PFD out */
    r = call_stub(win_gdi32_DescribePixelFormat, a, 4, &abi);
    CHECK(abi && r == 1, "shim: DescribePixelFormat reports one format");
    CHECK(load8(&g_test_cpu, 0x500) == 40, "shim: PFD.nSize is 40");
    CHECK(load8(&g_test_cpu, 0x500 + 9) == 32, "shim: PFD.cColorBits is 32");
    CHECK(load8(&g_test_cpu, 0x500 + 23) == 24, "shim: PFD.cDepthBits is 24");
  }
  {
    /* SwapBuffers must forward to present without a context */
    abi = 0;
    a[0] = 0x00041000u;
    call_stub(win_gdi32_SwapBuffers, a, 1, &abi);
    CHECK(abi, "shim: SwapBuffers (1 arg) restores esp and sets pc");
  }
  {
    uint32_t r;
    a[0] = 0x00041000u;
    a[1] = 12;                    /* BITSPIXEL */
    r = call_stub(win_gdi32_GetDeviceCaps, a, 2, &abi);
    CHECK(abi && r == 32, "shim: GetDeviceCaps(BITSPIXEL) is 32");
  }
  {
    /* glGetIntegerv through the guest pointer */
    uint32_t r;
    a[0] = GL_MAX_TEXTURE_SIZE;
    a[1] = 0x600;
    call_stub(win_opengl32_glGetIntegerv, a, 2, &abi);
    r = (uint32_t)load32(&g_test_cpu, 0x600);
    CHECK(abi && r == 4096, "shim: glGetIntegerv(GL_MAX_TEXTURE_SIZE) is 4096");
  }
  {
    /* wglGetProcAddress must be NULL, the whole extension story depends on it */
    uint32_t r;
    const char *name = "glActiveTextureARB";
    uint32_t i;
    for (i = 0; name[i]; i++) store8(&g_test_cpu, 0x700 + i, (uint8_t)name[i]);
    store8(&g_test_cpu, 0x700 + i, 0);
    a[0] = 0x700;
    r = call_stub(win_opengl32_wglGetProcAddress, a, 1, &abi);
    CHECK(abi && r == 0, "shim: wglGetProcAddress returns NULL (fixed-function path)");
  }
  {
    /* Direct3DCreate8 -> NULL, once */
    uint32_t r;
    a[0] = 0x220;
    r = call_stub(win_d3d8_Direct3DCreate8, a, 1, &abi);
    CHECK(abi && r == 0, "shim: Direct3DCreate8 returns NULL");
  }
  {
    /* gluOrtho2D: 4 doubles = 8 slots */
    glc_matrix_mode(GL_PROJECTION);
    glc_load_identity();
    a[0] = d2u_lo(0.0); a[1] = d2u_hi(0.0);
    a[2] = d2u_lo(640.0); a[3] = d2u_hi(640.0);
    a[4] = d2u_lo(480.0); a[5] = d2u_hi(480.0);
    a[6] = d2u_lo(0.0); a[7] = d2u_hi(0.0);
    abi = 0;
    call_stub(win_glu32_gluOrtho2D, a, 8, &abi);
    CHECK(abi, "shim: gluOrtho2D (4 doubles = 8 slots) restores esp and sets pc");
  }

  glc_set_guest_memory(NULL, 0);
  glc_flush_batch();
  glc_state_reset();
  glc_texture_reset();
}
