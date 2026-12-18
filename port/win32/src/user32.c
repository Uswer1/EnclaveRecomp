/* user32.c -- window, message and input plumbing.
 *
 * The shim owns a small window/class table and one message queue.  Anything
 * that actually has to *appear* on a screen is delegated to the platform
 * "display" interface declared in include/win32.h; the default implementation
 * at the top of this file is headless (it logs and fakes a screen), which is
 * what the host unit test and any offline run use.  The Android layer installs
 * its own ops with win32_set_display() and pushes input with
 * win32_post_input().
 *
 * Painting is a no-op: the renderer (RndrGL / RndrD3D8 ports) draws straight
 * into its own surface and never goes through GDI.
 */
#include "win32_internal.h"

/* ====================================================================== */
/* 1. Display abstraction + headless default                              */
/* ====================================================================== */
static const win32_display_ops g_headless_ops = {
  "headless",
  0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0
};

static const win32_display_ops *g_display = &g_headless_ops;
static void *g_display_user;

void win32_set_display(const win32_display_ops *ops, void *user) {
  g_display = ops ? ops : &g_headless_ops;
  g_display_user = user;
}
const win32_display_ops *win32_display(void) { return g_display; }
void *win32_display_user(void) { return g_display_user; }

/* ====================================================================== */
/* 2. Tables                                                              */
/* ====================================================================== */
#define WIN32_MAX_WINDOWS 64
#define WIN32_MAX_CLASSES 32
#define WIN32_MAX_TIMERS 16
#define WIN32_MSG_QUEUE 256
#define HWND_BASE 0x00000200u

typedef struct {
  int used;
  char name[64];
  uint32_t wndproc;
  uint32_t style;
  uint32_t hinstance;
  uint32_t hicon;
  uint32_t hcursor;
  uint32_t hbrush;
  uint32_t menu_name;
  int cb_cls;
  int cb_wnd;
} win32_class_t;

typedef struct {
  int used;
  uint32_t hwnd;
  int class_idx;
  char title[160];
  char class_name[64];
  int x, y, w, h;
  uint32_t style, ex_style;
  uint32_t wndproc;
  uint32_t userdata;
  uint32_t id;
  uint32_t hinstance;
  int visible;
  int invalidated;
} win32_window_t;

typedef struct {
  int used;
  uint32_t hwnd;
  uint32_t id;
  uint32_t elapse;
  uint32_t proc;
  uint64_t next_ms;
} win32_timer_t;

typedef struct {
  uint32_t hwnd;
  unsigned msg;
  uint32_t wparam;
  uint32_t lparam;
  uint32_t time;
  int x, y;
} win32_qmsg;

static win32_class_t g_classes[WIN32_MAX_CLASSES];
static win32_window_t g_windows[WIN32_MAX_WINDOWS];
static win32_timer_t g_timers[WIN32_MAX_TIMERS];
static win32_qmsg g_queue[WIN32_MSG_QUEUE];
static int g_queue_n;
static os_lock g_ui_lock;

static uint32_t g_focus_hwnd;
static uint32_t g_active_hwnd;
static uint32_t g_capture_hwnd;
static uint32_t g_foreground_hwnd;
static uint32_t g_cursor_handle;
static int g_cursor_show_count = 1;
static int g_quit_code;
static int g_quit_pending;
static int g_screen_w = 1280, g_screen_h = 720;

/* ---- window-size mapping (the "window-size shim") -----------------------
 * The engine's client area is its own window (1280x720: the shim reports
 * 1280x720 screen metrics, the engine creates its OpenGL window at that size
 * and renders a 1280x720 viewport).  The Android EGL surface is the
 * SurfaceView (2352x1080 on the TECNO LH7n), so drawing 1280x720 1:1 into it
 * puts the picture in the lower-left corner with black everywhere else.
 * The GL layer and the input layer share this mapping: uniform
 * aspect-preserving scale, centred (letterbox).  The host never sets a
 * surface size, so the mapping is the identity there. */
static int g_client_w = 1280, g_client_h = 720;  /* engine window (client) */
static int g_surface_w, g_surface_h;            /* EGL surface (Android)  */

void win32_set_surface_size(int w, int h) {
  g_surface_w = w;
  g_surface_h = h;
}
void win32_get_client_size(int *w, int *h) {
  if (w) *w = g_client_w;
  if (h) *h = g_client_h;
}
/* ---- host-only window-size tracing / overrides (task-13 widescreen) -----
 * The host harness is headless, so an aspect-ratio investigation has to be
 * numeric: which size the engine asks the window for, what the screen metrics
 * report, and where it resizes.
 *   SREC_WIN_SIZE_TRACE=1  log window create/resize and screen-metric reads
 *   SREC_SCREEN_SIZE=WxH   override the reported screen size (SM_CXSCREEN...)
 *   SREC_CLIENT_SIZE=WxH   force the top-level window's client rect
 * Host only; compiled out on Android. */
#if !defined(__ANDROID__)
static int ws_trace_state = -1;
static int ws_screen_w, ws_screen_h, ws_client_w, ws_client_h;
static int ws_env_pair(const char *name, int *ow, int *oh) {
  extern __declspec(dllimport) unsigned long __stdcall
      GetEnvironmentVariableA(const char *, char *, unsigned long);
  char b[48];
  unsigned long n = GetEnvironmentVariableA(name, b, sizeof b);
  int w = 0, h = 0, i = 0;
  if (n == 0 || n >= sizeof b) return 0;
  b[n] = 0;
  while (b[i] >= '0' && b[i] <= '9') { w = w * 10 + (b[i] - '0'); i++; }
  if (b[i] != 'x' && b[i] != 'X') return 0;
  i++;
  while (b[i] >= '0' && b[i] <= '9') { h = h * 10 + (b[i] - '0'); i++; }
  if (w > 0 && h > 0) { *ow = w; *oh = h; return 1; }
  return 0;
}
static void ws_init(void) {
  if (ws_trace_state >= 0) return;
  ws_trace_state = 0;
  {
    extern __declspec(dllimport) unsigned long __stdcall
        GetEnvironmentVariableA(const char *, char *, unsigned long);
    char b[8];
    if (GetEnvironmentVariableA("SREC_WIN_SIZE_TRACE", b, sizeof b) &&
        b[0] == '1')
      ws_trace_state = 1;
  }
  ws_env_pair("SREC_SCREEN_SIZE", &ws_screen_w, &ws_screen_h);
  ws_env_pair("SREC_CLIENT_SIZE", &ws_client_w, &ws_client_h);
}
static int ws_trace(void) { ws_init(); return ws_trace_state == 1; }
#else
static int ws_screen_w, ws_screen_h, ws_client_w, ws_client_h;
static int ws_trace(void) { return 0; }
static void ws_init(void) {}
#endif
/* 1 when a real mapping exists (surface != client), 0 for identity */
static int surface_fit(int *fw, int *fh, int *ox, int *oy) {
  int sw = g_surface_w, sh = g_surface_h, cw = g_client_w, ch = g_client_h;
  if (sw <= 0 || sh <= 0 || cw <= 0 || ch <= 0) return 0;
  if (sw == cw && sh == ch) return 0;
  if ((int64_t)sw * ch >= (int64_t)sh * cw) {
    /* surface wider than the client aspect: fit height, bars left/right */
    *fh = sh;
    *fw = (int)((int64_t)cw * sh / ch);
    *ox = (sw - *fw) / 2;
    *oy = 0;
  } else {
    *fw = sw;
    *fh = (int)((int64_t)ch * sw / cw);
    *ox = 0;
    *oy = (sh - *fh) / 2;
  }
  if (*fw < 1) *fw = 1;
  if (*fh < 1) *fh = 1;
  return 1;
}
/* client-space rect (engine coords, either orientation: the fit is centred,
 * so the same offset applies bottom-up and top-down) -> surface pixels */
int win32_map_client_rect(int x, int y, int w, int h,
                          int *ox, int *oy, int *ow, int *oh) {
  int fw, fh, dx, dy;
  if (!surface_fit(&fw, &fh, &dx, &dy)) {
    if (ox) *ox = x;
    if (oy) *oy = y;
    if (ow) *ow = w;
    if (oh) *oh = h;
    return 0;
  }
  if (ox) *ox = dx + (int)((int64_t)x * fw / g_client_w);
  if (oy) *oy = dy + (int)((int64_t)y * fh / g_client_h);
  if (ow) *ow = (int)((int64_t)w * fw / g_client_w);
  if (oh) *oh = (int)((int64_t)h * fh / g_client_h);
  return 1;
}
/* surface pixel (touch, SurfaceView-local) -> engine client coords (clamped) */
void win32_map_surface_point(int sx, int sy, int *cx, int *cy) {
  int fw, fh, dx, dy, x, y;
  if (!surface_fit(&fw, &fh, &dx, &dy)) {
    if (cx) *cx = sx;
    if (cy) *cy = sy;
    return;
  }
  x = (int)((int64_t)(sx - dx) * g_client_w / fw);
  y = (int)((int64_t)(sy - dy) * g_client_h / fh);
  if (x < 0) x = 0;
  if (x > g_client_w - 1) x = g_client_w - 1;
  if (y < 0) y = 0;
  if (y > g_client_h - 1) y = g_client_h - 1;
  if (cx) *cx = x;
  if (cy) *cy = y;
}
static unsigned char g_key_state[256];
static unsigned char g_key_async[256];
static int g_mouse_x, g_mouse_y;

/* one-time initialisation, called from the first entry point */
static int g_ui_ready;
static void ui_init(void) {
  if (g_ui_ready) return;
  memset(g_classes, 0, sizeof g_classes);
  memset(g_windows, 0, sizeof g_windows);
  memset(g_timers, 0, sizeof g_timers);
  memset(g_queue, 0, sizeof g_queue);
  memset(g_key_state, 0, sizeof g_key_state);
  memset(g_key_async, 0, sizeof g_key_async);
  os_lock_init(&g_ui_lock);
  g_queue_n = 0;
  g_ui_ready = 1;
}

/* the kernel32 init tears the tables down too, so a second win32_init in the
 * same process starts from a clean slate */
