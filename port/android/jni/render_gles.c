/* OpenGL ES 3.0 renderer backend for the recompiled Enclave port.
 *
 * The game ships two renderer plug-ins:
 *   RndrGL.dll   -- OpenGL 1.x immediate mode
 *   RndrD3D8.dll -- Direct3D 8
 * Both ultimately issue a small set of operations: create/upload a texture,
 * bind state, submit vertices, swap buffers.  This file is the GLES side of that
 * contract; the Win32 shim's opengl32/d3d8 entry points forward here.
 *
 * Status: surface/context management and the frame boundary are complete; the
 * per-call translation (glBegin/glVertex3f -> GLES3 buffers, DXT upload, render
 * state mapping) is the next milestone.
 */
#include <jni.h>
#include <android/log.h>
#include <EGL/egl.h>
#include <GLES3/gl3.h>

#define TAG "EnclaveGL"

static EGLDisplay g_dpy = EGL_NO_DISPLAY;
static EGLSurface g_surf = EGL_NO_SURFACE;
static EGLContext g_ctx = EGL_NO_CONTEXT;
static EGLConfig g_cfg;
static int g_width, g_height;
static int g_surface_ready;

/* ---- lifecycle ----------------------------------------------------------
 * The EGLContext outlives the window surface.  All GL objects (textures, VBOs,
 * shaders, FBOs and the compatibility layer's caches) belong to the context:
 * destroying it in surfaceDestroyed and creating a new one in surfaceCreated
 * loses all of them and the picture after a pause/resume stays black (device
 * 2026-12-16, fb-target #1500/#1800 "nothing-wrote").  The UI thread therefore
 * only destroys the old surface and creates a new one on the SAME context;
 * the game thread re-binds it in gles_ensure_current() at the end of a frame. */
