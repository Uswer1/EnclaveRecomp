package org.enclave.port;

import android.content.Context;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.graphics.RectF;
import android.graphics.Typeface;
import android.os.Handler;
import android.os.Looper;
import android.os.SystemClock;
import android.util.Log;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.View;

/**
 * On-screen gamepad overlay for the 2002 PC engine, which only understands
 * keyboard + mouse.  Everything here is a thin Java layer over the existing
 * input bridge ({@link EnclaveInput}):
 *
 * <ul>
 *   <li>left stick / d-pad: W/A/S/D by default, switchable to the arrow keys
 *       (the arrow keys are what the engine's own menus / lists / inventory /
 *       chat navigate with and need the extended DIK scancodes -- see
 *       win_dinput.c; W/A/S/D do not navigate; in game the arrows also move,
 *       except that LEFT is next-item per options.cfg);</li>
 *   <li>right side (anywhere not on a control): relative mouse look through
 *       {@code EV_MOUSE_MOVE} (a 9th event type in jni/input_android.c) -- the
 *       DirectInput mouse shim reports exactly the finger delta, no clamp,
 *       no button, no camera jump;</li>
 *   <li>buttons (aligned with the game's options.cfg key bindings:
 *       KB_JUMP=SPACE, KB_ITEM_USE=MOUSE2, KB_WEAPON_NEXT=Q, KB_ITEM_NEXT=LEFT,
 *       KB_DRINK_POTION=F, KB_CROUCH=E, KB_INGAME_MENU=ESC): ATK = mouse1
 *       (press attack / release attack), JMP = SPACE (moveup 1; press jump /
 *       moveup 0; release jump), Q and SPC = nextweapon (Q), E = LEFT arrow
 *       (cmd nextitem), T = mouse2 (press attack2 / release attack2, use
 *       item), F = drink potion (activateitem "0x106"), TAB = scores (toggle),
 *       C = crouch (toggle), X = movedown (hold), ESC = cl_opengamemenu (hold),
 *       ENTER = confirm in the in-game menu (in the engine's front-end menu a
 *       normal click; in gameplay only a hold of ~300 ms, because a short
 *       ENTER opens the chat and freezes rendering).</li>
 * </ul>
 *
 * <p>Two modes, switched by {@link #setGameplayMode(boolean)} when the engine
 * leaves its front end and renders a world: <b>menu</b> (retail intro/menu,
 * P3Wnd is keyboard/D-pad driven) starts the d-pad in ARROW mode and makes
 * ENTER a plain click (down on press, up on release, at least
 * {@link #MIN_HOLD_MS}); <b>gameplay</b> starts the d-pad in WASD mode and
 * requires the ENTER hold.  The WASD/ARROWS pill always switches the d-pad
 * manually (in the in-game ESC menu, switch to ARROWS to navigate).</p>
 *
 * <p>Multi-touch: the stick, the look finger and any number of buttons can be
 * held at once; each pointer is bound to at most one control.  Short taps are
 * stretched to {@link #MIN_HOLD_MS} because the engine polls DirectInput only
 * once per rendered frame (~7 fps in the world on the device), and a
 * down+up pair inside one poll would otherwise collapse to nothing.
 *
 * <p>The overlay only receives touches while it is visible; the port menu and
 * the retail front end keep the old tap = ENTER / swipe = arrows scheme.
 */
public class TouchGamepad extends View {

    private static final String TAG = "EnclavePort";

    /** Host callback: the player tapped the small PAD button on the overlay. */
    public interface Host {
        void onGamepadHideRequested();
    }

    // ---------------------------------------------------------------- tuning
    /** Minimum time a key/mouse button stays down so an engine poll sees it. */
    private static final long MIN_HOLD_MS = 250L;
    /** ENTER needs a deliberate hold (in gameplay it would open the chat). */
    public static final long ENTER_HOLD_MS = 300L;
    /** Finger px -> engine client px multiplier for the look zone. */
    private static final float LOOK_GAIN = 1.0f;
    /** Stick dead zone as a fraction of the base radius. */
    private static final float STICK_DEADZONE = 0.30f;
    /** How far outside the drawn stick base a touch still grabs the stick. */
    private static final float STICK_GRAB = 1.55f;
    /** Extra hit slop around buttons, in view px. */
    private static final float SLOP = 14f;

