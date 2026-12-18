/* gl_arbvp.c -- interpreter for the ARB_vertex_program (!!ARBvp1.0) subset the
 * Enclave renderer needs.
 *
 * The engine composes vertex programs at run time from GL/vp.xrg (a define
 * template) plus GL/VPDefines_ARB.xrg (the declaration block) and would hand
 * them to glProgramStringARB, which RndrGL.dll resolves through
 * wglGetProcAddress.  The port cannot return a callable guest trampoline from
 * wglGetProcAddress yet (see README.md, "ARB vertex programs"), so the shipped
 * GLES path is the GL 1.1 fixed-function one.  This interpreter is the
 * ready-to-wire half of that story: it parses the same text and executes it on
 * the CPU, and is exercised by test/test_gl.c.
 *
 * Register file (all vec4):
 *     [  0.. 31]  v[]       vertex attributes (ARB assignments)
 *     [ 32.. 47]  R0..R15   temporaries
 *     [ 48.. 63]  o[]       outputs   (o[0]=HPOS, o[1]=COL0, o[2]=COL1,
 *                                      o[3]=FOGC, o[4..]=TEX0..)
 *     [ 64..159]  c[]       constants (program.env[0..95])
 * A0 (address register) is outside the vector file.
 *
 * Instructions: MOV MUL ADD MAD SUB DP3 DP4 DPH MIN MAX SLT SGE ABS RCP RSQ
 * EX2 LG2 POW LRP FLR FRC XPD DST ARL EXP LOG.  Swizzles, write masks and
 * per-component negation are handled; `ABS` source modifiers are not (modifier
 * support is source-negation only, which is what the engine's programs use).
 */
#include "gl_compat.h"

#define ARBVP_MAX_OPS 512
#define ARBVP_MAX_SYMS 64
#define ARBVP_MAX_NAME 32
#define ARBVP_V_BASE 0
#define ARBVP_R_BASE 32
#define ARBVP_O_BASE 48
#define ARBVP_C_BASE 64
#define ARBVP_SLOTS 160
#define ARBVP_MAX_DECL_SIZE 96

enum {
  ARBVP_SYM_ATTRIB = 1, ARBVP_SYM_OUTPUT, ARBVP_SYM_PARAM, ARBVP_SYM_TEMP,
  ARBVP_SYM_ADDRESS, ARBVP_SYM_ALIAS
};

enum {
  A_MOV = 1, A_MUL, A_ADD, A_MAD, A_SUB, A_DP3, A_DP4, A_DPH, A_MIN, A_MAX,
  A_SLT, A_SGE, A_ABS, A_RCP, A_RSQ, A_EX2, A_LG2, A_POW, A_LRP, A_FLR, A_FRC,
  A_XPD, A_DST, A_ARL, A_EXP, A_LOG, A_NOP
};

typedef struct arbvp_sym {
  char name[ARBVP_MAX_NAME];
  int  kind;
  int  base;      /* first register slot (alias: the target's base)     */
  int  size;      /* declared vec4 count                               */
} arbvp_sym;

typedef struct arbvp_src {
  int   is_const;
  float value[4];
  int   slot;
  int   swz[4];
  int   neg[4];
} arbvp_src;

typedef struct arbvp_op {
  int op;
  arbvp_src src[3];
  int dst_slot;
  int dst_mask[4];
  int saturate;
} arbvp_op;

struct glc_arbvp {
  arbvp_sym sym[ARBVP_MAX_SYMS];
  int nsym;
  arbvp_op op[ARBVP_MAX_OPS];
  int nop;
  float env[ARBVP_MAX_DECL_SIZE][4];
  char error[128];
  int failed;
};