void win32_ui_reset(void);
void win32_ui_reset(void) {
  g_ui_ready = 0;
  g_focus_hwnd = 0;
  g_active_hwnd = 0;
  g_capture_hwnd = 0;
  g_foreground_hwnd = 0;
  g_cursor_handle = 0;
  g_quit_code = 0;
  g_quit_pending = 0;
  g_queue_n = 0;
}

/* ---- lookups ---- */
static win32_window_t *win_of(uint32_t hwnd) {
  uint32_t idx;
  if (hwnd < HWND_BASE) return 0;
  idx = hwnd - HWND_BASE;
  if (idx >= WIN32_MAX_WINDOWS) return 0;
  if (!g_windows[idx].used) return 0;
  return &g_windows[idx];
}
static win32_class_t *class_by_name(const char *name) {
  if (!name) return 0;
  for (int i = 0; i < WIN32_MAX_CLASSES; i++)
    if (g_classes[i].used && win32_stricmp(g_classes[i].name, name) == 0)
      return &g_classes[i];
  return 0;
}
static win32_class_t *class_of_window(win32_window_t *w) {
  if (!w || w->class_idx < 0 || w->class_idx >= WIN32_MAX_CLASSES) return 0;
  return g_classes[w->class_idx].used ? &g_classes[w->class_idx] : 0;
}

/* ====================================================================== */
/* 3. Message queue                                                       */
/* ====================================================================== */
/* SREC_INPUT_TOUCH support: when the platform layer publishes a pointer from
 * posted messages (input_android.c does, through win32_set_pointer_tracking),
 * a mouse message's lParam moves the virtual cursor exactly like the real
 * window manager would.  Default off, so the pre-existing behaviour (cursor
 * stays wherever SetCursorPos put it) is unchanged until input is enabled. */
static int g_pointer_from_msgs;

void win32_set_pointer_tracking(int on) { g_pointer_from_msgs = on ? 1 : 0; }

/* Input messages posted by the port must carry the app window's hwnd, or the
 * engine's DispatchMessage() finds no window and drops them.  Same switch
 * discipline: off by default. */
static int g_input_tag_hwnd;

void win32_set_input_tag(int on) { g_input_tag_hwnd = on ? 1 : 0; }

static uint32_t input_target_hwnd(void) {
  for (int i = 0; i < WIN32_MAX_WINDOWS; i++) {
    if (!g_windows[i].used) continue;
    if (!g_windows[i].wndproc) continue;
    return g_windows[i].hwnd;      /* the app's only real window */
  }
  return 0;
}

static int is_mouse_msg(unsigned msg) {
  return msg >= 0x0200u && msg <= 0x020Eu;   /* WM_MOUSEFIRST..WM_MOUSELAST */
}

/* ====================================================================== */
/* 3b. GUI input probes (default off)                                     */
/* ====================================================================== */
/* The retail front end (`cg_menu "MENU"`) draws and walks its windows, but
 * nothing says which Win32-side input it consumes: messages delivered to a
 * guest window procedure, GetCursorPos/SetCursorPos, GetKeyboardState or
 * GetKeyState/GetAsyncKeyState.  These counters answer that while the menu is
 * up.  Inert unless switched on:
 *   host:    SREC_INPUT_PROBE=1 / SREC_INPUT_DEV=1 (read here, not shared with
 *            com/src/win_dinput.c because the win32 layer must not depend on
 *            the COM layer)
 *   Android: win32_gui_probe_enable(1), called by input_android.c when the
 *            SREC_INPUT_TOUCH switch is on.
 * Every 5 s one `gui-input:` line is printed; the first occurrence of each
 * distinct event prints a `gui-input-first:` line. */
typedef struct gui_probe {
  unsigned wnd_keydown, wnd_keyup, wnd_char, wnd_mmove, wnd_ldown, wnd_lup;
  unsigned wnd_other;
  unsigned dispatch, peek, getmsg;
  unsigned cursor_get, cursor_set;
  unsigned kbd_state, key_state, async_state;
  unsigned post_input;
  unsigned retrieved;       /* messages the app actually took off the queue */
  unsigned dispatch_drop;   /* dispatches whose hwnd had no window */
  unsigned last_msg, last_wparam, last_mx, last_my, last_vk;
  unsigned first_mask;      /* which gui-input-first lines were printed */
  unsigned last_log;
} gui_probe;

static gui_probe g_guiprobe;
static int g_guiprobe_force = -1;
static int g_guiprobe_env = -1;

static int gui_env_on(const char *name) {
#if defined(__ANDROID__)
  (void)name;                    /* the Java switch reaches us through
                                  * win32_gui_probe_enable() */
  return 0;
#else
  {
    extern __declspec(dllimport) unsigned long __stdcall
        GetEnvironmentVariableA(const char *, char *, unsigned long);
    char b[8];
    unsigned long n = GetEnvironmentVariableA(name, b, 8u);
    return (n > 0 && n < 8u && b[0] && b[0] != '0') ? 1 : 0;
  }
#endif
}

void win32_gui_probe_enable(int on) {
  if (on) g_guiprobe_force = 1;
}

static int gui_probe_on(void) {
  if (g_guiprobe_force == 1) return 1;
  if (g_guiprobe_env < 0)
    g_guiprobe_env = gui_env_on("SREC_INPUT_DEV") ||
                     gui_env_on("SREC_INPUT_PROBE") ||
                     gui_env_on("SREC_INPUT_TOUCH");
  return g_guiprobe_env == 1;
}

/* Log the first messages the app takes off the queue: this is what the engine's
 * own loop sees, whether or not it dispatches them. */
static void gui_probe_stats(void);

static void gui_probe_retrieved(const win32_qmsg *q) {
  if (!gui_probe_on()) return;
  g_guiprobe.retrieved++;
  if (g_guiprobe.retrieved <= 24)
    win32_logf("gui-input-take: msg=%x wp=%x lp=%x hwnd=%x\n", q->msg,
               (unsigned)q->wparam, (unsigned)q->lparam, (unsigned)q->hwnd);
  gui_probe_stats();
}

static void gui_probe_stats(void) {
  unsigned long now;
  if (!gui_probe_on()) return;
  now = (unsigned long)os_tick_ms();
  if (g_guiprobe.last_log && now - g_guiprobe.last_log < 5000u) return;
  g_guiprobe.last_log = (unsigned)now;
  win32_logf("gui-input: t=%lu wndproc kd=%u ku=%u char=%u mmove=%u ldown=%u "
             "lup=%u other=%u last(msg=%x wp=%x) | dispatch=%u drop=%u peek=%u "
             "getmsg=%u took=%u | cursor get=%u set=%u last=(%d,%d) | kbdstate=%u "
             "keystate=%u async=%u lastvk=%x | posts=%u\n",
             (unsigned long)now,
             g_guiprobe.wnd_keydown, g_guiprobe.wnd_keyup,
             g_guiprobe.wnd_char, g_guiprobe.wnd_mmove,
             g_guiprobe.wnd_ldown, g_guiprobe.wnd_lup,
             g_guiprobe.wnd_other, g_guiprobe.last_msg,
             g_guiprobe.last_wparam, g_guiprobe.dispatch,
             g_guiprobe.dispatch_drop, g_guiprobe.peek,
             g_guiprobe.getmsg, g_guiprobe.retrieved,
             g_guiprobe.cursor_get, g_guiprobe.cursor_set,
             (int)g_guiprobe.last_mx, (int)g_guiprobe.last_my,
             g_guiprobe.kbd_state, g_guiprobe.key_state,
             g_guiprobe.async_state, g_guiprobe.last_vk,
             g_guiprobe.post_input);
}

/* Called from call_wndproc() for every message that reaches a guest window
 * procedure (both DispatchMessage and SendMessage paths). */
static void gui_probe_wndproc_msg(unsigned msg, uint32_t wparam,
                                  uint32_t lparam) {
  if (!gui_probe_on()) return;
  g_guiprobe.last_msg = msg;
  g_guiprobe.last_wparam = wparam;
  switch (msg) {
    case 0x0100: g_guiprobe.wnd_keydown++; break;   /* WM_KEYDOWN */
    case 0x0101: g_guiprobe.wnd_keyup++; break;     /* WM_KEYUP   */
    case 0x0102: case 0x0103: g_guiprobe.wnd_char++; break;
    case 0x0200:                                    /* WM_MOUSEMOVE */
      g_guiprobe.wnd_mmove++;
      g_guiprobe.last_mx = (unsigned)(uint16_t)lparam;
      g_guiprobe.last_my = (unsigned)(uint16_t)(lparam >> 16);
      if (!(g_guiprobe.first_mask & 1u)) {
        g_guiprobe.first_mask |= 1u;
        win32_logf("gui-input-first: wndproc WM_MOUSEMOVE x=%d y=%d\n",
                   (int)(int16_t)(lparam & 0xFFFFu),
                   (int)(int16_t)((lparam >> 16) & 0xFFFFu));
      }
      break;
    case 0x0201:                                    /* WM_LBUTTONDOWN */
      g_guiprobe.wnd_ldown++;
      if (!(g_guiprobe.first_mask & 2u)) {
        g_guiprobe.first_mask |= 2u;
        win32_logf("gui-input-first: wndproc WM_LBUTTONDOWN x=%d y=%d wp=%x\n",
                   (int)(int16_t)(lparam & 0xFFFFu),
                   (int)(int16_t)((lparam >> 16) & 0xFFFFu), (unsigned)wparam);
      }
      break;
    case 0x0202: g_guiprobe.wnd_lup++; break;       /* WM_LBUTTONUP   */
    default: g_guiprobe.wnd_other++; break;
  }
}

static int queue_push(uint32_t hwnd, unsigned msg, uint32_t wp, uint32_t lp) {
  int r = 0;
  if (g_pointer_from_msgs && is_mouse_msg(msg)) {
    g_mouse_x = (int)(int16_t)(lp & 0xFFFFu);
    g_mouse_y = (int)(int16_t)((lp >> 16) & 0xFFFFu);
  }
  os_lock_enter(&g_ui_lock, INFINITE);
  if (g_queue_n < WIN32_MSG_QUEUE) {
    win32_qmsg *q = &g_queue[g_queue_n++];
    q->hwnd = hwnd;
    q->msg = msg;
    q->wparam = wp;
    q->lparam = lp;
    q->time = (uint32_t)os_tick_ms();
    q->x = g_mouse_x;
    q->y = g_mouse_y;
    r = 1;
  }
  os_lock_leave(&g_ui_lock);
  return r;
}