    // Layout: normalised to the view (x/w, y/h, radius/h).  Coordinates were
    // chosen for the phone's 2352x1080 surface and scale with the view.
    private static final float STICK_CX = 0.155f, STICK_CY = 0.640f;
    private static final float STICK_BASE_R = 0.135f, STICK_KNOB_R = 0.055f;
    private static final float MODE_CX = 0.155f, MODE_CY = 0.385f;
    private static final float MODE_HALF_W = 0.085f, MODE_HALF_H = 0.052f;
    private static final float HIDE_CX = 0.060f, HIDE_CY = 0.080f;
    private static final float HIDE_HALF_W = 0.045f, HIDE_HALF_H = 0.040f;

    // Button behaviours.
    private static final int BEHAV_HOLD = 0;       // down while finger down
    private static final int BEHAV_TOGGLE = 1;     // tap = flip press/release
    private static final int BEHAV_ENTER = 2;      // hold ENTER_HOLD_MS -> down

    private static final int KIND_NONE = 0, KIND_BUTTON = 1, KIND_STICK = 2,
            KIND_LOOK = 3, KIND_MODE = 4, KIND_HIDE = 5;

    private static final class Btn {
        final String label;
        final String caption;
        final int keyCode;      // -1 when this is a mouse button
        final int mouseBtn;     // -1 when this is a key
        final int behav;
        final float nx, ny, nr;
        int ptr = -1;
        boolean finger;
        boolean down;           // key/mouse button currently held to the engine
        boolean active;         // toggle state (TAB / C)
        long downAt;
        int token;

        Btn(String label, String caption, int keyCode, int mouseBtn, int behav,
            float nx, float ny, float nr) {
            this.label = label;
            this.caption = caption;
            this.keyCode = keyCode;
            this.mouseBtn = mouseBtn;
            this.behav = behav;
            this.nx = nx;
            this.ny = ny;
            this.nr = nr;
        }
    }

// The button set: Attack (mouse1), Jump (SPACE), Q, F, E (LEFT arrow), T
// (mouse2), C, X, ESC, ENTER.  Order matters only for hit-testing (they do not
    // overlap); keep the big right-hand cluster first.
    private final Btn[] btns = {
            new Btn("ATK", "удар", -1, 0, BEHAV_HOLD,
                    0.867f, 0.704f, 0.095f),
            new Btn("JMP", "прыжок", KeyEvent.KEYCODE_SPACE, -1, BEHAV_HOLD,
                    0.774f, 0.815f, 0.080f),
            new Btn("C", "присед", KeyEvent.KEYCODE_C, -1, BEHAV_TOGGLE,
                    0.945f, 0.790f, 0.068f),
            new Btn("X", "вниз", KeyEvent.KEYCODE_X, -1, BEHAV_HOLD,
                    0.855f, 0.885f, 0.058f),
            new Btn("ESC", "меню", KeyEvent.KEYCODE_ESCAPE, -1, BEHAV_HOLD,
                    0.835f, 0.145f, 0.060f),
            new Btn("TAB", "счёт", KeyEvent.KEYCODE_TAB, -1, BEHAV_TOGGLE,
                    0.900f, 0.145f, 0.060f),
            new Btn("ВВОД", "меню", KeyEvent.KEYCODE_ENTER, -1, BEHAV_ENTER,
                    0.965f, 0.145f, 0.060f),
            new Btn("Q", "оружие", KeyEvent.KEYCODE_Q, -1, BEHAV_HOLD,
                    0.840f, 0.300f, 0.058f),
            new Btn("E", "след.предм", KeyEvent.KEYCODE_DPAD_LEFT, -1, BEHAV_HOLD,
                    0.905f, 0.300f, 0.058f),
            new Btn("T", "предмет", -1, 1, BEHAV_HOLD,
                    0.970f, 0.300f, 0.058f),
            new Btn("F", "зелье", KeyEvent.KEYCODE_F, -1, BEHAV_HOLD,
                    0.860f, 0.445f, 0.062f),
            new Btn("SPC", "оружие+", KeyEvent.KEYCODE_Q, -1, BEHAV_HOLD,
                    0.945f, 0.445f, 0.062f),
    };