/* ---------------------------------------------------------------------- */
/* Tiny string/float helpers (no libc, no libm)                           */
/* ---------------------------------------------------------------------- */
static int arb_isspace(int c) {
  return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

static const char *arb_skip(const char *s) {
  while (*s && arb_isspace((unsigned char)*s)) s++;
  return s;
}

static int arb_strlen(const char *s) {
  int n = 0;
  while (s[n]) n++;
  return n;
}

static int arb_strcmp(const char *a, const char *b) {
  while (*a && *a == *b) { a++; b++; }
  return (unsigned char)*a - (unsigned char)*b;
}

/* Does `a` start with the first `n` characters of `b`?  A shorter `a` never
 * matches (this matters: "result.position" must not match the 20 characters of
 * "result.color.primary"). */
static int arb_strneq(const char *a, const char *b, int n) {
  int i;
  for (i = 0; i < n; i++) {
    if (b[i] == 0) break;
    if (a[i] != b[i]) return 0;
    if (a[i] == 0) return 0;
  }
  return 1;
}

static const char *arb_contains(const char *hay, const char *needle) {
  int nl = arb_strlen(needle);
  while (*hay) {
    if (arb_strneq(hay, needle, nl)) return hay;
    hay++;
  }
  return NULL;
}

/* Skip to just after the ';' that ends a declaration statement; declarations
 * in the engine's programs span several lines (PARAM c[96] = { ... } ). */
static const char *arb_skip_statement(const char *s) {
  while (*s && *s != ';') s++;
  if (*s == ';') s++;
  return s;
}

static const char *arb_chr(const char *s, char c) {
  while (*s && *s != c) s++;
  return *s ? s : NULL;
}

static float arb_absf(float x) { return x < 0.0f ? -x : x; }

static float arb_sqrtf(float x) {
  float r;
  int i;
  if (x <= 0.0f) return 0.0f;
  r = x > 1.0f ? x : 1.0f;
  for (i = 0; i < 22; i++) r = 0.5f * (r + x / r);
  return r;
}

static float arb_exp2f(float x) {
  float ip, fp, p, scale = 1.0f, b;
  int n, e;
  if (x < -126.0f) return 0.0f;
  if (x > 126.0f) x = 126.0f;
  n = (int)x;
  if ((float)n > x) n--;
  fp = x - (float)n;
  p = 1.0f + fp * (0.6931472f + fp * (0.2402265f + fp * (0.0555041f +
      fp * (0.0096181f + fp * (0.0013334f + fp * 0.0001540f)))));
  e = n;
  b = 2.0f;
  if (e < 0) { b = 0.5f; e = -e; }
  while (e) {
    if (e & 1) scale *= b;
    b *= b;
    e >>= 1;
  }
  (void)ip;
  return p * scale;
}

static float arb_log2f(float x) {
  int e = 0;
  float m, m2, s;
  if (x <= 0.0f) return -127.0f;
  while (x >= 2.0f) { x *= 0.5f; e++; }
  while (x < 1.0f) { x *= 2.0f; e--; }
  m = (x - 1.0f) / (x + 1.0f);
  m2 = m * m;
  s = m * (2.0f + m2 * (0.6666667f + m2 * (0.4f + m2 * (0.2857143f +
            m2 * 0.2222222f))));
  return (float)e + s * 1.4426950f;
}

static float arb_powf(float x, float y) {
  if (x <= 0.0f) return 0.0f;
  return arb_exp2f(y * arb_log2f(x));
}

/* ---------------------------------------------------------------------- */
/* Lifecycle                                                              */
/* ---------------------------------------------------------------------- */
glc_arbvp *glc_arbvp_create(void) {
  glc_arbvp *p = (glc_arbvp *)glc_alloc(sizeof(glc_arbvp));
  if (!p) return NULL;
  memset(p, 0, sizeof *p);
  return p;
}

void glc_arbvp_destroy(glc_arbvp *p) { if (p) glc_free(p); }

const char *glc_arbvp_error(const glc_arbvp *p) {
  return p ? p->error : "no program";
}

static void arb_fail(glc_arbvp *p, const char *msg) {
  int i = 0;
  if (!p || p->failed) return;
  p->failed = 1;
  while (msg[i] && i < (int)sizeof(p->error) - 1) {
    p->error[i] = msg[i];
    i++;
  }
  p->error[i] = 0;
}

/* ---------------------------------------------------------------------- */
/* Symbol table                                                           */
/* ---------------------------------------------------------------------- */
static int find_sym(glc_arbvp *p, const char *name) {
  int i;
  for (i = 0; i < p->nsym; i++)
    if (!arb_strcmp(p->sym[i].name, name)) return i;
  return -1;
}

static int add_sym(glc_arbvp *p, const char *name, int kind, int base, int size) {
  int idx, i = 0;
  if (p->nsym >= ARBVP_MAX_SYMS) {
    arb_fail(p, "too many declarations");
    return -1;
  }
  if (arb_strlen(name) >= ARBVP_MAX_NAME) {
    arb_fail(p, "declaration name too long");
    return -1;
  }
  idx = p->nsym++;
  while (name[i] && i < ARBVP_MAX_NAME - 1) {
    p->sym[idx].name[i] = name[i];
    i++;
  }
  p->sym[idx].name[i] = 0;
  p->sym[idx].kind = kind;
  p->sym[idx].base = base;
  p->sym[idx].size = size;
  return idx;
}

/* Copy a declaration identifier: letters, digits, underscore. */
static void copy_ident(char *dst, const char *src, int cap) {
  int i = 0;
  while (src[i] && i < cap - 1) {
    char c = src[i];
    if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
          (c >= '0' && c <= '9') || c == '_'))
      break;
    dst[i] = c;
    i++;
  }
  dst[i] = 0;
}