/* find a queued message for hwnd (0 = any) inside [min,max] */
static int queue_find(uint32_t hwnd, unsigned min, unsigned max, int remove,
                      win32_qmsg *out) {
  int found = 0;
  ui_init();
  os_lock_enter(&g_ui_lock, INFINITE);
  for (int i = 0; i < g_queue_n; i++) {
    win32_qmsg *q = &g_queue[i];
    if (hwnd && q->hwnd != hwnd) continue;
    if (q->msg < min || q->msg > max) continue;
    *out = *q;
    if (remove) {
      for (int k = i; k + 1 < g_queue_n; k++) g_queue[k] = g_queue[k + 1];
      g_queue_n--;
    }
    found = 1;
    break;
  }
  os_lock_leave(&g_ui_lock);
  return found;
}

void win32_post_input(uint32_t hwnd, unsigned msg, uint32_t wparam,
                      uint32_t lparam) {
  ui_init();
  if (g_input_tag_hwnd && !hwnd) {
    /* Win32 delivers keyboard/mouse messages to a window, and the engine's
     * DispatchMessage() looks the window up by the message's hwnd: a message
     * tagged 0 is dispatched to nothing.  Tag input with the app's window, like
     * the real window manager does.  Enabled by the input layer (Android) or the
     * host injector, so the default behaviour is unchanged. */
    uint32_t target = input_target_hwnd();
    if (target) hwnd = target;
  }
  if (gui_probe_on()) {
    /* the only producer is the input layer (Android) or the host injector */
    if (g_guiprobe.post_input < 24)
      win32_logf("gui-input-post: msg=%x wp=%x lp=%x hwnd=%x\n", msg,
                 (unsigned)wparam, (unsigned)lparam, (unsigned)hwnd);
    g_guiprobe.post_input++;
    gui_probe_stats();
  }
  queue_push(hwnd, msg, wparam, lparam);
}

void win32_msg_quit(int code) {
  ui_init();
  g_quit_code = code;
  g_quit_pending = 1;
  queue_push(0, WM_QUIT, (uint32_t)code, 0);
}

void win32_request_quit(int exit_code) { win32_msg_quit(exit_code); }

void win32_set_key_state(int vk, int down) {
  ui_init();
  if (vk < 0 || vk > 255) return;
  g_key_state[vk] = down ? 0x80 : 0;
  if (down) g_key_async[vk] |= 0x80;
}

/* synthesize WM_TIMER / WM_PAINT when the queue runs dry */
static void queue_synth(void) {
  uint64_t now = os_tick_ms();
  ui_init();
  for (int i = 0; i < WIN32_MAX_TIMERS; i++) {
    if (!g_timers[i].used) continue;
    if (now < g_timers[i].next_ms) continue;
    g_timers[i].next_ms = now + (g_timers[i].elapse ? g_timers[i].elapse : 1);
    queue_push(g_timers[i].hwnd, WM_TIMER, g_timers[i].id,
               g_timers[i].proc);
    return;
  }
  for (int i = 0; i < WIN32_MAX_WINDOWS; i++) {
    if (!g_windows[i].used || !g_windows[i].invalidated) continue;
    g_windows[i].invalidated = 0;
    queue_push(g_windows[i].hwnd, WM_PAINT, 0, 0);
    return;
  }
}

void win32_msg_pump(void) {
  if (g_display && g_display->pump) g_display->pump(g_display_user);
}

/* ====================================================================== */
/* 4. Guest window-procedure calls                                        */
/* ====================================================================== */
/* Returns the guest's LRESULT, or 0 when no hook is installed. */
static uint32_t call_wndproc(cpu_t *cpu, uint32_t proc, uint32_t hwnd,
                             unsigned msg, uint32_t wparam, uint32_t lparam) {
  /* The guest-call hook pushes arguments last-first, so fill the array in the
   * reverse of the documented order: the window procedure must see
   * (hwnd, msg, wparam, lparam) at [esp+4], [esp+8], [esp+0xc], [esp+0x10]. */
  uint32_t args[4];
  win32_guest_call_fn fn = win32_get_guest_call();
  args[0] = lparam;
  args[1] = wparam;
  args[2] = (uint32_t)msg;
  args[3] = hwnd;
  if (!proc) return 0;
  if (!fn) {
    if (win32_trace_level >= 1)
      win32_trace("user32", "wndproc",
                  "no guest-call hook; msg %u not delivered", msg);
    return 0;
  }
  gui_probe_wndproc_msg(msg, wparam, lparam);
  return fn(cpu, proc, args, 4);
}

/* ====================================================================== */
/* 5. Screen metrics                                                      */
/* ====================================================================== */
static void screen_size(int *w, int *h) {
  int sw = g_screen_w, sh = g_screen_h;
  if (g_display && g_display->screen_size) {
    int dw = 0, dh = 0;
    g_display->screen_size(g_display_user, &dw, &dh);
    if (dw > 0 && dh > 0) { sw = dw; sh = dh; }
  }
  ws_init();
  if (ws_screen_w > 0 && ws_screen_h > 0) { sw = ws_screen_w; sh = ws_screen_h; }
  *w = sw;
  *h = sh;
}

int win32_screen_metric(int index) {
  int w = 1280, h = 720;
  screen_size(&w, &h);
  switch (index) {
    case SM_CXSCREEN: return w;
    case SM_CYSCREEN: return h;
    case SM_CXVSCROLL: return 17;
    case SM_CYHSCROLL: return 17;
    case SM_CYCAPTION: return 21;
    case SM_CXBORDER: case SM_CYBORDER: return 1;
    case SM_CXDLGFRAME: case SM_CYDLGFRAME: return 4;
    case SM_CYVTHUMB: case SM_CXHTHUMB: return 17;
    case SM_CXICON: case SM_CYICON: return 32;
    case SM_CXCURSOR: case SM_CYCURSOR: return 32;
    case SM_CYMENU: return 19;
    case SM_CXFULLSCREEN: return w;
    case SM_CYFULLSCREEN: return h - 21;
    case SM_MOUSEPRESENT: return 1;
    case SM_CXFRAME: case SM_CYFRAME: return 4;
    case SM_CXMIN: return 132;
    case SM_CYMIN: return 38;
    case SM_CXMAXIMIZED: return w;
    case SM_CYMAXIMIZED: return h;
    case SM_CXMINTRACK: return 136;
    case SM_CYMINTRACK: return 39;
    case SM_CMONITORS: return 1;
    case SM_SAMEDISPLAYFORMAT: return 1;
    case SM_CXSMICON: case SM_CYSMICON: return 16;
    case SM_CXSIZE: return 21;
    case SM_CYSIZE: return 21;
    default: return 0;
  }
}

/* ====================================================================== */
/* 6. Window class / window management                                    */
/* ====================================================================== */
void win_kernel32_GetSystemMetrics(struct cpu *cpu);   /* kernel32.c */

static uint32_t class_register(uint32_t wndproc, uint32_t style, uint32_t hinst,
                               uint32_t hicon, uint32_t hcursor, uint32_t hbrush,
                               uint32_t menuname, int cbcls, int cbwnd,
                               const char *name) {
  ui_init();
  win32_class_t *c = class_by_name(name);
  if (!c) {
    for (int i = 0; i < WIN32_MAX_CLASSES; i++)
      if (!g_classes[i].used) { c = &g_classes[i]; c->used = 1; break; }
  }
  if (!c) return 0;
  win32_strlcpy(c->name, name, sizeof c->name);
  c->wndproc = wndproc;
  c->style = style;
  c->hinstance = hinst;
  c->hicon = hicon;
  c->hcursor = hcursor;
  c->hbrush = hbrush;
  c->menu_name = menuname;
  c->cb_cls = cbcls;
  c->cb_wnd = cbwnd;
  /* ATOM values are opaque: the address of the slot is unique per class */
  return (uint32_t)(0x8000u + (uint32_t)(c - g_classes));
}

void win_user32_RegisterClassA(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  WNDCLASSA wc;
  uint32_t p = WA(cpu, 0);
  if (!p || !g_range(cpu, p, (uint32_t)sizeof wc)) { WRET(cpu, 1, 0); return; }
  memcpy(&wc, cpu->mem + p, sizeof wc);
  char name[64];
  g_strcpy_out(cpu, (uint32_t)(uintptr_t)wc.lpszClassName, name, sizeof name);
  if (!name[0]) { WRET(cpu, 1, 0); return; }
  uint32_t atom = class_register((uint32_t)(uintptr_t)wc.lpfnWndProc, wc.style,
                                 wc.hInstance, wc.hIcon, wc.hCursor,
                                 wc.hbrBackground, (uint32_t)(uintptr_t)wc.lpszMenuName,
                                 wc.cbClsExtra, wc.cbWndExtra, name);
  win32_logf("RegisterClassA \"%s\" wndproc=0x%x -> atom=0x%x", name,
             (unsigned)(uintptr_t)wc.lpfnWndProc, (unsigned)atom);
  WRET(cpu, 1, atom);
}

void win_user32_RegisterClassW(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  /* the game registers ANSI classes; a W registration of the same shape is
   * converted to ANSI and shares the table */
  WNDCLASSW wc;
  uint32_t p = WA(cpu, 0);
  if (!p || !g_range(cpu, p, (uint32_t)sizeof wc)) { WRET(cpu, 1, 0); return; }
  memcpy(&wc, cpu->mem + p, sizeof wc);
  WCHAR wname[64];
  char name[64];
  g_wstrcpy_out(cpu, (uint32_t)(uintptr_t)wc.lpszClassName, wname, 64);
  for (unsigned i = 0; i < 64; i++) {
    name[i] = (char)(wname[i] & 0xFF);
    if (!wname[i]) break;
  }
  name[63] = 0;
  uint32_t atom = class_register((uint32_t)(uintptr_t)wc.lpfnWndProc, wc.style,
                                 wc.hInstance, wc.hIcon, wc.hCursor,
                                 wc.hbrBackground, (uint32_t)(uintptr_t)wc.lpszMenuName,
                                 wc.cbClsExtra, wc.cbWndExtra, name);
  WRET(cpu, 1, atom);
}

