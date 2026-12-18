/* bink_android.c -- JNI + GLES presentation for the Bink video player.
 *
 * TWO CONSUMERS
 *   1. the port itself: jni/CMakeLists.txt links this file into
 *      libenclave_port.so and Java calls
 *          org.enclave.port.EnclaveVideo.nativePlay(file, loop)
 *          org.enclave.port.EnclaveVideo.nativeFrame()
 *          org.enclave.port.EnclaveVideo.nativeStop()
 *      See README.md for the two hunks that wire it in (target_extras.cmake and
 *      MainActivity.java).  Frames are drawn on the thread that calls
 *      nativeFrame() -- the UI thread, where render_gles.c made the EGL context
 *      current -- exactly like port/apk/jni/gl_demo.c.
 *
 *   2. the standalone demo APK in port/video/apk, which links this file plus
 *      apk/jni/video_egl.c (a small EGL owner that provides the same gles_*
 *      entry points render_gles.c provides for the port).  That build is how the
 *      player is proven on the device before the engine starts.
 *
 * PRESENTATION
 *   The decode worker (bink_player.c) turns JPEG frames into RGBA; this file
 *   uploads each frame into one GL texture and draws an aspect-preserving
 *   full-screen quad, so a .bik movie fills the phone screen with correct
 *   letterboxing.  Audio (optional) goes through AAudio straight from the
 *   container's PCM track.
 */
#include <jni.h>
#include <android/log.h>
#include <aaudio/AAudio.h>
#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <string.h>
#include <stdlib.h>

#include "bink_video.h"
#include "bink_android.h"

#define TAG "EnclaveVideo"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)

/* Provided by port/android/jni/render_gles.c (port build) or by
 * apk/jni/video_egl.c (standalone demo build).  render_gles.c creates the EGL
 * surface/context from the SurfaceView, fixes the viewport and then *releases*
 * the context (eglMakeCurrent(NO_CONTEXT)) so whichever thread renders can bind
 * it with gles_make_current_here().  An EGL context can be current on one thread
 * at a time, so this file binds it for the duration of one movie and releases
 * it again in bink_android_stop(): that is what lets the engine's own render
 * thread take the same context over after the splash. */
extern int  gles_width(void);
extern int  gles_height(void);
extern void gles_begin_frame(void);
extern void gles_end_frame(void);
extern int  gles_make_current_here(void);

/* ==================================================================== */
/* State                                                                */
/* ==================================================================== */
typedef struct video_state {
  bink_player *player;
  bkv_movie   *movie;        /* the player's movie, for audio + info       */
  int          playing;
  int          loop;
  int          width, height;
  double       frame_ms;

  /* presentation */
  int          have_frame;
  const uint8_t *frame_rgba;
  int          frame_w, frame_h;
  GLuint       prog, vbo, tex, vao;
  GLint        u_tex, u_scale;
  int          tex_w, tex_h;
  int          gl_ready;
  int          presented;

  /* audio */
  AAudioStream *aastream;
  int          audio_on;
  int          audio_rate, audio_channels;
  long         audio_bytes_read;
} video_state;

static video_state g;

/* ==================================================================== */
/* EGL context ownership                                                */
/* ==================================================================== */
/* render_gles.c keeps the context current on exactly one thread at a time.  The
 * player is driven from the UI thread (the SurfaceView owner), so it binds the
 * context there before the first draw and releases it in stop() -- otherwise
 * the engine render thread would get EGL_BAD_ACCESS from
 * gles_make_current_here() and the game would draw into nothing. */
static int ctx_attached;      /* bound by this translation unit, on this thread */
static int ctx_failed;        /* attach failed once: report it, do not spam   */

