/* Graphics smoke test for the Android port.
 *
 * The engine's renderer cannot be exercised until its start-up completes, so this
 * file proves the *graphics path itself* on the device: the EGL/GLES 3.0 context
 * created by render_gles.c is used to compile the shader pair, build a vertex
 * buffer and draw a textured quad with a rotating triangle over it.  It renders to
 * the same surface the game will use, so a screenshot taken with `adb exec-out
 * screencap` is direct evidence that Mali-G57 + our EGL setup + GLES 3.0 shaders
 * work on the target device.
 *
 * It deliberately uses no game assets: the texture is generated procedurally, so the
 * test also runs when the game data is missing or still being copied.
 */
#include <jni.h>
#include <android/log.h>
#include <math.h>
#include <string.h>

#include <EGL/egl.h>
#include <GLES3/gl3.h>

#define TAG "EnclaveGLDemo"

/* Provided by render_gles.c: the context is current on the calling thread. */
/* render_gles.c exposes readiness through the widened helpers below */
extern int gles_width(void);
extern int gles_height(void);
static int gles_is_ready(void) { return gles_width() > 0 && gles_height() > 0; }
extern void gles_begin_frame(void);
extern int gles_make_current_here(void);
extern void gles_end_frame(void);

static GLuint g_prog, g_vbo, g_tex, g_vao;
static GLint g_u_time, g_u_res;
static int g_ready;
static int g_frames;

static const char *VS =
    "#version 300 es\n"
    "layout(location=0) in vec2 a_pos;\n"
    "layout(location=1) in vec2 a_uv;\n"
    "uniform float u_time;\n"
    "uniform vec2 u_res;\n"
    "out vec2 v_uv;\n"
    "void main() {\n"
    "  float s = sin(u_time), c = cos(u_time);\n"
    "  vec2 p = vec2(a_pos.x * c - a_pos.y * s, a_pos.x * s + a_pos.y * c);\n"
    "  p *= 0.55;\n"
    "  v_uv = a_uv;\n"
    "  gl_Position = vec4(p, 0.0, 1.0);\n"
    "}\n";

static const char *FS =
    "#version 300 es\n"
    "precision highp float;\n"
    "in vec2 v_uv;\n"
    "uniform highp float u_time;\n"
    "uniform sampler2D u_tex;\n"
    "out vec4 o_color;\n"
    "void main() {\n"
    "  vec4 t = texture(u_tex, v_uv);\n"
    "  float band = 0.5 + 0.5 * sin(u_time * 2.0 + v_uv.y * 24.0);\n"
    "  o_color = vec4(t.rgb * (0.55 + 0.45 * band), 1.0);\n"
    "}\n";

static GLuint compile(GLenum type, const char *src) {
  GLuint s = glCreateShader(type);
  glShaderSource(s, 1, &src, NULL);
  glCompileShader(s);
  GLint ok = 0;
  glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
  if (!ok) {
    char log[512];
    glGetShaderInfoLog(s, sizeof log, NULL, log);
    __android_log_print(ANDROID_LOG_ERROR, TAG, "shader: %s", log);
    return 0;
  }
  return s;
}

static void make_texture(void) {
  enum { W = 64, H = 64 };
  static unsigned char px[W * H * 4];
  for (int y = 0; y < H; y++) {
    for (int x = 0; x < W; x++) {
      int checker = ((x / 8) ^ (y / 8)) & 1;
      unsigned char *p = &px[(y * W + x) * 4];
      p[0] = (unsigned char)(checker ? 220 : 30);
      p[1] = (unsigned char)(checker ? 90 : 120);
      p[2] = (unsigned char)(checker ? 40 : 200);
      p[3] = 255;
    }
  }
  glGenTextures(1, &g_tex);
  glBindTexture(GL_TEXTURE_2D, g_tex);
  glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, W, H, 0, GL_RGBA,
               GL_UNSIGNED_BYTE, px);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
}

