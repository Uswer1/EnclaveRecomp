package org.enclave.port;

import android.app.Activity;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.os.SystemClock;
import android.util.Log;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.Surface;
import android.view.SurfaceHolder;
import android.view.SurfaceView;
import android.view.View;
import android.view.WindowManager;
import android.widget.Button;
import android.widget.FrameLayout;
import android.widget.LinearLayout;
import android.widget.RadioButton;
import android.widget.RadioGroup;
import android.widget.ScrollView;
import android.widget.TextView;
import android.widget.Toast;

import java.io.File;
import java.util.List;

/**
 * The only Android component.
 *
 * <p>This is deliberately <em>not</em> a {@code NativeActivity}: the recompiled
 * guest runs its own window/message loop inside
 * {@code Java_org_enclave_port_EnclaveNative_start}, so all the C code needs
 * from Android is (a) a native window with an EGL surface and (b) input
 * events. Both are pushed *into* C from here; nothing calls back into Java
 * while the game runs, which keeps the guest thread out of the Android
 * lifecycle.
 *
 * <p>Responsibilities, in the order they happen at runtime:
 *
 * <ol>
 *   <li>{@code onCreate}: fullscreen, keep-screen-on, create a
 *       {@link SurfaceView} that fills the screen, register the holder
 *       callback.</li>
 *   <li>{@code surfaceCreated/Changed}: hand the {@link Surface} to
 *       jni/render_gles.c, which creates the EGL context.</li>
 *   <li>splash phase (see {@link #SPLASH_ENABLED}): once the surface exists,
 *       play {@code Sbz1/Videos/Gui_Logo_01.bkv}, {@code Gui_Logo_02.bkv} and
 *       {@code Gui_MainA01.bkv} with port/video's player, pumping
 *       {@code EnclaveVideo.nativeFrame()} from this (UI) thread at ~60 Hz.
 *       The engine only starts after the movies, and never waits more than
 *       {@link #SPLASH_HARD_CAP_MS} for them.</li>
 *   <li>once the surface is ready: start the game on a background thread with
 *       the asset root. The guest maps 2 GiB and loads ~9 PE images, so this
 *       must never be the UI thread.</li>
 *   <li>touch/key events: forwarded as packed events to jni/input_android.c
 *       (lock-free ring, drained by the input pump).</li>
 *   <li>onPause/onResume: flip the native pause flag (which also releases any
 *       stuck keys), and drop the EGL surface.</li>
 * </ol>
 */
public class MainActivity extends Activity implements SurfaceHolder.Callback {

    private static final String TAG = "EnclavePort";

    /**
     * Key bindings registered in the console before the start script runs.
     *
     * <p>The port start scripts (both the level-selection path and
     * {@code initcampaign 1}) replace the engine's natural first ExecuteString,
     * so the engine's own binding registration ({@code option_setdefaultbinding}
     * / the CONFIG script) never runs on this path — the retail boot even
     * reports "Invalid filename: C:\devconfig.mpp" and leaves the console bind
     * table empty; every key (WASD, mouse, ESC, ENTER) then does nothing while
     * ProcessKey correctly returns 0.  {@code bind}/{@code bind2}/{@code bindrep}
     * are MSystem console commands and parse/execute in the injected script, so
     * registering the gameplay bindings here gives the same effect as the
     * retail option update.
     *
     * <p>The mapping follows the game's own options.cfg (the restored 966-byte
     * Options.cfg): KB_MOVE_FWD/BWD/LEFT/RIGHT = W/S/A/D,
     * KB_WEAPON_USE = MOUSE1 (attack), KB_ITEM_USE = MOUSE2 (attack2 = use
     * item), KB_JUMP = SPACE (moveup 1; press jump), KB_WEAPON_NEXT = Q,
     * KB_WEAPON_PREV = SHIFT+Q, KB_ITEM_NEXT = LEFT (nextitem),
     * KB_ITEM_PREV = SHIFT+E, KB_CROUCH = E, KB_DRINK_POTION = F,
     * KB_CYCLECAMERA = G, KB_INGAME_MENU = ESC, plus Config.mpp's
     * mouse look / arrow move / C crouch / X movedown / TAB scores / T item /
     * RETURN chat.  (Before 2026-12-18 it followed Config.mpp only, which put
     * jump on MOUSE2 and nextweapon on SPACE — the device test reported
     * "jump and mouse2 swapped".)  The touch pad buttons in TouchGamepad.java
     * send the keys this mapping expects.
     *
     * <p>Verified on the host: with these binds W moves the player
     * ({@code moveforward 1} -> client+0x1640 = 1.0, camera follows), SPACE
     * jumps, mouse2 uses the item and ESC opens GAMEMENU.  Total script stays
     * well under the native 2048-byte {@code srec_console_cmd} buffer
     * (~950-1000 chars with a 13-char world name).
     */
    private static final String START_BINDINGS =
            "bind2 \"w\", \"moveforward 1\", \"moveforward 0\";"
            + "bind2 \"s\", \"movebackward 1\", \"movebackward 0\";"
            + "bind2 \"a\", \"moveleft 1\", \"moveleft 0\";"
            + "bind2 \"d\", \"moveright 1\", \"moveright 0\";"
            + "bind2 \"up\", \"moveforward 0.25\", \"moveforward 0\";"
            + "bind2 \"down\", \"movebackward 0.25\", \"movebackward 0\";"
            + "bind2 \"right\", \"moveright 0.25\", \"moveright 0\";"
            + "bindrep \"mousemove\", \"look arg0,arg1\";"
            + "bind2 \"mouse1\", \"press attack\", \"release attack\";"
            + "bind2 \"mouse2\", \"press attack2\", \"release attack2\";"
            + "bind2 \"space\", \"moveup 1; press jump\", \"moveup 0; release jump\";"
            + "bind \"esc\", \"releaseall; cl_opengamemenu\";"
            + "bind \"return\", \"cl_messagemode\"; bind \"q\", \"cmd nextweapon\";"
            + "bind \"shift+q\", \"cmd prevweapon\";"
            + "bind \"left\", \"cmd nextitem\"; bind \"shift+e\", \"cmd previtem\";"
            + "bind2 \"e\", \"press crouch\", \"release crouch\";"
            + "bind2 \"c\", \"press crouch\", \"release crouch\";"
            + "bind \"f\", \"activateitem \\\"0x106\\\"\";"
            + "bind \"g\", \"cyclecameramode 0, 1\";"
            + "bind2 \"x\", \"movedown 1\", \"movedown 0\";"
            + "bind2 \"tab\", \"press scores\", \"release scores\";"
            + "bind \"t\", \"activateitem \\\"0x106\\\"\";";

    /** Asset root the C layer resolves guest paths against, relative to a base. */
    private static final String GAME_DIR = "game";
    /** Set once the one-shot renderer smoke test was scheduled. */
    private boolean renderTestStarted;

    // ---------------------------------------------------------------- splash
    /**
     * Plays the retail intro movies on the port's own EGL surface before the
     * engine starts.  The engine never plays them (its Bink calls return one
     * static frame), so this is the only path that puts real game video on the
     * phone.  Set to false to hand control to the engine immediately, exactly
     * like the pre-splash build.
     */
    private static final boolean SPLASH_ENABLED = true;
    /**
     * Show the port's own main menu after the intro movies and before the
     * engine starts.  This is the default front end and the only path that can
     * launch a level with the selected world.  With {@link #RETAIL_FRONT_END}
     * enabled at run time it is skipped and the engine builds its own retail
     * menu instead (see {@link #retailFrontEnd}).
     */
    private static final boolean PORT_MENU_ENABLED = true;

    /**
     * Retail front-end mode: hand the guest the bare console command
     * {@code cg_menu "MENU"} so the ENGINE builds and runs its own retail menu
     * (window set {@code GUI/P3Wnd.XRG}, background movie, per-frame window
     * walk and GUI text - measured in {@code docs/evidence/retail_menu.md}).
     *
     * <p>DEFAULT OFF and selectable at run time without a rebuild, exactly like
     * the input switches: environment variable {@code SREC_RETAIL_MENU=1}, or a
     * marker file named {@code srec_retail_menu} in the app's files directory
     * or beside the game data.  With it off the port menu and the
     * {@code cg_menu "LOGO"; map "<world>"} level start are unchanged.
     */
    private static final boolean RETAIL_FRONT_END_DEFAULT = false;