static int video_attach_context(void) {
  EGLContext cur = eglGetCurrentContext();

  if (cur != EGL_NO_CONTEXT) return 1;      /* already ours (or the caller's) */
  if (!gles_make_current_here()) {
    if (!ctx_failed) {
      ctx_failed = 1;
      LOGE("EGL: gles_make_current_here() failed - the video frame cannot be "
           "drawn on this thread (context owned by another thread?)");
    }
    return 0;
  }
  ctx_attached = 1;
  LOGI("EGL: context bound on the UI thread for video presentation");
  return 1;
}

static void video_detach_context(void) {
  EGLDisplay dpy;

  /* Only release a context this file bound: if the caller already had its own
   * context current (e.g. the engine rendering on the same thread), it must
   * keep it. */
  if (!ctx_attached || eglGetCurrentContext() == EGL_NO_CONTEXT) {
    ctx_attached = 0;
    return;
  }
  dpy = eglGetCurrentDisplay();
  if (dpy != EGL_NO_DISPLAY &&
      eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT)) {
    LOGI("EGL: context released; the engine render thread can bind it now");
  } else {
    LOGW("EGL: could not release the context on this thread");
  }
  ctx_attached = 0;
}

/* ==================================================================== */
/* GL                                                                   */
/* ==================================================================== */
static const char *VS =
    "#version 300 es\n"
    "layout(location=0) in vec2 a_pos;\n"
    "layout(location=1) in vec2 a_uv;\n"
    "uniform vec2 u_scale;\n"
    "out vec2 v_uv;\n"
    "void main() {\n"
    "  v_uv = a_uv;\n"
    "  gl_Position = vec4(a_pos * u_scale, 0.0, 1.0);\n"
    "}\n";

static const char *FS =
    "#version 300 es\n"
    "precision mediump float;\n"
    "in vec2 v_uv;\n"
    "uniform sampler2D u_tex;\n"
    "out vec4 o_color;\n"
    "void main() { o_color = vec4(texture(u_tex, v_uv).rgb, 1.0); }\n";

static GLuint compile(GLenum type, const char *src) {
  GLuint s = glCreateShader(type);
  GLint ok = 0;
  glShaderSource(s, 1, &src, NULL);
  glCompileShader(s);
  glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
  if (!ok) {
    char log[512];
    glGetShaderInfoLog(s, sizeof log, NULL, log);
    LOGE("shader: %s", log);
    glDeleteShader(s);
    return 0;
  }
  return s;
}

static int gl_init(void) {
  GLuint vs, fs;
  if (g.gl_ready) return 1;
  if (gles_width() <= 0 || gles_height() <= 0) return 0;

  vs = compile(GL_VERTEX_SHADER, VS);
  fs = compile(GL_FRAGMENT_SHADER, FS);
  if (!vs || !fs) return 0;
  g.prog = glCreateProgram();
  glAttachShader(g.prog, vs);
  glAttachShader(g.prog, fs);
  glLinkProgram(g.prog);
  glDeleteShader(vs);
  glDeleteShader(fs);
  {
    GLint ok = 0;
    glGetProgramiv(g.prog, GL_LINK_STATUS, &ok);
    if (!ok) {
      char log[512];
      glGetProgramInfoLog(g.prog, sizeof log, NULL, log);
      LOGE("link failed: %s", log);
      return 0;
    }
  }
  g.u_tex = glGetUniformLocation(g.prog, "u_tex");
  g.u_scale = glGetUniformLocation(g.prog, "u_scale");

  /* unit quad, uv already flipped so a top-down RGBA frame appears upright */
  {
    static const float verts[] = {
        -1.0f, -1.0f, 0.0f, 1.0f,
         1.0f, -1.0f, 1.0f, 1.0f,
         1.0f,  1.0f, 1.0f, 0.0f,
        -1.0f, -1.0f, 0.0f, 1.0f,
         1.0f,  1.0f, 1.0f, 0.0f,
        -1.0f,  1.0f, 0.0f, 0.0f,
    };
    glGenVertexArrays(1, &g.vao);
    glBindVertexArray(g.vao);
    glGenBuffers(1, &g.vbo);
    glBindBuffer(GL_ARRAY_BUFFER, g.vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof verts, verts, GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float),
                          (const void *)0);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float),
                          (const void *)(2 * sizeof(float)));
  }
  glGenTextures(1, &g.tex);
  glBindTexture(GL_TEXTURE_2D, g.tex);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

  g.gl_ready = 1;
  LOGI("video GL ready: %dx%d", gles_width(), gles_height());
  return 1;
}

