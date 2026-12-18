/* gl_shader_compat.c -- one fixed-function-emulation shader pair for GLSL ES
 * 3.0, plus an ARB_vertex_program (!!ARBvp1.0) interpreter subset.
 *
 * The shader pair
 * ---------------
 * A single vertex + fragment program reproduces everything the GL 1.x fixed
 * pipeline did that the game relies on:
 *
 *   vertex    : modelview-projection transform, normal matrix, two directional/
 *               point lights with ambient+diffuse+specular and distance
 *               attenuation, glColorMaterial, per-vertex colour modulation,
 *               two texture coordinate sets + glTexGen (object/eye linear,
 *               sphere map), per-vertex fog coordinate/depth.
 *   fragment  : two texture units with GL_MODULATE / DECAL / REPLACE / BLEND /
 *               ADD combine, alpha test (all 8 comparison functions), and
 *               linear/exp/exp2 fog.
 *
 * Everything is uniform driven, so switching GL state never recompiles: the
 * dirty bits set by gl_state.c decide which uniforms are re-sent before a draw
 * (see glc_shader_upload_uniforms()).
 *
 * ARB vertex programs
 * -------------------
 * The engine composes `!!ARBvp1.0` programs at run time (GL/vp.xrg is a
 * define template, GL/VPDefines_ARB.xrg its declaration block) and hands them
 * to glProgramStringARB -- which it can only reach through wglGetProcAddress.
 * wglGetProcAddress cannot currently return a callable guest trampoline (see
 * README.md), so the GLES path this layer drives is the GL 1.1 fixed-function
 * one.  glc_arbvp_* below is a complete-enough interpreter for those programs,
 * unit tested in test/test_gl.c, ready for the day the thunk bridge exists:
 * the remaining TODO is listed in README.md.
 */
#include "gl_compat.h"

/* The GLSL sources below hard-code the light array size (8); keep it in sync
 * with GLC_MAX_LIGHTS (invert-agent, task-19: the engine drives GL_LIGHT0..7). */
#if GLC_MAX_LIGHTS != 8
#error "gl_shader_compat.c GLSL light arrays must match GLC_MAX_LIGHTS"
#endif

/* ---- invert-agent (task-19): lighting trace --------------------------------
 * Host: SREC_WL_TRACE=1.  Android: temporary diagnostic build (bounded). */
#if defined(_WIN32) && !defined(__ANDROID__)
extern unsigned long __stdcall GetEnvironmentVariableA(const char *, char *,
                                                       unsigned long);
static int wl_sh_on(void) {
  static int s = -1;
  if (s < 0) {
    char b[8];
    s = (GetEnvironmentVariableA("SREC_WL_TRACE", b, sizeof b) && b[0] == '1')
            ? 1 : 0;
  }
  return s;
}
#elif defined(__ANDROID__)
#define wl_sh_on() 1
#else
#define wl_sh_on() 0
#endif