void win_user32_UnregisterClassA(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  char name[64];
  g_strcpy_out(cpu, WA(cpu, 0), name, sizeof name);
  win32_class_t *c = class_by_name(name);
  if (c) c->used = 0;
  WRET(cpu, 2, c ? TRUE : FALSE);
}

static uint32_t window_create(cpu_t *cpu, uint32_t ex_style, const char *cls,
                              const char *title, uint32_t style, int x, int y,
                              int w, int h, uint32_t parent, uint32_t hinst,
                              uint32_t param, uint32_t *err_out) {
  win32_class_t *c = class_by_name(cls);
  int idx = -1;
  ui_init();
  if (!c) { *err_out = ERROR_INVALID_NAME; return 0; }
  for (int i = 0; i < WIN32_MAX_WINDOWS; i++)
    if (!g_windows[i].used) { idx = i; break; }
  if (idx < 0) { *err_out = ERROR_NOT_ENOUGH_MEMORY; return 0; }
  win32_window_t *win = &g_windows[idx];
  memset(win, 0, sizeof *win);
  win->used = 1;
  win->hwnd = HWND_BASE + (uint32_t)idx;
  win->class_idx = (int)(c - g_classes);
  win32_strlcpy(win->class_name, cls, sizeof win->class_name);
  win32_strlcpy(win->title, title ? title : "", sizeof win->title);
  win->style = style;
  win->ex_style = ex_style;
  win->wndproc = c->wndproc;
  win->hinstance = hinst;
  if (!w || w < 0) { int sw = 1280, sh = 720; screen_size(&sw, &sh); w = sw; }
  if (!h || h < 0) { int sw = 1280, sh = 720; screen_size(&sw, &sh); h = sh; }
  win->x = x; win->y = y; win->w = w; win->h = h;
  ws_init();
  if (!parent && ws_client_w > 0 && ws_client_h > 0) {
    w = ws_client_w; h = ws_client_h;
    win->w = w; win->h = h;
  }
  /* ---- widescreen client (task-13) -------------------------------------
   * The engine renders its 3D pass into the whole client viewport and gives
   * the 2D / video passes an aspect-matched centred viewport of their own
   * (4:3 in a 16:9 client: glViewport(160,0,960,720) at 1280x720).  So the
   * level's aspect follows the client: a wide client gives the level a wide
   * horizontal FOV while menus and movies stay in their centred 4:3 view.
   * On Android make the top-level client 720 high with the EGL surface's
   * aspect (1568x720 for the 2352x1080 SurfaceView, 21:9-ish).  The shared
   * client->surface mapping then maps it 1:1 (exact 1.5x, no bars) in the
   * level; the host keeps its requested size unless SREC_CLIENT_SIZE is set,
   * so the identity regression path is unchanged. */
#if defined(__ANDROID__)
  if (!parent && w > 0 && h > 0 && g_surface_w > 0 && g_surface_h > 0) {
    /* marker file srec_wide_off / SREC_WIDE_OFF=1 keeps the old 16:9 client
     * for an on-device A/B (gl_device_gles.c owns the switch) */
    extern int glc_wide_client_enabled(void);
    if (glc_wide_client_enabled()) {
    int cw = (int)(((int64_t)720 * g_surface_w + g_surface_h / 2) /
                   g_surface_h);
    if (cw < 320) cw = 320;
    if (cw != w || 720 != h) {
      win32_logf("win32: widescreen client %dx%d (surface %dx%d, was %dx%d)",
                 cw, 720, g_surface_w, g_surface_h, w, h);
    }
    w = cw; h = 720;
    win->w = w; win->h = h;
    }
  }
#endif
  /* the engine's client area = the top-level window it creates */
  if (!parent && w > 0 && h > 0) { g_client_w = w; g_client_h = h; }
  if (ws_trace()) {
    int sw = 1280, sh = 720;
    screen_size(&sw, &sh);
    win32_logf("ws: window_create cls=\"%s\" title=\"%s\" x=%d y=%d w=%d h=%d"
               " parent=%x client=%dx%d screen=%dx%d",
               cls, title ? title : "", x, y, win->w, win->h,
               (unsigned)parent, g_client_w, g_client_h, sw, sh);
  }
  win->visible = (style & WS_VISIBLE) ? 1 : 0;
  win->id = parent ? 0 : 0;
  if (g_display && g_display->window_create) {
    win32_window_info info;
    info.id = idx;
    info.title = win->title;
    info.class_name = win->class_name;
    info.x = win->x; info.y = win->y; info.width = win->w; info.height = win->h;
    info.style = win->style; info.ex_style = win->ex_style;
    info.visible = win->visible;
    g_display->window_create(g_display_user, &info);
  }
  ui_init();
  g_active_hwnd = win->hwnd;
  if (!g_foreground_hwnd) g_foreground_hwnd = win->hwnd;
  /* WM_CREATE must be delivered before CreateWindowEx returns: the game
   * stores `this` in GWLP_USERDATA from inside it */
  call_wndproc(cpu, win->wndproc, win->hwnd, WM_CREATE, 0, param);
  if (win->visible) {
    if (g_display && g_display->window_show)
      g_display->window_show(g_display_user, idx, SW_SHOWNORMAL);
    call_wndproc(cpu, win->wndproc, win->hwnd, WM_SHOWWINDOW, TRUE, 0);
    call_wndproc(cpu, win->wndproc, win->hwnd, WM_SIZE, 0,
                 ((uint32_t)(win->h & 0xFFFF) << 16) | (uint32_t)(win->w & 0xFFFF));
  }
  *err_out = 0;
  return win->hwnd;
}

void win_user32_CreateWindowExA(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  char cls[64], title[160];
  uint32_t e = 0;
  uint32_t ex_style = WA(cpu, 0);
  g_strcpy_out(cpu, WA(cpu, 1), cls, sizeof cls);
  g_strcpy_out(cpu, WA(cpu, 2), title, sizeof title);
  uint32_t hwnd = window_create(cpu, ex_style, cls, title, WA(cpu, 3),
                                (int)WA(cpu, 4), (int)WA(cpu, 5),
                                (int)WA(cpu, 6), (int)WA(cpu, 7),
                                WA(cpu, 8), WA(cpu, 10), WA(cpu, 11), &e);
  if (!hwnd) os_tlsdata()->last_error = e;
  win32_logf("CreateWindowExA class=\"%s\" title=\"%s\" %dx%d -> 0x%x (err %u)",
             cls, title, (int)WA(cpu, 5), (int)WA(cpu, 6), (unsigned)hwnd,
             (unsigned)e);
  if (ws_trace())
    win32_logf("ws: CreateWindowExA args x=%d y=%d w=%d h=%d caller=%x",
               (int)WA(cpu, 4), (int)WA(cpu, 5), (int)WA(cpu, 6),
               (int)WA(cpu, 7), g_ld32(cpu, win_sp_));
  WRET(cpu, 12, hwnd);
}

void win_user32_CreateWindowExW(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  /* the ANSI table is shared; convert the two strings then reuse */
  char cls[64], title[160];
  WCHAR wcls[64], wtitle[160];
  uint32_t e = 0;
  g_wstrcpy_out(cpu, WA(cpu, 1), wcls, 64);
  g_wstrcpy_out(cpu, WA(cpu, 2), wtitle, 160);
  for (unsigned i = 0; i < 64; i++) {
    cls[i] = (char)(wcls[i] & 0xFF);
    if (!wcls[i]) break;
  }
  cls[63] = 0;
  for (unsigned i = 0; i < 160; i++) {
    title[i] = (char)(wtitle[i] & 0xFF);
    if (!wtitle[i]) break;
  }
  title[159] = 0;
  uint32_t hwnd = window_create(cpu, WA(cpu, 0), cls, title, WA(cpu, 3),
                                (int)WA(cpu, 4), (int)WA(cpu, 5),
                                (int)WA(cpu, 6), (int)WA(cpu, 7),
                                WA(cpu, 8), WA(cpu, 10), WA(cpu, 11), &e);
  if (!hwnd) os_tlsdata()->last_error = e;
  WRET(cpu, 12, hwnd);
}

void win_user32_DestroyWindow(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t hwnd = WA(cpu, 0);
  win32_window_t *win = win_of(hwnd);
  if (!win) { WRET(cpu, 1, FALSE); return; }
  call_wndproc(cpu, win->wndproc, hwnd, WM_DESTROY, 0, 0);
  if (g_display && g_display->window_destroy)
    g_display->window_destroy(g_display_user, (int)(hwnd - HWND_BASE));
  if (g_focus_hwnd == hwnd) g_focus_hwnd = 0;
  if (g_active_hwnd == hwnd) g_active_hwnd = 0;
  if (g_capture_hwnd == hwnd) g_capture_hwnd = 0;
  if (g_foreground_hwnd == hwnd) g_foreground_hwnd = 0;
  win->used = 0;
  WRET(cpu, 1, TRUE);
}

void win_user32_ShowWindow(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t hwnd = WA(cpu, 0), cmd = WA(cpu, 1);
  win32_window_t *win = win_of(hwnd);
  if (!win) { WRET(cpu, 2, FALSE); return; }
  int was = win->visible;
  win->visible = cmd != SW_HIDE;
  if (g_display && g_display->window_show)
    g_display->window_show(g_display_user, (int)(hwnd - HWND_BASE), (int)cmd);
  if (win->visible) {
    g_active_hwnd = hwnd;
    call_wndproc(cpu, win->wndproc, hwnd, WM_SHOWWINDOW, TRUE, 0);
    call_wndproc(cpu, win->wndproc, hwnd, WM_SIZE, 0,
                 ((uint32_t)(win->h & 0xFFFF) << 16) | (uint32_t)(win->w & 0xFFFF));
  }
  WRET(cpu, 2, was);
}

void win_user32_UpdateWindow(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  win32_window_t *win = win_of(WA(cpu, 0));
  if (win) {
    win->invalidated = 0;
    call_wndproc(cpu, win->wndproc, win->hwnd, WM_PAINT, 0, 0);
  }
  WRET(cpu, 1, TRUE);
}

void win_user32_InvalidateRect(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  win32_window_t *win = win_of(WA(cpu, 0));
  if (win) win->invalidated = 1;
  WRET(cpu, 3, TRUE);
}

