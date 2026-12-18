package org.enclave.port;

/**
 * Input bridge between the Android UI thread and the Win32/DirectInput shim
 * (jni/input_android.c).
 *
 * <p>Everything the player does arrives here as a packed event
 * {@code (type, code, x, y)}. On the C side the call is a lock-free
 * single-producer/single-consumer enqueue into a 1024-entry ring buffer; a
 * dedicated pump thread drains it and turns each event into the Win32 message
 * (and key state) the guest expects. Enqueuing never blocks and never
 * allocates, which is what makes it safe to call from
 * {@code onTouchEvent}/{@code onKeyDown}: those run on the UI thread and must
 * not wait for the game.
 *
 * <p>Event semantics:
 *
 * <pre>
 *   type                code                 x            y
 *   EV_KEY_DOWN/UP      Android keycode      repeatCount  hardware scanCode
 *   EV_TOUCH_DOWN/MOVE  pointer id           screen x     screen y
 *   EV_TOUCH_UP         pointer id           screen x     screen y
 *   EV_TOUCH_CANCEL     -                    -            -
 *   EV_PAUSE/_RESUME    -                    -            -
 *   EV_MOUSE_MOVE       -                    dx (client)  dy (client)
 *   EV_MOUSE_BUTTON     button (0 L, 1 R)    down 1/0     0
 * </pre>
 *
 * <p>Touch is translated to a virtual mouse: the pointer position becomes the
 * mouse cursor and DOWN/UP become the left button, because the 2002 PC engine
 * polls DirectInput and has no touch concept of its own.
 *
 * <p>The on-screen gamepad ({@link TouchGamepad}) uses the two relative mouse
 * events instead of absolute touches: {@code EV_MOUSE_MOVE} adds a look delta
 * without moving through the clamped 1280x720 surface mapping, and
 * {@code EV_MOUSE_BUTTON} presses mouse1/mouse2 without moving the pointer
 * (so Attack/Jump cannot make the camera jump).
 */
public final class EnclaveInput {
    private EnclaveInput() {}

    static {
        System.loadLibrary("enclave_port");
    }

    /* Event types -- must stay in sync with jni/input_android.h. */
    public static final int EV_NONE = 0;
    public static final int EV_KEY_DOWN = 1;
    public static final int EV_KEY_UP = 2;
    public static final int EV_TOUCH_DOWN = 3;
    public static final int EV_TOUCH_MOVE = 4;
    public static final int EV_TOUCH_UP = 5;
    public static final int EV_TOUCH_CANCEL = 6;
    public static final int EV_PAUSE = 7;
    public static final int EV_RESUME = 8;
    /** Relative mouse look: x = dx, y = dy in engine client pixels. */
    public static final int EV_MOUSE_MOVE = 9;
    /** Synthetic mouse button: code 0 = left (mouse1), 1 = right (mouse2); x = 1 down / 0 up. */
    public static final int EV_MOUSE_BUTTON = 10;

    /**
     * Enqueues one event. Safe to call from any thread; returns immediately.
     *
     * @param type one of the {@code EV_*} constants
     * @param code keycode (keys) or pointer id (touch), 16 bits
     * @param x    screen x for touch, repeat count for keys
     * @param y    screen y for touch, hardware scan code for keys
     */
    public static native void pushEvent(int type, int code, int x, int y);

    /** Number of events waiting to be consumed (diagnostics only). */
    public static native int pending();

    /**
     * SREC_INPUT_TOUCH switch (default off), resolved by MainActivity from the
     * environment variable or a marker file and pushed down before the first
     * frame.
     *
     * <p>When enabled, a touch additionally publishes the absolute pointer
     * position to the compiler's DirectInput mouse shim, so the guest sees real
     * {@code lX}/{@code lY} deltas: the engine polls the buffered DirectInput
     * queue ({@code GetDeviceData}) and would otherwise never see the pointer
     * move. Keys are unaffected -- they already reach the guest through
     * {@code win32_set_key_state()}.
     */
    public static native void setTouchEnabled(boolean enabled);

    /**
     * True once the engine has rendered a world frame (first MXR render-chain
     * root hit; the retail intro/menu screens never reach it).  The on-screen
     * gamepad uses it to tell the engine's front-end menu (arrow d-pad,
     * ENTER = click) from gameplay (WASD d-pad, ENTER = hold 300 ms, because a
     * short ENTER opens the chat and freezes rendering).
     */
    public static native boolean worldStarted();
}
