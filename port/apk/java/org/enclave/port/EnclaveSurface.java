package org.enclave.port;

import android.view.Surface;

/**
 * JNI declarations for the EGL/GLES3 surface (jni/render_gles.c).
 *
 * <p>The Java side owns the {@link android.view.SurfaceView}; the C side owns
 * the EGL display/config/context and the {@code ANativeWindow}. The contract is
 * the one every game engine uses:
 *
 * <ul>
 *   <li>{@link #nativeSurfaceCreated(Surface)} is called from
 *       {@code SurfaceHolder.Callback.surfaceCreated} and from the first
 *       {@code surfaceChanged} with a valid surface. The C side calls
 *       {@code eglCreateWindowSurface} + {@code eglCreateContext} +
 *       {@code eglMakeCurrent}.</li>
 *   <li>{@link #nativeSurfaceDestroyed()} must be called from
 *       {@code surfaceDestroyed} <em>before</em> that callback returns: after
 *       it returns the platform is free to free the window, and any later EGL
 *       call on the old surface is undefined behaviour.</li>
 *   <li>{@link #nativeIsReady()} reports whether a current GLES3 context
 *       exists, so the render thread can skip frames instead of drawing into a
 *       destroyed surface.</li>
 * </ul>
 */
public final class EnclaveSurface {
    private EnclaveSurface() {}

    static {
        System.loadLibrary("enclave_port");
    }

    /** Creates the EGL surface + GLES3 context for {@code surface}. */
    public static native void nativeSurfaceCreated(Surface surface);

    /** Tears the EGL surface + context down. Must be called from the callback. */
    public static native void nativeSurfaceDestroyed();

    /** True while a current GLES3 context exists. */
    public static native boolean nativeIsReady();
}