void win_user32_ValidateRect(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  win32_window_t *win = win_of(WA(cpu, 0));
  if (win) win->invalidated = 0;
  WRET(cpu, 2, TRUE);
}

/* ====================================================================== */
/* 7. Message pump                                                        */
/* ====================================================================== */
static void store_msg(cpu_t *cpu, uint32_t addr, const win32_qmsg *q) {
  MSG m;
  if (!addr || !g_range(cpu, addr, (uint32_t)sizeof m)) return;
  memset(&m, 0, sizeof m);
  m.hwnd = q->hwnd;
  m.message = q->msg;
  m.wParam = q->wparam;
  m.lParam = q->lparam;
  m.time = q->time;
  m.pt.x = q->x;
  m.pt.y = q->y;
  memcpy(cpu->mem + addr, &m, sizeof m);
}

void win_user32_PostQuitMessage(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  win32_msg_quit((int)WA(cpu, 0));
  WEND(cpu, 1);
}

void win_user32_GetMessageA(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t addr = WA(cpu, 0), hwnd = WA(cpu, 1), min = WA(cpu, 2),
           max = WA(cpu, 3);
  win32_qmsg q;
  if (gui_probe_on()) { g_guiprobe.getmsg++; gui_probe_stats(); }
  if (!min && !max) { min = 0; max = 0xFFFFFFFFu; }
  for (;;) {
    if (queue_find(hwnd, min, max, 1, &q)) {
      store_msg(cpu, addr, &q);
      gui_probe_retrieved(&q);
      if (q.msg == WM_QUIT) { WRET(cpu, 4, 0); return; }
      WRET(cpu, 4, (uint32_t)q.msg);
      return;
    }
    queue_synth();
    if (queue_find(hwnd, min, max, 1, &q)) {
      store_msg(cpu, addr, &q);
      gui_probe_retrieved(&q);
      if (q.msg == WM_QUIT) { WRET(cpu, 4, 0); return; }
      WRET(cpu, 4, (uint32_t)q.msg);
      return;
    }
    win32_msg_pump();
    os_sleep_ms(1);
  }
}

void win_user32_GetMessageW(struct cpu *cpu) { win_user32_GetMessageA(cpu); }


/* ------------------------------------------------- synthetic input (bring-up)
 * A front end that only redraws on input looks frozen under the host harness, which has no
 * keyboard or mouse.  Pressing a key every few seconds lets such a menu advance and proves
 * whether the game is waiting for input rather than stuck.
 */
#ifndef WIN32_SYNTH_KEY
#define WIN32_SYNTH_KEY 0x0u       /* disabled: it may end the engine message loop */
#endif
#ifndef WIN32_SYNTH_MS
#define WIN32_SYNTH_MS 4000u
#endif

static void synth_key_tick(cpu_t *cpu) {
#if WIN32_SYNTH_KEY
  static uint32_t last;
  uint32_t now = (uint32_t)os_tick_ms();
  win32_window_t *w;
  int i;
  if (!last) { last = now; return; }
  if (now - last < WIN32_SYNTH_MS) return;
  last = now;
  for (i = 0; i < WIN32_MAX_WINDOWS; i++)
    if (g_windows[i].used) break;
  if (i >= WIN32_MAX_WINDOWS) return;
  w = &g_windows[i];
  call_wndproc(cpu, w->wndproc, w->hwnd, WM_KEYDOWN, WIN32_SYNTH_KEY, 1);
  call_wndproc(cpu, w->wndproc, w->hwnd, WM_KEYUP, WIN32_SYNTH_KEY, 1);
  win32_logf("win32: synthetic key %u delivered to hwnd %x",
             (unsigned)WIN32_SYNTH_KEY, (unsigned)w->hwnd);
#else
  (void)cpu;
#endif
}

void win_user32_PeekMessageA(struct cpu *cpu) {
  synth_key_tick(cpu);
  WIN_BEGIN(cpu);
  uint32_t addr = WA(cpu, 0), hwnd = WA(cpu, 1), min = WA(cpu, 2),
           max = WA(cpu, 3), flags = WA(cpu, 4);
  win32_qmsg q;
  int remove = (flags & PM_REMOVE) != 0;
  if (gui_probe_on()) { g_guiprobe.peek++; gui_probe_stats(); }
  if (!min && !max) { min = 0; max = 0xFFFFFFFFu; }
  if (!queue_find(hwnd, min, max, remove, &q)) {
    queue_synth();
    if (!queue_find(hwnd, min, max, remove, &q)) {
      win32_msg_pump();
      WRET(cpu, 5, FALSE);
      return;
    }
  }
  store_msg(cpu, addr, &q);
  gui_probe_retrieved(&q);
  WRET(cpu, 5, TRUE);
}

void win_user32_PeekMessageW(struct cpu *cpu) { win_user32_PeekMessageA(cpu); }

void win_user32_TranslateMessage(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t addr = WA(cpu, 0);
  MSG m;
  if (addr && g_range(cpu, addr, (uint32_t)sizeof m)) {
    memcpy(&m, cpu->mem + addr, sizeof m);
    if (m.message == WM_KEYDOWN || m.message == WM_SYSKEYDOWN) {
      unsigned ch = (unsigned)(m.wParam & 0xFF);
      if (ch >= 0x20 && ch < 0x7F)
        queue_push(m.hwnd, m.message == WM_KEYDOWN ? WM_CHAR : WM_SYSCHAR, ch,
                   m.lParam);
    }
  }
  WRET(cpu, 1, TRUE);
}

void win_user32_DispatchMessageA(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t addr = WA(cpu, 0);
  MSG m;
  if (!addr || !g_range(cpu, addr, (uint32_t)sizeof m)) { WRET(cpu, 1, 0); return; }
  memcpy(&m, cpu->mem + addr, sizeof m);
  if (gui_probe_on()) { g_guiprobe.dispatch++; gui_probe_stats(); }
  if (m.message == WM_QUIT) { WRET(cpu, 1, 0); return; }
  win32_window_t *win = win_of(m.hwnd);
  if (!win) {
    if (gui_probe_on() && g_guiprobe.dispatch_drop < 12) {
      g_guiprobe.dispatch_drop++;
      win32_logf("gui-input-drop: dispatch msg=%x hwnd=%x (no window)\n",
                 (unsigned)m.message, (unsigned)m.hwnd);
    }
    WRET(cpu, 1, 0);
    return;
  }
  uint32_t r = call_wndproc(cpu, win->wndproc, m.hwnd, m.message, m.wParam,
                            (uint32_t)m.lParam);
  WRET(cpu, 1, r);
}

void win_user32_DispatchMessageW(struct cpu *cpu) { win_user32_DispatchMessageA(cpu); }

/* ====================================================================== */
/* 8. Message sending                                                     */
/* ====================================================================== */
void win_user32_PostMessageA(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  ui_init();
  WRET(cpu, 4, queue_push(WA(cpu, 0), WA(cpu, 1), WA(cpu, 2), WA(cpu, 3))
                   ? TRUE : FALSE);
}

void win_user32_SendMessageA(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t hwnd = WA(cpu, 0), msg = WA(cpu, 1), wp = WA(cpu, 2), lp = WA(cpu, 3);
  win32_window_t *win = win_of(hwnd);
  if (!win) {
    if (hwnd == 0xFFFF) {   /* HWND_BROADCAST */
      for (int i = 0; i < WIN32_MAX_WINDOWS; i++)
        if (g_windows[i].used)
          call_wndproc(cpu, g_windows[i].wndproc, g_windows[i].hwnd, msg, wp, lp);
    }
    WRET(cpu, 4, 0);
    return;
  }
  WRET(cpu, 4, call_wndproc(cpu, win->wndproc, hwnd, msg, wp, lp));
}

void win_user32_DefWindowProcA(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t hwnd = WA(cpu, 0), msg = WA(cpu, 1), wp = WA(cpu, 2), lp = WA(cpu, 3);
  win32_window_t *win = win_of(hwnd);
  switch (msg) {
    case WM_CLOSE:
      if (win) {
        call_wndproc(cpu, win->wndproc, hwnd, WM_DESTROY, 0, 0);
        if (g_display && g_display->window_destroy)
          g_display->window_destroy(g_display_user, (int)(hwnd - HWND_BASE));
        win->used = 0;
      }
      WRET(cpu, 4, 0);
      return;
    case WM_GETTEXT: {
      if (win && lp && wp) {
        unsigned cap = wp, i = 0;
        for (; i + 1 < cap && win->title[i]; i++)
          g_st8(cpu, lp + i, (uint8_t)win->title[i]);
        g_st8(cpu, lp + i, 0);
        WRET(cpu, 4, i);
        return;
      }
      WRET(cpu, 4, 0);
      return;
    }
    case WM_GETTEXTLENGTH:
      WRET(cpu, 4, win ? (uint32_t)strlen(win->title) : 0);
      return;
    case WM_ERASEBKGND:
    case WM_PAINT:
    case WM_SETCURSOR:
      WRET(cpu, 4, 1);
      return;
    default:
      WRET(cpu, 4, 0);
      return;
  }
}

/* ====================================================================== */
/* 9. Window properties                                                   */
/* ====================================================================== */
void win_user32_SetWindowLongA(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t hwnd = WA(cpu, 0), idx = WA(cpu, 1), v = WA(cpu, 2);
  win32_window_t *win = win_of(hwnd);
  uint32_t old = 0;
  if (!win) { WRET(cpu, 3, 0); return; }
  switch ((int32_t)idx) {
    case GWL_WNDPROC: old = win->wndproc; win->wndproc = v; break;
    case GWL_STYLE: old = win->style; win->style = v; break;
    case GWL_EXSTYLE: old = win->ex_style; win->ex_style = v; break;
    case GWL_USERDATA: old = win->userdata; win->userdata = v; break;
    case GWL_ID: old = win->id; win->id = v; break;
    case GWL_HINSTANCE: old = win->hinstance; win->hinstance = v; break;
    default: old = 0; break;
  }
  WRET(cpu, 3, old);
}