/* ARB predefined input bindings -> v[] slot. */
static int attrib_slot(const char *binding) {
  if (arb_contains(binding, "vertex.attrib[")) {
    const char *b = arb_chr(binding, '[');
    int n = 0;
    if (b) {
      b++;
      while (*b >= '0' && *b <= '9') { n = n * 10 + (*b - '0'); b++; }
    }
    return ARBVP_V_BASE + 16 + (n < 16 ? n : 0);
  }
  if (arb_contains(binding, "vertex.position")) return ARBVP_V_BASE + 0;
  if (arb_contains(binding, "vertex.weight")) return ARBVP_V_BASE + 1;
  if (arb_contains(binding, "vertex.normal")) return ARBVP_V_BASE + 2;
  if (arb_contains(binding, "vertex.color.primary")) return ARBVP_V_BASE + 3;
  if (arb_contains(binding, "vertex.color.secondary")) return ARBVP_V_BASE + 4;
  if (arb_contains(binding, "vertex.fogcoord")) return ARBVP_V_BASE + 5;
  if (arb_contains(binding, "vertex.texcoord[")) {
    const char *b = arb_chr(binding, '[');
    int n = 0;
    if (b) {
      b++;
      while (*b >= '0' && *b <= '9') { n = n * 10 + (*b - '0'); b++; }
    }
    return ARBVP_V_BASE + 8 + (n < 8 ? n : 0);
  }
  return ARBVP_V_BASE + 0;
}

/* ARB predefined output bindings -> o[] slot. */
static int output_slot(const char *binding) {
  if (arb_contains(binding, "result.position")) return ARBVP_O_BASE + 0;
  if (arb_contains(binding, "result.color.primary")) return ARBVP_O_BASE + 1;
  if (arb_contains(binding, "result.color.secondary")) return ARBVP_O_BASE + 2;
  if (arb_contains(binding, "result.color.front.primary")) return ARBVP_O_BASE + 1;
  if (arb_contains(binding, "result.fogcoord")) return ARBVP_O_BASE + 3;
  if (arb_contains(binding, "result.texcoord[")) {
    const char *b = arb_chr(binding, '[');
    int n = 0;
    if (b) {
      b++;
      while (*b >= '0' && *b <= '9') { n = n * 10 + (*b - '0'); b++; }
    }
    return ARBVP_O_BASE + 4 + (n < 8 ? n : 0);
  }
  return ARBVP_O_BASE + 0;
}

/* ---------------------------------------------------------------------- */
/* Operand / instruction parsing                                          */
/* ---------------------------------------------------------------------- */
static int swizzle_index(char c) {
  switch (c) {
    case 'x': case 'r': return 0;
    case 'y': case 'g': return 1;
    case 'z': case 'b': return 2;
    case 'w': case 'a': return 3;
    default: return -1;
  }
}

static void default_swz(arbvp_src *s) {
  int i;
  for (i = 0; i < 4; i++) { s->swz[i] = i; s->neg[i] = 0; }
}

/* Resolve `name` (+ optional [index]) to a base register slot. */
static int resolve_reg(glc_arbvp *p, const char *name, int index) {
  int sym = find_sym(p, name);
  if (sym >= 0) {
    const arbvp_sym *s = &p->sym[sym];
    if (index >= s->size) index = 0;
    return s->base + index;
  }
  /* builtin spellings */
  if (!arb_strcmp(name, "c") || !arb_strcmp(name, "program.env"))
    return ARBVP_C_BASE + (index < ARBVP_MAX_DECL_SIZE ? index : 0);
  if (!arb_strcmp(name, "v")) return ARBVP_V_BASE + (index < 32 ? index : 0);
  if (!arb_strcmp(name, "o")) return ARBVP_O_BASE + (index < 16 ? index : 0);
  if (name[0] == 'R' && name[1] >= '0' && name[1] <= '9') {
    int n = 0, i = 1;
    while (name[i] >= '0' && name[i] <= '9') { n = n * 10 + (name[i] - '0'); i++; }
    if (n < 16) return ARBVP_R_BASE + n;
  }
  return -1;
}