/* ====================================================================== */
/* GLSL ES 3.0 sources                                                    */
/* ====================================================================== */
const char *glc_shader_vertex_source =
"#version 300 es\n"
"precision highp float;\n"
"layout(location = 0) in vec3 aPos;\n"
"layout(location = 1) in vec3 aNormal;\n"
"layout(location = 2) in vec2 aUV0;\n"
"layout(location = 3) in vec2 aUV1;\n"
"layout(location = 4) in vec4 aColor;\n"
"layout(location = 5) in float aFog;\n"
"uniform mat4 uMVP;\n"
"uniform mat4 uModelView;\n"
"uniform mat3 uNormalMat;\n"
"uniform mat4 uTexMat0;\n"
"uniform mat4 uTexMat1;\n"
"uniform int  uLighting;\n"
"uniform int  uLightOn[8];\n"
"uniform vec4 uLightPos[8];\n"
"uniform vec4 uLightDiffuse[8];\n"
"uniform vec4 uLightAmbient[8];\n"
"uniform vec4 uLightSpecular[8];\n"
"uniform vec3 uLightAtten[8];\n"
"uniform vec4 uMatAmbient;\n"
"uniform vec4 uMatDiffuse;\n"
"uniform vec4 uMatSpecular;\n"
"uniform vec4 uMatEmission;\n"
"uniform float uMatShininess;\n"
"uniform vec4 uGlobalAmbient;\n"
"uniform int  uColorMaterial;\n"
"uniform int  uTexGenMode0;\n"
"uniform int  uTexGenMode1;\n"
"uniform vec4 uTexGenPlaneS0;\n"
"uniform vec4 uTexGenPlaneT0;\n"
"uniform int  uFogEnabled;\n"
"uniform int  uFogMode;\n"
"uniform float uFogStart;\n"
"uniform float uFogEnd;\n"
"uniform float uFogDensity;\n"
"uniform int  uFogPerVertex;\n"
"out vec2 vUV0;\n"
"out vec2 vUV1;\n"
"out vec4 vColor;\n"
"out float vFogDepth;\n"
"out float vFogCoord;\n"
"void main() {\n"
"  vec4 eye = uModelView * vec4(aPos, 1.0);\n"
"  gl_Position = uMVP * vec4(aPos, 1.0);\n"
"  vFogDepth = -eye.z;\n"
"  vFogCoord = aFog;\n"
"  vec3 n = normalize(uNormalMat * aNormal);\n"
"  vec4 col = aColor;\n"
"  vec4 matAmb = uMatAmbient;\n"
"  vec4 matDif = uMatDiffuse;\n"
"  if (uColorMaterial == 1) { matAmb.rgb = aColor.rgb; matDif.rgb = aColor.rgb; }\n"
"  vec4 lit = uMatEmission;\n"
"  if (uLighting == 1) {\n"
"    vec3 eyeDir = normalize(-eye.xyz);\n"
"    lit.rgb += matAmb.rgb * uGlobalAmbient.rgb;\n"
"    for (int i = 0; i < 8; i++) {\n"
"      if (uLightOn[i] == 0) continue;\n"
"      vec3 L;\n"
"      float atten = 1.0;\n"
"      if (uLightPos[i].w == 0.0) {\n"
"        L = normalize(uLightPos[i].xyz);\n"
"      } else {\n"
"        vec3 d = uLightPos[i].xyz - eye.xyz;\n"
"        float dist = length(d);\n"
"        L = d / max(dist, 1e-5);\n"
"        atten = 1.0 / max(uLightAtten[i].x + uLightAtten[i].y * dist +\n"
"                          uLightAtten[i].z * dist * dist, 1e-5);\n"
"      }\n"
"      float ndl = max(dot(n, L), 0.0);\n"
"      lit.rgb += (matAmb.rgb * uLightAmbient[i].rgb +\n"
"                 matDif.rgb * uLightDiffuse[i].rgb * ndl) * atten;\n"
"      vec3 h = normalize(L + eyeDir);\n"
"      float spec = pow(max(dot(n, h), 0.0), max(uMatShininess, 1.0));\n"
"      lit.rgb += uMatSpecular.rgb * uLightSpecular[i].rgb * spec * atten;\n"
"    }\n"
"    lit.a = (uColorMaterial == 1) ? aColor.a : uMatDiffuse.a;\n"
"  } else {\n"
"    lit = col;\n"
"  }\n"
"  vColor = lit;\n"
"  vec2 uv0 = aUV0;\n"
"  vec2 uv1 = aUV1;\n"
"  if (uTexGenMode0 == 1) {\n"
"    uv0 = vec2(dot(eye, uTexGenPlaneS0), dot(eye, uTexGenPlaneT0));\n"
"  } else if (uTexGenMode0 == 2) {\n"
"    vec3 e = normalize(eye.xyz);\n"
"    float m = 2.0 * sqrt(e.x * e.x + e.y * e.y + (e.z + 1.0) * (e.z + 1.0));\n"
"    uv0 = vec2(e.x / m + 0.5, e.y / m + 0.5);\n"
"  }\n"
"  if (uTexGenMode1 == 1) {\n"
"    uv1 = vec2(dot(eye, uTexGenPlaneS0), dot(eye, uTexGenPlaneT0));\n"
"  } else if (uTexGenMode1 == 2) {\n"
"    vec3 e = normalize(eye.xyz);\n"
"    float m = 2.0 * sqrt(e.x * e.x + e.y * e.y + (e.z + 1.0) * (e.z + 1.0));\n"
"    uv1 = vec2(e.x / m + 0.5, e.y / m + 0.5);\n"
"  }\n"
"  vUV0 = (uTexMat0 * vec4(uv0, 0.0, 1.0)).xy;\n"
"  vUV1 = (uTexMat1 * vec4(uv1, 0.0, 1.0)).xy;\n"
"}\n";

const char *glc_shader_fragment_source =
"#version 300 es\n"
"precision mediump float;\n"
"in vec2 vUV0;\n"
"in vec2 vUV1;\n"
"in vec4 vColor;\n"
"in float vFogDepth;\n"
"in float vFogCoord;\n"
"uniform sampler2D uTex0;\n"
"uniform sampler2D uTex1;\n"
"uniform int  uTex0On;\n"
"uniform int  uTex1On;\n"
"uniform int  uTexMode0;\n"
"uniform int  uTexMode1;\n"
"uniform vec4 uEnvColor0;\n"
"uniform vec4 uEnvColor1;\n"
"uniform int  uAlphaTest;\n"
"uniform int  uAlphaFunc;\n"
"uniform float uAlphaRef;\n"
"uniform int  uFogEnabled;\n"
"uniform int  uFogMode;\n"
"uniform vec4 uFogColor;\n"
"uniform float uFogStart;\n"
"uniform float uFogEnd;\n"
"uniform float uFogDensity;\n"
"uniform int  uFogPerVertex;\n"
"out vec4 oColor;\n"
"vec4 applyEnv(int mode, vec4 texel, vec4 primary, vec4 env) {\n"
"  if (mode == 0) return texel * primary;\n"          /* MODULATE  */
"  if (mode == 1) return mix(primary, texel, texel.a);\n" /* DECAL */
"  if (mode == 2) return texel;\n"                     /* REPLACE   */
"  if (mode == 3) return vec4(mix(texel.rgb, env.rgb, primary.rgb), texel.a);\n" /* BLEND */
"  if (mode == 4) return texel + primary;\n"           /* ADD       */
"  return texel * primary;\n"
"}\n"
"void main() {\n"
"  vec4 c = vColor;\n"
"  if (uTex0On == 1) c = applyEnv(uTexMode0, texture(uTex0, vUV0), c, uEnvColor0);\n"
"  if (uTex1On == 1) {\n"
"    vec4 t1 = texture(uTex1, vUV1);\n"
"    if (uTexMode1 == 0) c *= t1;\n"
"    else c = applyEnv(uTexMode1, t1, c, uEnvColor1);\n"
"  }\n"
"  if (uAlphaTest == 1) {\n"
"    float a = c.a;\n"
"    bool kill = false;\n"
"    if (uAlphaFunc == 0) kill = true;\n"                   /* NEVER  */
"    else if (uAlphaFunc == 1) kill = !(a < uAlphaRef);\n"   /* LESS   */
"    else if (uAlphaFunc == 2) kill = !(a == uAlphaRef);\n"  /* EQUAL  */
"    else if (uAlphaFunc == 3) kill = !(a <= uAlphaRef);\n"  /* LEQUAL */
"    else if (uAlphaFunc == 4) kill = !(a > uAlphaRef);\n"   /* GREATER*/
"    else if (uAlphaFunc == 5) kill = !(a != uAlphaRef);\n"  /* NOTEQ  */
"    else if (uAlphaFunc == 6) kill = !(a >= uAlphaRef);\n"  /* GEQUAL */
"    if (kill) discard;\n"
"  }\n"
"  if (uFogEnabled == 1) {\n"
"    float d = (uFogPerVertex == 1) ? vFogCoord : vFogDepth;\n"
"    float f;\n"
"    if (uFogMode == 0) f = (uFogEnd - d) / max(uFogEnd - uFogStart, 1e-6);\n"
"    else if (uFogMode == 1) f = exp(-uFogDensity * d);\n"
"    else f = exp(-(uFogDensity * d) * (uFogDensity * d));\n"
"    f = clamp(f, 0.0, 1.0);\n"
"    c.rgb = mix(uFogColor.rgb, c.rgb, f);\n"
"  }\n"
"  oColor = c;\n"
"}\n";