void win_user32_GetWindowLongA(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t hwnd = WA(cpu, 0), idx = WA(cpu, 1);
  win32_window_t *win = win_of(hwnd);
  uint32_t v = 0;
  if (!win) { WRET(cpu, 2, 0); return; }
  switch ((int32_t)idx) {
    case GWL_WNDPROC: v = win->wndproc; break;
    case GWL_STYLE: v = win->style; break;
    case GWL_EXSTYLE: v = win->ex_style; break;
    case GWL_USERDATA: v = win->userdata; break;
    case GWL_ID: v = win->id; break;
    case GWL_HINSTANCE: v = win->hinstance; break;
    default: v = 0; break;
  }
  WRET(cpu, 2, v);
}

void win_user32_GetClassLongA(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t hwnd = WA(cpu, 0), idx = WA(cpu, 1);
  win32_window_t *win = win_of(hwnd);
  win32_class_t *c = class_of_window(win);
  uint32_t v = 0;
  if (c) {
    switch ((int32_t)idx) {
      case GCL_WNDPROC: v = c->wndproc; break;
      case GCL_STYLE: v = c->style; break;
      case GCL_HICON: v = c->hicon; break;
      case GCL_HCURSOR: v = c->hcursor; break;
      case GCL_HBRBACKGROUND: v = c->hbrush; break;
      case GCL_HMODULE: v = c->hinstance; break;
      case GCL_CBWNDEXTRA: v = (uint32_t)c->cb_wnd; break;
      case GCL_CBCLSEXTRA: v = (uint32_t)c->cb_cls; break;
      default: break;
    }
  }
  WRET(cpu, 2, v);
}

void win_user32_SetWindowTextA(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t hwnd = WA(cpu, 0);
  char title[160];
  win32_window_t *win = win_of(hwnd);
  g_strcpy_out(cpu, WA(cpu, 1), title, sizeof title);
  if (!win) { WRET(cpu, 2, FALSE); return; }
  win32_strlcpy(win->title, title, sizeof win->title);
  if (g_display && g_display->window_title)
    g_display->window_title(g_display_user, (int)(hwnd - HWND_BASE), win->title);
  call_wndproc(cpu, win->wndproc, hwnd, WM_SETTEXT, 0, WA(cpu, 1));
  WRET(cpu, 2, TRUE);
}

void win_user32_GetWindowTextA(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t hwnd = WA(cpu, 0), buf = WA(cpu, 1), n = WA(cpu, 2);
  win32_window_t *win = win_of(hwnd);
  if (!win || !buf) { WRET(cpu, 3, 0); return; }
  unsigned len = (unsigned)strlen(win->title);
  unsigned copy = len < n - 1 ? len : (n ? n - 1 : 0);
  for (unsigned i = 0; i < copy; i++) g_st8(cpu, buf + i, (uint8_t)win->title[i]);
  if (n) g_st8(cpu, buf + copy, 0);
  WRET(cpu, 3, copy);
}

void win_user32_GetClientRect(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t hwnd = WA(cpu, 0), p = WA(cpu, 1);
  win32_window_t *win = win_of(hwnd);
  RECT r;
  memset(&r, 0, sizeof r);
  if (win) { r.right = win->w; r.bottom = win->h; }
  if (p && g_range(cpu, p, (uint32_t)sizeof r)) memcpy(cpu->mem + p, &r, sizeof r);
  if (ws_trace()) {
    static unsigned gcr_n;
    if (gcr_n < 24u) {
      gcr_n++;
      win32_logf("ws: GetClientRect(hwnd=%x) -> %ldx%ld caller=%x", (unsigned)hwnd,
                 (long)r.right, (long)r.bottom, g_ld32(cpu, win_sp_));
    }
  }
  WRET(cpu, 2, TRUE);
}

void win_user32_GetWindowRect(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t hwnd = WA(cpu, 0), p = WA(cpu, 1);
  win32_window_t *win = win_of(hwnd);
  RECT r;
  memset(&r, 0, sizeof r);
  if (win) { r.left = win->x; r.top = win->y; r.right = win->x + win->w; r.bottom = win->y + win->h; }
  if (p && g_range(cpu, p, (uint32_t)sizeof r)) memcpy(cpu->mem + p, &r, sizeof r);
  WRET(cpu, 2, TRUE);
}

void win_user32_MoveWindow(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t hwnd = WA(cpu, 0);
  win32_window_t *win = win_of(hwnd);
  if (!win) { WRET(cpu, 6, FALSE); return; }
  win->x = (int)WA(cpu, 1);
  win->y = (int)WA(cpu, 2);
  win->w = (int)WA(cpu, 3);
  win->h = (int)WA(cpu, 4);
  if (ws_trace())
    win32_logf("ws: MoveWindow(hwnd=%x) -> x=%d y=%d w=%d h=%d caller=%x",
               (unsigned)hwnd, win->x, win->y, win->w, win->h,
               g_ld32(cpu, win_sp_));
  if (g_display && g_display->window_move)
    g_display->window_move(g_display_user, (int)(hwnd - HWND_BASE), win->x,
                           win->y, win->w, win->h);
  if (WA(cpu, 5)) {
    call_wndproc(cpu, win->wndproc, hwnd, WM_SIZE, 0,
                 ((uint32_t)(win->h & 0xFFFF) << 16) | (uint32_t)(win->w & 0xFFFF));
    call_wndproc(cpu, win->wndproc, hwnd, WM_MOVE, 0, 0);
  }
  WRET(cpu, 6, TRUE);
}

void win_user32_SetWindowPos(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t hwnd = WA(cpu, 0), flags = WA(cpu, 6);
  win32_window_t *win = win_of(hwnd);
  if (!win) { WRET(cpu, 7, FALSE); return; }
  if (!(flags & 0x0002u /*SWP_NOMOVE*/)) {
    win->x = (int)WA(cpu, 2);
    win->y = (int)WA(cpu, 3);
  }
  if (!(flags & 0x0001u /*SWP_NOSIZE*/)) {
    win->w = (int)WA(cpu, 4);
    win->h = (int)WA(cpu, 5);
  }
  if (g_display && g_display->window_move)
    g_display->window_move(g_display_user, (int)(hwnd - HWND_BASE), win->x,
                           win->y, win->w, win->h);
  if (flags & 0x0040u /*SWP_SHOWWINDOW*/) win->visible = 1;
  if (flags & 0x0080u /*SWP_HIDEWINDOW*/) win->visible = 0;
  if (ws_trace())
    win32_logf("ws: SetWindowPos(hwnd=%x flags=%x) -> x=%d y=%d w=%d h=%d"
               " caller=%x",
               (unsigned)hwnd, (unsigned)flags, win->x, win->y, win->w,
               win->h, g_ld32(cpu, win_sp_));
  WRET(cpu, 7, TRUE);
}

void win_user32_AdjustWindowRect(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t p = WA(cpu, 0), style = WA(cpu, 1);
  RECT r;
  if (!p || !g_range(cpu, p, (uint32_t)sizeof r)) { WRET(cpu, 3, FALSE); return; }
  memcpy(&r, cpu->mem + p, sizeof r);
  if (style & WS_CAPTION) { r.top -= 21; r.bottom += 21; }
  if (style & WS_THICKFRAME) { r.left -= 4; r.right += 4; r.top -= 4; r.bottom += 4; }
  else if (style & WS_BORDER) { r.left -= 1; r.right += 1; r.top -= 1; r.bottom += 1; }
  memcpy(cpu->mem + p, &r, sizeof r);
  WRET(cpu, 3, TRUE);
}

void win_user32_AdjustWindowRectEx(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t p = WA(cpu, 0), style = WA(cpu, 1);
  RECT r;
  if (!p || !g_range(cpu, p, (uint32_t)sizeof r)) { WRET(cpu, 4, FALSE); return; }
  memcpy(&r, cpu->mem + p, sizeof r);
  if (style & WS_CAPTION) { r.top -= 21; r.bottom += 21; }
  if (style & WS_THICKFRAME) { r.left -= 4; r.right += 4; r.top -= 4; r.bottom += 4; }
  else if (style & WS_BORDER) { r.left -= 1; r.right += 1; r.top -= 1; r.bottom += 1; }
  if (style & WS_SYSMENU) r.top -= 0;
  memcpy(cpu->mem + p, &r, sizeof r);
  WRET(cpu, 4, TRUE);
}

/* ====================================================================== */
/* 10. Focus, capture, cursor                                             */
/* ====================================================================== */
void win_user32_SetFocus(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t hwnd = WA(cpu, 0), prev = g_focus_hwnd;
  win32_window_t *win = win_of(hwnd);
  if (prev && win_of(prev)) call_wndproc(cpu, win_of(prev)->wndproc, prev, WM_KILLFOCUS, hwnd, 0);
  g_focus_hwnd = win ? hwnd : 0;
  if (win) call_wndproc(cpu, win->wndproc, hwnd, WM_SETFOCUS, prev, 0);
  WRET(cpu, 1, prev);
}

void win_user32_GetFocus(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  WRET(cpu, 0, g_focus_hwnd);
}

void win_user32_SetCapture(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t prev = g_capture_hwnd;
  g_capture_hwnd = WA(cpu, 0);
  WRET(cpu, 1, prev);
}

void win_user32_ReleaseCapture(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  int had = g_capture_hwnd != 0;
  g_capture_hwnd = 0;
  WRET(cpu, 0, had ? TRUE : FALSE);
}

void win_user32_ClientToScreen(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t p = WA(cpu, 1);
  POINT pt;
  if (!p || !g_range(cpu, p, (uint32_t)sizeof pt)) { WRET(cpu, 2, FALSE); return; }
  memcpy(&pt, cpu->mem + p, sizeof pt);
  win32_window_t *win = win_of(WA(cpu, 0));
  if (win) { pt.x += win->x; pt.y += win->y; }
  memcpy(cpu->mem + p, &pt, sizeof pt);
  WRET(cpu, 2, TRUE);
}

void win_user32_ScreenToClient(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t p = WA(cpu, 1);
  POINT pt;
  if (!p || !g_range(cpu, p, (uint32_t)sizeof pt)) { WRET(cpu, 2, FALSE); return; }
  memcpy(&pt, cpu->mem + p, sizeof pt);
  win32_window_t *win = win_of(WA(cpu, 0));
  if (win) { pt.x -= win->x; pt.y -= win->y; }
  memcpy(cpu->mem + p, &pt, sizeof pt);
  WRET(cpu, 2, TRUE);
}