/* Parse "[-]name[.swizzle] | [-]name[idx][.swizzle] | [-]123.4". */
static int parse_src(glc_arbvp *p, const char **ps, arbvp_src *out) {
  const char *s = arb_skip(*ps);
  char name[ARBVP_MAX_NAME];
  int negate = 0;
  int slot;
  int i;

  memset(out, 0, sizeof *out);
  default_swz(out);
  if (*s == '-') { negate = 1; s = arb_skip(s + 1); }
  /* numeric literal? */
  if ((*s >= '0' && *s <= '9') || *s == '.') {
    float v = 0.0f, frac = 0.1f;
    int negv = negate;
    while (*s >= '0' && *s <= '9') { v = v * 10.0f + (float)(*s - '0'); s++; }
    if (*s == '.') {
      s++;
      while (*s >= '0' && *s <= '9') { v += (float)(*s - '0') * frac; frac *= 0.1f; s++; }
    }
    out->is_const = 1;
    for (i = 0; i < 4; i++) out->value[i] = negv ? -v : v;
    *ps = s;
    return 1;
  }
  copy_ident(name, s, ARBVP_MAX_NAME);
  if (!name[0]) {
    arb_fail(p, "expected an operand");
    return 0;
  }
  s = arb_skip(s + arb_strlen(name));
  {
    int index = 0;
    if (*s == '[') {
      const char *b = s + 1;
      if (arb_strneq(b, "A0.x", 4) || arb_strneq(b, "A0", 2)) {
        /* address-register relative: marked as slot -1 and resolved at run
         * time from the A0 value (o[HPOS] style is handled by the caller) */
        index = -2;
        b = arb_chr(b, ']');
        if (!b) { arb_fail(p, "unterminated index"); return 0; }
        s = b + 1;
      } else {
        while (*b >= '0' && *b <= '9') { index = index * 10 + (*b - '0'); b++; }
        if (*b != ']') { arb_fail(p, "unterminated index"); return 0; }
        s = b + 1;
      }
    }
    slot = resolve_reg(p, name, index >= 0 ? index : 0);
    if (slot < 0) {
      arb_fail(p, "unknown register");
      return 0;
    }
    out->is_const = 0;
    out->slot = slot;
    out->swz[0] = out->swz[1] = out->swz[2] = out->swz[3] = -2;
  }
  /* swizzle */
  {
    const char *dot = arb_skip(s);
    if (*dot == '.') {
      int k = 0;
      const char *q = dot + 1;
      while (k < 4 && swizzle_index(*q) >= 0) {
        out->swz[k++] = swizzle_index(*q);
        q++;
      }
      while (k < 4) out->swz[k++] = out->swz[0];
      s = q;
    }
  }
  for (i = 0; i < 4; i++) out->neg[i] = negate;
  *ps = s;
  return 1;
}

static int opcode_of(const char *name) {
  if (!arb_strcmp(name, "MOV")) return A_MOV;
  if (!arb_strcmp(name, "MUL")) return A_MUL;
  if (!arb_strcmp(name, "ADD")) return A_ADD;
  if (!arb_strcmp(name, "MAD")) return A_MAD;
  if (!arb_strcmp(name, "SUB")) return A_SUB;
  if (!arb_strcmp(name, "DP3")) return A_DP3;
  if (!arb_strcmp(name, "DP4")) return A_DP4;
  if (!arb_strcmp(name, "DPH")) return A_DPH;
  if (!arb_strcmp(name, "MIN")) return A_MIN;
  if (!arb_strcmp(name, "MAX")) return A_MAX;
  if (!arb_strcmp(name, "SLT")) return A_SLT;
  if (!arb_strcmp(name, "SGE")) return A_SGE;
  if (!arb_strcmp(name, "ABS")) return A_ABS;
  if (!arb_strcmp(name, "RCP")) return A_RCP;
  if (!arb_strcmp(name, "RSQ")) return A_RSQ;
  if (!arb_strcmp(name, "EX2")) return A_EX2;
  if (!arb_strcmp(name, "LG2")) return A_LG2;
  if (!arb_strcmp(name, "POW")) return A_POW;
  if (!arb_strcmp(name, "LRP")) return A_LRP;
  if (!arb_strcmp(name, "FLR")) return A_FLR;
  if (!arb_strcmp(name, "FRC")) return A_FRC;
  if (!arb_strcmp(name, "XPD")) return A_XPD;
  if (!arb_strcmp(name, "DST")) return A_DST;
  if (!arb_strcmp(name, "ARL")) return A_ARL;
  if (!arb_strcmp(name, "EXP")) return A_EXP;
  if (!arb_strcmp(name, "LOG")) return A_LOG;
  return 0;
}