    // Stick key tables: [0]=up, [1]=down, [2]=left, [3]=right.
    private static final int[] WASD = {
            KeyEvent.KEYCODE_W, KeyEvent.KEYCODE_S,
            KeyEvent.KEYCODE_A, KeyEvent.KEYCODE_D,
    };
    private static final int[] ARROWS = {
            KeyEvent.KEYCODE_DPAD_UP, KeyEvent.KEYCODE_DPAD_DOWN,
            KeyEvent.KEYCODE_DPAD_LEFT, KeyEvent.KEYCODE_DPAD_RIGHT,
    };
    private static final String[] MOVE_NAMES = {"UP", "DOWN", "LEFT", "RIGHT"};
    private final boolean[] moveHeld = new boolean[4];

    // ---------------------------------------------------------------- state
    private final Host host;
    private final Handler handler = new Handler(Looper.getMainLooper());
    private volatile boolean arrowsMode;     // false = WASD, true = arrow keys
    /** false = engine menu (ARROWS + ENTER click), true = gameplay (WASD + ENTER hold). */
    private volatile boolean gameplayMode;

    private int viewW, viewH;

    private final int[] ptrKind = new int[32];
    private final int[] ptrBtn = new int[32];

    private int stickPtr = -1;
    private float stickX, stickY;
    private float stickKnobDx, stickKnobDy;  // normalised to base radius

    private int lookPtr = -1;
    private float lookLastX, lookLastY;
    private float lookAccX, lookAccY;

    private boolean primePending;
    private boolean primed;

    // ---------------------------------------------------------------- paints
    private final Paint fill = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint stroke = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint text = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint textSmall = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint knob = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint accent = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final RectF r = new RectF();

    public TouchGamepad(Context ctx, Host host, boolean gameplayMode) {
        super(ctx);
        this.host = host;
        this.gameplayMode = gameplayMode;
        this.arrowsMode = !gameplayMode;
        setFocusable(false);
        setClickable(true);
        fill.setColor(0x55101820);
        stroke.setColor(0x99E7D9A8);
        stroke.setStyle(Paint.Style.STROKE);
        stroke.setStrokeWidth(3f);
        knob.setColor(0x99E7D9A8);
        accent.setColor(0xCCE7D9A8);
        text.setColor(0xFFE7D9A8);
        text.setTextAlign(Paint.Align.CENTER);
        text.setTypeface(Typeface.DEFAULT_BOLD);
        textSmall.setColor(0xCCE7D9A8);
        textSmall.setTextAlign(Paint.Align.CENTER);
        textSmall.setTypeface(Typeface.DEFAULT);
        Log.i(TAG, "pad: overlay mode -> " + (gameplayMode
                ? "GAMEPLAY (d-pad WASD, ENTER hold " + ENTER_HOLD_MS + " ms)"
                : "MENU (d-pad ARROWS, ENTER click)"));
    }

    // ------------------------------------------------------------- lifecycle

    /**
     * Switches between the engine's front-end menu and gameplay:
     * <ul>
     *   <li>menu (false): d-pad defaults to the ARROW keys (what P3Wnd
     *       navigates with) and ENTER becomes a normal click;</li>
     *   <li>gameplay (true): d-pad defaults to W/A/S/D and ENTER requires the
     *       {@link #ENTER_HOLD_MS} hold (a short ENTER opens the chat and
     *       freezes the renderer).</li>
     * </ul>
     * Called from MainActivity when {@code EnclaveInput.worldStarted()}
     * flips (retail menu -> world); the WASD/ARROWS pill still overrides the
     * d-pad mode manually afterwards.
     */
    public void setGameplayMode(boolean gameplay) {
        if (this.gameplayMode == gameplay) return;
        // Drop the stick keys in the old layout, then re-press in the new one
        // (if a finger is still on the stick).
        releaseMoveKeys();
        this.gameplayMode = gameplay;
        this.arrowsMode = !gameplay;
        if (stickPtr != -1) updateStick();
        Log.i(TAG, "pad: mode -> " + (gameplay
                ? "GAMEPLAY (d-pad WASD, ENTER hold " + ENTER_HOLD_MS + " ms)"
                : "MENU (d-pad ARROWS, ENTER click)"));
        invalidate();
    }

    /** True in gameplay (WASD + ENTER hold), false in the engine's menu. */
    public boolean isGameplayMode() { return gameplayMode; }

