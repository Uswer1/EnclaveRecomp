package org.enclave.port;

/**
 * JNI bridge to the port's Bink video player (port/video/src/bink_android.c).
 *
 * <p>COPY THIS FILE TO: port/apk/java/org/enclave/port/EnclaveVideo.java
 *
 * <p>The native side draws on the EGL surface the port already owns, so every
 * call must happen on the UI thread -- the thread that called
 * EnclaveSurface.nativeSurfaceCreated() and therefore holds the EGL context
 * (see port/apk/jni/gl_demo.c for the same rule).
 *
 * <p>Context ownership: render_gles.c creates the EGL context and releases it
 * again, so no thread owns it between frames.  {@link #nativePlay} binds it on
 * the calling thread and {@link #nativeStop} releases it, which is what lets
 * the engine's render thread bind the same context after the splash phase.
 * Keep play()/frame()/stop() on one thread (the UI thread).
 *
 * <p>Typical use, once the surface exists:
 *
 * <pre>
 *   int frames = EnclaveVideo.nativePlay("/data/.../game/Sbz1/Videos/STD01_01.bkv", true);
 *   if (frames &gt; 0) handler.post(frameTick);   // frameTick calls nativeFrame()
 * </pre>
 */
public final class EnclaveVideo {
    private EnclaveVideo() {}

    static {
        System.loadLibrary("enclave_port");
    }

    /**
     * Opens a movie (.bkv, or a .bik whose transcoded sidecar sits beside it),
     * starts the decode worker and AAudio playback, and binds the port's EGL
     * context to the calling (UI) thread.
     *
     * @return the movie's frame count, -1 when it cannot be opened, or -2 when
     *         this thread does not own the EGL context so nothing could be
     *         presented (the movie is not left open in that case)
     */
    public static native int nativePlay(String path, boolean loop);

    /**
     * Presents the frames that are ready and draws them full screen.
     *
     * @return 1 while playing, 0 when finished, -1 when nothing is playing.
     *         Must be called on the UI thread.
     */
    public static native int nativeFrame();

    public static native void nativeStop();
    public static native boolean nativeIsPlaying();
    public static native int nativeWidth();
    public static native int nativeHeight();
    /** Length of the current movie in whole seconds (0 when nothing is open). */
    public static native int nativeSeconds();
}