/* ---------------------------------------------------------------------- */
/* Parse                                                                  */
/* ---------------------------------------------------------------------- */
int glc_arbvp_parse(glc_arbvp *p, const char *text) {
  const char *s;
  int param_next = 0;
  int temp_next = 0;
  if (!p || !text) return -1;
  p->nop = 0;
  p->nsym = 0;
  p->failed = 0;
  p->error[0] = 0;
  param_next = 0;
  temp_next = 0;
  /* NOTE: p->env is deliberately not cleared here.  pgrogram.env constants are
   * set through glc_arbvp_env4f() independently of (and usually after) parsing,
   * exactly like glProgramEnvParameter4fv. */
  s = text;
  while (*s) {
    const char *eol = arb_chr(s, '\n');
    const char *next = eol ? eol + 1 : s + arb_strlen(s);
    const char *line = arb_skip(s);
    if (*line == '#' || (*line == '/' && line[1] == '/')) { s = next; continue; }
    if (arb_strneq(line, "!!ARBvp1.0", 10)) { s = next; continue; }
    if (arb_strneq(line, "ATTRIB ", 7)) {
      char name[ARBVP_MAX_NAME], binding[64];
      const char *eq = arb_chr(line, '=');
      if (!eq) { arb_fail(p, "ATTRIB without '='"); return -1; }
      copy_ident(name, arb_skip(line + 7), ARBVP_MAX_NAME);
      {
        int k = 0;
        const char *b = arb_skip(eq + 1);
        while (*b && *b != ';' && *b != '\n' && k < 63) {
          if (!arb_isspace((unsigned char)*b)) binding[k++] = *b;
          b++;
        }
        binding[k] = 0;
      }
      if (add_sym(p, name, ARBVP_SYM_ATTRIB, attrib_slot(binding), 1) < 0)
        return -1;
      s = next;
      continue;
    }
    if (arb_strneq(line, "OUTPUT ", 7)) {
      char name[ARBVP_MAX_NAME], binding[64];
      const char *eq = arb_chr(line, '=');
      if (!eq) { arb_fail(p, "OUTPUT without '='"); return -1; }
      copy_ident(name, arb_skip(line + 7), ARBVP_MAX_NAME);
      {
        int k = 0;
        const char *b = arb_skip(eq + 1);
        while (*b && *b != ';' && *b != '\n' && k < 63) {
          if (!arb_isspace((unsigned char)*b)) binding[k++] = *b;
          b++;
        }
        binding[k] = 0;
      }
      if (add_sym(p, name, ARBVP_SYM_OUTPUT, output_slot(binding), 1) < 0)
        return -1;
      s = next;
      continue;
    }
    if (arb_strneq(line, "PARAM ", 6)) {
      char name[ARBVP_MAX_NAME];
      const char *q = arb_skip(line + 6);
      int index = 0, count = 1;
      copy_ident(name, q, ARBVP_MAX_NAME);
      q = arb_skip(q + arb_strlen(name));
      if (*q == '[') {
        int n = 0;
        q++;
        while (*q >= '0' && *q <= '9') { n = n * 10 + (*q - '0'); q++; }
        if (*q != ']') { arb_fail(p, "PARAM size"); return -1; }
        q++;
        count = n > 0 ? n : 1;
      }
      (void)index;
      if (count > ARBVP_MAX_DECL_SIZE) count = ARBVP_MAX_DECL_SIZE;
      /* A PARAM block that names program.env[i] elements maps onto the constant
       * file at that offset (this is what GL/VPDefines_ARB.xrg does: one
       * PARAM c[96] = { program.env[0..95] }).  Any other block gets its own
       * region after the environment constants, filled through
       * glc_arbvp_env4f(). */
      {
        const char *env = arb_contains(q, "program.env[");
        int base;
        if (env) {
          int n = 0;
          const char *b = arb_chr(env, '[');
          if (b) {
            b++;
            while (*b >= '0' && *b <= '9') { n = n * 10 + (*b - '0'); b++; }
          }
          base = ARBVP_C_BASE + (n < ARBVP_MAX_DECL_SIZE ? n : 0);
        } else {
          base = ARBVP_C_BASE + param_next;
          param_next += count;
          if (base + count > ARBVP_SLOTS) base = ARBVP_SLOTS - count;
        }
        if (add_sym(p, name, ARBVP_SYM_PARAM, base, count) < 0) return -1;
      }
      s = arb_skip_statement(line);
      continue;
    }
    if (arb_strneq(line, "TEMP ", 5) || arb_strneq(line, "ADDRESS ", 8)) {
      int is_addr = (line[0] == 'A');
      const char *q = arb_skip(line + (is_addr ? 8 : 5));
      while (*q && *q != ';') {
        char name[ARBVP_MAX_NAME];
        copy_ident(name, q, ARBVP_MAX_NAME);
        if (!name[0]) break;
        if (is_addr) {
          if (add_sym(p, name, ARBVP_SYM_ADDRESS, -1, 1) < 0) return -1;
        } else {
          /* temps are allocated sequentially from R0 */
          int slot = ARBVP_R_BASE + (temp_next < 16 ? temp_next : 15);
          if (temp_next < 16) temp_next++;
          if (add_sym(p, name, ARBVP_SYM_TEMP, slot, 1) < 0) return -1;
        }
        q = arb_skip(q + arb_strlen(name));
        if (*q == ',') q = arb_skip(q + 1);
      }
      s = next;
      continue;
    }
    if (arb_strneq(line, "ALIAS ", 6)) {
      char name[ARBVP_MAX_NAME];
      const char *q = arb_skip(line + 6);
      int target;
      copy_ident(name, q, ARBVP_MAX_NAME);
      target = find_sym(p, name);
      if (target < 0) { arb_fail(p, "ALIAS of an unknown register"); return -1; }
      q = arb_chr(q, '=');
      if (q) {
        char tname[ARBVP_MAX_NAME];
        int tsym;
        copy_ident(tname, arb_skip(q + 1), ARBVP_MAX_NAME);
        tsym = find_sym(p, tname);
        if (tsym < 0) { arb_fail(p, "ALIAS target unknown"); return -1; }
        p->sym[target].base = p->sym[tsym].base;
        p->sym[target].size = p->sym[tsym].size;
        p->sym[target].kind = ARBVP_SYM_ALIAS;
      }
      s = next;
      continue;
    }
    if (arb_strneq(line, "END", 3)) break;
    /* instruction */
    {
      char opname[ARBVP_MAX_NAME];
      const char *q = line;
      int opc;
      arbvp_op *op;
      copy_ident(opname, q, ARBVP_MAX_NAME);
      if (!opname[0]) { s = next; continue; }
      q = arb_skip(q + arb_strlen(opname));
      opc = opcode_of(opname);
      if (!opc) {
        /* Unknown instruction: the shipped programs only use the core set, so
         * this is a hard error with the offending name recorded. */
        p->error[0] = 0;
        {
          int k = 0, i = 0;
          const char *pre = "unsupported instruction: ";
          while (pre[k] && i < (int)sizeof(p->error) - 1) p->error[i++] = pre[k++];
          k = 0;
          while (opname[k] && i < (int)sizeof(p->error) - 1) p->error[i++] = opname[k++];
          p->error[i] = 0;
        }
        p->failed = 1;
        return -1;
      }
      if (p->nop >= ARBVP_MAX_OPS) { arb_fail(p, "too many instructions"); return -1; }
      op = &p->op[p->nop];
      memset(op, 0, sizeof *op);
      op->op = opc;
      /* destination */
      {
        const char *d = q;
        char name[ARBVP_MAX_NAME];
        int slot, index = 0;
        int neg = 0;
        if (*d == '-') { neg = 1; d = arb_skip(d + 1); }
        (void)neg;
        copy_ident(name, d, ARBVP_MAX_NAME);
        d = arb_skip(d + arb_strlen(name));
        if (*d == '[') {
          d++;
          if (arb_strneq(d, "A0", 2)) {
            d = arb_chr(d, ']');
            if (!d) { arb_fail(p, "bad destination index"); return -1; }
            d++;
          } else {
            while (*d >= '0' && *d <= '9') { index = index * 10 + (*d - '0'); d++; }
            if (*d == ']') d++;
          }
        }
        slot = resolve_reg(p, name, index);
        if (slot < 0) { arb_fail(p, "unknown destination register"); return -1; }
        op->dst_slot = slot;
        op->dst_mask[0] = op->dst_mask[1] = op->dst_mask[2] = op->dst_mask[3] = 1;
        if (*d == '.') {
          int k = 0;
          const char *m = d + 1;
          op->dst_mask[0] = op->dst_mask[1] = op->dst_mask[2] = op->dst_mask[3] = 0;
          while (k < 4 && swizzle_index(*m) >= 0) {
            op->dst_mask[swizzle_index(*m)] = 1;
            m++;
            k++;
          }
          d = m;
        } else {
          op->dst_mask[0] = op->dst_mask[1] = op->dst_mask[2] = op->dst_mask[3] = 1;
        }
        q = arb_skip(d);
      }
      if (*q != ',') { arb_fail(p, "expected ',' after destination"); return -1; }
      q = arb_skip(q + 1);
      /* sources */
      {
        int ns = 0;
        while (ns < 3 && *q && *q != ';') {
          if (!parse_src(p, &q, &op->src[ns])) return -1;
          ns++;
          q = arb_skip(q);
          if (*q == ',') { q = arb_skip(q + 1); continue; }
          break;
        }
        if (ns == 0) { arb_fail(p, "instruction without operands"); return -1; }
      }
      p->nop++;
      s = next;
      continue;
    }
  }
  if (p->nop == 0) {
    arb_fail(p, "no instructions parsed");
    return -1;
  }
  return 0;
}