    /** Called when the overlay becomes visible.  {@code primeAbsolute} sends
     *  one absolute pointer move to the centre of the screen so the native
     *  DirectInput mouse starts from a known position (needed only when no
     *  EV_TOUCH_* event was sent yet; otherwise the pointer state is already
     *  in sync and an absolute jump would turn the camera). */
    public void onShown(boolean primeAbsolute) {
        releaseAll();
        primePending = primeAbsolute && !primed;
        primeIfNeeded();
        invalidate();
    }

    /** Releases every key/button the overlay holds and forgets all pointers. */
    public void releaseAll() {
        releaseMoveKeys();
        for (Btn b : btns) {
            b.token++;
            if (b.down) sendUp(b);
            b.down = false;
            b.active = false;
            b.finger = false;
            b.ptr = -1;
        }
        stickPtr = -1;
        lookPtr = -1;
        stickKnobDx = stickKnobDy = 0f;
        for (int i = 0; i < ptrKind.length; i++) {
            ptrKind[i] = KIND_NONE;
            ptrBtn[i] = -1;
        }
        invalidate();
    }

    @Override
    protected void onDetachedFromWindow() {
        releaseAll();
        handler.removeCallbacksAndMessages(null);
        super.onDetachedFromWindow();
    }

    private void primeIfNeeded() {
        if (!primePending || primed || viewW <= 0 || viewH <= 0) return;
        int cx = Math.round(viewW / 2f);
        int cy = Math.round(viewH / 2f);
        EnclaveInput.pushEvent(EnclaveInput.EV_TOUCH_MOVE, 0, cx, cy);
        primed = true;
        primePending = false;
        Log.i(TAG, "pad: pointer primed at " + cx + "," + cy);
    }

    // ------------------------------------------------------------- geometry
    private float btnCx(Btn b) { return b.nx * viewW; }
    private float btnCy(Btn b) { return b.ny * viewH; }
    private float btnR(Btn b) { return b.nr * viewH; }

    private float stickCx() { return STICK_CX * viewW; }
    private float stickCy() { return STICK_CY * viewH; }
    private float stickR() { return STICK_BASE_R * viewH; }

    private boolean inModePill(float x, float y) {
        return Math.abs(x - MODE_CX * viewW) <= MODE_HALF_W * viewW + SLOP
                && Math.abs(y - MODE_CY * viewH) <= MODE_HALF_H * viewH + SLOP;
    }

    private boolean inHidePill(float x, float y) {
        return Math.abs(x - HIDE_CX * viewW) <= HIDE_HALF_W * viewW + SLOP
                && Math.abs(y - HIDE_CY * viewH) <= HIDE_HALF_H * viewH + SLOP;
    }

    private Btn hitButton(float x, float y) {
        for (int i = btns.length - 1; i >= 0; i--) {
            Btn b = btns[i];
            float dx = x - btnCx(b), dy = y - btnCy(b);
            float rr = btnR(b) + SLOP;
            if (dx * dx + dy * dy <= rr * rr) return b;
        }
        return null;
    }

    private int indexOf(Btn b) {
        for (int i = 0; i < btns.length; i++) if (btns[i] == b) return i;
        return -1;
    }

    // ---------------------------------------------------------------- touch

    @Override
    public boolean onTouchEvent(MotionEvent e) {
        if (viewW <= 0 || viewH <= 0) {
            viewW = getWidth();
            viewH = getHeight();
        }
        final int action = e.getActionMasked();
        switch (action) {
            case MotionEvent.ACTION_DOWN:
            case MotionEvent.ACTION_POINTER_DOWN: {
                final int idx = e.getActionIndex();
                onDown(e.getPointerId(idx), e.getX(idx), e.getY(idx));
                break;
            }
            case MotionEvent.ACTION_MOVE: {
                final int n = e.getPointerCount();
                for (int i = 0; i < n; i++) {
                    final int id = e.getPointerId(i);
                    final float x = e.getX(i), y = e.getY(i);
                    if (id == stickPtr) {
                        stickX = x;
                        stickY = y;
                        updateStick();
                        invalidate();
                    } else if (id == lookPtr) {
                        onLookMove(x, y);
                    }
                }
                break;
            }
            case MotionEvent.ACTION_UP:
            case MotionEvent.ACTION_POINTER_UP: {
                final int idx = e.getActionIndex();
                onUp(e.getPointerId(idx));
                break;
            }
            case MotionEvent.ACTION_CANCEL:
                releaseAll();
                break;
            default:
                return super.onTouchEvent(e);
        }
        return true;
    }

