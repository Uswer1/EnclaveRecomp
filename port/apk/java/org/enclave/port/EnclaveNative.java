package org.enclave.port;

/**
 * JNI declarations for the game core (jni/platform_android.c).
 *
 * <p>The C side implements exactly these four entry points:
 *
 * <pre>
 *   Java_org_enclave_port_EnclaveNative_start(JNIEnv*, jclass, jstring)
 *   Java_org_enclave_port_EnclaveNative_isRunning(JNIEnv*, jclass)
 *   Java_org_enclave_port_EnclaveNative_setPaused(JNIEnv*, jclass, jboolean)
 * </pre>
 *
 * <p>{@code start} blocks for the whole lifetime of the game: it maps the 2 GiB
 * guest window, loads the nine PE modules through {@code srec_load_all}, and
 * then runs the guest entry point in a dispatch loop. It must therefore be
 * called from a dedicated background thread, never from the UI thread. The
 * {@code root} argument installs the asset root that the Win32 file stubs
 * resolve against; the C layer copies the string immediately, so the Java
 * {@code String} may be collected afterwards.
 */
public final class EnclaveNative {
    private EnclaveNative() {}

    static {
        // libenclave_port.so: recompiled guest code + PE loader + Win32 shim.
        System.loadLibrary("enclave_port");
    }

    /**
     * Boots the guest and runs until it halts.
     *
     * @param root absolute path of the directory that contains
     *             {@code Enclave.exe} and {@code Sbz1/} -- the guest sees this
     *             as {@code C:\}
     * @return true if the guest ran to a clean halt, false if guest memory or
     *         the module load failed (look for "EnclavePort" in logcat)
     */
    public static native boolean start(String root);

    /**
     * Installs the guest console script the port menu starts the chosen level
     * with, e.g. {@code cg_menu "LOGO"; map "Iellon_Dungeon"}.
     *
     * <p>Implemented by {@code jni/platform_android.c}, which copies the text
     * into the runtime's existing {@code srec_console_cmd} lever: at the first
     * {@code CConsole::ExecuteString} the engine's own script text is replaced
     * (same path the host harness drives through {@code SREC_CONSOLE_CMD}).
     * Must be called before {@link #start}, from the game thread.  An empty or
     * null script restores the built-in default.  The runtime's render/input
     * code is not involved.
     */
    public static native void setStartScript(String script);

    /** True while the guest dispatch loop is running. */
    public static native boolean isRunning();

    /**
     * Directory the framebuffer-capture diagnostic writes {@code fb_<n>.png}
     * and {@code fb_<n>.ppm} into.
     *
     * <p>Implemented by {@code jni/platform_android.c}, which hands the path to
     * the GL/EGL layer ({@code gles/src/gl_device_gles.c}). That layer reads the
     * EGL default framebuffer at the present and writes the captures, which is
     * the only way to see what the engine really rendered on the device (the
     * host harness is headless and reads zeros). Pass
     * {@code getFilesDir().getAbsolutePath()}; {@code adb shell run-as
     * org.enclave.port cat files/fb_60.png} is how they come off the phone.
     * Must be called before {@link #start}. See
     * {@code docs/evidence/fb_capture.md}.
     */
    public static native void setCaptureDir(String dir);

    /**
     * Activity lifecycle pause flag, owned by jni/input_android.c.
     *
     * <p>Pausing releases every key the port believes is held (so no key
     * sticks down across a resume) and stops the input pump from posting
     * Win32 messages; resuming re-arms it. The guest itself is not suspended:
     * the recompiled code keeps running and simply sees an idle keyboard.
     */
    public static native void setPaused(boolean paused);

    /**
     * Draw the renderer smoke test for {@code seconds} on the calling thread.
     *
     * The EGL context made current by {@code EnclaveSurface} belongs to that thread,
     * so this must be called from the same one (the UI thread after the surface
     * exists).  Returns false when no context is available yet.
     */
    public static native boolean renderTest(int seconds);

    /** Draw {@code frames} frames of the smoke test; returns false without a surface. */
    public static native boolean renderTestFrames(int frames);
}