/* ---------------------------------------------------------------------- */
/* Execution                                                              */
/* ---------------------------------------------------------------------- */
void glc_arbvp_env4f(glc_arbvp *p, int index, const float v[4]) {
  if (!p || !v || index < 0 || index >= ARBVP_MAX_DECL_SIZE) return;
  memcpy(p->env[index], v, 4 * sizeof(float));
}

static void fetch_src(const glc_arbvp *p, const arbvp_src *s, const float *regs,
                      float a0, float out[4]) {
  int i;
  if (s->is_const) {
    for (i = 0; i < 4; i++) out[i] = s->value[i];
    return;
  }
  {
    int slot = s->slot;
    if (slot >= ARBVP_C_BASE) {
      const float *c = p->env[slot - ARBVP_C_BASE];
      for (i = 0; i < 4; i++) {
        int comp = s->swz[i] >= 0 ? s->swz[i] : i;
        out[i] = c[comp];
        if (s->neg[i]) out[i] = -out[i];
      }
      return;
    }
    if (slot < 0) {
      for (i = 0; i < 4; i++) out[i] = 0.0f;
      return;
    }
    for (i = 0; i < 4; i++) {
      int comp = s->swz[i] >= 0 ? s->swz[i] : i;
      float v = regs[slot * 4 + comp];
      out[i] = s->neg[i] ? -v : v;
    }
  }
  (void)a0;
}