/* ====================================================================== */
/* Uniform locations                                                     */
/* ====================================================================== */
typedef struct uniforms {
  int uMVP, uModelView, uNormalMat, uTexMat0, uTexMat1;
  int uLighting;
  int uLightOn[GLC_MAX_LIGHTS], uLightPos[GLC_MAX_LIGHTS];
  int uLightDiffuse[GLC_MAX_LIGHTS], uLightAmbient[GLC_MAX_LIGHTS];
  int uLightSpecular[GLC_MAX_LIGHTS], uLightAtten[GLC_MAX_LIGHTS];
  int uMatAmbient, uMatDiffuse, uMatSpecular, uMatEmission, uMatShininess;
  int uGlobalAmbient, uColorMaterial;
  int uTexGenMode0, uTexGenMode1, uTexGenPlaneS0, uTexGenPlaneT0;
  int uFogEnabled, uFogMode, uFogStart, uFogEnd, uFogDensity, uFogPerVertex;
  int uFogColor;
  int uTex0, uTex1, uTex0On, uTex1On, uTexMode0, uTexMode1;
  int uEnvColor0, uEnvColor1;
  int uAlphaTest, uAlphaFunc, uAlphaRef;
} uniforms;

static uniforms U;
static uint32_t g_prog;
static uint32_t g_vs, g_fs;
static int g_ready;
static int g_warn_link;
static uint32_t g_dirty = 0xFFFFFFFFu;

/* Shadow of the values last sent, so unchanged uniforms cost nothing. */
typedef struct uniform_shadow {
  float mvp[16], modelview[16], normal[9];
  float texmat[2][16];
  int   lighting, fog_enabled, fog_mode, fog_pervertex, alpha_test, alpha_func;
  float fog_start, fog_end, fog_density, alpha_ref, shininess, fog_color[3];
  int   light_on[GLC_MAX_LIGHTS], tex_on[2], tex_mode[2];
  float light_pos[GLC_MAX_LIGHTS][4], light_diffuse[GLC_MAX_LIGHTS][4],
        light_ambient[GLC_MAX_LIGHTS][4], light_specular[GLC_MAX_LIGHTS][4],
        light_atten[GLC_MAX_LIGHTS][3];
  float mat_ambient[4], mat_diffuse[4], mat_specular[4], mat_emission[4];
  float global_ambient[4], env_color[2][4];
  int   color_material;
  int   texgen_mode[2];
  float texgen_s[4], texgen_t[4];
} uniform_shadow;
static uniform_shadow S;
static int g_shadow_valid;

const char *glc_arbvp_error(const glc_arbvp *p);

/* ---- enum -> shader uniform mapping ------------------------------------ */
/* The fragment shader hard-codes the GL comparison order: NEVER..ALWAYS. */
static int alpha_func_index(int func) {
  switch (func) {
    case GL_NEVER: return 0;
    case GL_LESS: return 1;
    case GL_EQUAL: return 2;
    case GL_LEQUAL: return 3;
    case GL_GREATER: return 4;
    case GL_NOTEQUAL: return 5;
    case GL_GEQUAL: return 6;
    case GL_ALWAYS:
    default: return 7;
  }
}

static int fog_mode_index(int mode) {
  switch (mode) {
    case GL_LINEAR: return 0;
    case GL_EXP: return 1;
    case GL_EXP2: return 2;
    default: return 1;
  }
}