static void gl_draw_frame(const uint8_t *rgba, int w, int h) {
  float vw = (float)gles_width(), vh = (float)gles_height();
  float movie_aspect = (float)w / (float)h;
  float screen_aspect = vw / vh;
  float sx = 1.0f, sy = 1.0f;

  if (!gl_init()) return;
  if (movie_aspect > screen_aspect) sy = screen_aspect / movie_aspect;
  else sx = movie_aspect / screen_aspect;

  gles_begin_frame();

  glUseProgram(g.prog);
  glUniform2f(g.u_scale, sx, sy);
  glActiveTexture(GL_TEXTURE0);
  glBindTexture(GL_TEXTURE_2D, g.tex);
  if (g.tex_w != w || g.tex_h != h) {
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA,
                 GL_UNSIGNED_BYTE, rgba);
    g.tex_w = w; g.tex_h = h;
  } else {
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE,
                    rgba);
  }
  glUniform1i(g.u_tex, 0);
  glBindVertexArray(g.vao);
  glDrawArrays(GL_TRIANGLES, 0, 6);

  gles_end_frame();
  g.presented++;
}

/* ==================================================================== */
/* Audio (AAudio) -- optional: a missing/failing stream is not fatal     */
/* ==================================================================== */
static aaudio_data_callback_result_t audio_cb(AAudioStream *stream, void *user,
                                              void *audio_data,
                                              int32_t num_frames) {
  video_state *s = (video_state *)user;
  int bytes = num_frames * s->audio_channels * 2;
  int got = 0;
  (void)stream;
  if (s->movie && s->audio_on) got = bkv_read_audio(s->movie, audio_data, bytes);
  if (got < bytes) {
    /* underrun or end of track: silence the remainder */
    memset((uint8_t *)audio_data + got, 0, (size_t)(bytes - got));
    if (got == 0 && s->player && bink_player_finished(s->player)) {
      /* keep returning silence; the video loop stops playback */
    }
  }
  s->audio_bytes_read += got;
  return AAUDIO_CALLBACK_RESULT_CONTINUE;
}

static void audio_stop(void) {
  if (g.aastream) {
    AAudioStream_requestStop(g.aastream);
    AAudioStream_close(g.aastream);
    g.aastream = 0;
  }
  g.audio_on = 0;
}

