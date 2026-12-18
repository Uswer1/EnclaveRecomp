/* gl_compat.h -- internal API of the Enclave GL-1.x -> GLES 3.0 compatibility
 * layer.
 *
 * The layer has three jobs:
 *
 *   1. implement the fixed-function OpenGL 1.1 pipeline the game's renderer
 *      plug-in (RndrGL.dll) uses: matrix stacks, immediate mode, client vertex
 *      arrays, display lists, texture objects, material/light/fog state;
 *   2. express all of it as a handful of GLES 3.0 draw calls through one
 *      fixed-function-emulation shader pair (gl_shader_compat.c);
 *   3. stay completely inert when no EGL/GLES context is current.  Every entry
 *      point below is safe to call headless: state is recorded, draws are
 *      dropped, nothing crashes.  The port boots the game headless first (see
 *      README.md "Headless contract").
 *
 * The Win32 shim (src/win_opengl32.c) is a thin stdcall translation of the 84
 * opengl32 imports onto the glc_* functions below; it is the only consumer of
 * this header besides the host unit test.
 *
 * Portability: C11, no libc beyond <stdint.h>/<stddef.h> (plus the malloc/free
 * provider noted below), no GL headers except the optional GLES3 include in
 * gl_device_gles.c.
 */
#ifndef GLC_GL_COMPAT_H
#define GLC_GL_COMPAT_H

#include <stdint.h>
#include <stddef.h>

#include "gl_enums.h"

/* ---------------------------------------------------------------------- */
/* The libc subset this layer uses.                                       */
/* ---------------------------------------------------------------------- */
/* Declared here rather than through <string.h>/<stdlib.h> so the freestanding
 * host test build (x86-64 Windows, no CRT) needs no libc headers, exactly like
 * port/win32.  bionic on Android and the host test's tiny libc supply the
 * definitions. */
void *memcpy(void *dst, const void *src, size_t n);
void *memmove(void *dst, const void *src, size_t n);
void *memset(void *dst, int c, size_t n);
int   memcmp(const void *a, const void *b, size_t n);
size_t strlen(const char *s);
int   strcmp(const char *a, const char *b);
int   strncmp(const char *a, const char *b, size_t n);
void *malloc(size_t n);
void  free(void *p);
void *realloc(void *p, size_t n);