/* 0 = use the vertex's texcoords, 1 = object/eye linear, 2 = sphere map. */
static int texgen_mode_index(int enabled, int mode) {
  if (!enabled) return 0;
  if (mode == GL_SPHERE_MAP) return 2;
  return 1;
}

/* ====================================================================== */
/* Program setup                                                          */
/* ====================================================================== */
static void set_dirty_all(void) { g_dirty = 0xFFFFFFFFu; }

int glc_shader_is_ready(void) { return g_ready; }
void glc_shader_mark_dirty(uint32_t bits) { g_dirty |= bits; }

void glc_shader_ensure_ready(void) {
  if (g_ready) return;
  if (!glc_device_available()) return;
  glc_shader_init();
}

/* ====================================================================== */
/* Diagnostic shader overrides (docs/evidence/fb_capture.md)              */
/* ====================================================================== */
/* Two switches of the device framebuffer check replace one half of the fixed-
 * function program with a deliberately trivial one, so one run separates
 * "raster/present is fine" from "attributes or texturing is broken":
 *
 *   quad      - the vertex shader ignores every attribute and builds a
 *               screen-covering triangle from gl_VertexID; the fragment stage
 *               (and therefore texturing/fog/alpha test) stays in place,
 *   constfrag - the fragment shader outputs magenta instead of sampling.
 *
 * The fragment stage of `quad` still applies the alpha test to the sampled
 * texel, so the decisive combination for "is anything presented at all" is
 * quad + constfrag.  Called once from the GLES backend before the first drawn
 * frame; if the program is already linked it is rebuilt from the new sources. */
static const char *g_vs_orig;
static const char *g_fs_orig;

static const char g_quad_vs[] =
    "#version 300 es\n"
    "precision highp float;\n"
    "out vec2 vUV0;\n"
    "out vec2 vUV1;\n"
    "out vec4 vColor;\n"
    "out float vFogDepth;\n"
    "out float vFogCoord;\n"
    "void main() {\n"
    "  int k = gl_VertexID - (gl_VertexID / 3) * 3;\n"
    "  vec2 p = vec2(-1.0, -1.0);\n"
    "  if (k == 1) p = vec2(3.0, -1.0);\n"
    "  if (k == 2) p = vec2(-1.0, 3.0);\n"
    "  gl_Position = vec4(p, 0.0, 1.0);\n"
    "  vUV0 = vec2(0.5);\n"
    "  vUV1 = vec2(0.5);\n"
    "  vColor = vec4(1.0);\n"
    "  vFogDepth = 0.0;\n"
    "  vFogCoord = 0.0;\n"
    "}\n";

static const char g_const_fs[] =
    "#version 300 es\n"
    "precision mediump float;\n"
    "in vec2 vUV0;\n"
    "in vec2 vUV1;\n"
    "in vec4 vColor;\n"
    "in float vFogDepth;\n"
    "in float vFogCoord;\n"
    "out vec4 oColor;\n"
    "void main() { oColor = vec4(1.0, 0.0, 1.0, 1.0); }\n";