static void audio_start(bkv_movie *movie) {
  const bkv_info *info = bkv_get_info(movie);
  AAudioStreamBuilder *builder = 0;
  aaudio_result_t rc;

  if (!info || !info->has_audio || info->audio_channels <= 0 ||
      info->audio_rate <= 0)
    return;

  rc = AAudio_createStreamBuilder(&builder);
  if (rc != AAUDIO_OK || !builder) {
    LOGW("AAudio_createStreamBuilder failed: %s", AAudio_convertResultToText(rc));
    return;
  }
  AAudioStreamBuilder_setFormat(builder, AAUDIO_FORMAT_PCM_I16);
  AAudioStreamBuilder_setChannelCount(builder, info->audio_channels);
  AAudioStreamBuilder_setSampleRate(builder, info->audio_rate);
  AAudioStreamBuilder_setPerformanceMode(builder, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
  AAudioStreamBuilder_setDataCallback(builder, audio_cb, &g);
  rc = AAudioStreamBuilder_openStream(builder, &g.aastream);
  AAudioStreamBuilder_delete(builder);
  if (rc != AAUDIO_OK || !g.aastream) {
    LOGW("AAudio openStream failed: %s", AAudio_convertResultToText(rc));
    g.aastream = 0;
    return;
  }
  g.audio_channels = info->audio_channels;
  g.audio_rate = info->audio_rate;
  bkv_rewind_audio(movie);
  g.audio_bytes_read = 0;
  g.audio_on = 1;
  rc = AAudioStream_requestStart(g.aastream);
  if (rc != AAUDIO_OK) {
    LOGW("AAudio start failed: %s", AAudio_convertResultToText(rc));
    audio_stop();
    return;
  }
  LOGI("audio: %d Hz x %d ch via AAudio", info->audio_rate, info->audio_channels);
}

/* ==================================================================== */
/* Public core (used by the port's JNI wrappers and by the demo APK)     */
/* ==================================================================== */
/* Called by the player while the frame slot is owned by the presenting side,
 * i.e. the worker cannot overwrite `rgba` until we return -- so the upload and
 * the draw happen here, on the caller's (UI) thread, where the EGL context is
 * current. */
static void on_present(const uint8_t *rgba, int w, int h) {
  g.frame_w = w;
  g.frame_h = h;
  gl_draw_frame(rgba, w, h);   /* counts the frame in g.presented when drawn */
}

int bink_android_play(const char *path, int loop) {
  bink_player_opts opts;

  bink_android_stop();

  /* The frames are drawn from the thread that calls bink_android_frame(), and
   * that thread must own the EGL context.  Bind it before the first draw and
   * report the failure honestly instead of playing silently into nothing. */
  if (!video_attach_context()) {
    LOGE("movie %s: no EGL context on this thread, video is not presented",
         path ? path : "(null)");
    return BINK_ANDROID_NO_CONTEXT;
  }

  memset(&opts, 0, sizeof opts);
  opts.loop = loop ? 1 : 0;
  opts.realtime = 1;

  g.player = bink_player_open(path, &opts);
  if (!g.player) {
    LOGE("cannot open movie: %s", path ? path : "(null)");
    video_detach_context();
    return -1;
  }
  g.width = bink_player_width(g.player);
  g.height = bink_player_height(g.player);
  g.loop = loop ? 1 : 0;
  g.playing = 1;
  g.presented = 0;
  g.have_frame = 0;

  /* the player owns a bkv_movie; the audio callback reads its PCM track */
  {
    bkv_movie *m = bkv_open(path);
    g.movie = m;
    if (m) {
      const bkv_info *info = bkv_get_info(m);
      g.frame_ms = info->fps_num > 0
                       ? 1000.0 * info->fps_den / info->fps_num : 40.0;
      audio_start(m);
    }
  }
  LOGI("playing %s: %dx%d, %d frames, %.1f fps", path, g.width, g.height,
       bink_player_frame_count(g.player),
       g.frame_ms > 0.0 ? 1000.0 / g.frame_ms : 0.0);
  return bink_player_frame_count(g.player);
}

/* Called repeatedly from the UI thread (the thread that owns the EGL context).
 * Returns 1 while the movie is playing, 0 when it finished, -1 on error. */
int bink_android_frame(void) {
  if (!g.playing || !g.player) return -1;

  /* A surface recreation can drop the binding mid-movie; re-bind rather than
   * drawing into no context. */
  if (eglGetCurrentContext() == EGL_NO_CONTEXT && !video_attach_context()) {
    g.playing = 0;
    audio_stop();
    return -1;
  }

  bink_player_pump(g.player, on_present);
  if (bink_player_finished(g.player)) {
    /* the worker stops one frame *after* the last decode; present whatever is
     * still queued so the final frames of the movie are actually seen */
    while (bink_player_pump(g.player, on_present)) {
    }
    g.playing = 0;
    audio_stop();
    LOGI("movie finished after %d frames", g.presented);
    return 0;
  }
  return 1;
}

void bink_android_stop(void) {
  audio_stop();
  if (g.player) {
    bink_player_close(g.player);
    g.player = 0;
  }
  if (g.movie) {
    bkv_close(g.movie);
    g.movie = 0;
  }
  if (g.gl_ready && eglGetCurrentContext() != EGL_NO_CONTEXT) {
    /* Leave the engine a clean binding state: the port's own GLES backend and
     * the engine's RndrGL path must not inherit our VAO/program.  Only touched
     * with a current context -- a driver is allowed to resent GL calls made
     * without one, and stop() can legitimately run from onPause while the
     * engine's render thread owns the context. */
    glBindVertexArray(0);
    glUseProgram(0);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, 0);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
  }
  g.playing = 0;
  g.have_frame = 0;
  g.frame_rgba = 0;
  /* Hand the EGL context back: the engine starts its own render thread and
   * binds it there (gles_make_current_here).  No-op when this thread never
   * held it (e.g. stop() from onPause while the engine renders). */
  video_detach_context();
}