    private void onDown(int id, float x, float y) {
        if (id < 0 || id >= ptrKind.length) return;
        ptrKind[id] = KIND_NONE;
        ptrBtn[id] = -1;

        if (inHidePill(x, y)) {
            ptrKind[id] = KIND_HIDE;
            Log.i(TAG, "pad: hide tapped");
            if (host != null) host.onGamepadHideRequested();
            return;
        }
        if (inModePill(x, y)) {
            ptrKind[id] = KIND_MODE;
            toggleStickMode();
            return;
        }
        Btn b = hitButton(x, y);
        if (b != null) {
            if (b.finger) {
                // A second finger on a button that is already held: ignore it
                // so lifting either finger cannot release the other's press.
                return;
            }
            ptrKind[id] = KIND_BUTTON;
            ptrBtn[id] = indexOf(b);
            b.ptr = id;
            onButtonDown(b);
            return;
        }
        float dx = x - stickCx(), dy = y - stickCy();
        float grab = stickR() * STICK_GRAB;
        if (dx * dx + dy * dy <= grab * grab) {
            if (stickPtr == -1) {
                ptrKind[id] = KIND_STICK;
                stickPtr = id;
                stickX = x;
                stickY = y;
                updateStick();
                invalidate();
            }
            return;
        }
        // Anything else on the right side is the look zone.
        if (lookPtr == -1) {
            ptrKind[id] = KIND_LOOK;
            lookPtr = id;
            lookLastX = x;
            lookLastY = y;
            lookAccX = 0f;
            lookAccY = 0f;
            Log.i(TAG, "pad: look start (" + Math.round(x) + "," + Math.round(y) + ")");
        }
    }

    private void onUp(int id) {
        if (id < 0 || id >= ptrKind.length) return;
        final int kind = ptrKind[id];
        ptrKind[id] = KIND_NONE;
        switch (kind) {
            case KIND_BUTTON: {
                final int bi = ptrBtn[id];
                if (bi >= 0 && bi < btns.length) {
                    Btn b = btns[bi];
                    if (b.ptr == id) b.ptr = -1;
                    onButtonUp(b);
                }
                ptrBtn[id] = -1;
                break;
            }
            case KIND_STICK:
                if (id == stickPtr) {
                    stickPtr = -1;
                    stickKnobDx = stickKnobDy = 0f;
                    releaseMoveKeys();
                    invalidate();
                }
                break;
            case KIND_LOOK:
                if (id == lookPtr) lookPtr = -1;
                break;
            default:
                break;
        }
    }

    // ------------------------------------------------------------------ look

    private void onLookMove(float x, float y) {
        if (viewW <= 0 || viewH <= 0) return;
        final float dx = x - lookLastX;
        final float dy = y - lookLastY;
        lookLastX = x;
        lookLastY = y;
        if (dx == 0f && dy == 0f) return;
        // Surface px -> engine client px: the 1280x720 client rect is fitted
        // and centred in the surface (see win32_map_surface_point), so the
        // scale is 1280 / min(w, h*16/9).
        final float fitW = Math.min(viewW, viewH * 16f / 9f);
        final float scale = (1280f / fitW) * LOOK_GAIN;
        lookAccX += dx * scale;
        lookAccY += dy * scale;
        final int ix = Math.round(lookAccX);
        final int iy = Math.round(lookAccY);
        lookAccX -= ix;
        lookAccY -= iy;
        if (ix != 0 || iy != 0) {
            EnclaveInput.pushEvent(EnclaveInput.EV_MOUSE_MOVE, 0, ix, iy);
        }
    }

    // ----------------------------------------------------------------- stick