void win_user32_SetCursor(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t prev = g_cursor_handle;
  g_cursor_handle = WA(cpu, 0);
  WRET(cpu, 1, prev);
}

void win_user32_GetCursor(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  WRET(cpu, 0, g_cursor_handle);
}

void win_user32_LoadCursorA(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t name = WA(cpu, 1);
  /* predefined cursors are resource ids in the low word */
  WRET(cpu, 2, (name && name < 0x10000u) ? (0x00050000u | name) : 0x00050001u);
}

void win_user32_LoadIconA(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t name = WA(cpu, 1);
  WRET(cpu, 2, (name && name < 0x10000u) ? (0x00060000u | name) : 0x00060001u);
}

void win_user32_ShowCursor(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t show = WA(cpu, 0);
  g_cursor_show_count += show ? 1 : -1;
  WRET(cpu, 1, (uint32_t)(int32_t)g_cursor_show_count);
}

void win_user32_SetCursorPos(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  g_mouse_x = (int)WA(cpu, 0);
  g_mouse_y = (int)WA(cpu, 1);
  if (gui_probe_on()) {
    g_guiprobe.cursor_set++;
    if (g_guiprobe.cursor_set <= 12)
      win32_logf("gui-input-setcursor: #%u (%d,%d)\n",
                 g_guiprobe.cursor_set, g_mouse_x, g_mouse_y);
    gui_probe_stats();
  }
  WRET(cpu, 2, TRUE);
}

void win_user32_GetCursorPos(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t p = WA(cpu, 0);
  POINT pt;
  pt.x = g_mouse_x;
  pt.y = g_mouse_y;
  if (p && g_range(cpu, p, (uint32_t)sizeof pt)) memcpy(cpu->mem + p, &pt, sizeof pt);
  if (gui_probe_on()) {
    uint32_t ra = (uint32_t)g_ld32(cpu, win_sp_);
    g_guiprobe.cursor_get++;
    g_guiprobe.last_mx = (unsigned)g_mouse_x;
    g_guiprobe.last_my = (unsigned)g_mouse_y;
    if (g_guiprobe.cursor_get <= 8)
      win32_logf("gui-input-cursor: #%u (%d,%d) ret=%x\n",
                 g_guiprobe.cursor_get, pt.x, pt.y, (unsigned)ra);
    gui_probe_stats();
  }
  WRET(cpu, 1, TRUE);
}

/* ====================================================================== */
/* 11. Device contexts and painting                                       */
/* ====================================================================== */
void win_user32_GetDC(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  /* every window shares one dummy DC: painting is a no-op */
  WRET(cpu, 1, 0x00040001u);
}

void win_user32_ReleaseDC(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  WRET(cpu, 2, TRUE);
}

void win_user32_BeginPaint(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t hwnd = WA(cpu, 0), p = WA(cpu, 1);
  win32_window_t *win = win_of(hwnd);
  PAINTSTRUCT ps;
  memset(&ps, 0, sizeof ps);
  ps.hdc = 0x00040001u;
  ps.fErase = TRUE;
  if (win) {
    ps.rcPaint.left = 0;
    ps.rcPaint.top = 0;
    ps.rcPaint.right = win->w;
    ps.rcPaint.bottom = win->h;
  }
  if (p && g_range(cpu, p, (uint32_t)sizeof ps)) memcpy(cpu->mem + p, &ps, sizeof ps);
  if (win) win->invalidated = 0;
  WRET(cpu, 2, 0x00040001u);
}

void win_user32_EndPaint(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  WRET(cpu, 2, TRUE);
}

/* ====================================================================== */
/* 12. Timers, keyboard                                                   */
/* ====================================================================== */
void win_user32_SetTimer(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t hwnd = WA(cpu, 0), id = WA(cpu, 1), elapse = WA(cpu, 2);
  int slot = -1;
  ui_init();
  for (int i = 0; i < WIN32_MAX_TIMERS; i++)
    if (g_timers[i].used && g_timers[i].hwnd == hwnd && g_timers[i].id == id) {
      slot = i;
      break;
    }
  if (slot < 0)
    for (int i = 0; i < WIN32_MAX_TIMERS; i++)
      if (!g_timers[i].used) { slot = i; break; }
  if (slot < 0) { WRET(cpu, 4, 0); return; }
  g_timers[slot].used = 1;
  g_timers[slot].hwnd = hwnd;
  g_timers[slot].id = id ? id : (uint32_t)(slot + 1);
  g_timers[slot].elapse = elapse;
  g_timers[slot].proc = WA(cpu, 3);
  g_timers[slot].next_ms = os_tick_ms() + (elapse ? elapse : 1);
  WRET(cpu, 4, g_timers[slot].id);
}

void win_user32_KillTimer(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t hwnd = WA(cpu, 0), id = WA(cpu, 1);
  for (int i = 0; i < WIN32_MAX_TIMERS; i++) {
    if (g_timers[i].used && g_timers[i].hwnd == hwnd && g_timers[i].id == id) {
      g_timers[i].used = 0;
      WRET(cpu, 2, TRUE);
      return;
    }
  }
  WRET(cpu, 2, FALSE);
}

void win_user32_GetKeyState(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t vk = WA(cpu, 0);
  if (gui_probe_on()) {
    g_guiprobe.key_state++;
    g_guiprobe.last_vk = vk;
    if (g_guiprobe.key_state <= 12)
      win32_logf("gui-input-keystate: GetKeyState vk=%x -> %x\n",
                 (unsigned)vk,
                 (unsigned)(vk < 256 ? (uint32_t)(int32_t)(int8_t)g_key_state[vk]
                                     : 0));
    gui_probe_stats();
  }
  WRET(cpu, 1, vk < 256 ? (uint32_t)(int32_t)(int8_t)g_key_state[vk] : 0);
}

void win_user32_GetAsyncKeyState(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t vk = WA(cpu, 0);
  uint32_t v = 0;
  if (vk < 256) {
    v = (uint32_t)(int32_t)(int8_t)g_key_async[vk];
    if (g_key_async[vk] & 0x80) v |= 0x8000u | 0x0001u;
    g_key_async[vk] &= (unsigned char)~0x01u;
  }
  if (gui_probe_on()) {
    g_guiprobe.async_state++;
    g_guiprobe.last_vk = vk;
    if (g_guiprobe.async_state <= 12)
      win32_logf("gui-input-keystate: GetAsyncKeyState vk=%x -> %x\n",
                 (unsigned)vk, (unsigned)v);
    gui_probe_stats();
  }
  WRET(cpu, 1, v);
}

void win_user32_GetKeyboardState(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t p = WA(cpu, 0);
  if (p && g_range(cpu, p, 256)) memcpy(cpu->mem + p, g_key_state, 256);
  if (gui_probe_on()) {
    uint32_t ra = (uint32_t)g_ld32(cpu, win_sp_);
    g_guiprobe.kbd_state++;
    if (g_guiprobe.kbd_state <= 8) {
      unsigned down = 0;
      for (int i = 0; i < 256; i++) if (g_key_state[i] & 0x80) down++;
      win32_logf("gui-input-kbdstate: #%u down=%u ret=%x\n",
                 g_guiprobe.kbd_state, down, (unsigned)ra);
    }
    gui_probe_stats();
  }
  WRET(cpu, 1, TRUE);
}

void win_user32_MapVirtualKeyA(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t code = WA(cpu, 0), type = WA(cpu, 1);
  if (type == 0) { WRET(cpu, 2, code); return; }        /* VK -> VSC (approx) */
  if (type == 1) { WRET(cpu, 2, code); return; }        /* VSC -> VK */
  if (type == 2) { WRET(cpu, 2, code < 0x80 ? code : 0); return; }  /* VK -> char */
  WRET(cpu, 2, 0);
}

/* ====================================================================== */
/* 13. MessageBox / beep / misc                                           */
/* ====================================================================== */
void win_user32_MessageBoxA(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  /* MessageBoxA(hwnd, lpText, lpCaption, uType): WA(1) is the message TEXT,
   * WA(2) the caption.  Both are logged verbatim (the CRT abort box puts its
   * diagnostic, e.g. "R6025 - pure virtual function call", in the text). */
  char text[512], caption[128];
  uint32_t type = WA(cpu, 3);
  g_strcpy_out(cpu, WA(cpu, 1), text, sizeof text);
  g_strcpy_out(cpu, WA(cpu, 2), caption, sizeof caption);
  int r = IDOK;
  if (g_display && g_display->message_box)
    r = g_display->message_box(g_display_user, text, caption, type);
  win32_logf("MessageBoxA(hwnd=0x%08x, type=0x%x) caption=\"%s\" text=\"%s\""
             " -> %d",
             (unsigned)WA(cpu, 0), (unsigned)type, caption, text, r);
  WRET(cpu, 4, (uint32_t)r);
}

void win_user32_GetSystemMetrics(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  {
    int idx = (int)WA(cpu, 0);
    uint32_t r = (uint32_t)win32_screen_metric(idx);
    if (ws_trace() &&
        (idx == 0 || idx == 1 || idx == 4 || idx == 16 || idx == 17 ||
         idx == 35 || idx == 36 || idx == 80 || idx == 81))
      win32_logf("ws: GetSystemMetrics(%d) -> %u caller=%x", idx, (unsigned)r,
                 g_ld32(cpu, win_sp_));
    WRET(cpu, 1, r);
  }
}

void win_user32_MessageBeep(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  if (g_display && g_display->beep) g_display->beep(g_display_user, WA(cpu, 0));
  WRET(cpu, 1, TRUE);
}

void win_user32_GetDesktopWindow(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  for (int i = 0; i < WIN32_MAX_WINDOWS; i++)
    if (g_windows[i].used) { WRET(cpu, 0, g_windows[i].hwnd); return; }
  WRET(cpu, 0, 0x00000100u);
}

void win_user32_GetParent(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  WRET(cpu, 1, 0);
}