void glc_shader_override(int quad, int constfrag) {
  if (!g_vs_orig) {
    g_vs_orig = glc_shader_vertex_source;
    g_fs_orig = glc_shader_fragment_source;
  }
  glc_shader_vertex_source = quad ? g_quad_vs : g_vs_orig;
  glc_shader_fragment_source = constfrag ? g_const_fs : g_fs_orig;
  glc_logf("glsl: diagnostic override quad=%d constfrag=%d", quad, constfrag);
  if (glc_shader_is_ready()) {
    glc_shader_shutdown();          /* rebuild from the new sources */
    glc_shader_ensure_ready();
  }
}
int glc_shader_init(void) {
  const glc_backend *d = glc_dev();
  char log[512];
  if (g_ready) return 0;
  if (!d) return -1;
  if (!d->create_shader || !d->create_program) {
    glc_warn_once(&g_warn_link, "GLES backend has no shader support");
    return -1;
  }
  g_vs = d->create_shader(0x8B31u /*GL_VERTEX_SHADER*/);
  g_fs = d->create_shader(0x8B30u /*GL_FRAGMENT_SHADER*/);
  if (!g_vs || !g_fs) {
    glc_warn_once(&g_warn_link, "glCreateShader failed");
    return -1;
  }
  d->shader_source(g_vs, glc_shader_vertex_source);
  d->compile_shader(g_vs);
  if (!d->get_shader_iv(g_vs, 0x8B81u /*GL_COMPILE_STATUS*/)) {
    log[0] = 0;
    if (d->get_shader_log) d->get_shader_log(g_vs, log, (int)sizeof log);
    glc_logf("glsl: vertex shader failed: %s", log);
    return -1;
  }
  d->shader_source(g_fs, glc_shader_fragment_source);
  d->compile_shader(g_fs);
  if (!d->get_shader_iv(g_fs, 0x8B81u)) {
    log[0] = 0;
    if (d->get_shader_log) d->get_shader_log(g_fs, log, (int)sizeof log);
    glc_logf("glsl: fragment shader failed: %s", log);
    return -1;
  }
  g_prog = d->create_program();
  d->attach_shader(g_prog, g_vs);
  d->attach_shader(g_prog, g_fs);
  if (d->bind_attrib_location) {
    d->bind_attrib_location(g_prog, GLC_ATTR_POS, "aPos");
    d->bind_attrib_location(g_prog, GLC_ATTR_NORMAL, "aNormal");
    d->bind_attrib_location(g_prog, GLC_ATTR_UV0, "aUV0");
    d->bind_attrib_location(g_prog, GLC_ATTR_UV1, "aUV1");
    d->bind_attrib_location(g_prog, GLC_ATTR_COLOR, "aColor");
    d->bind_attrib_location(g_prog, GLC_ATTR_FOG, "aFog");
  }
  d->link_program(g_prog);
  if (!d->get_program_iv(g_prog, 0x8B82u /*GL_LINK_STATUS*/)) {
    log[0] = 0;
    if (d->get_program_log) d->get_program_log(g_prog, log, (int)sizeof log);
    glc_logf("glsl: program link failed: %s", log);
    return -1;
  }

#define LOC(field, name)                                                       \
  U.field = d->get_uniform_location ? d->get_uniform_location(g_prog, name) : -1
  LOC(uMVP, "uMVP");
  LOC(uModelView, "uModelView");
  LOC(uNormalMat, "uNormalMat");
  LOC(uTexMat0, "uTexMat0");
  LOC(uTexMat1, "uTexMat1");
  LOC(uLighting, "uLighting");
  /* Query each light array element explicitly instead of assuming that the
   * elements of a uniform array get consecutive locations. */
  {
    static const char *const ln[6] = {"uLightOn", "uLightPos", "uLightDiffuse",
                                      "uLightAmbient", "uLightSpecular",
                                      "uLightAtten"};
    int *dst[6] = {U.uLightOn, U.uLightPos, U.uLightDiffuse, U.uLightAmbient,
                   U.uLightSpecular, U.uLightAtten};
    int j, a;
    for (j = 0; j < 6; j++) {
      for (a = 0; a < GLC_MAX_LIGHTS; a++) {
        char nm[32];
        int k = 0;
        const char *p = ln[j];
        while (*p && k < 26) nm[k++] = *p++;
        nm[k++] = '[';
        nm[k++] = (char)('0' + a);
        nm[k++] = ']';
        nm[k] = 0;
        dst[j][a] = d->get_uniform_location
                        ? d->get_uniform_location(g_prog, nm)
                        : -1;
      }
    }
  }
  LOC(uMatAmbient, "uMatAmbient");
  LOC(uMatDiffuse, "uMatDiffuse");
  LOC(uMatSpecular, "uMatSpecular");
  LOC(uMatEmission, "uMatEmission");
  LOC(uMatShininess, "uMatShininess");
  LOC(uGlobalAmbient, "uGlobalAmbient");
  LOC(uColorMaterial, "uColorMaterial");
  LOC(uTexGenMode0, "uTexGenMode0");
  LOC(uTexGenMode1, "uTexGenMode1");
  LOC(uTexGenPlaneS0, "uTexGenPlaneS0");
  LOC(uTexGenPlaneT0, "uTexGenPlaneT0");
  LOC(uFogEnabled, "uFogEnabled");
  LOC(uFogMode, "uFogMode");
  LOC(uFogStart, "uFogStart");
  LOC(uFogEnd, "uFogEnd");
  LOC(uFogDensity, "uFogDensity");
  LOC(uFogPerVertex, "uFogPerVertex");
  LOC(uFogColor, "uFogColor");
  LOC(uTex0, "uTex0");
  LOC(uTex1, "uTex1");
  LOC(uTex0On, "uTex0On");
  LOC(uTex1On, "uTex1On");
  LOC(uTexMode0, "uTexMode0");
  LOC(uTexMode1, "uTexMode1");
  LOC(uEnvColor0, "uEnvColor0");
  LOC(uEnvColor1, "uEnvColor1");
  LOC(uAlphaTest, "uAlphaTest");
  LOC(uAlphaFunc, "uAlphaFunc");
  LOC(uAlphaRef, "uAlphaRef");
#undef LOC

  if (wl_sh_on()) {
    glc_logf("wl-init locs lightOn=%d,%d,%d,%d,%d,%d,%d,%d lightPos=%d,%d "
             "lighting=%d matAmb=%d matDif=%d colmat=%d",
             U.uLightOn[0], U.uLightOn[1], U.uLightOn[2], U.uLightOn[3],
             U.uLightOn[4], U.uLightOn[5], U.uLightOn[6], U.uLightOn[7],
             U.uLightPos[0], U.uLightPos[1], U.uLighting, U.uMatAmbient,
             U.uMatDiffuse, U.uColorMaterial);
  }

  /* Sampler bindings never change. */
  if (U.uTex0 >= 0) d->uniform1i(U.uTex0, 0);
  if (U.uTex1 >= 0) d->uniform1i(U.uTex1, 1);
  g_ready = 1;
  g_shadow_valid = 0;
  set_dirty_all();
  glc_logf("glsl: fixed-function emulation program linked");
  return 0;
}

void glc_shader_shutdown(void) {
  const glc_backend *d = glc_dev();
  if (d && g_ready) {
    if (d->use_program) d->use_program(0);
    if (d->delete_program && g_prog) d->delete_program(g_prog);
    if (d->delete_shader) {
      if (g_vs) d->delete_shader(g_vs);
      if (g_fs) d->delete_shader(g_fs);
    }
  }
  g_prog = g_vs = g_fs = 0;
  g_ready = 0;
  g_shadow_valid = 0;
}