#ifdef __cplusplus
extern "C" {
#endif

/* ====================================================================== */
/* Limits                                                                 */
/* ====================================================================== */
#define GLC_MATRIX_STACK_DEPTH 32
#define GLC_MAX_TEXTURE_UNITS 2
#define GLC_MAX_LIGHTS 8            /* what the emulation shader supports; the
                                     * engine (RndrGL) drives GL_LIGHT0..7 */
#define GLC_MAX_TEXTURES 8192
#define GLC_TEXTURE_HASH 4096       /* open-addressed id -> slot table */
#define GLC_MAX_CAPS 64             /* distinct glEnable/glDisable caps */
#define GLC_ATTR_STACK_DEPTH 16
#define GLC_MAX_DISPLAY_LISTS 1024
#define GLC_LIST_MAX_OPS 65536      /* ops per list                     */
#define GLC_VERTEX_BATCH 65536      /* vertices per flush batch         */
#define GLC_NAME_MAX 96

/* Vertex attribute slots, bound before the program is linked and repeated as
 * layout(location=...) in the GLSL source. */
enum {
  GLC_ATTR_POS = 0,
  GLC_ATTR_NORMAL = 1,
  GLC_ATTR_UV0 = 2,
  GLC_ATTR_UV1 = 3,
  GLC_ATTR_COLOR = 4,
  GLC_ATTR_FOG = 5,
  GLC_ATTR_COUNT = 6
};

/* ====================================================================== */
/* Logging                                                                */
/* ====================================================================== */
/* The host installs a sink; by default nothing is printed.  win_opengl32.c
 * installs one that forwards to win32_logf(), so all GL diagnostics end up in
 * the port's log.  The formatter is local (no stdio) and supports
 * %s %c %d %i %u %x %X %p %f, with optional width/zero padding. */
typedef void (*glc_log_fn)(void *user, const char *msg);
void glc_set_log(glc_log_fn fn, void *user);
void glc_logf(const char *fmt, ...);

/* Log `fmt` once per distinct site.  `flag` must start at 0; returns 1 when it
 * logged this time.  Used for "first time seen" diagnostics on hostile or
 * unsupported input (the never-crash-on-bad-enum rule). */
int glc_warn_once(int *flag, const char *fmt, ...);

/* ====================================================================== */
/* Guest memory                                                           */
/* ====================================================================== */
/* The layer never sees a cpu_t: the Win32 shim binds the flat 32-bit guest
 * address space here.  Pointers the guest passes to GL (vertex arrays, texture
 * data, glGet* targets) are 32-bit guest addresses. */
void glc_set_guest_memory(const uint8_t *base, uint32_t size);
const uint8_t *glc_guest_ptr(uint32_t addr, uint32_t bytes); /* NULL if out of range */
uint32_t glc_guest_size(void);

/* ====================================================================== */
/* GLES backend vtable                                                    */
/* ====================================================================== */
/* Function-pointer table so the compatibility layer itself never references a
 * GL symbol: the host unit test links no GL at all, and the Android build binds
 * the real GLES 3.0 entry points in gl_device_gles.c.  Signatures are plain C
 * equivalents of the ES3 calls (GLenum/GLint/GLsizei are all 32-bit). */
typedef struct glc_backend {
  const char *name;

  int  (*is_current)(void);          /* 1 when an EGL/GLES context is current */
  void (*swap_buffers)(void);
  void (*finish)(void);
  void (*flush)(void);

  /* render state */
  void (*enable)(unsigned cap);
  void (*disable)(unsigned cap);
  void (*blend_func)(unsigned src, unsigned dst);
  void (*blend_equation)(unsigned eq);
  void (*depth_func)(unsigned func);
  void (*depth_mask)(int flag);
  void (*depth_range)(float near_, float far_);
  void (*cull_face)(unsigned mode);
  void (*front_face)(unsigned mode);
  void (*color_mask)(int r, int g, int b, int a);
  void (*scissor)(int x, int y, int w, int h);
  void (*viewport)(int x, int y, int w, int h);
  void (*clear_color)(float r, float g, float b, float a);
  void (*clear_depth)(float d);
  void (*clear_stencil)(int s);
  void (*clear)(unsigned mask);
  void (*line_width)(float w);
  void (*stencil_mask)(unsigned mask);
  void (*stencil_func)(unsigned func, int ref, unsigned mask);
  void (*stencil_op)(unsigned fail, unsigned zfail, unsigned zpass);

  /* buffers and draws */
  void (*gen_buffers)(int n, uint32_t *ids);
  void (*delete_buffers)(int n, const uint32_t *ids);
  void (*bind_buffer)(unsigned target, uint32_t id);
  void (*buffer_data)(unsigned target, size_t size, const void *data, unsigned usage);
  void (*buffer_sub_data)(unsigned target, size_t offset, size_t size,
                          const void *data);
  void (*draw_arrays)(unsigned mode, int first, int count);
  void (*draw_elements)(unsigned mode, int count, unsigned type, const void *indices);

  /* textures */
  void (*gen_textures)(int n, uint32_t *ids);
  void (*delete_textures)(int n, const uint32_t *ids);
  void (*bind_texture)(unsigned target, uint32_t id);
  void (*active_texture)(unsigned unit);
  void (*tex_image2d)(unsigned target, int level, int internalformat, int w, int h,
                      int border, unsigned format, unsigned type, const void *pixels);
  void (*tex_sub_image2d)(unsigned target, int level, int x, int y, int w, int h,
                          unsigned format, unsigned type, const void *pixels);
  void (*tex_parameteri)(unsigned target, unsigned pname, int value);
  void (*generate_mipmap)(unsigned target);
  void (*pixel_storei)(unsigned pname, int value);
  void (*copy_tex_image2d)(unsigned target, int level, int internalformat, int x,
                           int y, int w, int h, int border);
  void (*copy_tex_sub_image2d)(unsigned target, int level, int xoffset,
                               int yoffset, int x, int y, int w, int h);
  void (*read_pixels)(int x, int y, int w, int h, unsigned format, unsigned type,
                      void *pixels);

  /* shader plumbing (fixed-function emulation program) */
  uint32_t (*create_shader)(unsigned type);
  void (*shader_source)(uint32_t shader, const char *src);
  void (*compile_shader)(uint32_t shader);
  int  (*get_shader_iv)(uint32_t shader, unsigned pname);
  void (*get_shader_log)(uint32_t shader, char *out, int cap);
  uint32_t (*create_program)(void);
  void (*attach_shader)(uint32_t prog, uint32_t shader);
  void (*bind_attrib_location)(uint32_t prog, unsigned index, const char *name);
  void (*link_program)(uint32_t prog);
  int  (*get_program_iv)(uint32_t prog, unsigned pname);
  void (*get_program_log)(uint32_t prog, char *out, int cap);
  void (*use_program)(uint32_t prog);
  void (*delete_program)(uint32_t prog);
  void (*delete_shader)(uint32_t shader);
  int  (*get_uniform_location)(uint32_t prog, const char *name);
  void (*uniform1i)(int loc, int v);
  void (*uniform1f)(int loc, float v);
  void (*uniform2f)(int loc, float a, float b);
  void (*uniform3fv)(int loc, const float *v);
  void (*uniform4fv)(int loc, const float *v);
  void (*uniform_mat4fv)(int loc, const float *m);
  void (*uniform_mat3fv)(int loc, const float *m);
  void (*enable_attrib_array)(unsigned index);
  void (*disable_attrib_array)(unsigned index);
  void (*vertex_attrib_pointer)(unsigned index, int size, unsigned type,
                                int normalized, int stride, const void *ptr);

  /* strings (copied out; the layer never relies on GL pointer lifetimes) */
  void (*get_string)(unsigned name, char *out, int cap);
} glc_backend;

void glc_set_backend(const glc_backend *backend);
const glc_backend *glc_dev(void);       /* NULL when no context is current */
int  glc_device_available(void);
void glc_invalidate_device(void);       /* re-probe is_current() next use */

/* ====================================================================== */
/* Context / frame lifecycle                                              */
/* ====================================================================== */
int  glc_init(void);                    /* idempotent; 0 on success          */
void glc_shutdown(void);

/* wglCreateContext / wglMakeCurrent / wglDeleteContext bridge.  `on` mirrors
 * "a guest GL context is current"; the layer also re-probes the backend, so a
 * context created behind our back (the EGL skeleton in
 * port/android/jni/render_gles.c) is picked up automatically. */
void glc_context_activate(int on);
int  glc_context_is_active(void);

/* Frame boundary: resets per-frame statistics, flushes any pending batch and
 * (only when a real context is current) makes it presentable.  begin_frame
 * also sets the default viewport on the first frame. */
void glc_begin_frame(int width, int height);
void glc_end_frame(void);
void glc_present(void);                 /* eglSwapBuffers when available     */
void glc_set_surface_size(int width, int height);
void glc_get_surface_size(int *width, int *height);

/* Counters, for the port's status overlay / tests. */
typedef struct glc_stats {
  uint64_t frames;
  uint64_t draw_calls;
  uint64_t vertices;                   /* vertices submitted to the GPU      */
  uint64_t batches;                    /* flush events                       */
  uint64_t textures_uploaded;
  uint64_t textures_decompressed;
  uint64_t dxt_bytes_decoded;
  uint64_t state_changes;
  uint64_t display_list_calls;
  uint64_t unsupported;                /* entry points logged as approximated */
} glc_stats;
const glc_stats *glc_get_stats(void);
void glc_reset_stats(void);

/* ====================================================================== */
/* State shadow                                                           */
/* ====================================================================== */
typedef struct glc_cap_slot {
  uint32_t cap;
  uint8_t  on;
  uint8_t  used;
} glc_cap_slot;

typedef struct glc_light {
  int   enabled;
  float ambient[4], diffuse[4], specular[4];
  float position[4];        /* eye space once submitted                   */
  float spot_direction[3];
  float spot_exponent, spot_cutoff;
  float atten[3];           /* constant, linear, quadratic                */
} glc_light;

typedef struct glc_texenv {
  int   mode;               /* GL_MODULATE / GL_DECAL / GL_REPLACE / ...  */
  float color[4];
  int   combine_rgb, combine_alpha;
  int   src_rgb[3], src_alpha[3];
  int   op_rgb[3], op_alpha[3];
  int   scale_rgb, scale_alpha;
} glc_texenv;

typedef struct glc_texgen {
  int   enabled;
  int   mode_s, mode_t;
  float plane_s[4], plane_t[4];
} glc_texgen;

typedef struct glc_material {
  float ambient[4], diffuse[4], specular[4], emission[4];
  float shininess;
} glc_material;

/* Everything glPushAttrib/glPopAttrib saves.  Client-array state and the
 * matrix stacks are deliberately not here (GL cannot push those either). */
typedef struct glc_attrib {
  int   depth_func, depth_mask;
  float depth_range[2];
  int   blend_src, blend_dst, blend_eq;
  int   cull_mode, front_face;
  int   alpha_func;
  float alpha_ref;
  int   stencil_func, stencil_ref, stencil_value_mask, stencil_mask;
  int   stencil_fail, stencil_zfail, stencil_zpass;
  float clear_color[4], clear_depth;
  int   clear_stencil;
  int   fog_mode;
  float fog_start, fog_end, fog_density, fog_index;
  float fog_color[4];
  int   shade_model;
  int   normal_ivec3;                      /* GL_NORMALIZE style hint, unused */
  glc_light light[GLC_MAX_LIGHTS];
  float light_model_ambient[4];
  int   light_model_local_viewer, light_model_two_side;
  glc_material material;
  int   color_material, color_material_face, color_material_mode;
  glc_texenv texenv[GLC_MAX_TEXTURE_UNITS];
  glc_texgen texgen[GLC_MAX_TEXTURE_UNITS];
  uint32_t bound_tex[GLC_MAX_TEXTURE_UNITS];
  int   poly_front_mode, poly_back_mode;
  int   scissor_box[4];
  float line_width, point_size;
  int   color_mask[4];
  int   viewport[4];
  int   matrix_mode;
  glc_cap_slot caps[GLC_MAX_CAPS];
} glc_attrib;

/* Client-side vertex arrays (glVertexPointer & friends). */
typedef struct glc_client_array {
  int      enabled;
  int      size;        /* components: 2,3,4 (colour also 3)             */
  int      type;        /* GL_FLOAT / GL_SHORT / ...                     */
  int      stride;      /* bytes, 0 = tightly packed                     */
  uint32_t addr;        /* guest address of element 0                    */
} glc_client_array;

typedef struct glc_state {
  glc_attrib a;                              /* pushable attributes       */

  /* matrices (column-major, m[col*4+row] exactly like GL) */
  int   matrix_mode;
  float mv[16], proj[16], tex[GLC_MAX_TEXTURE_UNITS][16];
  float mv_stack[GLC_MATRIX_STACK_DEPTH][16];
  float proj_stack[GLC_MATRIX_STACK_DEPTH][16];
  float tex_stack[GLC_MAX_TEXTURE_UNITS][GLC_MATRIX_STACK_DEPTH][16];
  int   mv_sp, proj_sp, tex_sp[GLC_MAX_TEXTURE_UNITS];

  /* current vertex attribute values (immediate mode defaults) */
  float cur_color[4];
  float cur_normal[3];
  float cur_tex[GLC_MAX_TEXTURE_UNITS][4];
  float cur_fog;
  int   active_unit;

  /* client arrays: index by GLC_ATTR_* */
  glc_client_array client[GLC_ATTR_COUNT];

  /* raster position for glDrawPixels / glRasterPos */
  float raster_pos[4];
  int   raster_valid;

  /* pixel store */
  int   unpack_alignment, pack_alignment;

  /* display list recording/executing */
  int   list_mode;          /* 0 none, 1 compile                     */
  int   list_name;
  int   list_nesting;
  int   call_depth;

  /* shader uniform dirty mask, managed by gl_shader_compat.c */
  uint32_t shader_dirty;
  int      shader_ready;

  int   used;               /* 1 after glc_init()                    */
} glc_state;

extern glc_state glc_st;

void glc_state_reset(void);                 /* power-on GL defaults     */
void glc_apply_state(void);                 /* push shadow into GLES    */
int  glc_cap_on(uint32_t cap);
int  glc_enable(uint32_t cap);
int  glc_disable(uint32_t cap);
int  glc_is_enabled(uint32_t cap);
void glc_push_attrib(uint32_t mask);
void glc_pop_attrib(void);

/* --- individual state setters (gl_state.c) --- */
void glc_blend_func(uint32_t src, uint32_t dst);
void glc_blend_equation(uint32_t eq);
void glc_depth_func(uint32_t func);
void glc_depth_mask(int flag);
void glc_depth_range(float near_, float far_);
void glc_cull_face(uint32_t mode);
void glc_front_face(uint32_t mode);
void glc_alpha_func(uint32_t func, float ref);
void glc_shade_model(uint32_t mode);
void glc_color_mask(int r, int g, int b, int a);
void glc_scissor(int x, int y, int w, int h);
void glc_viewport(int x, int y, int w, int h);
void glc_clear_color(float r, float g, float b, float a);
void glc_clear_depth(float d);
void glc_clear_stencil(int s);
void glc_clear(uint32_t mask);
void glc_polygon_mode(uint32_t face, uint32_t mode);
void glc_line_width(float w);
void glc_point_size(float s);
void glc_hint(uint32_t target, uint32_t mode);
void glc_pixel_storei(uint32_t pname, int value);
void glc_stencil_mask(uint32_t mask);
void glc_stencil_func(uint32_t func, int ref, uint32_t mask);
void glc_stencil_op(uint32_t fail, uint32_t zfail, uint32_t zpass);
void glc_fogf(uint32_t pname, float value);
void glc_fogi(uint32_t pname, int value);
void glc_fogfv(uint32_t pname, const float *v);
void glc_fogiv(uint32_t pname, const int *v);
void glc_lightf(uint32_t light, uint32_t pname, float value);
void glc_lightfv(uint32_t light, uint32_t pname, const float *v);
void glc_light_modelfv(uint32_t pname, const float *v);
void glc_materialfv(uint32_t face, uint32_t pname, const float *v);
void glc_color_material(uint32_t face, uint32_t mode);
void glc_tex_envi(uint32_t target, uint32_t pname, int value);
void glc_tex_envf(uint32_t target, uint32_t pname, float value);
void glc_tex_envfv(uint32_t target, uint32_t pname, const float *v);
int  glc_get_tex_enviv(uint32_t target, uint32_t pname, int *out);
void glc_tex_geni(uint32_t coord, uint32_t pname, int value);
void glc_tex_genfv(uint32_t coord, uint32_t pname, const float *v);
void glc_finish(void);
void glc_flush(void);
void glc_read_pixels(int x, int y, int w, int h, uint32_t format, uint32_t type,
                     uint32_t guest_addr);

/* glGet* queries.  `out` is a native array; the caller writes it to guest
 * memory.  Return the number of values written, or -1 for an unknown pname. */
int glc_get_integerv(uint32_t pname, int *out, int cap);
int glc_get_floatv(uint32_t pname, float *out, int cap);
int glc_get_string(uint32_t name, char *out, int cap);
int glc_get_error(void);                   /* always GL_NO_ERROR, see .c */
uint32_t glc_get_bound_texture(uint32_t target);

/* Forget the "last values pushed to GLES" cache; called when a new context
 * appears so the whole shadow is re-applied to the fresh GL state. */
void glc_state_forget_applied(void);
/* A new GL context means every GL object name we minted is stale.  These drop
 * the names (textures keep their *logical* ids and pending pixel data, so the
 * next bind re-creates them). */
void glc_texture_forget_gl_names(void);
void glc_immediate_forget_gl_objects(void);
/* Extra shader-uniform dirty bits the state module owns. */
void glc_shader_mark_dirty_all(void);

/* ====================================================================== */
/* Matrix stack (gl_immediate.c)                                          */
/* ====================================================================== */
void glc_matrix_mode(uint32_t mode);
void glc_load_identity(void);
void glc_load_matrixf(const float *m);     /* column-major, 16 floats   */
void glc_mult_matrixf(const float *m);
void glc_push_matrix(void);
void glc_pop_matrix(void);
void glc_translatef(float x, float y, float z);
void glc_rotatef(float angle_deg, float x, float y, float z);
void glc_scalef(float x, float y, float z);
void glc_frustum(double l, double r, double b, double t, double n, double f);
void glc_ortho(double l, double r, double b, double t, double n, double f);
int  glc_matrix_mode_get(void);
int  glc_matrix_stack_depth(uint32_t mode);
void glc_get_matrix(uint32_t mode, float out[16]);
void glc_get_mvp(float out[16]);           /* proj * modelview          */
void glc_matrix_reset(void);

/* 4x4 helpers, exposed for the unit test. */
void glc_mat4_identity(float m[16]);
void glc_mat4_multiply(float out[16], const float a[16], const float b[16]);
void glc_mat4_transform_point(const float m[16], const float in[4], float out[4]);

/* ====================================================================== */
/* Vertex accumulator / immediate mode (gl_immediate.c)                   */
/* ====================================================================== */
/* One interleaved vertex, matching GLC_ATTR_* order. */
typedef struct glc_vertex {
  float px, py, pz;
  float nx, ny, nz;
  float u0, v0;
  float u1, v1;
  float r, g, b, a;
  float fog;
} glc_vertex;                              /* 60 bytes                  */

void glc_begin(uint32_t mode);
void glc_end(void);
int  glc_in_begin(void);

void glc_vertex2f(float x, float y);
void glc_vertex3f(float x, float y, float z);
void glc_vertex3fv(const float *v);
void glc_vertex4f(float x, float y, float z, float w);
void glc_normal3f(float x, float y, float z);
void glc_normal3fv(const float *v);
void glc_color3f(float r, float g, float b);
void glc_color4f(float r, float g, float b, float a);
void glc_color3fv(const float *v);
void glc_color4fv(const float *v);
void glc_color4ub(uint8_t r, uint8_t g, uint8_t b, uint8_t a);
void glc_color3ub(uint8_t r, uint8_t g, uint8_t b);
void glc_tex_coord2f(float s, float t);
void glc_tex_coord2fv(const float *v);
void glc_tex_coord3fv(const float *v);
void glc_tex_coord4fv(const float *v);
void glc_tex_coord1f(float s);
void glc_multi_tex_coord2f(uint32_t unit, float s, float t);
void glc_multi_tex_coord4fv(uint32_t unit, const float *v);

/* Force the accumulated batch out as draw calls.  Called by glEnd when the
 * batching window closes and by every state setter that matters. */
void glc_flush_batch(void);
/* Number of vertices currently accumulated (test hook). */
int  glc_batch_vertex_count(void);
/* Vertices of the most recent flush (test hook; up to 64, NULL when empty). */
const glc_vertex *glc_test_last_batch(int *count);

/* --- client vertex arrays --- */
void glc_client_state(uint32_t cap, int on);
void glc_vertex_pointer(int size, uint32_t type, int stride, uint32_t addr);
void glc_normal_pointer(uint32_t type, int stride, uint32_t addr);
void glc_color_pointer(int size, uint32_t type, int stride, uint32_t addr);
void glc_tex_coord_pointer(int size, uint32_t type, int stride, uint32_t addr);
void glc_draw_elements(uint32_t mode, int count, uint32_t type, uint32_t addr);
void glc_draw_arrays(uint32_t mode, int first, int count);

/* ====================================================================== */
/* Texture objects (gl_texture.c)                                         */
/* ====================================================================== */
void glc_gen_textures(int n, uint32_t *out);
void glc_delete_textures(int n, const uint32_t *ids);
void glc_bind_texture(uint32_t target, uint32_t id);
void glc_tex_image_2d(uint32_t target, int level, uint32_t internalformat,
                      int width, int height, int border, uint32_t format,
                      uint32_t type, uint32_t guest_addr);
void glc_tex_sub_image_2d(uint32_t target, int level, int x, int y, int w, int h,
                          uint32_t format, uint32_t type, uint32_t guest_addr);
void glc_tex_parameteri(uint32_t target, uint32_t pname, int value);
void glc_tex_parameterf(uint32_t target, uint32_t pname, float value);
void glc_tex_parameterfv(uint32_t target, uint32_t pname, const float *v);
void glc_copy_tex_image_2d(uint32_t target, int level, uint32_t internalformat,
                           int x, int y, int w, int h, int border);
void glc_copy_tex_sub_image_2d(uint32_t target, int level, int xoffset,
                               int yoffset, int x, int y, int w, int h);
void glc_generate_mipmap(uint32_t target);
int  glc_get_tex_level_parameteriv(uint32_t target, int level, uint32_t pname,
                                   int *out);
void glc_texture_reset(void);
/* Re-upload everything that was created while headless. */
void glc_texture_sync(void);

/* Texture upload entry points used by the port itself (not by the guest). */
/* Scalar/compressed aware RGBA8 upload from host memory. */
int  glc_texture_upload_rgba(uint32_t tex_id, int level, int width, int height,
                             const uint8_t *rgba, int generate_mips);
/* The game's compiled texture bank (.xtc, MOS DATAFILE2.0): uploads every mip
 * level of one named texture.  `bank` is a whole .xtc image in host memory.
 * Returns 0 on success, negative on a malformed/unknown texture. */
int  glc_texture_upload_xtc(uint32_t tex_id, const uint8_t *bank, uint32_t size,
                            const char *name, int *out_width, int *out_height);

/* S3TC block decoding, GLES3 has none.  Exposed for the unit test. */
void glc_dxt_decode(uint32_t internalformat, const uint8_t *src, int width,
                    int height, uint8_t *rgba_out);
/* Same, but keeps the decoding: used by the texture cache. */
const uint8_t *glc_dxt_decode_cached(uint32_t internalformat, const uint8_t *src,
                                     int width, int height, int *was_cached);
/* Byte size of one mip level in the guest's source layout (unpack alignment
 * honoured).  0 on an unsupported format/type pair. */
uint32_t glc_texture_source_bytes(uint32_t format, uint32_t type, int width,
                                  int height);
/* Convert a GL_UNSIGNED_BYTE source rectangle to RGBA8; NULL when GLES must
 * handle the pair natively.  Caller frees with glc_free(). */
uint8_t *glc_texture_unpack_rgba(uint32_t format, uint32_t type, int width,
                                 int height, const uint8_t *src,
                                 int row_stride);
/* A 1x1 opaque-white texture name, for samplers that must be complete even
 * when the corresponding GL texture unit is disabled. */
uint32_t glc_dummy_texture(void);
/* What a logical texture id currently holds (0 when it is not a live object).
 * Used by the present/draw diagnostics (docs/evidence/fb_capture.md) to print
 * the bound name, base size and internal format next to each draw. */
int glc_texture_describe(uint32_t id, int *w, int *h, uint32_t *ifmt,
                         int *levels, uint32_t *gl_name, int *gl_valid);
/* The real GL name for a logical texture id, creating it (and applying its
 * sampler state) if needed.  0 when there is no device or the id is unknown. */
uint32_t glc_texture_gl_name(uint32_t id);

/* ====================================================================== */
/* Fixed-function emulation shaders (gl_shader_compat.c)                   */
/* ====================================================================== */
int  glc_shader_init(void);            /* compile/link; 0 on success        */
void glc_shader_shutdown(void);
void glc_shader_use(void);
void glc_shader_mark_dirty(uint32_t bits);
void glc_shader_upload_uniforms(void);
void glc_shader_bind_textures(void);
void glc_shader_ensure_ready(void);
int  glc_shader_is_ready(void);
/* Diagnostic halves of the pair, for the device framebuffer check
 * (docs/evidence/fb_capture.md): `quad` swaps in a vertex shader that ignores
 * every attribute and emits a screen-covering triangle from gl_VertexID;
 * `constfrag` swaps in a fragment shader that outputs magenta.  Each rebuilds
 * the program if it is already linked; the fragment stage stays otherwise in
 * place for `quad`, so the two switches can be combined. */
void glc_shader_override(int quad, int constfrag);
extern const char *glc_shader_vertex_source;
extern const char *glc_shader_fragment_source;

/* ARB_vertex_program subset interpreter.
 *
 * The game builds `!!ARBvp1.0` programs at run time (GL/vp.xrg is a define
 * template, not a program) and would hand them to glProgramStringARB, which it
 * can only reach through wglGetProcAddress.  This interpreter is complete
 * enough to run those programs on the CPU, but the current port cannot feed it
 * from the guest: see README.md ("ARB vertex programs") for the missing thunk
 * bridge and the associated TODO. */
typedef struct glc_arbvp glc_arbvp;                 /* opaque, see .c      */
glc_arbvp *glc_arbvp_create(void);
void       glc_arbvp_destroy(glc_arbvp *p);
int        glc_arbvp_parse(glc_arbvp *p, const char *text);   /* 0 = ok   */
void       glc_arbvp_env4f(glc_arbvp *p, int index, const float v[4]);
/* attribs[i] is a 16-component (4 per generic attribute) input block;
 * outputs[i] receives the same layout.  Returns 0 on success. */
int        glc_arbvp_exec(glc_arbvp *p, const float *attribs, float *outputs);
const char *glc_arbvp_error(const glc_arbvp *p);

/* ====================================================================== */
/* Display lists                                                          */
/* ====================================================================== */
/* Opcodes shared by the recorders (gl_immediate.c / gl_state.c) and the
 * replayer (gl_list.c). */
enum {
  GLL_BEGIN = 1,
  GLL_END,
  GLL_VERTEX2F,
  GLL_VERTEX3F,
  GLL_VERTEX4F,
  GLL_NORMAL3F,
  GLL_COLOR4F,
  GLL_TEXCOORD2F,
  GLL_TEXCOORD3FV,
  GLL_TEXCOORD4FV,
  GLL_MATRIXMODE,
  GLL_LOADIDENTITY,
  GLL_LOADMATRIXF,
  GLL_MULTMATRIXF,
  GLL_PUSHMATRIX,
  GLL_POPMATRIX,
  GLL_TRANSLATEF,
  GLL_ROTATEF,
  GLL_SCALEF,
  GLL_FRUSTUM,
  GLL_ORTHO,
  GLL_ENABLE,
  GLL_DISABLE,
  GLL_BINDTEXTURE,
  GLL_TEXENVI,
  GLL_TEXENVFV,
  GLL_MATERIALFV,
  GLL_LIGHTFV,
  GLL_LIGHTF,
  GLL_LIGHTMODELFV,
  GLL_FOGF,
  GLL_FOGFV,
  GLL_FOGI,
  GLL_FOGIV,
  GLL_POLYGONMODE,
  GLL_SHADEMODEL,
  GLL_DEPTHMASK,
  GLL_ALPHAFUNC,
  GLL_BLENDFUNC,
  GLL_PUSHATTRIB,
  GLL_POPATTRIB,
  GLL_CALLLIST,
  GLL_RASTERPOS,
  GLL_COLOR3F,
  GLL_COLOR4UB,
  GLL_NORMAL3FV,
  GLL_VERTEX3FV,
  GLL_TEXCOORD2FV,
  GLL_SCISSOR,
  GLL_VIEWPORT,
  GLL_COLORMASK,
  GLL_FRONTFACE,
  GLL_CULLFACE,
  GLL_DEPTHFUNC,
  GLL_TEXPARAMETERI,
  GLL_TEXPARAMETERF,
  GLL_OP_MAX
};

void glc_new_list(uint32_t id, uint32_t mode);
void glc_end_list(void);
void glc_call_list(uint32_t id);
void glc_delete_lists(uint32_t first, int count);
int  glc_list_is_recording(void);
void glc_list_record(int op, int a, int b, int c, const float *f, int nf);
void glc_display_list_reset(void);

/* Record one operation when a display list is being compiled.
 *
 * GLC_RECORD   : record and carry on executing (GL_COMPILE_AND_EXECUTE).
 * GLC_LIST_ONLY: record and return -- GL_COMPILE must not execute anything.
 *
 * Every guest-facing state/geometry entry point starts with GLC_LIST_ONLY, so
 * compiling a list has no side effects on the live GL state, exactly like GL.
 */
#define GLC_RECORD(op, a, b, c, f, nf)                                        \
  do {                                                                        \
    if (glc_st.list_mode) glc_list_record((op), (a), (b), (c), (f), (nf));     \
  } while (0)
#define GLC_LIST_ONLY(op, a, b, c, f, nf)                                     \
  do {                                                                        \
    if (glc_st.list_mode) {                                                    \
      glc_list_record((op), (a), (b), (c), (f), (nf));                         \
      if (glc_st.list_mode == 1) return;                                       \
    }                                                                          \
  } while (0)

/* ====================================================================== */
/* glDrawPixels / glRasterPos (approximated through a scratch texture)     */
/* ====================================================================== */
void glc_raster_pos2i(int x, int y);
void glc_raster_pos3f(float x, float y, float z);
void glc_raster_pos4f(float x, float y, float z, float w);
void glc_draw_pixels(int width, int height, uint32_t format, uint32_t type,
                     uint32_t guest_addr);

/* ====================================================================== */
/* Device framebuffer capture (docs/evidence/fb_capture.md)                */
/* ====================================================================== */
/* On the phone the engine's present goes through the platform layer, so the
 * true output of a frame only exists in the EGL default framebuffer; the host
 * harness is headless and glReadPixels() returns zeros there.  The device
 * backend (gl_device_gles.c) therefore dumps the back buffer just before
 * eglSwapBuffers() on a fixed schedule and writes fb_<n>.png + fb_<n>.ppm to a
 * directory that `adb shell run-as` can read.
 *
 * glc_png_encode is the portable half: it encodes an RGBA8 image (rows
 * top-down, no padding) into a valid PNG using stored deflate blocks, so no
 * zlib and no libc beyond glc_alloc/glc_free.  The result is glc_alloc()ed and
 * the caller frees it; NULL means bad input or out of memory. */
uint8_t *glc_png_encode(const uint8_t *rgba, int w, int h, size_t *out_len);

/* Sets the directory the Android backend writes fb_*.png/.ppm into (the app's
 * files directory, passed from Java through EnclaveNative.setCaptureDir).  Also
 * re-resolves the on/off switch: a marker file `srec_fb_off` in that directory
 * or SREC_FB_DUMP=0 disables the capture, `srec_fb_dump` forces it on.  A no-op
 * off-device (the host test's backend never captures). */
void glc_set_capture_dir(const char *dir);

/* ====================================================================== */
/* Misc                                                                   */
/* ====================================================================== */
/* Allocate/release host memory for the layer.  Defaults to malloc/free when
 * the platform provides them; the freestanding host test overrides the hooks. */
typedef struct glc_allocator {
  void *(*alloc)(size_t bytes);
  void  (*free)(void *p);
  void *(*realloc)(void *p, size_t bytes);
} glc_allocator;
void glc_set_allocator(const glc_allocator *a);
void *glc_alloc(size_t bytes);
void  glc_free(void *p);
void *glc_realloc(void *p, size_t bytes);

/* Statistics hooks used by the other translation units. */
void glc_stat_draw(int vertices);
void glc_stat_batch(void);
void glc_stat_upload(void);
void glc_stat_decompress(uint32_t bytes);
void glc_stat_state(void);
void glc_stat_list_call(void);
void glc_stat_unsupported(void);

/* The one entry point the platform layer should call:  replaces the EGL
 * surface used by glc_present().  Passing NULL switches to headless mode. */
void glc_set_native_window(void *native_window);
void *glc_get_native_window(void);

#ifdef __cplusplus
}
#endif
#endif /* GLC_GL_COMPAT_H */