    /** Resolved retail front-end switch (see {@link #detectRetailFrontEnd()}). */
    private boolean retailFrontEnd = RETAIL_FRONT_END_DEFAULT;

    /**
     * Retail order (GameWorld.dll: CMWnd_P3Intro plays *VIDEO_CONSPIRACY,
     * *VIDEO_BLG, *VIDEO_SBZ in that order, then switches to cg_menu "LOGO";
     * CMWnd_P3EnclaveLogo plays *VIDEO_Gui_Logo_01, *VIDEO_Gui_Logo_02 and
     * then cg_menu "MENU", whose backdrop is *VIDEO_Gui_MainA01).  The .bkv
     * sidecars are produced by port/video/tools/transcode.py.
     */
    private static final String[] SPLASH_MOVIES = {
            /* CMWnd_P3Intro: publisher/developer/engine intro movies */
            "Sbz1/Videos/CONSPIRACY.bkv",
            "Sbz1/Videos/BLG.bkv",
            "Sbz1/Videos/SBZ.bkv",
            /* CMWnd_P3EnclaveLogo: the two Enclave logo movies */
            "Sbz1/Videos/Gui_Logo_01.bkv",
            "Sbz1/Videos/Gui_Logo_02.bkv",
            /* main-menu backdrop clip (CG menu "MENU") */
            "Sbz1/Videos/Gui_MainA01.bkv",
    };
    /** Hard cap on the whole splash: a broken movie can never block the engine. */
    private static final long SPLASH_HARD_CAP_MS = 240000L;
    /** How long the splash waits for the .bkv pre-push before starting anyway. */
    private static final long SPLASH_PREP_CAP_MS = 10000L;
    /** Drive nativeFrame() at ~60 Hz (the decoder runs at the movie's own fps). */
    private static final long SPLASH_FRAME_MS = 16L;
    /**
     * After a splash that really showed video, keep the last intro frame on
     * screen instead of painting the checkerboard smoke test when the engine
     * fails to start -- the real frame is the better picture, and the GLES path
     * has already been proven by the movies.  The smoke test still runs when no
     * video was shown (missing .bkv, no EGL context, splash disabled).
     */
    private static final boolean SPLASH_KEEP_LAST_FRAME = true;

    /** True while the splash owns the UI thread's movie loop. */
    private boolean splashActive;
    /** True once the splash is over (finished, aborted or disabled). */
    private boolean menuShown;
    private View menuView;

    // ----------------------------------------------------------- touch gamepad
    /**
     * On-screen gamepad overlay (TouchGamepad.java) — the ONLY game input.
     *
     * <p>The old tap = ENTER / swipe = arrows scheme and the raw-touch virtual
     * mouse are gone: touches outside the overlay (when it is hidden with PAD)
     * do nothing in the engine.  The Java port menu and the small PAD button
     * are ordinary Android views and still take taps.
     *
     * <p>The pad is shown as soon as the engine starts, in BOTH paths (port
     * menu and the retail front end).  Its mode follows the engine state:
     * <ul>
     *   <li><b>menu</b> (retail intro / front end, before a world is rendered;
     *       {@code gameplayInput == false}): d-pad defaults to the ARROW keys
     *       (P3Wnd is keyboard/D-pad driven) and ENTER is a normal click;</li>
     *   <li><b>gameplay</b> ({@code gameplayInput == true}): d-pad defaults to
     *       W/A/S/D and ENTER requires a ~300 ms hold, because a short ENTER
     *       opens the engine chat (cl_messagemode) and freezes the renderer.</li>
     * </ul>
     * The port-menu path enters gameplay immediately after Start; the retail
     * path polls {@link EnclaveInput#worldStarted()} every
     * {@link #GAMEPLAY_POLL_MS} and switches when the first world frame is
     * rendered (the retail intro/menu never reaches the MXR render chain).
     * The WASD/ARROWS pill still switches the d-pad manually (e.g. arrow
     * navigation inside the in-game ESC menu).  PAD hides the overlay and
     * leaves a small PAD button in the top-left corner to bring it back.
     *
     * <p>ON by default; {@code SREC_GAMEPAD=0} or the marker file
     * {@code srec_gamepad_off} disables it.
     */
    private static final boolean GAMEPAD_DEFAULT_ON = true;
    /** Resolved in onCreate (see {@link #detectGamepad()}). */
    private boolean gamepadEnabled;
    /** True while the overlay is visible (and consuming touches). */
    private boolean gamepadVisible;
    private TouchGamepad gamepadView;
    /** Small top-left "PAD" button: shown while the overlay is hidden. */
    private View gamepadShowButton;
    /**
     * True while the engine is in gameplay (a world is rendered): the overlay
     * is in gameplay mode (WASD d-pad, ENTER = 300 ms hold).  The port-menu
     * path sets it in {@link #startGameWhenReady()} (the level starts
     * directly); the retail path sets it from {@link #gameplayPoll} when
     * {@link EnclaveInput#worldStarted()} flips.
     */
    private volatile boolean gameplayInput;
    /** Poll interval for {@link EnclaveInput#worldStarted()} (retail menu -> world). */
    private static final long GAMEPLAY_POLL_MS = 300L;
    private boolean worldStartedWarned;
    /** Set once {@link EnclaveInput#worldStarted()} returned true (a world frame was rendered). */
    private volatile boolean worldObserved;
    /**
     * UI-thread poll: waits for the first rendered world frame
     * ({@link EnclaveInput#worldStarted()}).  In the retail path it switches
     * the overlay from menu mode (ARROWS + ENTER click) to gameplay mode
     * (WASD + ENTER hold); on the port-menu path the overlay is already in
     * gameplay mode and the poll only logs the confirmation.  Stops once the
     * world is seen (or the activity is destroyed).
     */
    private final Runnable gameplayPoll = new Runnable() {
        @Override
        public void run() {
            if (destroyed || gamepadView == null) {
                return;
            }
            if (!worldObserved) {
                boolean started = false;
                try {
                    started = EnclaveInput.worldStarted();
                } catch (Throwable t) {
                    if (!worldStartedWarned) {
                        worldStartedWarned = true;
                        Log.w(TAG, "pad: worldStarted unavailable (" + t
                                + "); staying in menu mode");
                    }
                }
                if (started) {
                    worldObserved = true;
                    if (!gameplayInput) {
                        gameplayInput = true;
                        gamepadView.setGameplayMode(true);
                        Log.i(TAG, "pad: world frame rendered -> GAMEPLAY mode "
                                + "(d-pad WASD, ENTER hold " + TouchGamepad.ENTER_HOLD_MS + " ms)");
                    } else {
                        Log.i(TAG, "pad: worldStarted=1 confirmed (already in GAMEPLAY mode)");
                    }
                }
            }
            if (!worldObserved && !destroyed) {
                ui.postDelayed(this, GAMEPLAY_POLL_MS);
            }
        }
    };

    // ------------------------------------------------------------- port menu
    /** SharedPreferences file that remembers the last campaign/level choice. */
    private static final String MENU_PREFS = "enclave_menu";
    private static final String PREF_CAMPAIGN = "campaign";
    private static final String PREF_LEVEL = "level";
    /** Catalog read from the shipped game data when New Game is pressed. */
    private List<LevelCatalog.Campaign> menuCatalog;
    /** Campaign and level currently selected in the menu. */
    private LevelCatalog.Campaign menuCampaign;
    private LevelCatalog.Level menuLevel;
    /**
     * World name handed to the guest start lever, e.g. "Iellon_Dungeon".
     * Null keeps the runtime's built-in default (`map "csd08"`).  Volatile:
     * the game thread reads it right before EnclaveNative.start().
     */
    private volatile String startWorld;
    /** Which menu screen is up: 0 none, 1 main, 2 campaign list, 3 level list. */
    private int menuScreen;

    private boolean splashDone;
    /** True once splashBeginMovies() ran (guards the prep-timeout path). */
    private boolean splashMoviesStarted;
    /** True once at least one movie was decoded and presented on screen. */
    private boolean splashPresentedFrames;
    /**
     * Set when a game-data patch was started, so the game thread never opens a
     * second connection to the patch server.  Volatile: the splash-prep thread
     * sets it.
     */
    private volatile boolean patchAttempted;
    /** Root the splash reads the movies from (same root the engine gets). */
    private String splashRoot;
    private int splashIndex;
    private long splashDeadline;
    private long splashMovieStartMs;
    private String splashMovieName = "";
    private int splashMovieFrames;