void glc_shader_use(void) {
  const glc_backend *d = glc_dev();
  if (!d) return;
  glc_shader_ensure_ready();
  if (!g_ready) return;
  if (d->use_program) d->use_program(g_prog);
}

/* ====================================================================== */
/* Uniform upload                                                         */
/* ====================================================================== */
static int eqf(float a, float b) { return a > b - 1e-6f && a < b + 1e-6f; }

static int eqv(const float *a, const float *b, int n) {
  int i;
  for (i = 0; i < n; i++) {
    if (!eqf(a[i], b[i])) return 0;
  }
  return 1;
}

void glc_shader_upload_uniforms(void) {
  const glc_backend *d = glc_dev();
  int i;
  if (!d) return;
  glc_shader_ensure_ready();
  if (!g_ready) return;

  /* Matrices are cheap to recompute and are dirty on every transform. */
  if (!g_shadow_valid || (g_dirty & 1u) || 1) {
    float mvp[16], nm[9];
    glc_get_mvp(mvp);
    if (d->uniform_mat4fv) {
      if (U.uMVP >= 0) d->uniform_mat4fv(U.uMVP, mvp);
      if (U.uModelView >= 0) d->uniform_mat4fv(U.uModelView, glc_st.mv);
      if (U.uTexMat0 >= 0) d->uniform_mat4fv(U.uTexMat0, glc_st.tex[0]);
      if (U.uTexMat1 >= 0)
        d->uniform_mat4fv(U.uTexMat1,
                          glc_st.tex[GLC_MAX_TEXTURE_UNITS > 1 ? 1 : 0]);
      (void)nm;
    }
    if (d->uniform3fv && U.uNormalMat >= 0) {
      /* normal matrix = inverse-transpose of the modelview upper 3x3 */
      float m[9];
      const float *a = glc_st.mv;
      float det;
      float c00 = a[5] * a[10] - a[6] * a[9];
      float c01 = a[6] * a[8] - a[4] * a[10];
      float c02 = a[4] * a[9] - a[5] * a[8];
      det = a[0] * c00 + a[1] * c01 + a[2] * c02;
      if (det < 1e-9f && det > -1e-9f) {
        m[0] = a[0]; m[1] = a[1]; m[2] = a[2];
        m[3] = a[4]; m[4] = a[5]; m[5] = a[6];
        m[6] = a[8]; m[7] = a[9]; m[8] = a[10];
      } else {
        float inv = 1.0f / det;
        /* rows of the inverse-transpose = columns of the cofactor matrix */
        m[0] = c00 * inv;
        m[1] = c01 * inv;
        m[2] = c02 * inv;
        m[3] = (a[2] * a[9] - a[1] * a[10]) * inv;
        m[4] = (a[0] * a[10] - a[2] * a[8]) * inv;
        m[5] = (a[1] * a[8] - a[0] * a[9]) * inv;
        m[6] = (a[1] * a[6] - a[2] * a[5]) * inv;
        m[7] = (a[2] * a[4] - a[0] * a[6]) * inv;
        m[8] = (a[0] * a[5] - a[1] * a[4]) * inv;
      }
      d->uniform3fv(U.uNormalMat, m);
    }
    g_dirty &= ~1u;
  }

  if (d->uniform1i) {
    int lighting = glc_cap_on(GL_LIGHTING) ? 1 : 0;
    if (!g_shadow_valid || S.lighting != lighting) {
      S.lighting = lighting;
      d->uniform1i(U.uLighting, lighting);
    }
    for (i = 0; i < GLC_MAX_LIGHTS; i++) {
      int on = (glc_st.a.light[i].enabled && lighting) ? 1 : 0;
      if (!g_shadow_valid || S.light_on[i] != on) {
        S.light_on[i] = on;
        if (U.uLightOn[i] >= 0) d->uniform1i(U.uLightOn[i], on);
      }
    }
    if (wl_sh_on()) {
      static unsigned wl_last_key = 0xFFFFFFFFu;
      static unsigned wl_n;
      unsigned mask = 0u;
      for (i = 0; i < GLC_MAX_LIGHTS; i++)
        if (glc_st.a.light[i].enabled) mask |= 1u << i;
      {
        unsigned key = mask | ((unsigned)lighting << 8) |
                       ((unsigned)(glc_st.a.color_material ? 1 : 0) << 9);
        if (key != wl_last_key && wl_n < 120u) {
          wl_last_key = key;
          wl_n++;
          glc_logf("wl-shader lighting=%d mask=0x%X matAmb=%3f,%3f,%3f "
                 "matDif=%3f,%3f,%3f gAmb=%3f,%3f,%3f colmat=%d",
                 lighting, mask, glc_st.a.material.ambient[0],
                 glc_st.a.material.ambient[1], glc_st.a.material.ambient[2],
                 glc_st.a.material.diffuse[0], glc_st.a.material.diffuse[1],
                 glc_st.a.material.diffuse[2],
                 glc_st.a.light_model_ambient[0],
                 glc_st.a.light_model_ambient[1],
                 glc_st.a.light_model_ambient[2],
                 glc_st.a.color_material);
          for (i = 0; i < GLC_MAX_LIGHTS; i++) {
            const glc_light *l = &glc_st.a.light[i];
            if (l->enabled)
              glc_logf("wl-ulight%d pos=%3f,%3f,%3f,%3f dif=%3f,%3f,%3f "
                       "amb=%3f,%3f,%3f att=%3f,%3f,%3f", i, l->position[0],
                       l->position[1], l->position[2], l->position[3],
                       l->diffuse[0], l->diffuse[1], l->diffuse[2],
                       l->ambient[0], l->ambient[1], l->ambient[2],
                       l->atten[0], l->atten[1], l->atten[2]);
          }
        }
      }
    }
    for (i = 0; i < 2; i++) {
      int on = (glc_st.a.bound_tex[i] != 0) ? 1 : 0;
      if (!g_shadow_valid || S.tex_on[i] != on) {
        S.tex_on[i] = on;
        d->uniform1i(i == 0 ? U.uTex0On : U.uTex1On, on);
      }
      {
        int mode = glc_st.a.texenv[i].mode;
        int shader_mode = 0;
        switch (mode) {
          case GL_MODULATE: shader_mode = 0; break;
          case GL_DECAL: shader_mode = 1; break;
          case GL_REPLACE: shader_mode = 2; break;
          case GL_BLEND: shader_mode = 3; break;
          case GL_ADD: shader_mode = 4; break;
          default: shader_mode = 0; break;
        }
        if (!g_shadow_valid || S.tex_mode[i] != shader_mode) {
          S.tex_mode[i] = shader_mode;
          d->uniform1i(i == 0 ? U.uTexMode0 : U.uTexMode1, shader_mode);
        }
      }
    }
    {
      int at = glc_cap_on(GL_ALPHA_TEST) ? 1 : 0;
      if (!g_shadow_valid || S.alpha_test != at) {
        S.alpha_test = at;
        d->uniform1i(U.uAlphaTest, at);
      }
      {
        int f = alpha_func_index(glc_st.a.alpha_func);
        if (!g_shadow_valid || S.alpha_func != f) {
          S.alpha_func = f;
          d->uniform1i(U.uAlphaFunc, f);
        }
      }
    }
    {
      int fog = glc_cap_on(GL_FOG) ? 1 : 0;
      int mode = fog_mode_index(glc_st.a.fog_mode);
      int pv = 0;
      if (!g_shadow_valid || S.fog_enabled != fog) {
        S.fog_enabled = fog;
        d->uniform1i(U.uFogEnabled, fog);
      }
      if (!g_shadow_valid || S.fog_mode != mode) {
        S.fog_mode = mode;
        d->uniform1i(U.uFogMode, mode);
      }
      if (!g_shadow_valid || S.fog_pervertex != pv) {
        S.fog_pervertex = pv;
        d->uniform1i(U.uFogPerVertex, pv);
      }
    }
    {
      int cm = glc_st.a.color_material ? 1 : 0;
      if (!g_shadow_valid || S.color_material != cm) {
        S.color_material = cm;
        if (U.uColorMaterial >= 0) d->uniform1i(U.uColorMaterial, cm);
      }
    }
    {
      int m0 = texgen_mode_index(glc_st.a.texgen[0].enabled,
                                 glc_st.a.texgen[0].mode_s);
      int m1 = texgen_mode_index(glc_st.a.texgen[1].enabled,
                                 glc_st.a.texgen[1].mode_s);
      if (!g_shadow_valid || S.texgen_mode[0] != m0) {
        S.texgen_mode[0] = m0;
        d->uniform1i(U.uTexGenMode0, m0);
      }
      if (!g_shadow_valid || S.texgen_mode[1] != m1) {
        S.texgen_mode[1] = m1;
        d->uniform1i(U.uTexGenMode1, m1);
      }
    }
  }

  if (d->uniform1f) {
    if (!g_shadow_valid || !eqf(S.alpha_ref, glc_st.a.alpha_ref)) {
      S.alpha_ref = glc_st.a.alpha_ref;
      d->uniform1f(U.uAlphaRef, S.alpha_ref);
    }
    if (!g_shadow_valid || !eqf(S.fog_start, glc_st.a.fog_start)) {
      S.fog_start = glc_st.a.fog_start;
      d->uniform1f(U.uFogStart, S.fog_start);
    }
    if (!g_shadow_valid || !eqf(S.fog_end, glc_st.a.fog_end)) {
      S.fog_end = glc_st.a.fog_end;
      d->uniform1f(U.uFogEnd, S.fog_end);
    }
    if (!g_shadow_valid || !eqf(S.fog_density, glc_st.a.fog_density)) {
      S.fog_density = glc_st.a.fog_density;
      d->uniform1f(U.uFogDensity, S.fog_density);
    }
    if (!g_shadow_valid || !eqf(S.shininess, glc_st.a.material.shininess)) {
      S.shininess = glc_st.a.material.shininess;
      d->uniform1f(U.uMatShininess, S.shininess);
    }
  }

  if (d->uniform4fv) {
    if (U.uFogColor >= 0 &&
        (!g_shadow_valid || !eqv(S.fog_color, glc_st.a.fog_color, 3))) {
      memcpy(S.fog_color, glc_st.a.fog_color, 3 * sizeof(float));
      d->uniform4fv(U.uFogColor, glc_st.a.fog_color);
    }
    if (!g_shadow_valid || !eqv(S.mat_ambient, glc_st.a.material.ambient, 4)) {
      memcpy(S.mat_ambient, glc_st.a.material.ambient, 4 * sizeof(float));
      d->uniform4fv(U.uMatAmbient, S.mat_ambient);
    }
    if (!g_shadow_valid || !eqv(S.mat_diffuse, glc_st.a.material.diffuse, 4)) {
      memcpy(S.mat_diffuse, glc_st.a.material.diffuse, 4 * sizeof(float));
      d->uniform4fv(U.uMatDiffuse, S.mat_diffuse);
    }
    if (!g_shadow_valid || !eqv(S.mat_specular, glc_st.a.material.specular, 4)) {
      memcpy(S.mat_specular, glc_st.a.material.specular, 4 * sizeof(float));
      d->uniform4fv(U.uMatSpecular, S.mat_specular);
    }
    if (!g_shadow_valid || !eqv(S.mat_emission, glc_st.a.material.emission, 4)) {
      memcpy(S.mat_emission, glc_st.a.material.emission, 4 * sizeof(float));
      d->uniform4fv(U.uMatEmission, S.mat_emission);
    }
    if (!g_shadow_valid ||
        !eqv(S.global_ambient, glc_st.a.light_model_ambient, 4)) {
      memcpy(S.global_ambient, glc_st.a.light_model_ambient, 4 * sizeof(float));
      d->uniform4fv(U.uGlobalAmbient, S.global_ambient);
    }
    for (i = 0; i < GLC_MAX_LIGHTS; i++) {
      const glc_light *l = &glc_st.a.light[i];
      if (!g_shadow_valid || !eqv(S.light_pos[i], l->position, 4)) {
        memcpy(S.light_pos[i], l->position, 4 * sizeof(float));
        if (U.uLightPos[i] >= 0)
          d->uniform4fv(U.uLightPos[i], S.light_pos[i]);
      }
      if (!g_shadow_valid || !eqv(S.light_diffuse[i], l->diffuse, 4)) {
        memcpy(S.light_diffuse[i], l->diffuse, 4 * sizeof(float));
        if (U.uLightDiffuse[i] >= 0)
          d->uniform4fv(U.uLightDiffuse[i], S.light_diffuse[i]);
      }
      if (!g_shadow_valid || !eqv(S.light_ambient[i], l->ambient, 4)) {
        memcpy(S.light_ambient[i], l->ambient, 4 * sizeof(float));
        if (U.uLightAmbient[i] >= 0)
          d->uniform4fv(U.uLightAmbient[i], S.light_ambient[i]);
      }
      if (!g_shadow_valid || !eqv(S.light_specular[i], l->specular, 4)) {
        memcpy(S.light_specular[i], l->specular, 4 * sizeof(float));
        if (U.uLightSpecular[i] >= 0)
          d->uniform4fv(U.uLightSpecular[i], S.light_specular[i]);
      }
      if (!g_shadow_valid || !eqv(S.light_atten[i], l->atten, 3)) {
        memcpy(S.light_atten[i], l->atten, 3 * sizeof(float));
        if (U.uLightAtten[i] >= 0 && d->uniform3fv)
          d->uniform3fv(U.uLightAtten[i], S.light_atten[i]);
      }
    }
    for (i = 0; i < 2; i++) {
      if (!g_shadow_valid || !eqv(S.env_color[i], glc_st.a.texenv[i].color, 4)) {
        memcpy(S.env_color[i], glc_st.a.texenv[i].color, 4 * sizeof(float));
        if (i == 0 && U.uEnvColor0 >= 0) d->uniform4fv(U.uEnvColor0, S.env_color[0]);
        if (i == 1 && U.uEnvColor1 >= 0) d->uniform4fv(U.uEnvColor1, S.env_color[1]);
      }
    }
    if (U.uTexGenPlaneS0 >= 0 &&
        (!g_shadow_valid || !eqv(S.texgen_s, glc_st.a.texgen[0].plane_s, 4))) {
      memcpy(S.texgen_s, glc_st.a.texgen[0].plane_s, 4 * sizeof(float));
      d->uniform4fv(U.uTexGenPlaneS0, S.texgen_s);
    }
    if (U.uTexGenPlaneT0 >= 0 &&
        (!g_shadow_valid || !eqv(S.texgen_t, glc_st.a.texgen[0].plane_t, 4))) {
      memcpy(S.texgen_t, glc_st.a.texgen[0].plane_t, 4 * sizeof(float));
      d->uniform4fv(U.uTexGenPlaneT0, S.texgen_t);
    }
  }
  g_dirty = 0;
  g_shadow_valid = 1;
}

/* Bind the two texture units the shader samples.  Unit 0/1 sample whatever our
 * texture cache has bound; when a unit is disabled the shader ignores it, so we
 * only have to make sure *something* valid is bound (GLES requires a complete
 * texture for the sampler or the draw is invalid). */
void glc_shader_bind_textures(void) {
  const glc_backend *d = glc_dev();
  int i;
  if (!d || !d->bind_texture) return;
  for (i = 0; i < 2; i++) {
    uint32_t id = glc_st.a.bound_tex[i];
    uint32_t name = id ? glc_texture_gl_name(id) : 0;
    if (d->active_texture) d->active_texture((unsigned)i);
    d->bind_texture(GL_TEXTURE_2D, name ? name : glc_dummy_texture());
  }
  if (d->active_texture) d->active_texture(0);
}