    /** Sends/clears the movement keys so the held set matches the stick. */
    private void updateStick() {
        final float baseR = stickR();
        final float dx = stickX - stickCx();
        final float dy = stickY - stickCy();
        final float dead = STICK_DEADZONE * baseR;
        final boolean[] want = {
                dy < -dead, dy > dead, dx < -dead, dx > dead,
        };
        for (int i = 0; i < 4; i++) {
            if (want[i] == moveHeld[i]) continue;
            moveHeld[i] = want[i];
            final int key = arrowsMode ? ARROWS[i] : WASD[i];
            if (want[i]) {
                EnclaveInput.pushEvent(EnclaveInput.EV_KEY_DOWN, key, 0, 0);
                Log.i(TAG, "pad: move " + MOVE_NAMES[i] + " down ("
                        + (arrowsMode ? "arrow" : "wasd") + " key " + key + ")");
            } else {
                EnclaveInput.pushEvent(EnclaveInput.EV_KEY_UP, key, 0, 0);
            }
        }
        // Knob position, clamped to the base radius.
        float kx = dx, ky = dy;
        final float len = (float) Math.sqrt(dx * dx + dy * dy);
        if (len > baseR && len > 0f) {
            kx *= baseR / len;
            ky *= baseR / len;
        }
        stickKnobDx = kx / baseR;
        stickKnobDy = ky / baseR;
    }

    private void releaseMoveKeys() {
        for (int i = 0; i < 4; i++) {
            if (!moveHeld[i]) continue;
            moveHeld[i] = false;
            final int key = arrowsMode ? ARROWS[i] : WASD[i];
            EnclaveInput.pushEvent(EnclaveInput.EV_KEY_UP, key, 0, 0);
        }
        stickKnobDx = stickKnobDy = 0f;
    }

    private void toggleStickMode() {
        // Release whatever the stick holds in the old mode first, then let the
        // next move (or the current stick position) press the new keys.
        releaseMoveKeys();
        arrowsMode = !arrowsMode;
        if (stickPtr != -1) updateStick();
        Log.i(TAG, "pad: d-pad mode -> " + (arrowsMode ? "ARROW KEYS" : "WASD"));
        invalidate();
    }

    // --------------------------------------------------------------- buttons

    private void sendDown(Btn b) {
        if (b.keyCode > 0) {
            EnclaveInput.pushEvent(EnclaveInput.EV_KEY_DOWN, b.keyCode, 0, 0);
            Log.i(TAG, "pad: key down " + b.label + " (code " + b.keyCode + ")");
        } else {
            EnclaveInput.pushEvent(EnclaveInput.EV_MOUSE_BUTTON, b.mouseBtn, 1, 0);
            Log.i(TAG, "pad: mouse button " + b.mouseBtn + " down (" + b.label + ")");
        }
    }

    private void sendUp(Btn b) {
        if (b.keyCode > 0) {
            EnclaveInput.pushEvent(EnclaveInput.EV_KEY_UP, b.keyCode, 0, 0);
            Log.i(TAG, "pad: key up " + b.label + " (code " + b.keyCode + ")");
        } else {
            EnclaveInput.pushEvent(EnclaveInput.EV_MOUSE_BUTTON, b.mouseBtn, 0, 0);
            Log.i(TAG, "pad: mouse button " + b.mouseBtn + " up (" + b.label + ")");
        }
    }

    private void onButtonDown(Btn b) {
        final long now = SystemClock.uptimeMillis();
        switch (b.behav) {
            case BEHAV_TOGGLE: {
                b.finger = true;
                b.active = !b.active;
                b.down = b.active;
                if (b.active) sendDown(b);
                else sendUp(b);
                Log.i(TAG, "pad: toggle " + b.label + " -> " + (b.active ? "ON" : "OFF"));
                invalidate();
                break;
            }
            case BEHAV_ENTER: {
                if (!gameplayMode) {
                    // Engine front-end menu: ENTER is a normal click.  Down
                    // immediately (a menu run is fast, >=2 frames of hold are
                    // guaranteed by MIN_HOLD_MS on release).
                    b.token++;
                    b.finger = true;
                    b.downAt = now;
                    if (!b.down) {
                        b.down = true;
                        sendDown(b);
                    }
                    invalidate();
                    break;
                }
                // Gameplay: NEVER send ENTER on touch-down.  A short press
                // opens the engine chat (cl_messagemode) and freezes the
                // renderer.  Only a deliberate hold longer than ENTER_HOLD_MS
                // presses it; releasing earlier sends nothing (the pending
                // runnable is cancelled by the token).
                b.token++;
                b.finger = true;
                b.downAt = now;
                b.down = false;
                final int tok = b.token;
                handler.postDelayed(new Runnable() {
                    @Override public void run() {
                        if (b.token != tok || !b.finger) return;
                        b.down = true;
                        sendDown(b);
                        invalidate();
                    }
                }, ENTER_HOLD_MS);
                invalidate();
                break;
            }
            default: { // BEHAV_HOLD
                b.token++;
                b.finger = true;
                b.downAt = now;
                if (b.keyCode == KeyEvent.KEYCODE_ESCAPE) {
                    // Esc runs `releaseall` in the engine: drop our held
                    // movement keys first so the Java state cannot stick.
                    releaseMoveKeys();
                }
                if (!b.down) {
                    b.down = true;
                    sendDown(b);
                }
                invalidate();
                break;
            }
        }
    }