static int demo_init(void) {
  if (g_ready) return 1;
  if (!gles_is_ready()) return 0;
  if (!gles_make_current_here()) return 0;

  GLuint vs = compile(GL_VERTEX_SHADER, VS);
  GLuint fs = compile(GL_FRAGMENT_SHADER, FS);
  if (!vs || !fs) return 0;
  g_prog = glCreateProgram();
  glAttachShader(g_prog, vs);
  glAttachShader(g_prog, fs);
  glLinkProgram(g_prog);
  GLint ok = 0;
  glGetProgramiv(g_prog, GL_LINK_STATUS, &ok);
  if (!ok) {
    char log[512];
    glGetProgramInfoLog(g_prog, sizeof log, NULL, log);
    __android_log_print(ANDROID_LOG_ERROR, TAG, "link failed: %s", log);
    return 0;
  }
  g_u_time = glGetUniformLocation(g_prog, "u_time");
  g_u_res = glGetUniformLocation(g_prog, "u_res");

  /* two triangles, interleaved position + uv */
  static const float verts[] = {
      -1.0f, -1.0f, 0.0f, 1.0f,
       1.0f, -1.0f, 1.0f, 1.0f,
       1.0f,  1.0f, 1.0f, 0.0f,
      -1.0f, -1.0f, 0.0f, 1.0f,
       1.0f,  1.0f, 1.0f, 0.0f,
      -1.0f,  1.0f, 0.0f, 0.0f,
  };
  glGenVertexArrays(1, &g_vao);
  glBindVertexArray(g_vao);
  glGenBuffers(1, &g_vbo);
  glBindBuffer(GL_ARRAY_BUFFER, g_vbo);
  glBufferData(GL_ARRAY_BUFFER, sizeof verts, verts, GL_STATIC_DRAW);
  glEnableVertexAttribArray(0);
  glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float),
                        (const void *)0);
  glEnableVertexAttribArray(1);
  glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float),
                        (const void *)(2 * sizeof(float)));
  make_texture();

  __android_log_print(ANDROID_LOG_INFO, TAG,
                      "renderer smoke test ready: %s / %dx%d",
                      (const char *)glGetString(GL_RENDERER), gles_width(),
                      gles_height());
  g_ready = 1;
  return 1;
}

/* Draw `count` frames; returns the number actually drawn (0 = no surface yet). */
int gl_demo_draw(int count) {
  if (!demo_init()) return 0;
  int drawn = 0;
  for (int i = 0; i < count; i++) {
    gles_begin_frame();
    glUseProgram(g_prog);
    glUniform1f(g_u_time, (float)(g_frames + i) * 0.016f);
    glUniform2f(g_u_res, (float)gles_width(), (float)gles_height());
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, g_tex);
    glBindVertexArray(g_vao);
    glDrawArrays(GL_TRIANGLES, 0, 6);
    gles_end_frame();
    drawn++;
  }
  g_frames += count;
  return drawn;
}

int gl_demo_frame_count(void) { return g_frames; }

JNIEXPORT jboolean JNICALL
Java_org_enclave_port_EnclaveNative_renderTest(JNIEnv *env, jclass cls,
                                               jint seconds) {
  (void)env;
  (void)cls;
  __android_log_print(ANDROID_LOG_INFO, TAG, "render test: %d s", (int)seconds);
  /* ~60 frames per second, three seconds per batch so the caller can screenshot */
  int batch = (seconds > 0 ? seconds : 5) * 60;
  int drawn = gl_demo_draw(batch);
  __android_log_print(ANDROID_LOG_INFO, TAG, "render test: drew %d frames",
                      drawn);
  return drawn > 0 ? JNI_TRUE : JNI_FALSE;
}

/* Draw a small batch and return, so the Java side can keep the UI thread alive
 * between batches (a multi-second native call would trip the ANR watchdog). */
JNIEXPORT jboolean JNICALL
Java_org_enclave_port_EnclaveNative_renderTestFrames(JNIEnv *env, jclass cls,
                                                     jint frames) {
  (void)env;
  (void)cls;
  int drawn = gl_demo_draw(frames > 0 ? frames : 1);
  if (drawn > 0 && (g_frames % 120) == 0)
    __android_log_print(ANDROID_LOG_INFO, TAG, "rendered %d frames", g_frames);
  return drawn > 0 ? JNI_TRUE : JNI_FALSE;
}