void win_user32_GetWindow(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t hwnd = WA(cpu, 0), cmd = WA(cpu, 1);
  int start = (int)(hwnd - HWND_BASE) + 1;
  if (start < 0) start = 0;
  if (cmd == GW_HWNDNEXT) {
    for (int i = start; i < WIN32_MAX_WINDOWS; i++)
      if (g_windows[i].used) { WRET(cpu, 2, g_windows[i].hwnd); return; }
  } else if (cmd == GW_HWNDPREV || cmd == GW_HWNDFIRST) {
    for (int i = 0; i < WIN32_MAX_WINDOWS; i++)
      if (g_windows[i].used) { WRET(cpu, 2, g_windows[i].hwnd); return; }
  }
  WRET(cpu, 2, 0);
}

void win_user32_GetTopWindow(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  for (int i = 0; i < WIN32_MAX_WINDOWS; i++)
    if (g_windows[i].used) { WRET(cpu, 1, g_windows[i].hwnd); return; }
  WRET(cpu, 1, 0);
}

void win_user32_GetActiveWindow(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  WRET(cpu, 0, g_active_hwnd);
}

void win_user32_SetActiveWindow(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t prev = g_active_hwnd;
  g_active_hwnd = WA(cpu, 0);
  WRET(cpu, 1, prev);
}

void win_user32_SetForegroundWindow(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  g_foreground_hwnd = WA(cpu, 0);
  WRET(cpu, 1, TRUE);
}

void win_user32_GetForegroundWindow(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  WRET(cpu, 0, g_foreground_hwnd);
}

void win_user32_IsWindow(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  WRET(cpu, 1, win_of(WA(cpu, 0)) ? TRUE : FALSE);
}

void win_user32_IsWindowVisible(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  win32_window_t *win = win_of(WA(cpu, 0));
  WRET(cpu, 1, win && win->visible ? TRUE : FALSE);
}

void win_user32_GetWindowThreadProcessId(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t p = WA(cpu, 1);
  if (p) g_st32(cpu, p, 0x4C4Eu);
  WRET(cpu, 2, 0x4C4Eu);
}

/* ====================================================================== */
/* 14. Display modes and dialogs                                          */
/* ====================================================================== */
void win_user32_ChangeDisplaySettingsA(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t dm = WA(cpu, 0);
  DEVMODEA m;
  if (dm && g_range(cpu, dm, (uint32_t)sizeof m)) {
    memcpy(&m, cpu->mem + dm, sizeof m);
    if (m.dmFields & DM_PELSWIDTH) g_screen_w = (int)m.dmPelsWidth;
    if (m.dmFields & DM_PELSHEIGHT) g_screen_h = (int)m.dmPelsHeight;
    win32_logf("win32: ChangeDisplaySettingsA(%ux%u %ubpp)", (unsigned)g_screen_w,
               (unsigned)g_screen_h, (unsigned)m.dmBitsPerPel);
  }
  if (ws_trace())
    win32_logf("ws: ChangeDisplaySettingsA(dm=%x) -> screen=%dx%d caller=%x",
               (unsigned)dm, g_screen_w, g_screen_h, g_ld32(cpu, win_sp_));
  WRET(cpu, 2, DISP_CHANGE_SUCCESSFUL);
}

/* Modes a 2002 game expects to find; index 0 is always the active mode. */
static const struct { unsigned w, h, bpp; } g_modes[] = {
  { 0, 0, 32 },          /* placeholder: filled with the current mode */
  { 640, 480, 32 }, { 640, 480, 16 },
  { 800, 600, 32 }, { 800, 600, 16 },
  { 1024, 768, 32 }, { 1024, 768, 16 },
  { 1152, 864, 32 },
  { 1280, 720, 32 }, { 1280, 1024, 32 },
  { 1600, 900, 32 }, { 1600, 1200, 32 },
  { 1920, 1080, 32 }, { 1920, 1200, 32 }
};

void win_user32_EnumDisplaySettingsA(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t mode = WA(cpu, 1), p = WA(cpu, 2);
  DEVMODEA m;
  int w = 1280, h = 720;
  const unsigned nmode = (unsigned)(sizeof g_modes / sizeof g_modes[0]);
  screen_size(&w, &h);
  if (ws_trace())
    win32_logf("ws: EnumDisplaySettingsA(mode=%u) -> current screen=%dx%d"
               " caller=%x",
               (unsigned)mode, w, h, g_ld32(cpu, win_sp_));
  if (mode != ENUM_CURRENT_SETTINGS) {
    /* walking the list by index is how the renderer discovers modes */
    if (mode >= nmode) { WRET(cpu, 3, FALSE); return; }
    memset(&m, 0, sizeof m);
    m.dmSpecVersion = DM_SPECVERSION;
    m.dmSize = (WORD)sizeof m;
    m.dmFields = DM_BITSPERPEL | DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYFREQUENCY;
    if (mode == 0) {
      m.dmPelsWidth = (DWORD)w;
      m.dmPelsHeight = (DWORD)h;
      m.dmBitsPerPel = 32;
    } else {
      m.dmPelsWidth = g_modes[mode].w;
      m.dmPelsHeight = g_modes[mode].h;
      m.dmBitsPerPel = g_modes[mode].bpp;
    }
    m.dmDisplayFrequency = 60;
    if (p && g_range(cpu, p, (uint32_t)sizeof m)) memcpy(cpu->mem + p, &m, sizeof m);
    WRET(cpu, 3, TRUE);
    return;
  }
  memset(&m, 0, sizeof m);
  m.dmSpecVersion = DM_SPECVERSION;
  m.dmSize = (WORD)sizeof m;
  m.dmFields = DM_BITSPERPEL | DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYFREQUENCY;
  m.dmBitsPerPel = 32;
  m.dmPelsWidth = (DWORD)g_screen_w;
  m.dmPelsHeight = (DWORD)g_screen_h;
  m.dmDisplayFrequency = 60;
  if (p && g_range(cpu, p, (uint32_t)sizeof m)) memcpy(cpu->mem + p, &m, sizeof m);
  WRET(cpu, 3, TRUE);
}

void win_user32_GetDlgItem(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  WRET(cpu, 2, 0);
}

void win_user32_CreateDialogParamA(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  win32_logf("win32: CreateDialogParamA is not supported (no dialog resources)");
  WRET(cpu, 5, 0);
}

void win_user32_EndDialog(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  WRET(cpu, 2, TRUE);
}

/* ====================================================================== */
/* 15. Text drawing (no-op: the renderer owns the frame buffer)           */
/* ====================================================================== */
void win_user32_DrawTextA(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t text = WA(cpu, 1), count = WA(cpu, 2);
  unsigned n = count == 0xFFFFFFFFu ? 0xFFFFFFFFu : count;
  uint32_t len = 0;
  if (text) {
    while (len < n && g_ld8(cpu, text + len)) len++;
  }
  WRET(cpu, 5, len);   /* "text height" in pixels: harmless for layout maths */
}

void win_user32_DrawTextW(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t text = WA(cpu, 1), count = WA(cpu, 2);
  unsigned n = count == 0xFFFFFFFFu ? 0xFFFFFFFFu : count;
  uint32_t len = 0;
  if (text) while (len < n && g_ld16(cpu, text + len * 2)) len++;
  WRET(cpu, 5, len);
}

/* ====================================================================== */
/* 16. wsprintfA -- cdecl varargs!                                        */
/* ====================================================================== */
/* The guest calls wsprintfA via `call`, pushes the arguments and pops them
 * itself (cdecl), so the stub only removes the return address.  Supported
 * conversions: %s %c %d %i %u %x %X %p %% with width/zero-pad. */
void win_user32_wsprintfA(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t dst = WA(cpu, 0);
  uint32_t fmt_addr = WA(cpu, 1);
  char fmt[256], out[1024];
  unsigned olen = 0;
  unsigned argi = 2;
  g_strcpy_out(cpu, fmt_addr, fmt, sizeof fmt);
  for (unsigned i = 0; fmt[i] && olen + 2 < sizeof out; i++) {
    if (fmt[i] != '%') { out[olen++] = fmt[i]; continue; }
    i++;
    int zero = 0, lng = 0, width = 0;
    if (fmt[i] == '0') { zero = 1; }
    while (fmt[i] >= '0' && fmt[i] <= '9') { width = width * 10 + (fmt[i] - '0'); i++; }
    if (fmt[i] == 'l') { lng = 1; i++; }
    (void)lng;
    char tmp[32];
    unsigned n = 0;
    switch (fmt[i]) {
      case 's': {
        char s[256];
        g_strcpy_out(cpu, WA(cpu, argi++), s, sizeof s);
        for (unsigned k = 0; s[k] && olen + 2 < sizeof out; k++) out[olen++] = s[k];
        break;
      }
      case 'c':
        out[olen++] = (char)(WA(cpu, argi++) & 0xFF);
        break;
      case 'd': case 'i': {
        int32_t v = (int32_t)WA(cpu, argi++);
        uint32_t uv = v < 0 ? (uint32_t)(-v) : (uint32_t)v;
        if (v < 0 && olen + 2 < sizeof out) out[olen++] = '-';
        do { tmp[n++] = (char)('0' + uv % 10); uv /= 10; } while (uv);
        while (n) out[olen++] = tmp[--n];
        break;
      }
      case 'u': case 'x': case 'X': {
        uint32_t v = WA(cpu, argi++);
        unsigned base = (fmt[i] == 'u') ? 10u : 16u;
        const char *digits = (fmt[i] == 'X') ? "0123456789ABCDEF" : "0123456789abcdef";
        do { tmp[n++] = digits[v % base]; v /= base; } while (v);
        if ((unsigned)width > n && zero)
          while ((unsigned)width > n && olen + 2 < sizeof out) { out[olen++] = '0'; n++; }
        while (n) out[olen++] = tmp[--n];
        break;
      }
      case 'p': {
        uint32_t v = WA(cpu, argi++);
        out[olen++] = '0';
        out[olen++] = 'x';
        for (int sh = 28; sh >= 0; sh -= 4)
          out[olen++] = "0123456789abcdef"[(v >> sh) & 0xF];
        break;
      }
      case '%':
        out[olen++] = '%';
        break;
      default:
        out[olen++] = fmt[i] ? fmt[i] : '%';
        break;
    }
  }
  out[olen] = 0;
  for (unsigned i = 0; i <= olen; i++) g_st8(cpu, dst + i, (uint8_t)out[i]);
  cpu->eax = olen;
  WEND_CDECL(cpu);
}