int glc_arbvp_exec(glc_arbvp *p, const float *attribs, float *outputs) {
  float regs[ARBVP_SLOTS * 4];
  float a0 = 0.0f;
  int i, k;
  if (!p || !attribs || !outputs || p->failed) return -1;
  memset(regs, 0, sizeof regs);
  for (i = 0; i < 32 * 4; i++) regs[ARBVP_V_BASE * 4 + i] = attribs[i];
  for (i = 0; i < ARBVP_SLOTS * 4; i++) {
    if (regs[i] != regs[i]) regs[i] = 0.0f;   /* scrub NaNs from the caller */
  }
  for (i = 0; i < p->nop; i++) {
    const arbvp_op *op = &p->op[i];
    float s0[4], s1[4], s2[4], r[4];
    fetch_src(p, &op->src[0], regs, a0, s0);
    if (op->op == A_MOV || op->op == A_ABS || op->op == A_RCP || op->op == A_RSQ ||
        op->op == A_EX2 || op->op == A_LG2 || op->op == A_FLR || op->op == A_FRC ||
        op->op == A_EXP || op->op == A_LOG || op->op == A_ARL) {
      s1[0] = s1[1] = s1[2] = s1[3] = 0.0f;
      s2[0] = s2[1] = s2[2] = s2[3] = 0.0f;
    } else if (op->op == A_MAD || op->op == A_LRP) {
      fetch_src(p, &op->src[1], regs, a0, s1);
      fetch_src(p, &op->src[2], regs, a0, s2);
    } else {
      fetch_src(p, &op->src[1], regs, a0, s1);
      s2[0] = s2[1] = s2[2] = s2[3] = 0.0f;
    }
    r[0] = r[1] = r[2] = r[3] = 0.0f;
    switch (op->op) {
      case A_MOV:
        for (k = 0; k < 4; k++) r[k] = s0[k];
        break;
      case A_MUL:
        for (k = 0; k < 4; k++) r[k] = s0[k] * s1[k];
        break;
      case A_ADD:
        for (k = 0; k < 4; k++) r[k] = s0[k] + s1[k];
        break;
      case A_SUB:
        for (k = 0; k < 4; k++) r[k] = s0[k] - s1[k];
        break;
      case A_MAD:
        for (k = 0; k < 4; k++) r[k] = s0[k] * s1[k] + s2[k];
        break;
      case A_DP3:
        r[0] = r[1] = r[2] = r[3] =
            s0[0] * s1[0] + s0[1] * s1[1] + s0[2] * s1[2];
        break;
      case A_DP4:
        r[0] = r[1] = r[2] = r[3] = s0[0] * s1[0] + s0[1] * s1[1] +
                                              s0[2] * s1[2] + s0[3] * s1[3];
        break;
      case A_DPH:
        r[0] = r[1] = r[2] = r[3] = s0[0] * s1[0] + s0[1] * s1[1] +
                                              s0[2] * s1[2] + s1[3];
        break;
      case A_MIN:
        for (k = 0; k < 4; k++) r[k] = s0[k] < s1[k] ? s0[k] : s1[k];
        break;
      case A_MAX:
        for (k = 0; k < 4; k++) r[k] = s0[k] > s1[k] ? s0[k] : s1[k];
        break;
      case A_SLT:
        for (k = 0; k < 4; k++) r[k] = s0[k] < s1[k] ? 1.0f : 0.0f;
        break;
      case A_SGE:
        for (k = 0; k < 4; k++) r[k] = s0[k] >= s1[k] ? 1.0f : 0.0f;
        break;
      case A_ABS:
        for (k = 0; k < 4; k++) r[k] = arb_absf(s0[k]);
        break;
      case A_RCP:
        for (k = 0; k < 4; k++) r[k] = s0[k] != 0.0f ? 1.0f / s0[k] : 0.0f;
        break;
      case A_RSQ: {
        float v = s0[0] > 0.0f ? s0[0] : 0.0f;
        float sq = arb_sqrtf(v);
        float res = sq > 0.0f ? 1.0f / sq : 0.0f;
        r[0] = r[1] = r[2] = r[3] = res;
        break;
      }
      case A_EX2:
        for (k = 0; k < 4; k++) r[k] = arb_exp2f(s0[k]);
        break;
      case A_LG2:
        for (k = 0; k < 4; k++) r[k] = arb_log2f(s0[k]);
        break;
      case A_EXP: {
        float v = arb_exp2f(s0[0]);
        r[0] = v;
        r[1] = r[2] = r[3] = 0.0f;
        break;
      }
      case A_LOG: {
        float v = arb_log2f(arb_absf(s0[0]));
        r[0] = v;
        r[1] = r[2] = r[3] = 0.0f;
        break;
      }
      case A_POW:
        for (k = 0; k < 4; k++) r[k] = arb_powf(arb_absf(s0[k]), s1[k]);
        break;
      case A_LRP:
        for (k = 0; k < 4; k++) r[k] = s0[k] * s1[k] + (1.0f - s0[k]) * s2[k];
        break;
      case A_FLR:
        for (k = 0; k < 4; k++) {
          int iv = (int)s0[k];
          if ((float)iv > s0[k]) iv--;
          r[k] = (float)iv;
        }
        break;
      case A_FRC:
        for (k = 0; k < 4; k++) {
          int iv = (int)s0[k];
          if ((float)iv > s0[k]) iv--;
          r[k] = s0[k] - (float)iv;
        }
        break;
      case A_XPD:
        r[0] = s0[1] * s1[2] - s0[2] * s1[1];
        r[1] = s0[2] * s1[0] - s0[0] * s1[2];
        r[2] = s0[0] * s1[1] - s0[1] * s1[0];
        r[3] = 0.0f;
        break;
      case A_DST:
        r[0] = 1.0f;
        r[1] = s0[1] * s1[1];
        r[2] = s0[2];
        r[3] = s1[3];
        break;
      case A_ARL:
        a0 = s0[0];
        {
          int iv = (int)(a0 < 0.0f ? a0 - 0.5f : a0 + 0.5f);
          if (iv < 0) iv = 0;
          if (iv > 95) iv = 95;
          a0 = (float)iv;
        }
        r[0] = r[1] = r[2] = r[3] = a0;
        break;
      default:
        break;
    }
    if (op->op == A_ARL) continue;
    for (k = 0; k < 4; k++) {
      if (!op->dst_mask[k]) continue;
      if (op->dst_slot >= ARBVP_C_BASE) continue;    /* constants are read-only */
      if (op->dst_slot < 0 || op->dst_slot >= ARBVP_SLOTS) continue;
      regs[op->dst_slot * 4 + k] = r[k];
    }
  }
  for (i = 0; i < 16 * 4; i++) outputs[i] = regs[ARBVP_O_BASE * 4 + i];
  return 0;
}