    private void onButtonUp(final Btn b) {
        b.finger = false;
        switch (b.behav) {
            case BEHAV_TOGGLE:
                // Toggle state survives the finger lift; the next tap flips it.
                invalidate();
                break;
            case BEHAV_ENTER: {
                if (gameplayMode) {
                    b.token++;                   // cancel a pending hold
                    if (b.down) {
                        b.down = false;
                        sendUp(b);
                    }
                    invalidate();
                } else {
                    // Menu click: release the ENTER key (min-hold for the
                    // engine poll) -- same as any other key.
                    b.token++;
                    releaseAfterMinHold(b);
                }
                break;
            }
            default:
                b.token++;
                releaseAfterMinHold(b);
                break;
        }
    }

    /**
     * Releases a held key/mouse button, but never earlier than
     * {@link #MIN_HOLD_MS} after the press: the engine polls input once per
     * rendered frame and a shorter down+up pair would collapse in its
     * state-diff.  A re-press during the wait bumps {@code token} and cancels
     * the pending release.
     */
    private void releaseAfterMinHold(final Btn b) {
        if (!b.down) {
            invalidate();
            return;
        }
        final long now = SystemClock.uptimeMillis();
        final long due = b.downAt + MIN_HOLD_MS;
        if (now >= due) {
            b.down = false;
            sendUp(b);
            invalidate();
            return;
        }
        final int tok = b.token;
        handler.postDelayed(new Runnable() {
            @Override public void run() {
                if (b.token != tok || b.finger || !b.down) return;
                b.down = false;
                sendUp(b);
                invalidate();
            }
        }, due - now);
        invalidate();
    }

    // ---------------------------------------------------------------- draw

    @Override
    protected void onSizeChanged(int w, int h, int oldw, int oldh) {
        super.onSizeChanged(w, h, oldw, oldh);
        viewW = w;
        viewH = h;
        primeIfNeeded();
    }

    @Override
    protected void onDraw(Canvas c) {
        final float W = viewW > 0 ? viewW : getWidth();
        final float H = viewH > 0 ? viewH : getHeight();
        if (W <= 0 || H <= 0) return;
        viewW = (int) W;
        viewH = (int) H;

        final float mainSize = 0.040f * H;
        final float smallSize = 0.021f * H;
        text.setTextSize(mainSize);
        textSmall.setTextSize(smallSize);

        drawStick(c, W, H);
        drawModePill(c, W, H);
        drawHidePill(c, W, H);
        drawLookHint(c, W, H);
        for (Btn b : btns) drawButton(c, b, W, H);
    }

    private void drawStick(Canvas c, float W, float H) {
        final float cx = STICK_CX * W, cy = STICK_CY * H;
        final float baseR = STICK_BASE_R * H;
        final float knobR = STICK_KNOB_R * H;

        c.drawCircle(cx, cy, baseR, fill);
        stroke.setStrokeWidth(3f);
        stroke.setColor(0x99E7D9A8);
        c.drawCircle(cx, cy, baseR, stroke);

        // Direction hints inside the base: the keys the stick currently sends.
        textSmall.setTextSize(0.030f * H);
        textSmall.setColor(0x88E7D9A8);
        final float off = 0.72f * baseR;
        if (arrowsMode) {
            c.drawText("↑", cx, cy - off + 0.012f * H, textSmall);
            c.drawText("↓", cx, cy + off + 0.012f * H, textSmall);
            c.drawText("←", cx - off, cy + 0.012f * H, textSmall);
            c.drawText("→", cx + off, cy + 0.012f * H, textSmall);
        } else {
            c.drawText("W", cx, cy - off + 0.012f * H, textSmall);
            c.drawText("S", cx, cy + off + 0.012f * H, textSmall);
            c.drawText("A", cx - off, cy + 0.012f * H, textSmall);
            c.drawText("D", cx + off, cy + 0.012f * H, textSmall);
        }

        final float kx = cx + stickKnobDx * baseR;
        final float ky = cy + stickKnobDy * baseR;
        float len = (float) Math.sqrt(stickKnobDx * stickKnobDx
                + stickKnobDy * stickKnobDy);
        knob.setColor(len > 0.02f ? 0xCCE7D9A8 : 0x88E7D9A8);
        c.drawCircle(kx, ky, knobR, knob);
        stroke.setStrokeWidth(2f);
        c.drawCircle(kx, ky, knobR, stroke);
    }