static int gles_ensure_context(void) {
  if (g_ctx != EGL_NO_CONTEXT) return 0;
  g_dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
  if (g_dpy == EGL_NO_DISPLAY) {
    __android_log_print(ANDROID_LOG_ERROR, TAG, "no EGL display");
    return -1;
  }
  if (!eglInitialize(g_dpy, NULL, NULL)) {
    __android_log_print(ANDROID_LOG_ERROR, TAG, "eglInitialize failed");
    return -1;
  }
  const EGLint cfg_attr[] = {
      EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
      EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
      EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
      EGL_DEPTH_SIZE, 24, EGL_STENCIL_SIZE, 8,
      EGL_NONE};
  EGLint n = 0;
  if (!eglChooseConfig(g_dpy, cfg_attr, &g_cfg, 1, &n) || n == 0) {
    __android_log_print(ANDROID_LOG_ERROR, TAG, "no EGL config");
    return -1;
  }
  const EGLint ctx_attr[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
  g_ctx = eglCreateContext(g_dpy, g_cfg, EGL_NO_CONTEXT, ctx_attr);
  if (g_ctx == EGL_NO_CONTEXT) {
    __android_log_print(ANDROID_LOG_ERROR, TAG, "eglCreateContext failed");
    return -1;
  }
  return 0;
}

int gles_init(void *native_window) {
  int first = (g_ctx == EGL_NO_CONTEXT);
  if (gles_ensure_context() != 0) return -1;
  if (g_surf != EGL_NO_SURFACE) {
    EGLSurface old = g_surf;
    g_surf = EGL_NO_SURFACE;
    eglDestroySurface(g_dpy, old);
  }
  {
    EGLNativeWindowType win = (EGLNativeWindowType)native_window;
    g_surf = eglCreateWindowSurface(g_dpy, g_cfg, win, NULL);
    if (g_surf == EGL_NO_SURFACE) {
      __android_log_print(ANDROID_LOG_ERROR, TAG,
                          "eglCreateWindowSurface failed");
      return -1;
    }
  }
  eglQuerySurface(g_dpy, g_surf, EGL_WIDTH, &g_width);
  eglQuerySurface(g_dpy, g_surf, EGL_HEIGHT, &g_height);
  /* tell the window-size shim the real drawing surface: the GL viewport /
   * scissor and the touch->client pointer mapping scale the engine's
   * 1280x720 frame into this surface (centred, aspect preserved). */
  { extern void win32_set_surface_size(int, int);
    win32_set_surface_size(g_width, g_height); }
  if (first) {
    /* Bind once on the UI thread just long enough to set the viewport and log
     * the renderer, then release: the game thread owns the binding. */
    if (eglMakeCurrent(g_dpy, g_surf, g_surf, g_ctx)) {
      glViewport(0, 0, g_width, g_height);
      __android_log_print(ANDROID_LOG_INFO, TAG, "GLES3 context %dx%d, %s",
                          g_width, g_height, glGetString(GL_RENDERER));
      eglMakeCurrent(g_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    } else {
      __android_log_print(ANDROID_LOG_ERROR, TAG, "eglMakeCurrent failed");
    }
  } else {
    __android_log_print(ANDROID_LOG_INFO, TAG,
                        "GLES3 surface %dx%d recreated (context kept)",
                        g_width, g_height);
  }
  g_surface_ready = 1;
  return 0;
}

void gles_shutdown(void) {
  /* nativeSurfaceDestroyed: destroy only the window surface; the EGLContext
   * (and with it every GL object the engine created) is kept for the next
   * surface.  The game thread may still have the old surface current, so
   * eglDestroySurface is deferred until it re-binds in gles_ensure_current. */
  g_surface_ready = 0;
  if (g_dpy == EGL_NO_DISPLAY) return;
  if (g_surf != EGL_NO_SURFACE) {
    EGLSurface old = g_surf;
    g_surf = EGL_NO_SURFACE;
    eglDestroySurface(g_dpy, old);
  }
}

/* ---- frame -------------------------------------------------------------- */
void gles_begin_frame(void) {
  glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
  glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
}

void gles_end_frame(void) {
  eglSwapBuffers(g_dpy, g_surf);
}

/* Make the current EGL context/window surface current on the calling thread.
 * EGL contexts are per-thread and the guest renders on its own thread.  It
 * binds once at startup (gles_make_current_here called from platform_android.c)
 * -- but a pause/resume (another app in front) makes the UI thread destroy the
 * EGL surface/context and create a new one, while this thread still holds the
 * old, dead pair current: the engine keeps running (frames, sound) but every
 * GL draw/present is lost -> black picture after returning to the app (device
 * 2026-12-16: fb-target #1500/#1800 = "nothing-wrote").  Cheap when already
 * bound (two EGL queries); called at the end of every frame from
 * gl_device_gles.c gles_swap_buffers() so the next frame draws into the live
 * context. */
int gles_ensure_current(void) {
  if (g_dpy == EGL_NO_DISPLAY || g_surf == EGL_NO_SURFACE ||
      g_ctx == EGL_NO_CONTEXT)
    return 0;
  if (eglGetCurrentContext() == g_ctx &&
      eglGetCurrentSurface(EGL_DRAW) == g_surf)
    return 1;
  return eglMakeCurrent(g_dpy, g_surf, g_surf, g_ctx) ? 1 : 0;
}

int gles_make_current_here(void) { return gles_ensure_current(); }

int gles_ready(void) { return g_surf != EGL_NO_SURFACE && g_ctx != EGL_NO_CONTEXT; }

int gles_width(void) { return g_width; }
int gles_height(void) { return g_height; }

/* ---- JNI bridge --------------------------------------------------------- */
JNIEXPORT void JNICALL
Java_org_enclave_port_EnclaveSurface_nativeSurfaceCreated(JNIEnv *env, jclass c,
                                                          jobject surface) {
  (void)env; (void)c;
  ANativeWindow *win = ANativeWindow_fromSurface(env, surface);
  if (!win) return;
  gles_init(win);
  ANativeWindow_release(win);
}

JNIEXPORT void JNICALL
Java_org_enclave_port_EnclaveSurface_nativeSurfaceDestroyed(JNIEnv *env,
                                                            jclass c) {
  (void)env; (void)c;
  g_surface_ready = 0;
  gles_shutdown();
}

JNIEXPORT jboolean JNICALL
Java_org_enclave_port_EnclaveSurface_nativeIsReady(JNIEnv *env, jclass c) {
  (void)env; (void)c;
  return g_surface_ready ? JNI_TRUE : JNI_FALSE;
}