int bink_android_is_playing(void) { return g.playing; }
int bink_android_presented(void) { return g.presented; }
int bink_android_width(void) { return g.width; }
int bink_android_height(void) { return g.height; }

/* 0 = still playing, positive = done, negative = not playing */
int bink_android_status(void) {
  if (g.playing && g.player) return bink_player_finished(g.player) ? 1 : 0;
  return -1;
}

int bink_android_movie_seconds(void) {
  if (g.frame_ms <= 0.0 || !g.player) return 0;
  return (int)((double)bink_player_frame_count(g.player) * g.frame_ms / 1000.0);
}

/* ==================================================================== */
/* JNI for the port itself (org.enclave.port.EnclaveVideo)              */
/* ==================================================================== */
static char *jstr_dup(JNIEnv *env, jstring s) {
  const char *c;
  char *out;
  size_t n;
  if (!s) return 0;
  c = (*env)->GetStringUTFChars(env, s, 0);
  if (!c) return 0;
  n = strlen(c);
  out = (char *)malloc(n + 1);
  if (out) memcpy(out, c, n + 1);
  (*env)->ReleaseStringUTFChars(env, s, c);
  return out;
}

JNIEXPORT jint JNICALL
Java_org_enclave_port_EnclaveVideo_nativePlay(JNIEnv *env, jclass cls,
                                              jstring path, jboolean loop) {
  char *p = jstr_dup(env, path);
  int rc;
  (void)cls;
  if (!p) return -1;
  rc = bink_android_play(p, loop ? 1 : 0);
  free(p);
  return rc;
}

JNIEXPORT jint JNICALL
Java_org_enclave_port_EnclaveVideo_nativeFrame(JNIEnv *env, jclass cls) {
  (void)env; (void)cls;
  return bink_android_frame();
}

JNIEXPORT void JNICALL
Java_org_enclave_port_EnclaveVideo_nativeStop(JNIEnv *env, jclass cls) {
  (void)env; (void)cls;
  bink_android_stop();
}

JNIEXPORT jboolean JNICALL
Java_org_enclave_port_EnclaveVideo_nativeIsPlaying(JNIEnv *env, jclass cls) {
  (void)env; (void)cls;
  return bink_android_is_playing() ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jint JNICALL
Java_org_enclave_port_EnclaveVideo_nativeWidth(JNIEnv *env, jclass cls) {
  (void)env; (void)cls;
  return bink_android_width();
}

JNIEXPORT jint JNICALL
Java_org_enclave_port_EnclaveVideo_nativeHeight(JNIEnv *env, jclass cls) {
  (void)env; (void)cls;
  return bink_android_height();
}

JNIEXPORT jint JNICALL
Java_org_enclave_port_EnclaveVideo_nativeSeconds(JNIEnv *env, jclass cls) {
  (void)env; (void)cls;
  return bink_android_movie_seconds();
}
