/* bink_android.h -- the Android presentation core of the Bink video player.
 *
 * Implemented in src/bink_android.c.  Used by the port's JNI wrappers
 * (org.enclave.port.EnclaveVideo) and by the standalone demo APK's wrappers
 * (org.enclave.video.VideoNative), so both applications drive one code path.
 *
 * Threading: bink_android_frame() must be called on the thread that owns the
 * EGL context -- on Android that is the UI thread, because render_gles.c (or
 * apk/jni/video_egl.c) makes the context current there when the SurfaceView is
 * created.
 *
 * Context ownership (added for the port's splash phase): render_gles.c creates
 * the context and then releases it, so no thread owns it between frames.
 * bink_android_play() binds it on the calling thread (gles_make_current_here)
 * and bink_android_stop() releases it again, which is what lets the engine's
 * render thread bind the same context afterwards.  bink_android_play() returns
 * BINK_ANDROID_NO_CONTEXT when the context belongs to another thread (or the
 * surface is gone), so the caller can skip the video instead of decoding for
 * nothing.
 */
#ifndef BINK_ANDROID_H
#define BINK_ANDROID_H

#ifdef __cplusplus
extern "C" {
#endif

/* bink_android_play() result meaning "the movie opened but this thread does not
 * own the EGL context, so nothing can be presented".  Any other negative value
 * means the movie could not be opened. */
#define BINK_ANDROID_NO_CONTEXT (-2)

/* Opens a movie (.bkv, or a .bik whose sidecar exists) and starts the decode
 * worker plus, when the container has audio, AAudio playback.  Returns the
 * frame count, -1 on failure, or BINK_ANDROID_NO_CONTEXT. */
int  bink_android_play(const char *path, int loop);

/* Presents whatever is ready: 1 = still playing, 0 = finished, -1 = error. */
int  bink_android_frame(void);

void bink_android_stop(void);
int  bink_android_is_playing(void);
int  bink_android_width(void);
int  bink_android_height(void);
int  bink_android_presented(void);
int  bink_android_movie_seconds(void);

#ifdef __cplusplus
}
#endif

#endif /* BINK_ANDROID_H */