    private void drawModePill(Canvas c, float W, float H) {
        final float cx = MODE_CX * W, cy = MODE_CY * H;
        final float hw = MODE_HALF_W * W, hh = MODE_HALF_H * H;
        r.set(cx - hw, cy - hh, cx + hw, cy + hh);
        fill.setColor(arrowsMode ? 0xAA4A3B24 : 0x55101820);
        c.drawRoundRect(r, hh, hh, fill);
        stroke.setStrokeWidth(2.5f);
        stroke.setColor(0xCCE7D9A8);
        c.drawRoundRect(r, hh, hh, stroke);
        text.setTextSize(0.032f * H);
        text.setColor(0xFFE7D9A8);
        c.drawText(arrowsMode ? "СТРЕЛКИ" : "WASD", cx, cy + 0.006f * H, text);
        textSmall.setTextSize(0.020f * H);
        textSmall.setColor(0xCCE7D9A8);
        c.drawText("режим д-пада", cx, cy + 0.040f * H, textSmall);
    }

    private void drawHidePill(Canvas c, float W, float H) {
        final float cx = HIDE_CX * W, cy = HIDE_CY * H;
        final float hw = HIDE_HALF_W * W, hh = HIDE_HALF_H * H;
        r.set(cx - hw, cy - hh, cx + hw, cy + hh);
        fill.setColor(0x66101820);
        c.drawRoundRect(r, 0.025f * H, 0.025f * H, fill);
        stroke.setStrokeWidth(2f);
        stroke.setColor(0x99E7D9A8);
        c.drawRoundRect(r, 0.025f * H, 0.025f * H, stroke);
        text.setTextSize(0.032f * H);
        text.setColor(0xFFE7D9A8);
        c.drawText("PAD", cx, cy + 0.004f * H, text);
        textSmall.setTextSize(0.018f * H);
        textSmall.setColor(0xAAE7D9A8);
        c.drawText("скрыть", cx, cy + 0.032f * H, textSmall);
    }

    private void drawLookHint(Canvas c, float W, float H) {
        textSmall.setTextSize(0.022f * H);
        textSmall.setColor(0x66E7D9A8);
        c.drawText("обзор — веди пальцем", 0.60f * W, 0.115f * H, textSmall);
    }

    private void drawButton(Canvas c, Btn b, float W, float H) {
        final float cx = btnCx(b), cy = btnCy(b), rad = btnR(b);
        final boolean hot = b.finger || b.active || b.down;
        fill.setColor(hot ? 0xBBE7D9A8 : 0x55101820);
        c.drawCircle(cx, cy, rad, fill);
        stroke.setStrokeWidth(hot ? 3.5f : 2.5f);
        stroke.setColor(hot ? 0xFFF2E6BE : 0xBBE7D9A8);
        c.drawCircle(cx, cy, rad, stroke);

        final float mainSize = (b.behav == BEHAV_ENTER ? 0.030f : 0.044f) * H;
        final float capSize = 0.020f * H;
        text.setColor(hot ? 0xFF101820 : 0xFFE7D9A8);
        text.setTextSize(mainSize);
        textSmall.setColor(hot ? 0xDD101820 : 0xCCE7D9A8);
        textSmall.setTextSize(capSize);
        c.drawText(b.label, cx, cy + 0.006f * H, text);
        String cap = b.caption;
        if (b.behav == BEHAV_ENTER && b.finger && !b.down) {
            // ENTER is hold-to-press in the in-game menu: say so while held.
            cap = "держать";
        }
        c.drawText(cap, cx, cy + 0.042f * H, textSmall);
    }
}