    private SurfaceView surfaceView;
    private SurfaceHolder holder;

    /** Set once a Surface exists; guarded by {@code this}. */
    private boolean surfaceReady;
    /** Set once the game thread has been launched; guarded by {@code this}. */
    private boolean gameStarted;
    /** Set when the activity is going away, so late callbacks do nothing. */
    private volatile boolean destroyed;

    private Thread gameThread;
    private final Handler ui = new Handler(Looper.getMainLooper());
    /** Timestamp of the previous BACK press, for the exit confirmation. */
    private long lastBackMs;

    // ------------------------------------------------------------------ setup

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        Log.i(TAG, "onCreate: package=" + getPackageName());

        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);

        surfaceView = new SurfaceView(this);
        surfaceView.setFocusable(true);
        surfaceView.setFocusableInTouchMode(true);
        surfaceView.setKeepScreenOn(true);
        holder = surfaceView.getHolder();
        holder.addCallback(this);
        setContentView(surfaceView);

        // The game needs the whole screen and its own input focus.
        surfaceView.requestFocus();
        applyFullscreen();
        logDataPlan();
        detectGamepad();
        applyInputSwitches();
        detectRetailFrontEnd();
        installCaptureDir();
        logMenuPrefs();
    }

    /**
     * Hands the framebuffer-capture diagnostic the app's private files
     * directory ({@code docs/evidence/fb_capture.md}).
     *
     * <p>The capture itself lives in the GL/EGL layer
     * ({@code gles/src/gl_device_gles.c}): at presents 60/120/180 and then every
     * 300 it reads the EGL default framebuffer just before {@code
     * eglSwapBuffers}, logs one summary line and writes
     * {@code fb_<n>.png} + {@code fb_<n>.ppm}. This build has it on by default
     * because it is the diagnostic for "the engine draws but the screen stays
     * grey"; a marker file {@code srec_fb_off} in this directory (or
     * {@code SREC_FB_DUMP=0}) turns it off, {@code srec_fb_dump} forces it on.
     * Pull the captures with
     * {@code adb exec-out run-as org.enclave.port cat files/fb_60.png > fb_60.png}.
     */
    private void installCaptureDir() {
        try {
            String dir = getFilesDir().getAbsolutePath();
            EnclaveNative.setCaptureDir(dir);
            Log.i(TAG, "fb-capture: files dir " + dir);
        } catch (Throwable t) {
            Log.e(TAG, "fb-capture: setCaptureDir failed", t);
        }
    }

    /**
     * Resolves the native DirectInput-mouse-axes switch and pushes it down.
     * The on-screen gamepad's look zone sends relative {@code EV_MOUSE_MOVE}
     * deltas through {@code win32_dinput_mouse_position()}, which only works
     * when the touch-axes switch is ON, so the switch is forced ON whenever the
     * gamepad is enabled.  The {@code SREC_INPUT_TOUCH} env var / marker file
     * {@code srec_input_touch} stays as an override for the (disabled) gamepad
     * case.  Raw touches no longer feed the engine at all (the old
     * tap = ENTER / swipe = arrows scheme was removed).
     */
    private void applyInputSwitches() {
        boolean enabled = false;
        String why = "no SREC_INPUT_TOUCH";
        try {
            String env = System.getenv("SREC_INPUT_TOUCH");
            if (env != null && env.length() > 0 && !"0".equals(env)) {
                enabled = true;
                why = "SREC_INPUT_TOUCH=" + env;
            }
        } catch (Throwable t) {
            Log.i(TAG, "input: System.getenv unavailable: " + t);
        }
        if (!enabled) {
            File[] markers = new File[] {
                    new File(getFilesDir(), "srec_input_touch"),
                    new File(gameRootCandidates()[0], "srec_input_touch"),
            };
            for (File f : markers) {
                if (f.isFile()) {
                    enabled = true;
                    why = "marker " + f.getAbsolutePath();
                    break;
                }
            }
        }
        // The gamepad's look zone needs the DirectInput mouse axes even
        // without the srec_input_touch marker, so the overlay forces it on.
        final boolean axesOn = enabled || gamepadEnabled;
        String axesWhy = enabled ? why
                : (gamepadEnabled ? "gamepad overlay (look needs DirectInput mouse axes)"
                                  : why);
        try {
            EnclaveInput.setTouchEnabled(axesOn);
            Log.i(TAG, "input: DirectInput mouse axes "
                    + (axesOn ? "ON" : "off") + " (" + axesWhy + ")");
        } catch (Throwable t) {
            Log.e(TAG, "input: setTouchEnabled failed: " + t);
        }
    }

    /**
     * Resolves the on-screen gamepad switch (default ON).
     *
     * <p>Runtime levers, same style as the other switches:
     * <ol>
     *   <li>environment variable {@code SREC_GAMEPAD}: "0" disables, any other
     *       non-empty value enables;</li>
     *   <li>marker file {@code srec_gamepad_off} in the app's files directory
     *       disables it (e.g. {@code adb shell run-as org.enclave.port touch
     *       files/srec_gamepad_off}); restart the app after changing it.</li>
     * </ol>
     */
    private void detectGamepad() {
        boolean on = GAMEPAD_DEFAULT_ON;
        String why = GAMEPAD_DEFAULT_ON ? "compiled default on" : "default off";
        try {
            String env = System.getenv("SREC_GAMEPAD");
            if (env != null && env.length() > 0) {
                on = !"0".equals(env);
                why = "SREC_GAMEPAD=" + env;
            }
        } catch (Throwable t) {
            Log.i(TAG, "pad: System.getenv unavailable: " + t);
        }
        File off = new File(getFilesDir(), "srec_gamepad_off");
        if (off.isFile()) {
            on = false;
            why = "marker " + off.getAbsolutePath();
        }
        gamepadEnabled = on;
        Log.i(TAG, "pad: gamepad overlay " + (on ? "ON" : "off") + " (" + why + ")");
    }

    /**
     * Resolves the retail front-end switch (default off).
     *
     * <p>Same runtime lever as the input switches, so a device run can be
     * switched without rebuilding the APK:
     * <ol>
     *   <li>environment variable {@code SREC_RETAIL_MENU} (any value except
     *       "0"/empty turns it on; the host harness can export it), then</li>
     *   <li>marker file {@code srec_retail_menu} in the app's files directory
     *       or beside the game data (e.g.
     *       {@code adb shell run-as org.enclave.port touch files/srec_retail_menu},
     *       or the same file pushed/patched into the game root).</li>
     * </ol>
     * The marker is read once in {@code onCreate}; restart the app after
     * changing it.  A log line records the resolved value and why.
     */
    private void detectRetailFrontEnd() {
        boolean on = RETAIL_FRONT_END_DEFAULT;
        String why = RETAIL_FRONT_END_DEFAULT ? "compiled default on"
                                             : "default off, no SREC_RETAIL_MENU";
        try {
            String env = System.getenv("SREC_RETAIL_MENU");
            if (env != null && env.length() > 0 && !"0".equals(env)) {
                on = true;
                why = "SREC_RETAIL_MENU=" + env;
            }
        } catch (Throwable t) {
            Log.i(TAG, "menu: retail: System.getenv unavailable: " + t);
        }
        if (!on) {
            File[] markers = new File[] {
                    new File(getFilesDir(), "srec_retail_menu"),
                    new File(gameRootCandidates()[0], "srec_retail_menu"),
            };
            for (File f : markers) {
                if (f.isFile()) {
                    on = true;
                    why = "marker " + f.getAbsolutePath();
                    break;
                }
            }
        }
        retailFrontEnd = on;
        Log.i(TAG, "menu: retail front-end=" + (on ? 1 : 0) + " (" + why + ")");
        if (on) {
            Log.i(TAG, "menu: retail front-end=1: port menu suppressed; "
                    + "the engine's own front end is the UI");
        }
    }

    /** Logs, and complains loudly about, every path the game data may live in. */
    private void logDataPlan() {
        boolean allFiles = false;
        try {
            // API 30+: true once MANAGE_EXTERNAL_STORAGE is granted (dev builds:
            // adb shell appops set org.enclave.port MANAGE_EXTERNAL_STORAGE allow).
            // Without it the app cannot even stat shell-pushed files in its own
            // external Android/data directory (measured 2026-11-28).
            allFiles = android.os.Environment.isExternalStorageManager();
        } catch (Throwable t) {
            Log.i(TAG, "isExternalStorageManager() unavailable: " + t);
        }
        Log.i(TAG, "all-files access (MANAGE_EXTERNAL_STORAGE): " + allFiles);
        File[] candidates = gameRootCandidates();
        for (File f : candidates) {
            File exe = new File(f, "Enclave.exe");
            int firstByte;
            try (java.io.FileInputStream in = new java.io.FileInputStream(exe)) {
                firstByte = in.read();
            } catch (Throwable t) {
                firstByte = -2;
            }
            Log.i(TAG, "game data candidate: " + f.getAbsolutePath()
                    + (hasGameData(f) ? "  [present]" : "  [missing]")
                    + "  dirExists=" + f.exists()
                    + " exeExists=" + exe.exists()
                    + " exeIsFile=" + exe.isFile()
                    + " exeCanRead=" + exe.canRead()
                    + " exeLen=" + exe.length()
                    + " exeFirstByte=" + firstByte);
        }
    }

    private File[] gameRootCandidates() {
        File ext = getExternalFilesDir(null);   // .../Android/data/org.enclave.port/files
        File[] all = new File[] {
                ext != null ? new File(ext, GAME_DIR) : null,
                new File(getFilesDir(), GAME_DIR),
        };
        return all[0] != null ? all : new File[] { all[1] };
    }

    private static boolean hasGameData(File root) {
        return root != null && new File(root, "Enclave.exe").isFile();
    }

    /**
     * Development-only data repair.  `adb push` cannot write app-private storage
     * and `run-as` is denied on this device, so when the PC offers bytes on the
     * forwarded loopback port (port/work/serve_patch.py + `adb forward tcp:8765
     * tcp:8765`) the app writes them into its own copy before the engine starts.
     * Wire format: int32 magic 'PATH', int64 offset, int64 length, raw bytes.
     * No server reachable = no-op (a normal run).
     */
    private void patchGameData(String root) {
        final int MAGIC = 0x48544150;   /* 'PATH' little-endian */
        java.net.Socket s = new java.net.Socket();
        try {
            s.connect(new java.net.InetSocketAddress("127.0.0.1", 8765), 500);
            /* Bound every read as well: a PC that dies mid-record must not pin
             * this thread -- and, now that the splash pre-pushes the movies, the
             * engine start -- forever. */
            s.setSoTimeout(15000);
            java.io.DataInputStream in =
                    new java.io.DataInputStream(new java.io.BufferedInputStream(
                            s.getInputStream(), 1 << 20));
            /* Repeat until the server closes the connection or sends 'DONE'.  Each
             * record is: 'PATH', int64 offset, int64 length, int32 pathLen, path
             * bytes (UTF-8), then length raw bytes.  The path is relative to the
             * game root, so one connection can repair several files (the texture
             * cache tail and the transcoded .bkv movies, for example). */
            while (true) {
                byte[] hdr = new byte[4];
                try {
                    in.readFully(hdr);
                } catch (java.io.EOFException eof) {
                    break;
                }
                if (hdr[0] == 'D' && hdr[1] == 'O' && hdr[2] == 'N' && hdr[3] == 'E') {
                    break;
                }
                if (hdr[0] != 'P' || hdr[1] != 'A' || hdr[2] != 'T' || hdr[3] != 'H') {
                    Log.w(TAG, "patch: bad header " + hdr[0] + "," + hdr[1] + ","
                            + hdr[2] + "," + hdr[3]);
                    break;
                }
                long off = in.readLong();
                long len = in.readLong();
                int plen = in.readInt();
                if (len <= 0 || off < 0 || plen <= 0 || plen > 1024) {
                    Log.w(TAG, "patch: bad record off=" + off + " len=" + len
                            + " pathLen=" + plen);
                    break;
                }
                byte[] pb = new byte[plen];
                in.readFully(pb);
                String rel = new String(pb, "UTF-8");
                File target = new File(new File(root), rel);
                File parent = target.getParentFile();
                if (parent != null) parent.mkdirs();
                Log.i(TAG, "patch: writing " + len + " bytes at " + off + " to "
                        + target);
                try (java.io.RandomAccessFile raf =
                             new java.io.RandomAccessFile(target, "rw")) {
                    raf.seek(off);
                    byte[] buf = new byte[1 << 20];
                    long left = len;
                    long t0 = System.currentTimeMillis();
                    while (left > 0) {
                        int n = in.read(buf, 0, (int) Math.min(buf.length, left));
                        if (n <= 0) break;
                        raf.write(buf, 0, n);
                        left -= n;
                    }
                    raf.getFD().sync();
                    Log.i(TAG, "patch: done, " + (len - left) + " bytes in "
                            + (System.currentTimeMillis() - t0) + " ms, left=" + left);
                }
            }
            s.close();
        } catch (Throwable t) {
            /* No server (normal run), or the transfer failed: keep going, the
             * engine will report its own error if the data is still wrong. */
            Log.i(TAG, "patch: no patch applied (" + t + ")");
            try {
                s.close();
            } catch (Throwable ignored) {
            }
        }
    }

    /**
     * Picks the asset root handed to {@code EnclaveNative.start()}.
     *
     * <p>{@code tools/push_data.py} pushes to the app's <em>external</em> files
     * dir (no permission needed, visible over MTP), so that copy wins when it
     * is populated. If it is not, the internal {@code filesDir/game} path is
     * used -- that is the path hard-coded by the port specification and it is
     * what {@code start(filesDir + "/game")} resolves to on a device whose
     * external storage is unavailable.
     */
    private String resolveGameRoot() {
        for (File candidate : gameRootCandidates()) {
            if (hasGameData(candidate)) {
                return candidate.getAbsolutePath();
            }
        }
        return new File(getFilesDir(), GAME_DIR).getAbsolutePath();
    }

    /**
     * Diagnostic mode, started with
     * `adb shell am start -n org.enclave.port/.MainActivity --es mode render_test`:
     * draws the graphics smoke test for a few seconds so a screenshot proves the
     * GLES 3.0 path on this device, no matter how far the engine's start-up got.
     */
    private void runRenderTest(final int seconds) {
        Log.i(TAG, "render test: " + seconds + "s");
        final int batchFrames = 12;                 // ~0.2 s per UI callback
        final int batches = Math.max(1, seconds * 5);
        runOnUiThread(new Runnable() {
            private int done;

            @Override public void run() {
                boolean ok = EnclaveNative.renderTestFrames(batchFrames);
                if (!ok) {
                    Log.w(TAG, "render test: no EGL surface yet");
                    return;
                }
                if (++done < batches) {
                    // return to the message loop so the system never sees an ANR
                    surfaceView.postDelayed(this, 16);
                } else {
                    Log.i(TAG, "render test finished: " + done + " batches");
                }
            }
        });
    }

    // -------------------------------------------------------- surface callbacks

    @Override
    public void surfaceCreated(SurfaceHolder h) {
        Log.i(TAG, "surfaceCreated");
        attachSurface(h.getSurface());
    }

    @Override
    public void surfaceChanged(SurfaceHolder h, int format, int width, int height) {
        Log.i(TAG, "surfaceChanged " + width + "x" + height);
        if ("render_test".equals(getIntent().getStringExtra("mode"))
                && !renderTestStarted) {
            renderTestStarted = true;
            runRenderTest(30);
        }
        // Some devices (and every rotation, which landscape-only mode avoids)
        // deliver changed before created. Re-attach only when EGL is not up yet.
        if (!EnclaveSurface.nativeIsReady()) {
            attachSurface(h.getSurface());
        }
    }

    @Override
    public void surfaceDestroyed(SurfaceHolder h) {
        // The platform frees the window as soon as this returns, so EGL must be
        // gone by then. render_gles.c does eglMakeCurrent(NO_SURFACE) first.
        surfaceReady = false;
        if (splashActive) {
            /* The surface the video draws into is going away: stop the movie
             * and let the next surface (or onResume) start the engine. */
            Log.i(TAG, "surfaceDestroyed during splash: aborting the splash");
            synchronized (this) {
                splashActive = false;
                splashDone = true;
            }
            stopVideo();
        }
        try {
            EnclaveSurface.nativeSurfaceDestroyed();
        } catch (Throwable t) {
            Log.e(TAG, "nativeSurfaceDestroyed failed", t);
        }
        Log.i(TAG, "surfaceDestroyed");
    }

    private void attachSurface(Surface surface) {
        if (surface == null || !surface.isValid()) {
            Log.w(TAG, "attachSurface: invalid surface");
            return;
        }
        try {
            EnclaveSurface.nativeSurfaceCreated(surface);
        } catch (Throwable t) {
            Log.e(TAG, "nativeSurfaceCreated failed", t);
            return;
        }
        surfaceReady = true;
        onSurfaceReady();
    }

    // ----------------------------------------------------------------- splash

    /**
     * Runs once per usable surface, before the engine: the intro movies, then
     * the engine.  Keeping the engine start on the far side of this call is what
     * lets the video own the EGL context cleanly (see EnclaveVideo).
     */
    private void onSurfaceReady() {
        /* The render_test diagnostic draws on the same surface from this thread;
         * keep it exclusive so the smoke test stays a clean measurement. */
        final boolean renderTest =
                "render_test".equals(getIntent().getStringExtra("mode"));
        if (SPLASH_ENABLED && !retailFrontEnd && !renderTest && !splashDone
                && !splashActive) {
            startSplash();
        } else if (!splashActive) {
            startGameWhenReady();
        }
    }

    /** Starts the intro phase: pre-push the .bkv sidecars, then play in order. */
    private void startSplash() {
        synchronized (this) {
            if (splashActive || splashDone || destroyed) {
                return;
            }
            splashActive = true;
        }
        splashRoot = resolveGameRoot();
        splashDeadline = SystemClock.uptimeMillis() + SPLASH_HARD_CAP_MS;
        Log.i(TAG, "splash: begin root=" + splashRoot + " movies="
                + SPLASH_MOVIES.length + " cap=" + SPLASH_HARD_CAP_MS + "ms");

        /* The .bkv files arrive through patchGameData(), which is blocking
         * socket I/O, so it runs on its own thread: the UI thread is free for
         * the movie loop, and a PC that is not serving never delays the engine
         * (connect fails in <= 500 ms). */
        patchAttempted = true;
        Thread prep = new Thread(null, new Runnable() {
            @Override
            public void run() {
                try {
                    patchGameData(splashRoot);
                } catch (Throwable t) {
                    Log.w(TAG, "splash: data prep failed: " + t);
                } finally {
                    ui.post(new Runnable() {
                        @Override
                        public void run() {
                            splashBeginMovies();
                        }
                    });
                }
            }
        }, "splash-prep", 256L * 1024 * 1024);
        prep.setDaemon(true);
        prep.start();

        /* A stalled transfer must not hold the splash hostage. */
        ui.postDelayed(new Runnable() {
            @Override
            public void run() {
                if (splashActive && !splashMoviesStarted) {
                    Log.w(TAG, "splash: data prep still running after "
                            + SPLASH_PREP_CAP_MS + " ms, starting the movies");
                    splashBeginMovies();
                }
            }
        }, SPLASH_PREP_CAP_MS);
    }

    /** UI thread: starts the first movie (once). */
    private void splashBeginMovies() {
        if (splashMoviesStarted || !splashActive || destroyed) {
            return;
        }
        splashMoviesStarted = true;
        splashIndex = 0;
        splashPlayNext();
    }

    /** UI thread: opens the next movie, or ends the splash. */
    private void splashPlayNext() {
        if (destroyed || !splashActive) {
            return;
        }
        if (SystemClock.uptimeMillis() >= splashDeadline) {
            Log.w(TAG, "splash: hard cap reached, ending the splash");
            finishSplash();
            return;
        }
        if (splashIndex >= SPLASH_MOVIES.length) {
            finishSplash();
            return;
        }
        final String rel = SPLASH_MOVIES[splashIndex++];
        final File movie = new File(splashRoot, rel);
        int frames;
        try {
            frames = EnclaveVideo.nativePlay(movie.getAbsolutePath(), false);
        } catch (Throwable t) {
            Log.w(TAG, "splash: nativePlay failed for " + rel + ": " + t);
            frames = -1;
        }
        splashMovieName = movie.getName();
        splashMovieFrames = frames;
        Log.i(TAG, "splash: playing " + splashMovieName + " frames=" + frames);
        if (frames < 0) {
            if (frames == -2) {
                /* No EGL context on this thread: video can never appear here.
                 * Say so and go straight to the engine rather than decoding
                 * three movies into nothing. */
                Log.w(TAG, "splash: the UI thread does not own the EGL context, "
                        + "skipping the rest of the splash");
                finishSplash();
                return;
            }
            Log.w(TAG, "splash: cannot open " + movie.getAbsolutePath()
                    + ", skipping");
            splashPlayNext();
            return;
        }
        splashMovieStartMs = SystemClock.uptimeMillis();
        ui.post(splashTick);
    }

    /**
     * UI thread: pumps one movie frame.  Decoding happens on the player's worker
     * thread; only the draw runs here, where the EGL context is current.
     */
    private final Runnable splashTick = new Runnable() {
        @Override
        public void run() {
            if (destroyed || !splashActive) {
                return;
            }
            if (SystemClock.uptimeMillis() >= splashDeadline) {
                Log.w(TAG, "splash: hard cap reached during " + splashMovieName);
                finishSplash();
                return;
            }
            int status;
            try {
                status = EnclaveVideo.nativeFrame();
            } catch (Throwable t) {
                Log.e(TAG, "splash: nativeFrame failed", t);
                status = -1;
            }
            if (status > 0) {
                ui.postDelayed(this, SPLASH_FRAME_MS);
                return;
            }
            long ms = SystemClock.uptimeMillis() - splashMovieStartMs;
            Log.i(TAG, "splash: " + splashMovieName + " done in " + ms + " ms"
                    + " frames=" + splashMovieFrames + " status=" + status);
            if (status == 0) {
                splashPresentedFrames = true;
            }
            stopVideo();
            splashPlayNext();
        }
    };

    /** Stops the movie and hands the EGL context back; safe to call twice. */
    private void stopVideo() {
        try {
            EnclaveVideo.nativeStop();
        } catch (Throwable t) {
            Log.w(TAG, "splash: nativeStop failed: " + t);
        }
    }

    // ------------------------------------------------------------- port menu

    /**
     * Port-side main menu shown after the intro movies: a dark screen with the
     * retail-style flow "New Game" -> campaign -> level -> Start, plus "Exit".
     * The engine's internal menu is unreachable in this binary, so the port
     * provides the front end and hands the chosen world to the guest.
     */
    private void showMainMenu() {
        runOnUiThread(new Runnable() {
            @Override
            public void run() {
                if (retailFrontEnd) {
                    /* Safety net: the port menu must never cover the engine's
                     * own front end in retail mode. */
                    Log.i(TAG, "menu: port menu suppressed (retail front-end=1)");
                    return;
                }
                if (destroyed || menuShown) {
                    return;
                }
                menuShown = true;
                menuScreen = 1;
                setMenuScreen(buildMainScreen());
                Log.i(TAG, "menu: shown");
            }
        });
    }

    /** Logs the remembered choice so a fresh launch shows what will be preselected. */
    private void logMenuPrefs() {
        android.content.SharedPreferences p =
                getSharedPreferences(MENU_PREFS, MODE_PRIVATE);
        Log.i(TAG, "menu: prefs campaign=" + p.getString(PREF_CAMPAIGN, "(none)")
                + " level=" + p.getString(PREF_LEVEL, "(none)"));
    }

    /** Empty screen with the port menu's look: dark, centred column. */
    private LinearLayout newMenuScreen(String title, String subtitle) {
        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        root.setGravity(android.view.Gravity.CENTER);
        /* Semi-transparent: the splash keeps its last movie frame on the
         * surface, so the retail menu art stays visible behind the buttons. */
        root.setBackgroundColor(0xCC05080D);
        /* Swallow stray taps so they do not reach the (not yet started) game. */
        root.setClickable(true);

        TextView t = new TextView(this);
        t.setText(title);
        t.setTextColor(0xFFE7D9A8);
        t.setTextSize(40f);
        t.setGravity(android.view.Gravity.CENTER);
        root.addView(t);

        TextView s = new TextView(this);
        s.setText(subtitle);
        s.setTextColor(0xFF6E7A8A);
        s.setTextSize(14f);
        s.setGravity(android.view.Gravity.CENTER);
        s.setPadding(0, 6, 0, 28);
        root.addView(s);
        return root;
    }

    /** Adds one wide menu button to a screen. */
    private Button menuButton(LinearLayout parent, String text,
                              View.OnClickListener l) {
        Button b = new Button(this);
        b.setText(text);
        b.setOnClickListener(l);
        parent.addView(b, new LinearLayout.LayoutParams(520,
                LinearLayout.LayoutParams.WRAP_CONTENT));
        return b;
    }

    /** Replaces the visible port menu with {@code content} (UI thread only). */
    private void setMenuScreen(View content) {
        dismissMainMenu();
        menuView = content;
        addContentView(content, new android.view.ViewGroup.LayoutParams(
                android.view.ViewGroup.LayoutParams.MATCH_PARENT,
                android.view.ViewGroup.LayoutParams.MATCH_PARENT));
    }

    private View buildMainScreen() {
        LinearLayout root = newMenuScreen("ENCLAVE", "port menu");
        menuButton(root, "New Game", new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                menuNewGame();
            }
        });
        menuButton(root, "Exit", new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                Log.i(TAG, "menu: exit");
                finishAndRemoveTask();
            }
        });
        return root;
    }

    /** New Game: build/refresh the catalog from the shipped data, then ask for the campaign. */
    private void menuNewGame() {
        if (menuCatalog == null) {
            menuCatalog = LevelCatalog.load(new File(resolveGameRoot()));
            logMenuCatalog();
        }
        if (menuCatalog.isEmpty()) {
            Toast.makeText(this, "No campaign data found -- push the game data",
                    Toast.LENGTH_LONG).show();
            return;
        }
        menuScreen = 2;
        setMenuScreen(buildCampaignScreen());
    }

    /** Logs the derived catalog, so logcat proves which campaigns/levels exist. */
    private void logMenuCatalog() {
        if (menuCatalog == null) return;
        Log.i(TAG, "menu: catalog campaigns=" + menuCatalog.size());
        for (LevelCatalog.Campaign c : menuCatalog) {
            Log.i(TAG, "menu: campaign " + c.key + " \"" + c.name + "\" levels="
                    + c.levels.size());
            for (int i = 0; i < c.levels.size(); i++) {
                LevelCatalog.Level l = c.levels.get(i);
                Log.i(TAG, "menu: level " + (i + 1) + " campaign=" + c.key
                        + " id=" + l.id + " location=" + l.location
                        + " world=" + l.world);
            }
        }
    }

    private View buildCampaignScreen() {
        LinearLayout root = newMenuScreen("NEW GAME", "choose a campaign");
        for (final LevelCatalog.Campaign c : menuCatalog) {
            menuButton(root, c.name + " (" + c.levels.size() + " levels)",
                    new View.OnClickListener() {
                        @Override
                        public void onClick(View v) {
                            menuCampaign = c;
                            menuLevel = c.levels.get(0);
                            menuScreen = 3;
                            setMenuScreen(buildLevelScreen(c));
                        }
                    });
        }
        menuButton(root, "Back", new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                menuScreen = 1;
                setMenuScreen(buildMainScreen());
            }
        });
        return root;
    }

    /**
     * Level list for one campaign.  The remembered level of this campaign is
     * preselected; otherwise the first level is, exactly as the retail menu
     * preselects the first mission.
     */
    private View buildLevelScreen(final LevelCatalog.Campaign c) {
        LinearLayout root = newMenuScreen(c.name, "choose a level");

        android.content.SharedPreferences prefs =
                getSharedPreferences(MENU_PREFS, MODE_PRIVATE);
        String want = prefs.getString(PREF_LEVEL, null);
        /* Only honour the remembered level when it belongs to this campaign. */
        if (want != null && !campaignHasWorld(c, want)) want = null;

        ScrollView scroll = new ScrollView(this);
        RadioGroup group = new RadioGroup(this);
        group.setOrientation(RadioGroup.VERTICAL);
        int checkedId = -1;
        for (int i = 0; i < c.levels.size(); i++) {
            LevelCatalog.Level l = c.levels.get(i);
            RadioButton rb = new RadioButton(this);
            rb.setId(1000 + i);
            rb.setText((i + 1) + ". " + l.location + "  -  " + l.world);
            rb.setTextColor(0xFFE7D9A8);
            rb.setTextSize(18f);
            group.addView(rb);
            if (l.world.equals(want)) checkedId = 1000 + i;
        }
        if (checkedId < 0) checkedId = 1000;
        menuLevel = c.levels.get(checkedId - 1000);
        group.check(checkedId);

        final int firstId = 1000;
        group.setOnCheckedChangeListener(new RadioGroup.OnCheckedChangeListener() {
            @Override
            public void onCheckedChanged(RadioGroup g, int id) {
                int idx = id - firstId;
                if (idx >= 0 && idx < c.levels.size()) menuLevel = c.levels.get(idx);
            }
        });
        int h = getResources().getDisplayMetrics().heightPixels / 2;
        scroll.addView(group);
        root.addView(scroll, new LinearLayout.LayoutParams(560, h));

        LinearLayout row = new LinearLayout(this);
        row.setOrientation(LinearLayout.HORIZONTAL);
        row.setGravity(android.view.Gravity.CENTER);
        Button start = new Button(this);
        start.setText("Start");
        start.setOnClickListener(new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                menuStart();
            }
        });
        row.addView(start, new LinearLayout.LayoutParams(260,
                LinearLayout.LayoutParams.WRAP_CONTENT));
        Button back = new Button(this);
        back.setText("Back");
        back.setOnClickListener(new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                menuScreen = 2;
                setMenuScreen(buildCampaignScreen());
            }
        });
        row.addView(back, new LinearLayout.LayoutParams(260,
                LinearLayout.LayoutParams.WRAP_CONTENT));
        root.addView(row);
        return root;
    }

    private static boolean campaignHasWorld(LevelCatalog.Campaign c, String world) {
        for (LevelCatalog.Level l : c.levels) {
            if (l.world.equals(world)) return true;
        }
        return false;
    }

    /**
     * Start: remember the choice, hand the world to the guest start lever and
     * launch the engine.
     */
    private void menuStart() {
        final LevelCatalog.Campaign c = menuCampaign;
        final LevelCatalog.Level l = menuLevel;
        if (c == null || l == null) {
            Log.w(TAG, "menu: start without a campaign/level");
            return;
        }
        startWorld = l.world;
        android.content.SharedPreferences.Editor e =
                getSharedPreferences(MENU_PREFS, MODE_PRIVATE).edit();
        e.putString(PREF_CAMPAIGN, c.key);
        e.putString(PREF_LEVEL, l.world);
        e.apply();
        dismissMainMenu();
        menuScreen = 0;
        Log.i(TAG, "menu: new game campaign=" + c.key + " level=" + l.world);
        startGameWhenReady();
    }

    /** Hardware/keyboard BACK inside the menu: one screen up, never into the game. */
    private void menuBack() {
        if (menuScreen == 3 && menuCampaign != null) {
            menuScreen = 2;
            setMenuScreen(buildCampaignScreen());
        } else if (menuScreen == 2) {
            menuScreen = 1;
            setMenuScreen(buildMainScreen());
        } else {
            Toast.makeText(this, "Use Exit to quit", Toast.LENGTH_SHORT).show();
        }
    }

    private void dismissMainMenu() {
        final View v = menuView;
        menuView = null;
        if (v != null) {
            runOnUiThread(new Runnable() {
                @Override
                public void run() {
                    try {
                        ((android.view.ViewGroup) v.getParent()).removeView(v);
                    } catch (Throwable ignored) {
                        /* already detached */
                    }
                }
            });
        }
    }

    private void finishSplash() {
        synchronized (this) {
            if (!splashActive) {
                return;
            }
            splashActive = false;
            splashDone = true;
        }
        stopVideo();
        Log.i(TAG, "splash: done, video=" + (splashPresentedFrames ? "shown"
                : "not shown"));
        if (PORT_MENU_ENABLED && !retailFrontEnd) {
            Log.i(TAG, "splash: showing the port menu");
            showMainMenu();
            return;
        }
        if (retailFrontEnd) {
            /* The engine's own MENU screen is the UI: draw no Java overlay, so
             * it cannot cover the retail front end.  Double BACK still exits. */
            Log.i(TAG, "splash: retail front-end=1, no port menu; starting the "
                    + "engine and letting it build its own menu");
            Toast.makeText(MainActivity.this,
                    "Retail front-end mode: engine menu is the UI",
                    Toast.LENGTH_SHORT).show();
        }
        Log.i(TAG, "splash: starting engine");
        startGameWhenReady();
    }

    // ------------------------------------------------------------------- game

    /**
     * Launches the guest on a background thread, once, after the surface
     * exists. {@code EnclaveNative.start} does not return until the guest
     * halts, so it owns the thread for the life of the process.
     */
    private void startGameWhenReady() {
        final String root;
        synchronized (this) {
            if (gameStarted || destroyed) {
                return;
            }
            gameStarted = true;
            /* Port-menu path: the engine starts straight into the level, so
             * this is gameplay (WASD d-pad, ENTER = hold).  Retail front end:
             * the engine's own menu comes up first, so the overlay starts in
             * menu mode (ARROWS d-pad, ENTER = click) until the gameplayPoll
             * sees the first world frame (EnclaveInput.worldStarted()). */
            gameplayInput = !retailFrontEnd;
            root = resolveGameRoot();
        }

        if (!hasGameData(new File(root))) {
            reportMissingData(root);
        }

        gameThread = new Thread(null, new Runnable() {
            @Override
            public void run() {
                /* The splash prep already pushed the .bkv sidecars (and marks
                 * patchAttempted before it connects), so a second connection is
                 * never opened: a patch server that is still busy with the
                 * first one would otherwise stall the engine thread. */
                if (!patchAttempted) {
                    patchGameData(root);
                }
                /* Selection -> guest start lever.  Only the text of the first
                 * ExecuteString is replaced by the runtime, so this string is
                 * exactly what the engine compiles and runs:
                 *   retail front-end ON : cg_menu "MENU"      (bare: builds the
                 *                         engine's own menu screen; a `map`
                 *                         suffix stalls it, retail_menu.md s.4)
                 *   OFF + a chosen world: cg_menu "LOGO"; map "<world>"
                 *   OFF without a choice: leave the lever empty, the runtime
                 *                         keeps its built-in default. */
                final String world = startWorld;
                String script = null;
                if (retailFrontEnd) {
                    /* The engine's own boot script: initcampaign 1 creates the
                     * campaign world + CWClient_P3 (which registers gui_next
                     * and friends) and runs the full retail intro/menu itself.
                     * `cg_menu "MENU"` alone skipped that world, so the DONE
                     * script's `gui_next 11` never resolved (retail-agent,
                     * docs/evidence/retail_campaign_start.md). */
                    /* START_BINDINGS first: the engine's own option/bind
                     * registration is not reached on this path either (the
                     * retail boot calls option_update, but the console bind
                     * table was empty when probed; registering the binds is
                     * harmless and idempotent if the engine later re-applies
                     * its options). */
                    script = START_BINDINGS + "initcampaign 1";
                } else if (world != null && world.length() > 0) {
                    /* Build the menu first (CWFrontEnd_P3::Create needs a
                     * non-empty name), then close it via the engine's own
                     * deferred script after Create has run, so the loading
                     * logo does not sit in front of the rendered world. */
                    script = START_BINDINGS
                            + "cg_menu \"LOGO\"; map \"" + world
                            + "\"; deferredscript \"cg_menu \\\"\\\"\"";
                }
                Log.i(TAG, "menu: retail front-end=" + (retailFrontEnd ? 1 : 0)
                        + " script=" + (script == null ? "(runtime default)"
                                                       : "\"" + script + "\"")
                        + (retailFrontEnd
                                ? " (port level selection bypassed"
                                  + (world != null ? ", remembered=" + world : "")
                                  + ")"
                                : ""));
                if (script != null) {
                    try {
                        EnclaveNative.setStartScript(script);
                    } catch (Throwable t) {
                        Log.e(TAG, "menu: setStartScript failed", t);
                    }
                }
                Log.i(TAG, "game thread: EnclaveNative.start(\"" + root + "\")");
                boolean ok;
                try {
                    ok = EnclaveNative.start(root);
                } catch (Throwable t) {
                    Log.e(TAG, "EnclaveNative.start threw", t);
                    ok = false;
                }
                Log.i(TAG, "EnclaveNative.start returned " + ok);
                if (!ok) {
                    final String msg = "Enclave failed to start -- see logcat tag "
                            + TAG;
                    ui.post(new Runnable() {
                        @Override
                        public void run() {
                            Toast.makeText(MainActivity.this, msg,
                                    Toast.LENGTH_LONG).show();
                        }
                    });
                }
                // Tolerant mode: the guest stops during engine bring-up, which used
                // to leave a black screen.  Draw the renderer smoke test instead so
                // the device shows that the GLES path itself works.
                ui.post(new Runnable() {
                    @Override
                    public void run() {
                        if (SPLASH_KEEP_LAST_FRAME && splashPresentedFrames) {
                            // The intro already proved the GLES path with real
                            // frames; overwriting the last of them with the
                            // checkerboard would take the picture away again.
                            Log.i(TAG, "splash: keeping the last intro frame on "
                                    + "screen instead of the renderer smoke test");
                            return;
                        }
                        Log.i(TAG, "falling back to the renderer smoke test");
                        runRenderTest(60);
                    }
                });
            }
        }, "enclave-game", 64L * 1024 * 1024);
        if (Looper.myLooper() == Looper.getMainLooper()) {
            installGamepad();
        } else {
            ui.post(new Runnable() {
                @Override
                public void run() {
                    installGamepad();
                }
            });
        }
        gameThread.start();
    }

    /**
     * Adds the on-screen gamepad (full-screen TouchGamepad view) and the small
     * "PAD" button that brings it back, then shows the pad — in the retail
     * front end too: the gamepad is the only game input now.  Starts the
     * world-start poll for the retail path (menu mode -> gameplay mode).
     * UI thread; runs once when the engine is about to start.
     */
    private void installGamepad() {
        if (!gamepadEnabled || gamepadView != null || destroyed) {
            return;
        }
        try {
            gamepadView = new TouchGamepad(this, new TouchGamepad.Host() {
                @Override
                public void onGamepadHideRequested() {
                    showGamepad(false, false);
                }
            }, gameplayInput);
            addContentView(gamepadView, new FrameLayout.LayoutParams(
                    FrameLayout.LayoutParams.MATCH_PARENT,
                    FrameLayout.LayoutParams.MATCH_PARENT));
            gamepadView.setVisibility(View.GONE);

            TextView b = new TextView(this);
            b.setText("PAD");
            b.setTextColor(0xFFE7D9A8);
            b.setTextSize(16f);
            b.setPadding(30, 16, 30, 16);
            b.setBackgroundColor(0x99101820);
            b.setClickable(true);
            b.setOnClickListener(new View.OnClickListener() {
                @Override
                public void onClick(View v) {
                    showGamepad(true, false);
                }
            });
            FrameLayout.LayoutParams lp = new FrameLayout.LayoutParams(
                    FrameLayout.LayoutParams.WRAP_CONTENT,
                    FrameLayout.LayoutParams.WRAP_CONTENT);
            lp.gravity = android.view.Gravity.TOP | android.view.Gravity.LEFT;
            lp.leftMargin = 24;
            lp.topMargin = 24;
            addContentView(b, lp);
            b.setVisibility(View.GONE);
            gamepadShowButton = b;
            Log.i(TAG, "pad: overlay installed (retailFrontEnd="
                    + (retailFrontEnd ? 1 : 0) + ", gameplayInput="
                    + (gameplayInput ? 1 : 0) + ")");
        } catch (Throwable t) {
            Log.e(TAG, "pad: install failed", t);
            gamepadView = null;
            gamepadShowButton = null;
            return;
        }
        /* The pad is the only input: show it as soon as the engine starts, in
         * both the port-menu path and the retail front end. */
        showGamepad(true, true);
        /* Retail front end: the engine is in its menu; poll for the first
         * rendered world frame to switch MENU -> GAMEPLAY (ARROWS/click ->
         * WASD/hold-ENTER).  Port-menu path is already gameplay. */
        ui.removeCallbacks(gameplayPoll);
        ui.postDelayed(gameplayPoll, GAMEPLAY_POLL_MS);
    }

    /**
     * Shows or hides the on-screen gamepad.  Hiding releases every key/button
     * the overlay holds (no stuck movement, attack or toggles) and leaves the
     * small PAD button in the top-left corner to bring it back.
     */
    private void showGamepad(boolean show, boolean allowPrime) {
        if (gamepadView == null) {
            return;
        }
        gamepadVisible = show;
        if (show) {
            gamepadView.setVisibility(View.VISIBLE);
            if (gamepadShowButton != null) {
                gamepadShowButton.setVisibility(View.GONE);
            }
            /* The one-shot absolute prime is only for the install-time show
             * (engine starting, before DirectInput Acquire).  A later re-show
             * must not send an absolute jump; the relative look deltas
             * continue from the tracked position on their own. */
            gamepadView.onShown(allowPrime);
            Log.i(TAG, "pad: shown");
        } else {
            gamepadView.releaseAll();
            gamepadView.setVisibility(View.GONE);
            if (gamepadShowButton != null) {
                gamepadShowButton.setVisibility(View.VISIBLE);
            }
            Log.i(TAG, "pad: hidden");
        }
    }

    /**
     * Tells the player exactly which directory to populate. The port cannot
     * install 2 GB of assets itself, so this is the only recovery path.
     */
    private void reportMissingData(final String root) {
        final String external = gameRootCandidates()[0].getAbsolutePath();
        final String internal = new File(getFilesDir(), GAME_DIR).getAbsolutePath();
        final String msg = "Enclave game data missing!\n"
                + "Expected Enclave.exe in:\n"
                + external + "\n"
                + "(or " + internal + ")\n"
                + "Push it from the PC with port\\apk\\tools\\push_data.py";
        Log.e(TAG, "GAME DATA MISSING. Path tried: " + root);
        Log.e(TAG, "  populate " + external + " with Enclave.exe and Sbz1\\");
        Log.e(TAG, "  or       " + internal);
        ui.post(new Runnable() {
            @Override
            public void run() {
                Toast.makeText(MainActivity.this, msg, Toast.LENGTH_LONG).show();
            }
        });
    }

    // ------------------------------------------------------------------ input

    /*
     * Raw touches (Activity.onTouchEvent) are deliberately NOT overridden any
     * more: the old tap = ENTER / swipe = arrows scheme and the raw-touch
     * virtual mouse were removed (user decision).  Game input is the
     * on-screen gamepad only (TouchGamepad.java): touches on the overlay are
     * its buttons / stick / look zone; the Java port menu and the small PAD
     * button are ordinary views and still take taps.  While the overlay is
     * hidden, touches on the SurfaceView do nothing in the engine.
     */

    /**
     * Keys -- physical keyboard, gamepad, remote -- are forwarded with the raw
     * Android keycode; jni/input_android.c owns the Android-to-DirectInput
     * scancode table, so adding a key means touching one C table, not this
     * file.
     */
    @Override
    public boolean onKeyDown(int keyCode, KeyEvent event) {
        Log.i(TAG, "input: key down code=" + keyCode
                + " repeat=" + event.getRepeatCount());
        // Volume must keep working (the player needs it, and the guest has no
        // mixer yet); everything else goes to the game.
        if (keyCode == KeyEvent.KEYCODE_VOLUME_UP
                || keyCode == KeyEvent.KEYCODE_VOLUME_DOWN
                || keyCode == KeyEvent.KEYCODE_VOLUME_MUTE) {
            return super.onKeyDown(keyCode, event);
        }
        if (keyCode == KeyEvent.KEYCODE_BACK) {
            handleBack();
            return true;
        }
        EnclaveInput.pushEvent(EnclaveInput.EV_KEY_DOWN, keyCode,
                event.getRepeatCount(), event.getScanCode());
        return true;
    }

    @Override
    public boolean onKeyUp(int keyCode, KeyEvent event) {
        Log.i(TAG, "input: key up code=" + keyCode);
        // BACK already pushed its own DOWN+UP pair in handleBack().
        if (keyCode == KeyEvent.KEYCODE_BACK) {
            return true;
        }
        EnclaveInput.pushEvent(EnclaveInput.EV_KEY_UP, keyCode,
                event.getRepeatCount(), event.getScanCode());
        return true;
    }

    @Override
    public boolean onGenericMotionEvent(MotionEvent e) {
        // Analog gamepad sticks are not mapped yet (the guest reads DirectInput
        // axes through a joystick shim that does not exist). Report so the log
        // is not silent when a controller is used.
        if ((e.getSource() & android.view.InputDevice.SOURCE_JOYSTICK) != 0) {
            Log.v(TAG, "joystick axis event ignored (no DirectInput axis shim)");
        }
        return super.onGenericMotionEvent(e);
    }

    // -------------------------------------------------------------- lifecycle

    @Override
    protected void onResume() {
        super.onResume();
        destroyed = false;
        Log.i(TAG, "onResume");
        if (gameStarted) {
            EnclaveNative.setPaused(false);
            EnclaveInput.pushEvent(EnclaveInput.EV_RESUME, 0, 0, 0);
        }
        if (surfaceView != null) {
            surfaceView.requestFocus();
        }
    }

    @Override
    protected void onPause() {
        Log.i(TAG, "onPause");
        // Order matters: stop input first (releases every held key), then mark
        // the frame loop paused. The guest keeps running; it just idles.
        if (gamepadView != null) {
            gamepadView.releaseAll();
        }
        EnclaveInput.pushEvent(EnclaveInput.EV_PAUSE, 0, 0, 0);
        if (splashActive) {
            /* Nothing should keep decoding while we are not the visible app; the
             * next surface/resume path starts the engine. */
            Log.i(TAG, "onPause during splash: stopping the movie");
            synchronized (this) {
                splashActive = false;
                splashDone = true;
            }
            stopVideo();
        }
        if (gameStarted) {
            EnclaveNative.setPaused(true);
        }
        super.onPause();
    }

    @Override
    protected void onDestroy() {
        Log.i(TAG, "onDestroy");
        destroyed = true;
        ui.removeCallbacks(gameplayPoll);
        if (gamepadView != null) {
            gamepadView.releaseAll();
        }
        if (splashActive) {
            synchronized (this) {
                splashActive = false;
                splashDone = true;
            }
            stopVideo();
        }
        if (gameStarted) {
            EnclaveNative.setPaused(true);
        }
        if (holder != null) {
            holder.removeCallback(this);
        }
        super.onDestroy();
    }

    @Override
    public void onWindowFocusChanged(boolean hasFocus) {
        super.onWindowFocusChanged(hasFocus);
        // Losing focus never generates KEY_UP for keys held at that moment;
        // the pause path releases them, and this covers e.g. a notification
        // shade pull without an onPause.
        if (!hasFocus && gameStarted) {
            if (gamepadView != null) {
                gamepadView.releaseAll();
            }
            EnclaveNative.setPaused(true);
        } else if (hasFocus && gameStarted) {
            EnclaveNative.setPaused(false);
        }
    }

    /**
     * BACK must not close the game: the 2002 engine uses Escape for its menus,
     * and a mistap would otherwise kill an unsaved run. The first BACK opens
     * (or closes) the in-game menu; a second BACK within two seconds exits.
     */
    private void handleBack() {
        /* Inside the port menu BACK is navigation, not an exit request. */
        if (menuView != null && !gameStarted) {
            menuBack();
            return;
        }
        long now = android.os.SystemClock.uptimeMillis();
        if (now - lastBackMs <= 2000L) {
            finish();
            return;
        }
        lastBackMs = now;
        EnclaveInput.pushEvent(EnclaveInput.EV_KEY_DOWN, KeyEvent.KEYCODE_BACK, 0, 0);
        EnclaveInput.pushEvent(EnclaveInput.EV_KEY_UP, KeyEvent.KEYCODE_BACK, 0, 0);
        Toast.makeText(this, "Press BACK again to exit", Toast.LENGTH_SHORT).show();
    }

    /** Gesture navigation (Android 13+) delivers BACK here instead of onKeyDown. */
    @Override
    @SuppressWarnings("deprecation")
    public void onBackPressed() {
        handleBack();
    }

    /** Keeps the fullscreen, no-title look even if the theme is overridden. */
    private void applyFullscreen() {
        View decor = getWindow().getDecorView();
        decor.setSystemUiVisibility(
                View.SYSTEM_UI_FLAG_FULLSCREEN
                        | View.SYSTEM_UI_FLAG_HIDE_NAVIGATION
                        | View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY
                        | View.SYSTEM_UI_FLAG_LAYOUT_STABLE);
    }
}
