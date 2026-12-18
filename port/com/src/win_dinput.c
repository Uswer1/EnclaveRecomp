/* win_dinput.c -- DirectInput shim: the IDirectInput(7|8) root object and the
 *                 IDirectInputDevice(7|8) device objects.
 *
 * WHAT THE ENGINE ACTUALLY IMPORTS
 *   MSystem.dll imports DINPUT.dll!DirectInputCreateA (DirectInput 7 ABI) and
 *   that is the single dinput import in the whole game.  DirectInputCreateA,
 *   DirectInputCreateW, DirectInputCreateEx and DirectInput8Create are all
 *   provided here and share one implementation: the only difference is which
 *   root vtable the object carries (v7 has CreateDeviceEx at slot 8, v8 has
 *   FindDevice/EnumDevicesBySemantics/ConfigureDevices there).
 *
 * WHERE THE STATE COMES FROM
 *   The Android input ring (port/apk/jni/input_android.c) publishes key state
 *   through win32_set_key_state(), which is exactly what user32's
 *   GetKeyboardState reads.  The keyboard device therefore asks the shim for
 *   that array (one re-entrant stub call per poll) and maps VK -> DIK
 *   scancode.  Mouse deltas come from a documented hook or, failing that,
 *   GetCursorPos().  A real gamepad can be fed in through
 *   win32_dinput_joystick_state(); the default joystick state is neutral.
 *
 * REAL vs ACCEPTING
 *   Every method below is implemented.  The ones that only accept and return
 *   DI_OK are the ones a 2002 game cannot observe (force feedback, action
 *   maps, image info); see README.md for the per-method table.
 */
#include "win32_internal.h"
#include "com_guest.h"

/* ====================================================================== */
/* 1. Per-device host-private state                                       */
/* ====================================================================== */
typedef struct didev_state {
  uint32_t acquired;
  uint32_t coop_hwnd;
  uint32_t coop_flags;
  uint32_t event_handle;
  uint32_t fmt_size;        /* dwDataSize of the last SetDataFormat       */
  uint32_t fmt_numobjs;
  uint32_t fmt_ptr;
  int32_t  mouse_x, mouse_y;/* absolute position at the previous poll     */
  int32_t  range_min[8];
  int32_t  range_max[8];
  uint32_t deadzone[8];
  uint32_t saturation[8];
  uint32_t have_range;      /* bitmask of axes with a stored range         */
  uint32_t have_deadzone;
  uint32_t have_saturation;
  /* buffered-input bridge (GetDeviceData): the engine polls only the buffered
   * queue, so the shim keeps the previously reported state and turns each
   * change into a DIDEVICEOBJECTDATA entry. */
  uint32_t snap_ptr;        /* guest arena, 256 bytes: last reported DIK   */
  uint32_t snap_valid;
  uint32_t last_buttons;    /* mouse buttons at the previous report        */
  uint32_t ev_seq;          /* dwSequence counter                          */
} didev_state;

COM_ASSERT_STATE(didev_state);

#define DIDEVCAPS_DEFAULT_AXES 6

static didev_state *dev_state(com_object *o) {
  return (didev_state *)com_object_state(o);
}

/* ====================================================================== */
/* 2. Vtables                                                             */
/* ====================================================================== */
/* IDirectInput7 (DirectInput 7): IUnknown + CreateDevice, EnumDevices,
 * GetDeviceStatus, RunControlPanel, Initialize, CreateDeviceEx. */
static const com_method g_input7_methods[9] = {
  COM_METHOD(IUnknown, QueryInterface, 3),
  COM_METHOD(IUnknown, AddRef, 1),
  COM_METHOD(IUnknown, Release, 1),
  COM_METHOD(IDirectInput, CreateDevice, 4),
  COM_METHOD(IDirectInput, EnumDevices, 5),
  COM_METHOD(IDirectInput, GetDeviceStatus, 2),
  COM_METHOD(IDirectInput, RunControlPanel, 3),
  COM_METHOD(IDirectInput, Initialize, 3),
  COM_METHOD(IDirectInput, CreateDeviceEx, 5)
};

/* IDirectInput8: the first eight slots are identical to v7, then FindDevice,
 * EnumDevicesBySemantics and ConfigureDevices. */
static const com_method g_input8_methods[11] = {
  COM_METHOD(IUnknown, QueryInterface, 3),
  COM_METHOD(IUnknown, AddRef, 1),
  COM_METHOD(IUnknown, Release, 1),
  COM_METHOD(IDirectInput, CreateDevice, 4),
  COM_METHOD(IDirectInput, EnumDevices, 5),
  COM_METHOD(IDirectInput, GetDeviceStatus, 2),
  COM_METHOD(IDirectInput, RunControlPanel, 3),
  COM_METHOD(IDirectInput, Initialize, 3),
  COM_METHOD(IDirectInput8, FindDevice, 4),
  COM_METHOD(IDirectInput8, EnumDevicesBySemantics, 6),
  COM_METHOD(IDirectInput8, ConfigureDevices, 5)
};

/* IDirectInputDevice8.  Slots 0..17 are the IDirectInputDevice7 prefix (and
 * 0..25 the IDirectInputDevice2 prefix), so this one vtable is reported for
 * every device IID a 2002 game may query for. */
static const com_method g_didev_methods[32] = {
  COM_METHOD(IUnknown, QueryInterface, 3),
  COM_METHOD(IUnknown, AddRef, 1),
  COM_METHOD(IUnknown, Release, 1),
  COM_METHOD(IDirectInputDevice8, GetCapabilities, 2),
  COM_METHOD(IDirectInputDevice8, EnumObjects, 4),
  COM_METHOD(IDirectInputDevice8, GetProperty, 3),
  COM_METHOD(IDirectInputDevice8, SetProperty, 3),
  COM_METHOD(IDirectInputDevice8, Acquire, 1),
  COM_METHOD(IDirectInputDevice8, Unacquire, 1),
  COM_METHOD(IDirectInputDevice8, GetDeviceState, 3),
  COM_METHOD(IDirectInputDevice8, GetDeviceData, 5),
  COM_METHOD(IDirectInputDevice8, SetDataFormat, 2),
  COM_METHOD(IDirectInputDevice8, SetEventNotification, 2),
  COM_METHOD(IDirectInputDevice8, SetCooperativeLevel, 3),
  COM_METHOD(IDirectInputDevice8, GetObjectInfo, 4),
  COM_METHOD(IDirectInputDevice8, GetDeviceInfo, 2),
  COM_METHOD(IDirectInputDevice8, RunControlPanel, 3),
  COM_METHOD(IDirectInputDevice8, Initialize, 4),
  COM_METHOD(IDirectInputDevice8, CreateEffect, 5),
  COM_METHOD(IDirectInputDevice8, EnumEffects, 4),
  COM_METHOD(IDirectInputDevice8, GetEffectInfo, 3),
  COM_METHOD(IDirectInputDevice8, GetForceFeedbackState, 2),
  COM_METHOD(IDirectInputDevice8, SendForceFeedbackCommand, 2),
  COM_METHOD(IDirectInputDevice8, EnumCreatedEffectObjects, 4),
  COM_METHOD(IDirectInputDevice8, Escape, 2),
  COM_METHOD(IDirectInputDevice8, Poll, 1),
  COM_METHOD(IDirectInputDevice8, SendDeviceData, 5),
  COM_METHOD(IDirectInputDevice8, EnumEffectsInFile, 5),
  COM_METHOD(IDirectInputDevice8, WriteEffectToFile, 5),
  COM_METHOD(IDirectInputDevice8, BuildActionMap, 4),
  COM_METHOD(IDirectInputDevice8, SetActionMap, 4),
  COM_METHOD(IDirectInputDevice8, GetImageInfo, 2)
};

/* ====================================================================== */
/* 3. Small guest-scratch helpers                                         */
/* ====================================================================== */
/* The scratch blocks live in the COM arena; they stay valid for as long as
 * the arena's bump pointer covers them (a rebind to another CPU resets it). */
static int arena_holds(uint32_t p, uint32_t n) {
  uint32_t b = com_guest_arena_base();
  if (!p || !b || p < b) return 0;
  return (p - b) + n <= com_guest_arena_used();
}

static uint32_t scratch(uint32_t *slot, uint32_t bytes) {
  if (arena_holds(*slot, bytes)) return *slot;
  *slot = com_guest_alloc(bytes, 16);
  return *slot;
}

/* ====================================================================== */
/* 4. Hooks the platform layer can drive                                  */
/* ====================================================================== */
static int32_t g_mouse_hook_x;
static int32_t g_mouse_hook_y;
static int g_mouse_hook_valid;

void win32_dinput_mouse_position(int x, int y) {
  g_mouse_hook_x = x;
  g_mouse_hook_y = y;
  g_mouse_hook_valid = 1;
}

static win32_joystick_state g_joy;
static int g_joy_ready;

void win32_dinput_joystick_state(const win32_joystick_state *st) {
  if (!st) return;
  g_joy = *st;
  g_joy_ready = 1;
}

static const win32_joystick_state *joy_state(void) {
  if (!g_joy_ready) {
    memset(&g_joy, 0, sizeof g_joy);
    for (int i = 0; i < 4; i++) g_joy.pov[i] = 0xFFFFFFFFu;  /* centred */
    g_joy_ready = 1;
  }
  return &g_joy;
}

/* ====================================================================== */
/* 4b. Bring-up probes (default off)                                      */
/* ====================================================================== */
/* Before this round the engine's DirectInput use was only *assumed* ("devices
 * created, state polled"); nothing measured which vtable slots fire, how often,
 * or whether anything a touch could produce ever lands in the bytes the guest
 * reads.  The probes below answer exactly that, with counters and a state
 * digest, and they add nothing to the guest's timeline unless a switch is set:
 *
 *   SREC_INPUT_DEV=1   host: probes on, plus a scripted injection once a second
 *                      (key press, pointer move, button press) so the whole
 *                      Android -> JNI -> shim -> guest-buffer path can be
 *                      exercised without a touchscreen.
 *   SREC_INPUT_TOUCH=1 host: probes on, no injection (device-equivalent run).
 *   win32_dinput_probe_enable(1) on Android: the Java touch switch reaches the
 *                      shim through input_android.c (see EnclaveInput), so the
 *                      device log shows the same poll counters.
 *
 * The injection uses the same two entry points the Android layer uses
 * (win32_set_key_state + win32_dinput_mouse_position), so what is measured is
 * the production path, not a parallel one. */
typedef struct sr_diprobe {
  unsigned create;      /* CreateDevice / CreateDeviceEx for the class      */
  unsigned acquire;     /* Acquire / Unacquire                             */
  unsigned fmt;         /* SetDataFormat                                    */
  unsigned fmt_size;    /* last dwDataSize it installed                     */
  unsigned fmt_objs;    /* last dwNumObjs                                   */
  unsigned state;       /* GetDeviceState calls                             */
  unsigned state_cb;    /* first cbData                                     */
  unsigned dst;         /* last destination buffer                          */
  unsigned data;        /* GetDeviceData calls                              */
  unsigned data_in;     /* first *pdwInOut on entry                         */
  unsigned poll;        /* Poll calls                                       */
  unsigned caps;        /* GetCapabilities calls                            */
  unsigned setprop;     /* SetProperty calls                                */
  unsigned enumobj;     /* EnumObjects calls                                */
  unsigned changes;     /* GetDeviceState calls whose payload differed      */
  unsigned hash;        /* digest of the last payload written               */
  unsigned events;      /* buffered events handed to the guest              */
  unsigned last_out;    /* events in the last GetDeviceData answer           */
  unsigned last_log;    /* os_tick_ms of the last stats line                */
} sr_diprobe;

static sr_diprobe g_diprobe[3];
static int g_diprobe_force = -1;   /* -1 = read the env once, 1 = forced on */
static int g_diprobe_env = -1;
static int g_inject_env = -1;

static int sr_env_on(const char *name) {
#if defined(__ANDROID__)
  (void)name;                     /* the Java switch is the only device input */
  return 0;
#else
  /* Both the harness and the Android build are freestanding w.r.t. libc, so
   * the host branch asks Win32 (kernel32 is linked by the harness and by the
   * port) instead of getenv. */
  {
    extern __declspec(dllimport) unsigned long __stdcall
        GetEnvironmentVariableA(const char *, char *, unsigned long);
    char b[8];
    unsigned long n = GetEnvironmentVariableA(name, b, 8u);
    return (n > 0 && n < 8u && b[0] && b[0] != '0') ? 1 : 0;
  }
#endif
}

void win32_dinput_probe_enable(int on) {
  if (on) g_diprobe_force = 1;
}

static int sr_probe_on(void) {
  if (g_diprobe_force == 1) return 1;
  if (g_diprobe_env < 0) {
    int a = sr_env_on("SREC_INPUT_DEV");
    int b = sr_env_on("SREC_INPUT_TOUCH");
    int c = sr_env_on("SREC_INPUT_PROBE");
    g_diprobe_env = a || b || c;
    win32_logf("dinput-probe: switch DEV=%d TOUCH=%d PROBE=%d -> %s\n", a, b, c,
               g_diprobe_env == 1 ? "on" : "off");
  }
  return g_diprobe_env == 1;
}

/* Host-only scripted injection: one step per second, eight steps, so a 60 s run
 * covers every state transition several times. */
static int sr_inject_on(void) {
  if (g_inject_env < 0) g_inject_env = sr_env_on("SREC_INPUT_DEV");
  return g_inject_env == 1;
}


static int sr_kind_index(uint32_t kind) {
  unsigned i = kind - (uint32_t)COM_KIND_DIDEV_KEYBOARD;
  return i < 3u ? (int)i : -1;
}

static const char *sr_kind_name(int i) {
  static const char *names[3] = { "keyboard", "mouse", "joystick" };
  return (i >= 0 && i < 3) ? names[i] : "?";
}

/* Every poll logs a change line when the payload the guest receives differs
 * from the previous one, plus a stats line every 5 s.  Both are cheap and keep
 * a 150 s run readable. */
static void sr_probe_state(cpu_t *cpu, uint32_t kind, uint32_t dst,
                           const void *buf, uint32_t n) {
  int idx = sr_kind_index(kind);
  sr_diprobe *p;
  const uint8_t *b = (const uint8_t *)buf;
  uint32_t h = 2166136261u;
  uint64_t now;
  if (idx < 0) return;
  if (!sr_probe_on()) return;
  p = &g_diprobe[idx];
  now = os_tick_ms();
  for (uint32_t i = 0; i < n; i++) h = (h ^ b[i]) * 16777619u;
  p->state++;
  p->dst = dst;
  if (h != p->hash) {
    p->hash = h;
    p->changes++;
    if (kind == COM_KIND_DIDEV_KEYBOARD) {
      char down[64];
      unsigned k = 0;
      down[0] = 0;
      for (uint32_t i = 0; i < n && k + 4 < sizeof down; i++) {
        if (!b[i]) continue;
        win32_format(down + k, (uint32_t)(sizeof down - k), "%s%02X",
                     k ? "," : "", (unsigned)i);
        k = (unsigned)strlen(down);
      }
      win32_logf("dinput-state keyboard #%u dst=%x n=%u dik=%s\n",
                 p->changes, (unsigned)dst, (unsigned)n,
                 down[0] ? down : "-");
    } else if (kind == COM_KIND_DIDEV_MOUSE) {
      int32_t lx = 0, ly = 0, lz = 0;
      if (n >= 4) memcpy(&lx, b + 0, 4);
      if (n >= 8) memcpy(&ly, b + 4, 4);
      if (n >= 12) memcpy(&lz, b + 8, 4);
      win32_logf("dinput-state mouse #%u dst=%x n=%u x=%d y=%d z=%d "
                 "btn=%u\n",
                 p->changes, (unsigned)dst, (unsigned)n, (int)lx, (int)ly,
                 (int)lz, n > 12 ? (unsigned)b[12] : 0u);
    } else {
      win32_logf("dinput-state joystick #%u dst=%x n=%u\n", p->changes,
                 (unsigned)dst, (unsigned)n);
    }
  }
  if (!p->last_log || now - p->last_log >= 5000u) {
    p->last_log = (unsigned)now;
    win32_logf("dinput-stats %s: create=%u acq=%u fmt=%u(size=%u objs=%u) "
               "state=%u(cb=%u changes=%u) data=%u(in=%u) poll=%u caps=%u "
               "setprop=%u enumobj=%u\n",
               sr_kind_name(idx), p->create, p->acquire, p->fmt, p->fmt_size,
               p->fmt_objs, p->state, p->state_cb, p->changes, p->data,
               p->data_in, p->poll, p->caps, p->setprop, p->enumobj);
  }
  (void)cpu;
}

/* ====================================================================== */
/* 5. Virtual key -> DirectInput scancode                                 */
/* ====================================================================== */
/* DirectInput keyboard state is indexed by hardware scancode (set 1), the DIK_*
 * values.  The shim publishes *virtual key* state, so the table below is the
 * standard VK -> scan translation for the keys the port can generate. */
typedef struct vk_dik_pair {
  uint8_t vk;
  uint8_t dik;
} vk_dik_pair;

static const vk_dik_pair g_vk2dik_pairs[] = {
  { 0x08, 0x0E },  /* BACK      -> DIK_BACK      */
  { 0x09, 0x0F },  /* TAB       -> DIK_TAB       */
  { 0x0C, 0x4C },  /* CLEAR     -> DIK_NUMPAD5   */
  { 0x0D, 0x1C },  /* RETURN    -> DIK_RETURN    */
  { 0x10, 0x2A },  /* SHIFT     -> DIK_LSHIFT    */
  { 0x11, 0x1D },  /* CONTROL   -> DIK_LCONTROL  */
  { 0x12, 0x38 },  /* MENU      -> DIK_LMENU     */
  { 0x13, 0x45 },  /* PAUSE     -> DIK_PAUSE     */
  { 0x14, 0x3A },  /* CAPITAL   -> DIK_CAPITAL   */
  { 0x1B, 0x01 },  /* ESCAPE    -> DIK_ESCAPE    */
  { 0x20, 0x39 },  /* SPACE     -> DIK_SPACE     */
  { 0x21, 0x49 },  /* PRIOR     -> DIK_PRIOR     */
  { 0x22, 0x51 },  /* NEXT      -> DIK_NEXT      */
  { 0x23, 0x4F },  /* END       -> DIK_END       */
  { 0x24, 0x47 },  /* HOME      -> DIK_HOME      */
  /* Arrow keys are EXTENDED scan codes: DIK_LEFT=0xCB, DIK_UP=0xC8,
   * DIK_RIGHT=0xCD, DIK_DOWN=0xD0 (0x4B/0x48/0x4D/0x50 are the NUMPAD
   * cursor keys).  The engine converts extended scancodes 0x80..0xFF to
   * its own key codes 0x148/0x14B/0x14D/0x150 (MSystem CScanKey table
   * "UP"/"LEFT"/"RIGHT"/"DOWN" and the GameWorld front-end key handler
   * GW:10036280); the numpad codes match none of them, so menu focus did
   * not move on real arrow keys / Android DPAD (2026-12-18 morning test).
   * Numpad VK 0x60..0x69 still maps to the numpad DIKs below. */
  { 0x25, 0xCB },  /* LEFT      -> DIK_LEFT      (extended) */
  { 0x26, 0xC8 },  /* UP        -> DIK_UP        (extended) */
  { 0x27, 0xCD },  /* RIGHT     -> DIK_RIGHT     (extended) */
  { 0x28, 0xD0 },  /* DOWN      -> DIK_DOWN      (extended) */
  { 0x2C, 0x37 },  /* SNAPSHOT  -> DIK_SYSRQ     */
  { 0x2D, 0x52 },  /* INSERT    -> DIK_INSERT    */
  { 0x2E, 0x53 },  /* DELETE    -> DIK_DELETE    */
  /* digits 0..9 (top row) */
  { 0x30, 0x0B }, { 0x31, 0x02 }, { 0x32, 0x03 }, { 0x33, 0x04 },
  { 0x34, 0x05 }, { 0x35, 0x06 }, { 0x36, 0x07 }, { 0x37, 0x08 },
  { 0x38, 0x09 }, { 0x39, 0x0A },
  /* letters A..Z */
  { 'A', 0x1E }, { 'B', 0x30 }, { 'C', 0x2E }, { 'D', 0x20 },
  { 'E', 0x12 }, { 'F', 0x21 }, { 'G', 0x22 }, { 'H', 0x23 },
  { 'I', 0x17 }, { 'J', 0x24 }, { 'K', 0x25 }, { 'L', 0x26 },
  { 'M', 0x32 }, { 'N', 0x31 }, { 'O', 0x18 }, { 'P', 0x19 },
  { 'Q', 0x10 }, { 'R', 0x13 }, { 'S', 0x1F }, { 'T', 0x14 },
  { 'U', 0x16 }, { 'V', 0x2F }, { 'W', 0x11 }, { 'X', 0x2D },
  { 'Y', 0x15 }, { 'Z', 0x2C },
  /* Windows keys */
  { 0x5B, 0xDB }, { 0x5C, 0xDC }, { 0x5D, 0xDD },
  /* numeric keypad */
  { 0x60, 0x52 }, { 0x61, 0x4F }, { 0x62, 0x50 }, { 0x63, 0x51 },
  { 0x64, 0x4B }, { 0x65, 0x4C }, { 0x66, 0x4D }, { 0x67, 0x47 },
  { 0x68, 0x48 }, { 0x69, 0x49 },
  { 0x6A, 0x37 },  /* MULTIPLY  -> DIK_MULTIPLY  */
  { 0x6B, 0x4E },  /* ADD       -> DIK_ADD       */
  { 0x6D, 0x4A },  /* SUBTRACT  -> DIK_SUBTRACT  */
  { 0x6E, 0x53 },  /* DECIMAL   -> DIK_DECIMAL   */
  { 0x6F, 0x35 },  /* DIVIDE    -> DIK_DIVIDE    */
  /* function keys */
  { 0x70, 0x3B }, { 0x71, 0x3C }, { 0x72, 0x3D }, { 0x73, 0x3E },
  { 0x74, 0x3F }, { 0x75, 0x40 }, { 0x76, 0x41 }, { 0x77, 0x42 },
  { 0x78, 0x43 }, { 0x79, 0x44 }, { 0x7A, 0x57 }, { 0x7B, 0x58 },
  /* locks */
  { 0x90, 0x45 },  /* NUMLOCK   -> DIK_NUMLOCK   */
  { 0x91, 0x46 },  /* SCROLL    -> DIK_SCROLL    */
  /* left/right modifiers */
  { 0xA0, 0x2A }, { 0xA1, 0x36 },
  { 0xA2, 0x1D }, { 0xA3, 0x9D },
  { 0xA4, 0x38 }, { 0xA5, 0xB8 },
  /* OEM punctuation */
  { 0xBA, 0x27 },  /* OEM_1 ';'  */
  { 0xBB, 0x0D },  /* OEM_PLUS '=' */
  { 0xBC, 0x33 },  /* OEM_COMMA ',' */
  { 0xBD, 0x0C },  /* OEM_MINUS '-' */
  { 0xBE, 0x34 },  /* OEM_PERIOD '.' */
  { 0xBF, 0x35 },  /* OEM_2 '/'  */
  { 0xC0, 0x29 },  /* OEM_3 '`'  */
  { 0xDB, 0x1A }, { 0xDC, 0x2B }, { 0xDD, 0x1B }, { 0xDE, 0x28 },
  { 0xE2, 0x56 }   /* OEM_102 '\' */
};

static uint8_t g_vk2dik[256];
static int g_vk2dik_ready;

static void build_vk2dik(void) {
  memset(g_vk2dik, 0, sizeof g_vk2dik);
  for (unsigned i = 0; i < sizeof g_vk2dik_pairs / sizeof g_vk2dik_pairs[0];
       i++)
    g_vk2dik[g_vk2dik_pairs[i].vk] = g_vk2dik_pairs[i].dik;
  g_vk2dik_ready = 1;
}

/* declared by the win32 shim (user32.c); the win32 layer must not include
 * this header, so the one shared symbol is declared where it is used. */
void win32_set_pointer_tracking(int on);
void win32_set_input_tag(int on);

/* Host-only scripted injection.  Two sequences, chosen by SREC_INPUT_SEQ:
 *   unset / "state"  - the original state-only walk (keyboard W, pointer, button)
 *   "menu"           - a GUI-navigation walk: it publishes every channel the
 *                      Android layer can publish (DirectInput state AND the same
 *                      Win32 messages), so whichever channel the retail front
 *                      end consumes gets fed: pointer positions across the
 *                      640x480 screen, left-button down/up, arrow keys and
 *                      Enter.  One step every SREC_INPUT_MS (default 1000 ms). */
static uint8_t sr_vk2dik_scan(int vk) {
  if (!g_vk2dik_ready) build_vk2dik();
  return (vk >= 0 && vk < 256) ? g_vk2dik[vk] : 0;
}

static int sr_no_post(void) {
  static int v = -1;
  if (v < 0) {
#if defined(__ANDROID__)
    v = 0;
#else
    {
      extern __declspec(dllimport) unsigned long __stdcall
          GetEnvironmentVariableA(const char *, char *, unsigned long);
      char b[8];
      unsigned long n = GetEnvironmentVariableA("SREC_INPUT_NOPOST", b, 8u);
      v = (n > 0 && n < 8u && b[0] && b[0] != '0') ? 1 : 0;
    }
#endif
  }
  return v;
}

static void sr_post_key(int vk, int down) {
  if (sr_no_post()) return;
  uint32_t dik = (uint32_t)sr_vk2dik_scan(vk);
  uint32_t lp = 1u | (dik << 16);
  if (dik >= 0xC0u) lp |= 1u << 24;      /* extended key (arrows etc.) */
  if (!down) lp |= 0xC0000000u;          /* previous state + transition bits */
  win32_post_input(0, down ? 0x0100u : 0x0101u, (uint32_t)vk, lp);
}

static void sr_post_mouse(unsigned msg, int x, int y, uint32_t wp) {
  if (sr_no_post()) return;
  uint32_t lp = ((uint32_t)(uint16_t)y << 16) | (uint32_t)(uint16_t)x;
  win32_post_input(0, msg, wp, lp);
}

/* SREC_INPUT_SEQ: unset/"state" = 0, "menu" = 1 (all channels),
 * "keys" = 2 (arrow keys + Enter only), "mouse" = 3 (pointer +
 * left button only).  Host only; the Android build never injects. */
static int sr_inject_mode(void) {
  static int mode = -1;
  if (mode < 0) {
#if defined(__ANDROID__)
    mode = 0;
#else
    {
      extern __declspec(dllimport) unsigned long __stdcall
          GetEnvironmentVariableA(const char *, char *, unsigned long);
      char b[16];
      unsigned long n = GetEnvironmentVariableA("SREC_INPUT_SEQ", b, 16u);
      mode = 0;
      if (n > 0 && n < 16u) {
        if (b[0] == 'm' && b[1] == 'e') mode = 1;
        else if (b[0] == 'k') mode = 2;
        else if (b[0] == 's' && b[1] == 'e') mode = 4;
        else if (b[0] == 'm') mode = 3;
      }
    }
#endif
  }
  return mode;
}

static void sr_inject_pointer(int x, int y) {
  win32_dinput_mouse_position(x, y);
  sr_post_mouse(0x0200u, x, y, 0);        /* WM_MOUSEMOVE */
}

/* Host-only: optional click point from SREC_INPUT_POS="x,y" (client coords).
 * Mode 3 ("mouse") clicks there instead of the built-in 320,160 walk, so a
 * specific GUI button can be pressed headlessly. */
static int sr_inject_pos(int *px, int *py) {
  static int vx = -1, vy = -1;
  if (vx < 0) {
    vx = vy = 0;
#if !defined(__ANDROID__)
    {
      extern __declspec(dllimport) unsigned long __stdcall
          GetEnvironmentVariableA(const char *, char *, unsigned long);
      char b[32];
      unsigned long n = GetEnvironmentVariableA("SREC_INPUT_POS", b, 32u);
      if (n > 2 && n < 32u) {
        int a = 0, c = 0, i = 0;
        while (b[i] >= '0' && b[i] <= '9') a = a * 10 + (b[i++] - '0');
        if (b[i] == ',') {
          i++;
          while (b[i] >= '0' && b[i] <= '9') c = c * 10 + (b[i++] - '0');
          vx = a;
          vy = c;
        }
      }
    }
#endif
  }
  if (vx <= 0 || vy <= 0) return 0;
  *px = vx;
  *py = vy;
  return 1;
}

static void sr_inject_tick(void) {
  static uint64_t next;
  static unsigned step;
  static unsigned interval = 0;
  uint64_t now = os_tick_ms();
  int mode;
  if (!sr_inject_on()) return;
  if (!interval) {
    const char *v = 0;
#if !defined(__ANDROID__)
    extern __declspec(dllimport) unsigned long __stdcall
        GetEnvironmentVariableA(const char *, char *, unsigned long);
    char b[16];
    unsigned long n = GetEnvironmentVariableA("SREC_INPUT_MS", b, 16u);
    v = (n > 0 && n < 16u) ? b : 0;
    if (v) {
      unsigned ms = 0;
      for (int i = 0; v[i] >= '0' && v[i] <= '9'; i++) ms = ms * 10u + (unsigned)(v[i] - '0');
      if (ms >= 50u && ms <= 20000u) interval = ms;
    }
#endif
    (void)v;
    if (!interval) interval = 1000u;
    win32_set_pointer_tracking(1);       /* WM_MOUSEMOVE moves GetCursorPos */
    win32_set_input_tag(1);              /* post input to the app's window */
  }
  if (!next) {
    unsigned delay = 1000u;       /* first step this long after the first poll */
#if !defined(__ANDROID__)
    {
      extern __declspec(dllimport) unsigned long __stdcall
          GetEnvironmentVariableA(const char *, char *, unsigned long);
      char b[16];
      unsigned long n = GetEnvironmentVariableA("SREC_INPUT_DELAY", b, 16u);
      if (n > 0 && n < 16u) {
        unsigned ms = 0;
        for (int i = 0; b[i] >= '0' && b[i] <= '9'; i++)
          ms = ms * 10u + (unsigned)(b[i] - '0');
        if (ms <= 120000u) delay = ms;
      }
    }
#endif
    next = now + delay;
    win32_logf("dinput-inject: sequence starts in %u ms (mode %d, step %u ms, "
               "post=%d)\n", delay, sr_inject_mode(), interval,
               sr_no_post() ? 0 : 1);
    return;
  }
  if (now < next) return;
  next = now + interval;
  mode = sr_inject_mode();
#if !defined(__ANDROID__)
  if (mode == 4) {
    /* Scripted key sequence from SREC_INPUT_SEQ_KEYS: comma-separated tokens
     *   d:<hex VK>  key down      u:<hex VK>  key up      w:<ms>  wait
     * Drives the retail NEWGAME name entry end to end on the host
     * (type a name, Enter = Done, Enter = confirm Light campaign). */
    static char seqbuf[512];
    static char *stok[64];
    static int sinit, nseq, spos;
    if (!sinit) {
      sinit = 1;
      nseq = 0;
      {
        extern __declspec(dllimport) unsigned long __stdcall
            GetEnvironmentVariableA(const char *, char *, unsigned long);
        unsigned long n =
            GetEnvironmentVariableA("SREC_INPUT_SEQ_KEYS", seqbuf, 512u);
        if (n > 0 && n < 512u) {
          char *p = seqbuf;
          while (*p && nseq < 64) {
            stok[nseq++] = p;
            while (*p && *p != ',') p++;
            if (*p) *p++ = 0;
          }
        }
      }
    }
    if (spos < nseq) {
      char *t = stok[spos++];
      if (t[0] == 'w' && t[1] == ':') {
        unsigned ms = 0;
        for (char *q = t + 2; *q >= '0' && *q <= '9'; q++)
          ms = ms * 10u + (unsigned)(*q - '0');
        next = now + (ms ? ms : 1u);
        win32_logf("dinput-inject: seq wait %u ms\n", ms);
      } else if ((t[0] == 'd' || t[0] == 'u') && t[1] == ':') {
        unsigned vk = 0;
        char *q = t + 2;
        while ((*q >= '0' && *q <= '9') || (*q >= 'a' && *q <= 'f') ||
               (*q >= 'A' && *q <= 'F')) {
          vk = vk * 16u + (unsigned)((*q <= '9') ? *q - '0'
                                                    : ((*q >= 'a') ? *q - 'a'
                                                                   : *q - 'A') + 10);
          q++;
        }
        {
          int down = (t[0] == 'd');
          win32_set_key_state((int)vk, down);
          sr_post_key((int)vk, down);
          win32_logf("dinput-inject: seq %s vk=%x\n", down ? "down" : "up",
                     vk);
        }
      } else {
        win32_logf("dinput-inject: seq bad token %s\n", t);
      }
    }
    return;
  }
#endif
  if (mode == 0) {
    switch (step % 8u) {
      case 0:
        win32_set_key_state('W', 1);
        win32_logf("dinput-inject: W down\n");
        break;
      case 1:
        win32_set_key_state('W', 0);
        win32_logf("dinput-inject: W up\n");
        break;
      case 2:
        win32_dinput_mouse_position(320, 240);
        win32_logf("dinput-inject: mouse position 320,240\n");
        break;
      case 3:
        win32_set_key_state(0x01, 1);
        win32_logf("dinput-inject: left button down\n");
        break;
      case 4:
        win32_set_key_state(0x01, 0);
        win32_logf("dinput-inject: left button up\n");
        break;
      case 5:
        win32_set_key_state(0x1B, 1);
        win32_logf("dinput-inject: Escape down\n");
        break;
      case 6:
        win32_set_key_state(0x1B, 0);
        win32_logf("dinput-inject: Escape up\n");
        break;
      default:
        win32_dinput_mouse_position(400, 260);
        win32_logf("dinput-inject: mouse position 400,260\n");
        break;
    }
    step++;
    return;
  }
  if (mode == 2) {
    /* keys only */
    switch (step % 6u) {
      case 0: win32_set_key_state(0x28, 1); sr_post_key(0x28, 1); win32_logf("dinput-inject: keys DOWN down\n"); break;
      case 1: win32_set_key_state(0x28, 0); sr_post_key(0x28, 0); win32_logf("dinput-inject: keys DOWN up\n"); break;
      case 2: win32_set_key_state(0x0D, 1); sr_post_key(0x0D, 1); win32_logf("dinput-inject: keys ENTER down\n"); break;
      case 3: win32_set_key_state(0x0D, 0); sr_post_key(0x0D, 0); win32_logf("dinput-inject: keys ENTER up\n"); break;
      case 4: win32_set_key_state(0x26, 1); sr_post_key(0x26, 1); win32_logf("dinput-inject: keys UP down\n"); break;
      default: win32_set_key_state(0x26, 0); sr_post_key(0x26, 0); win32_logf("dinput-inject: keys UP up\n"); break;
    }
    step++;
    return;
  }
  if (mode == 3) {
    int px, py;
    if (sr_inject_pos(&px, &py)) {
      switch (step % 8u) {
        case 0: case 1: case 2:
          sr_inject_pointer(px, py);
          win32_logf("dinput-inject: mouse pointer %d,%d\n", px, py);
          break;
        case 3:
          win32_set_key_state(0x01, 1);
          sr_post_mouse(0x0201u, px, py, 1u);
          win32_logf("dinput-inject: mouse left down at %d,%d\n", px, py);
          break;
        case 4:
          win32_set_key_state(0x01, 0);
          sr_post_mouse(0x0202u, px, py, 0u);
          win32_logf("dinput-inject: mouse left up at %d,%d\n", px, py);
          break;
        case 5:
          sr_inject_pointer(px, py);
          break;
        case 6:
          win32_set_key_state(0x01, 1);
          sr_post_mouse(0x0201u, px, py, 1u);
          win32_logf("dinput-inject: mouse left down at %d,%d\n", px, py);
          break;
        default:
          win32_set_key_state(0x01, 0);
          sr_post_mouse(0x0202u, px, py, 0u);
          win32_logf("dinput-inject: mouse left up at %d,%d\n", px, py);
          break;
      }
      step++;
      return;
    }
    /* pointer + left button only */
    switch (step % 8u) {
      case 0: sr_inject_pointer(320, 240); win32_logf("dinput-inject: mouse pointer 320,240\n"); break;
      case 1: sr_inject_pointer(320, 200); win32_logf("dinput-inject: mouse pointer 320,200\n"); break;
      case 2: sr_inject_pointer(320, 160); win32_logf("dinput-inject: mouse pointer 320,160\n"); break;
      case 3:
        win32_set_key_state(0x01, 1);
        sr_post_mouse(0x0201u, 320, 160, 1u);
        win32_logf("dinput-inject: mouse left down at 320,160\n");
        break;
      case 4:
        win32_set_key_state(0x01, 0);
        sr_post_mouse(0x0202u, 320, 160, 0u);
        win32_logf("dinput-inject: mouse left up at 320,160\n");
        break;
      case 5: sr_inject_pointer(320, 280); win32_logf("dinput-inject: mouse pointer 320,280\n"); break;
      case 6:
        win32_set_key_state(0x01, 1);
        sr_post_mouse(0x0201u, 320, 280, 1u);
        win32_logf("dinput-inject: mouse left down at 320,280\n");
        break;
      default:
        win32_set_key_state(0x01, 0);
        sr_post_mouse(0x0202u, 320, 280, 0u);
        win32_logf("dinput-inject: mouse left up at 320,280\n");
        break;
    }
    step++;
    return;
  }
  /* all channels: sweep the pointer over the screen, then click, then use
   * the keyboard (arrow down + Enter), then click a second position. */
  switch (step % 12u) {
    case 0: sr_inject_pointer(320, 240); win32_logf("dinput-inject: menu pointer 320,240\n"); break;
    case 1: sr_inject_pointer(320, 200); win32_logf("dinput-inject: menu pointer 320,200\n"); break;
    case 2: sr_inject_pointer(320, 160); win32_logf("dinput-inject: menu pointer 320,160\n"); break;
    case 3:
      win32_set_key_state(0x01, 1);
      sr_post_mouse(0x0201u, 320, 160, 1u);          /* WM_LBUTTONDOWN */
      win32_logf("dinput-inject: menu left down at 320,160\n");
      break;
    case 4:
      win32_set_key_state(0x01, 0);
      sr_post_mouse(0x0202u, 320, 160, 0u);          /* WM_LBUTTONUP */
      win32_logf("dinput-inject: menu left up at 320,160\n");
      break;
    case 5:
      win32_set_key_state(0x28, 1);                  /* VK_DOWN */
      sr_post_key(0x28, 1);
      win32_logf("dinput-inject: menu DOWN down\n");
      break;
    case 6:
      win32_set_key_state(0x28, 0);
      sr_post_key(0x28, 0);
      win32_logf("dinput-inject: menu DOWN up\n");
      break;
    case 7:
      win32_set_key_state(0x0D, 1);                  /* VK_RETURN */
      sr_post_key(0x0D, 1);
      win32_logf("dinput-inject: menu ENTER down\n");
      break;
    case 8:
      win32_set_key_state(0x0D, 0);
      sr_post_key(0x0D, 0);
      win32_logf("dinput-inject: menu ENTER up\n");
      break;
    case 9: sr_inject_pointer(240, 300); win32_logf("dinput-inject: menu pointer 240,300\n"); break;
    case 10:
      win32_set_key_state(0x01, 1);
      sr_post_mouse(0x0201u, 240, 300, 1u);
      win32_logf("dinput-inject: menu left down at 240,300\n");
      break;
    default:
      win32_set_key_state(0x01, 0);
      sr_post_mouse(0x0202u, 240, 300, 0u);
      win32_logf("dinput-inject: menu left up at 240,300\n");
      break;
  }
  step++;
}


/* Read the shim's virtual-key state (indexed by VK) through the user32 stub.
 * That is the same array win32_set_key_state() writes, so Android keys reach
 * the DirectInput keyboard with no extra plumbing. */
static void read_vk_state(cpu_t *cpu, uint8_t out[256]) {
  static uint32_t s_vk;
  uint32_t args[1];
  uint32_t p;
  memset(out, 0, 256);
  p = scratch(&s_vk, 256u);
  if (!p) return;
  args[0] = p;
  if (!com_call_stub(cpu, win_user32_GetKeyboardState, args, 1)) return;
  if (g_range(cpu, p, 256)) memcpy(out, cpu->mem + p, 256);
}

/* Absolute pointer position: the documented hook first, GetCursorPos second. */
static void read_mouse_abs(cpu_t *cpu, int32_t *x, int32_t *y) {
  static uint32_t s_pt;
  uint32_t args[1];
  uint32_t p;
  *x = 0;
  *y = 0;
  if (g_mouse_hook_valid) {
    *x = g_mouse_hook_x;
    *y = g_mouse_hook_y;
    return;
  }
  p = scratch(&s_pt, 8u);
  if (!p) return;
  args[0] = p;
  if (!com_call_stub(cpu, win_user32_GetCursorPos, args, 1)) return;
  if (!g_range(cpu, p, 8)) return;
  *x = (int32_t)g_ld32(cpu, p);
  *y = (int32_t)g_ld32(cpu, p + 4u);
}

/* ====================================================================== */
/* 6. Object factory helpers                                              */
/* ====================================================================== */
static uint32_t make_object(cpu_t *cpu, const char *cls,
                            const com_method *methods, int nmeth,
                            uint32_t kind, uint32_t handle) {
  uint32_t addr = com_create_object(cls, methods, nmeth);
  com_object *o;
  if (!addr) return 0;
  o = com_object_get(cpu, addr);
  if (!o) return 0;
  o->kind = kind;
  o->handle = handle;
  return addr;
}

static uint32_t dinput_root(cpu_t *cpu, uint32_t kind) {
  if (kind == COM_KIND_DINPUT8)
    return make_object(cpu, "IDirectInput8", g_input8_methods, 11, kind, 0);
  return make_object(cpu, "IDirectInput7", g_input7_methods, 9, kind, 0);
}
static uint32_t dev_class_of_guid(const com_guid *g) {
  if (com_guid_equal(g, &COM_GUID_SYSKEYBOARD)) return COM_KIND_DIDEV_KEYBOARD;
  if (com_guid_equal(g, &COM_GUID_SYSMOUSE)) return COM_KIND_DIDEV_MOUSE;
  if (com_guid_equal(g, &COM_GUID_JOYSTICK) ||
      com_guid_equal(g, &COM_GUID_SYSJOYSTICK) ||
      com_guid_equal(g, &COM_GUID_GAMEPAD))
    return COM_KIND_DIDEV_JOYSTICK;
  return COM_KIND_NONE;
}

static uint32_t devtype_of_kind(uint32_t kind);

/* One guest object per CreateDevice() call: the engine may create a keyboard
 * and a mouse device (and a joystick), and each keeps its own state. */
static uint32_t create_device(cpu_t *cpu, uint32_t kind) {
  uint32_t addr;
  com_object *o;
  didev_state *st;
  int ki;
  addr = make_object(cpu, "IDirectInputDevice8", g_didev_methods, 32, kind,
                     devtype_of_kind(kind));
  if (!addr) return 0;
  o = com_object_get(cpu, addr);
  st = dev_state(o);
  memset(st, 0, sizeof *st);
  for (int i = 0; i < 8; i++) {
    st->range_min[i] = -1000;
    st->range_max[i] = 1000;
  }
  read_mouse_abs(cpu, &st->mouse_x, &st->mouse_y);
  ki = sr_kind_index(kind);
  if (ki >= 0 && sr_probe_on()) {
    g_diprobe[ki].create++;
    win32_logf("dinput-create: %s (#%u) object=%x\n", sr_kind_name(ki),
               g_diprobe[ki].create, (unsigned)addr);
  }
  return addr;
}

/* ====================================================================== */
/* 7. Device enumeration (used by EnumDevices and the instance structs)   */
/* ====================================================================== */
#define DI_MAX_ENUM_DEVICES 3

typedef struct enum_dev {
  uint32_t kind;
  uint32_t devtype;
  const char *name;
  const com_guid *guid;
} enum_dev;

static const enum_dev g_enum_devs[DI_MAX_ENUM_DEVICES] = {
  { COM_KIND_DIDEV_KEYBOARD, DI8DEVTYPE_KEYBOARD, "Keyboard", &COM_GUID_SYSKEYBOARD },
  { COM_KIND_DIDEV_MOUSE,    DI8DEVTYPE_MOUSE,    "Mouse",    &COM_GUID_SYSMOUSE    },
  { COM_KIND_DIDEV_JOYSTICK, DI8DEVTYPE_JOYSTICK, "Joystick", &COM_GUID_JOYSTICK    }
};

/* dwDevType filter: accept the DX8 encoding (0x11..), the DX3/5 encoding
 * (1..) and 0 (= enumerate everything). */
static int devtype_matches(uint32_t filter, uint32_t devtype) {
  if (filter == 0 || filter == DI8DEVCLASS_ALL) return 1;
  if (filter == devtype) return 1;
  if (filter == DI8DEVCLASS_KEYBOARD && devtype == DI8DEVTYPE_KEYBOARD) return 1;
  if (filter == DI8DEVCLASS_POINTER && devtype == DI8DEVTYPE_MOUSE) return 1;
  if (filter == DI8DEVCLASS_GAMECTRL && devtype == DI8DEVTYPE_JOYSTICK) return 1;
  if (filter == DIDEVTYPE_MOUSE && devtype == DI8DEVTYPE_MOUSE) return 1;
  if (filter == DIDEVTYPE_KEYBOARD && devtype == DI8DEVTYPE_KEYBOARD) return 1;
  if ((filter == DIDEVTYPE_JOYSTICK || filter == DI8DEVTYPE_GAMEPAD) &&
      devtype == DI8DEVTYPE_JOYSTICK)
    return 1;
  return 0;
}

static void fill_device_instance(cpu_t *cpu, const enum_dev *d, uint32_t addr,
                                 uint32_t dwsize) {
  com_deviceinstancea inst;
  uint32_t n;
  memset(&inst, 0, sizeof inst);
  inst.dwSize = (uint32_t)sizeof inst;
  inst.guidInstance = *d->guid;
  inst.guidProduct = *d->guid;
  inst.dwDevType = d->devtype;
  for (unsigned i = 0; d->name[i] && i < COM_MAX_PATH - 1; i++) {
    inst.tszInstanceName[i] = d->name[i];
    inst.tszProductName[i] = d->name[i];
  }
  if (!dwsize || dwsize > sizeof inst) dwsize = (uint32_t)sizeof inst;
  n = dwsize;
  com_gwrite(cpu, addr, &inst, n);
}

/* Shared EnumDevices body.  `cb`/`pvRef` are guest values; a missing guest
 * call hook (host test without one) simply enumerates nothing. */
static uint32_t enum_devices(cpu_t *cpu, uint32_t cb, uint32_t pvRef,
                             uint32_t filter) {
  static uint32_t s_inst;
  uint32_t addr = scratch(&s_inst, (uint32_t)sizeof(com_deviceinstancea));
  if (!addr) return DI_OK;
  for (int i = 0; i < DI_MAX_ENUM_DEVICES; i++) {
    const enum_dev *d = &g_enum_devs[i];
    uint32_t args[2], r;
    if (!devtype_matches(filter, d->devtype)) continue;
    fill_device_instance(cpu, d, addr, (uint32_t)sizeof(com_deviceinstancea));
    if (!cb) continue;
    args[0] = addr;
    args[1] = pvRef;
    r = com_call_guest(cpu, cb, args, 2);
    if (r == COM_NO_GUEST_CALL) {
      com_guest_note_stub("EnumDevices (no guest-call hook installed)");
      break;
    }
    if (r == DIENUM_STOP) break;
  }
  return DI_OK;
}

/* ====================================================================== */
/* 8. IDirectInput(7|8) methods                                           */
/* ====================================================================== */
void win_com32_IDirectInput_CreateDevice(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  uint32_t self = COM_THIS(cpu);
  com_object *root = com_object_get(cpu, self);
  uint32_t rguid = COM_ARG(cpu, 1);
  uint32_t ppDev = COM_ARG(cpu, 2);
  uint32_t outer = COM_ARG(cpu, 3);
  com_guid g;
  uint32_t kind, obj;
  (void)root;
  if (!ppDev) {
    WRET(cpu, 4, DIERR_INVALIDPARAM);
    return;
  }
  g_st32(cpu, ppDev, 0);
  if (outer) {                       /* aggregation is not supported */
    WRET(cpu, 4, DIERR_INVALIDPARAM);
    return;
  }
  if (!com_guid_read(cpu, rguid, &g)) {
    WRET(cpu, 4, DIERR_INVALIDPARAM);
    return;
  }
  kind = dev_class_of_guid(&g);
  if (kind == COM_KIND_NONE) {
    WRET(cpu, 4, DIERR_DEVICENOTREG);
    return;
  }
  obj = create_device(cpu, kind);
  if (!obj) {
    WRET(cpu, 4, COM_E_FAIL);
    return;
  }
  g_st32(cpu, ppDev, obj);
  WRET(cpu, 4, DI_OK);
}

void win_com32_IDirectInput_CreateDeviceEx(cpu_t *cpu) {
  /* (this, rguid, riid, ppvDevice, punkOuter) -- the riid is only a hint for
   * us: every device IID resolves to the same superset object. */
  WIN_BEGIN(cpu);
  uint32_t rguid = COM_ARG(cpu, 1);
  uint32_t riid = COM_ARG(cpu, 2);
  uint32_t ppDev = COM_ARG(cpu, 3);
  uint32_t outer = COM_ARG(cpu, 4);
  com_guid g, iid;
  uint32_t kind, obj;
  if (!ppDev) {
    WRET(cpu, 5, DIERR_INVALIDPARAM);
    return;
  }
  g_st32(cpu, ppDev, 0);
  if (outer) {
    WRET(cpu, 5, DIERR_INVALIDPARAM);
    return;
  }
  if (riid && !com_guid_read(cpu, riid, &iid)) {
    WRET(cpu, 5, DIERR_INVALIDPARAM);
    return;
  }
  if (!com_guid_read(cpu, rguid, &g)) {
    WRET(cpu, 5, DIERR_INVALIDPARAM);
    return;
  }
  kind = dev_class_of_guid(&g);
  if (kind == COM_KIND_NONE) {
    WRET(cpu, 5, DIERR_DEVICENOTREG);
    return;
  }
  obj = create_device(cpu, kind);
  if (!obj) {
    WRET(cpu, 5, COM_E_FAIL);
    return;
  }
  g_st32(cpu, ppDev, obj);
  WRET(cpu, 5, DI_OK);
}

void win_com32_IDirectInput_EnumDevices(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  uint32_t filter = COM_ARG(cpu, 1);
  uint32_t cb = COM_ARG(cpu, 2);
  uint32_t pvRef = COM_ARG(cpu, 3);
  (void)COM_ARG(cpu, 4);             /* dwFlags */
  WRET(cpu, 5, enum_devices(cpu, cb, pvRef, filter));
}

void win_com32_IDirectInput_GetDeviceStatus(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  uint32_t rguid = COM_ARG(cpu, 1);
  com_guid g;
  if (!com_guid_read(cpu, rguid, &g)) {
    WRET(cpu, 2, DIERR_INVALIDPARAM);
    return;
  }
  WRET(cpu, 2, dev_class_of_guid(&g) ? DI_OK : DIERR_DEVICENOTREG);
}

void win_com32_IDirectInput_RunControlPanel(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  com_guest_note_stub("IDirectInput.RunControlPanel");
  (void)COM_ARG(cpu, 1);
  (void)COM_ARG(cpu, 2);
  WRET(cpu, 3, DI_OK);
}

void win_com32_IDirectInput_Initialize(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  (void)COM_ARG(cpu, 1);
  (void)COM_ARG(cpu, 2);
  WRET(cpu, 3, DI_OK);
}

void win_com32_IDirectInput8_FindDevice(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  com_guest_note_stub("IDirectInput8.FindDevice");
  (void)COM_ARG(cpu, 1);
  (void)COM_ARG(cpu, 2);
  (void)COM_ARG(cpu, 3);
  WRET(cpu, 4, DIERR_UNSUPPORTED);
}

void win_com32_IDirectInput8_EnumDevicesBySemantics(cpu_t *cpu) {
  /* (this, pszUserFile, lpdiActionFormat, cb, pvRef, dwFlags).  Enclave has
   * no action-map UI, so this behaves like EnumDevices. */
  WIN_BEGIN(cpu);
  uint32_t cb = COM_ARG(cpu, 3);
  uint32_t pvRef = COM_ARG(cpu, 4);
  WRET(cpu, 6, enum_devices(cpu, cb, pvRef, 0));
}

void win_com32_IDirectInput8_ConfigureDevices(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  com_guest_note_stub("IDirectInput8.ConfigureDevices");
  (void)COM_ARG(cpu, 1);
  (void)COM_ARG(cpu, 2);
  (void)COM_ARG(cpu, 3);
  (void)COM_ARG(cpu, 4);
  WRET(cpu, 5, DI_OK);
}

/* ====================================================================== */
/* 9. IDirectInputDevice8: capabilities, objects, properties              */
/* ====================================================================== */
static uint32_t devtype_of_kind(uint32_t kind);

static void fill_devcaps(uint32_t kind, com_devcaps *c) {
  memset(c, 0, sizeof *c);
  c->dwSize = (uint32_t)sizeof *c;
  c->dwFlags = DIDC_ATTACHED;
  switch (kind) {
    case COM_KIND_DIDEV_KEYBOARD:
      c->dwDevType = DI8DEVTYPE_KEYBOARD;
      c->dwAxes = 0;
      c->dwButtons = 0;
      c->dwPOVs = 0;
      break;
    case COM_KIND_DIDEV_MOUSE:
      c->dwDevType = DI8DEVTYPE_MOUSE;
      c->dwAxes = 3;                 /* X, Y, wheel */
      c->dwButtons = 8;
      c->dwPOVs = 0;
      break;
    default:
      c->dwDevType = DI8DEVTYPE_JOYSTICK;
      c->dwAxes = DIDEVCAPS_DEFAULT_AXES;
      c->dwButtons = 32;
      c->dwPOVs = 4;
      break;
  }
}

static uint32_t devtype_of_kind(uint32_t kind) {
  com_devcaps c;
  fill_devcaps(kind, &c);
  return c.dwDevType;
}

void win_com32_IDirectInputDevice8_GetCapabilities(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  com_object *o = com_object_get(cpu, COM_THIS(cpu));
  uint32_t p = COM_ARG(cpu, 1);
  com_devcaps caps;
  uint32_t size;
  if (!o || o->kind == COM_KIND_NONE) {
    WRET(cpu, 2, COM_E_POINTER);
    return;
  }
  if (!p || !g_range(cpu, p, 4)) {
    WRET(cpu, 2, DIERR_INVALIDPARAM);
    return;
  }
  size = g_ld32(cpu, p);              /* dwSize supplied by the engine */
  fill_devcaps(o->kind, &caps);
  if (!size || size > (uint32_t)sizeof caps) size = (uint32_t)sizeof caps;
  com_gwrite(cpu, p, &caps, size);
  {
    int ki = sr_kind_index(o->kind);
    if (ki >= 0 && sr_probe_on()) {
      g_diprobe[ki].caps++;
      win32_logf("dinput-caps: %s (#%u) axes=%u buttons=%u povs=%u\n",
                 sr_kind_name(ki), g_diprobe[ki].caps,
                 (unsigned)caps.dwAxes, (unsigned)caps.dwButtons,
                 (unsigned)caps.dwPOVs);
    }
  }
  WRET(cpu, 2, DI_OK);
}

/* ---- object enumeration shared by EnumObjects and GetObjectInfo ---- */
typedef int (*didev_visit)(void *ctx, uint32_t ofs, uint32_t type,
                           uint32_t flags, const char *name, uint32_t dim);

static int visit_keyboard(didev_visit fn, void *ctx) {
  char name[24];
  for (uint32_t dik = 0; dik < 256u; dik++) {
    uint32_t type;
    if (!g_vk2dik_ready) build_vk2dik();
    /* skip scancodes the port can never produce, so the list is honest */
    int used = 0;
    for (unsigned i = 0; i < sizeof g_vk2dik_pairs / sizeof g_vk2dik_pairs[0];
         i++)
      if (g_vk2dik_pairs[i].dik == dik) { used = 1; break; }
    if (!used) continue;
    win32_format(name, sizeof name, "Key %02X", (unsigned)dik);
    type = DIDFT_BUTTON | DIDFT_MAKEINSTANCE(dik);
    if (!fn(ctx, dik, type, 0, name, 0)) return 0;
  }
  return 1;
}

static int visit_mouse(didev_visit fn, void *ctx) {
  static const char *axes[3] = { "X Axis", "Y Axis", "Z Axis" };
  static const uint32_t aofs[3] = { DIJOFS_X, DIJOFS_Y, DIJOFS_Z };
  char name[24];
  for (uint32_t i = 0; i < 3; i++) {
    uint32_t type = DIDFT_AXIS | DIDFT_MAKEINSTANCE(i);
    if (!fn(ctx, aofs[i], type, DIDOI_ASPECTPOSITION, axes[i], 4)) return 0;
  }
  for (uint32_t i = 0; i < 8; i++) {
    /* DIMOUSESTATE: buttons live at 12..15, DIMOUSESTATE2 adds 16..19 */
    uint32_t ofs = (i < 4) ? (12u + i) : (16u + (i - 4u));
    uint32_t type = DIDFT_BUTTON | DIDFT_MAKEINSTANCE(i);
    win32_format(name, sizeof name, "Button %u", (unsigned)i);
    if (!fn(ctx, ofs, type, 0, name, 0)) return 0;
  }
  return 1;
}

static int visit_joystick(didev_visit fn, void *ctx) {
  static const char *axes[6] = { "X Axis", "Y Axis", "Z Axis",
                                 "X Rotation", "Y Rotation", "Z Rotation" };
  static const uint32_t aofs[6] = { DIJOFS_X, DIJOFS_Y, DIJOFS_Z,
                                    DIJOFS_RX, DIJOFS_RY, DIJOFS_RZ };
  char name[24];
  for (uint32_t i = 0; i < 6; i++) {
    uint32_t type = DIDFT_AXIS | DIDFT_MAKEINSTANCE(i);
    if (!fn(ctx, aofs[i], type, DIDOI_ASPECTPOSITION, axes[i], 4)) return 0;
  }
  for (uint32_t i = 0; i < 4; i++) {
    uint32_t type = DIDFT_POV | DIDFT_MAKEINSTANCE(i);
    win32_format(name, sizeof name, "POV %u", (unsigned)i);
    if (!fn(ctx, DIJOFS_POV(i), type, 0, name, 0)) return 0;
  }
  for (uint32_t i = 0; i < 32; i++) {
    uint32_t type = DIDFT_BUTTON | DIDFT_MAKEINSTANCE(i);
    win32_format(name, sizeof name, "Button %u", (unsigned)i);
    if (!fn(ctx, DIJOFS_BUTTON(i), type, 0, name, 0)) return 0;
  }
  return 1;
}

static int didev_visit_objects(uint32_t kind, didev_visit fn, void *ctx) {
  switch (kind) {
    case COM_KIND_DIDEV_KEYBOARD: return visit_keyboard(fn, ctx);
    case COM_KIND_DIDEV_MOUSE: return visit_mouse(fn, ctx);
    case COM_KIND_DIDEV_JOYSTICK: return visit_joystick(fn, ctx);
    default: return 0;
  }
}

typedef struct enumobj_ctx {
  cpu_t *cpu;
  uint32_t cb;
  uint32_t pvRef;
  uint32_t inst;
  int rc;
} enumobj_ctx;

static int enumobj_visit(void *vctx, uint32_t ofs, uint32_t type,
                         uint32_t flags, const char *name, uint32_t dim) {
  enumobj_ctx *c = (enumobj_ctx *)vctx;
  com_objectinstancea inst;
  uint32_t args[2], r;
  memset(&inst, 0, sizeof inst);
  inst.dwSize = (uint32_t)sizeof inst;
  inst.dwOfs = ofs;
  inst.dwType = type;
  inst.dwFlags = flags;
  inst.dwDimension = dim;
  for (unsigned i = 0; name[i] && i < COM_MAX_PATH - 1; i++)
    inst.tszName[i] = name[i];
  if (!com_gwrite(c->cpu, c->inst, &inst, (uint32_t)sizeof inst)) return 0;
  args[0] = c->inst;
  args[1] = c->pvRef;
  r = com_call_guest(c->cpu, c->cb, args, 2);
  if (r == COM_NO_GUEST_CALL) {
    com_guest_note_stub("EnumObjects (no guest-call hook installed)");
    return 0;
  }
  return r != DIENUM_STOP;
}

void win_com32_IDirectInputDevice8_EnumObjects(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  com_object *o = com_object_get(cpu, COM_THIS(cpu));
  uint32_t cb = COM_ARG(cpu, 1);
  uint32_t pvRef = COM_ARG(cpu, 2);
  enumobj_ctx ctx;
  static uint32_t s_obj;
  (void)COM_ARG(cpu, 3);
  if (!o || o->kind == COM_KIND_NONE) {
    WRET(cpu, 4, COM_E_POINTER);
    return;
  }
  {
    int ki = sr_kind_index(o->kind);
    if (ki >= 0 && sr_probe_on()) {
      g_diprobe[ki].enumobj++;
      win32_logf("dinput-enumobjects: %s (#%u) cb=%x\n", sr_kind_name(ki),
                 g_diprobe[ki].enumobj, (unsigned)cb);
    }
  }
  if (!cb) {
    WRET(cpu, 4, DI_OK);
    return;
  }
  ctx.cpu = cpu;
  ctx.cb = cb;
  ctx.pvRef = pvRef;
  ctx.inst = scratch(&s_obj, (uint32_t)sizeof(com_objectinstancea));
  ctx.rc = 1;
  didev_visit_objects(o->kind, enumobj_visit, &ctx);
  WRET(cpu, 4, DI_OK);
}

typedef struct findobj_ctx {
  uint32_t want_ofs;
  uint32_t want_type;
  uint32_t use_type;
  int found;
  com_objectinstancea inst;
} findobj_ctx;

static int findobj_visit(void *vctx, uint32_t ofs, uint32_t type,
                         uint32_t flags, const char *name, uint32_t dim) {
  findobj_ctx *c = (findobj_ctx *)vctx;
  int match = c->use_type ? (type == c->want_type) : (ofs == c->want_ofs);
  if (!match) return 1;
  memset(&c->inst, 0, sizeof c->inst);
  c->inst.dwSize = (uint32_t)sizeof c->inst;
  c->inst.dwOfs = ofs;
  c->inst.dwType = type;
  c->inst.dwFlags = flags;
  c->inst.dwDimension = dim;
  for (unsigned i = 0; name[i] && i < COM_MAX_PATH - 1; i++)
    c->inst.tszName[i] = name[i];
  c->found = 1;
  return 0;
}

void win_com32_IDirectInputDevice8_GetObjectInfo(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  com_object *o = com_object_get(cpu, COM_THIS(cpu));
  uint32_t p = COM_ARG(cpu, 1);
  uint32_t how = COM_ARG(cpu, 3);
  findobj_ctx ctx;
  if (!o || o->kind == COM_KIND_NONE) {
    WRET(cpu, 4, COM_E_POINTER);
    return;
  }
  if (!p || !g_range(cpu, p, 4)) {
    WRET(cpu, 4, DIERR_INVALIDPARAM);
    return;
  }
  memset(&ctx, 0, sizeof ctx);
  ctx.use_type = (how == DIPH_BYID);
  ctx.want_type = COM_ARG(cpu, 2);
  ctx.want_ofs = COM_ARG(cpu, 2);
  didev_visit_objects(o->kind, findobj_visit, &ctx);
  if (!ctx.found) {
    WRET(cpu, 4, DIERR_OBJECTNOTFOUND);
    return;
  }
  {
    uint32_t size = g_ld32(cpu, p);
    if (!size || size > (uint32_t)sizeof ctx.inst) size = (uint32_t)sizeof ctx.inst;
    com_gwrite(cpu, p, &ctx.inst, size);
  }
  WRET(cpu, 4, DI_OK);
}

void win_com32_IDirectInputDevice8_GetDeviceInfo(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  com_object *o = com_object_get(cpu, COM_THIS(cpu));
  uint32_t p = COM_ARG(cpu, 1);
  uint32_t size;
  if (!o || o->kind == COM_KIND_NONE) {
    WRET(cpu, 2, COM_E_POINTER);
    return;
  }
  if (!p || !g_range(cpu, p, 4)) {
    WRET(cpu, 2, DIERR_INVALIDPARAM);
    return;
  }
  size = g_ld32(cpu, p);
  for (int i = 0; i < DI_MAX_ENUM_DEVICES; i++) {
    if (g_enum_devs[i].kind != o->kind) continue;
    fill_device_instance(cpu, &g_enum_devs[i], p, size);
    WRET(cpu, 2, DI_OK);
    return;
  }
  WRET(cpu, 2, DIERR_DEVICENOTREG);
}

/* ---- properties ---- */
/* dinput property GUIDs are {number,0,0,{C0,00,00,00,00,00,00,46}}; the 2002
 * engine only ever uses DIPROP_RANGE, DIPROP_DEADZONE and DIPROP_SATURATION, so
 * the property number is taken from Data1 when Data2/Data3 are zero.  This is
 * tolerant of a caller that spells the GUID with a different byte layout. */
static uint32_t property_number(cpu_t *cpu, uint32_t guid_ptr) {
  com_guid g;
  if (!com_guid_read(cpu, guid_ptr, &g)) return 0;
  if (g.data2 == 0 && g.data3 == 0) return g.data1;
  return 0;
}

static int axis_slot(cpu_t *cpu, uint32_t ph) {
  uint32_t dwObj = g_ld32(cpu, ph + 8u);
  uint32_t how = g_ld32(cpu, ph + 12u);
  int idx = 0;
  if (how == DIPH_BYOFFSET) idx = (int)(dwObj / 4u);
  else if (how == DIPH_BYID) idx = (int)DIDFT_GETINSTANCE(dwObj);
  if (idx < 0 || idx > 7) idx = 0;
  return idx;
}

void win_com32_IDirectInputDevice8_SetProperty(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  com_object *o = com_object_get(cpu, COM_THIS(cpu));
  uint32_t guid = COM_ARG(cpu, 1);
  uint32_t ph = COM_ARG(cpu, 2);
  uint32_t prop, size, slot;
  didev_state *st;
  if (!o || o->kind == COM_KIND_NONE) {
    WRET(cpu, 3, COM_E_POINTER);
    return;
  }
  if (!ph || !g_range(cpu, ph, (uint32_t)sizeof(com_propheader))) {
    WRET(cpu, 3, DIERR_INVALIDPARAM);
    return;
  }
  st = dev_state(o);
  size = g_ld32(cpu, ph);
  prop = property_number(cpu, guid);
  {
    int ki = sr_kind_index(o->kind);
    if (ki >= 0 && sr_probe_on()) {
      g_diprobe[ki].setprop++;
      if (g_diprobe[ki].setprop <= 8)
        win32_logf("dinput-setprop: %s (#%u) prop=%x how=%u obj=%x\n",
                   sr_kind_name(ki), g_diprobe[ki].setprop, (unsigned)prop,
                   (unsigned)g_ld32(cpu, ph + 12u),
                   (unsigned)g_ld32(cpu, ph + 8u));
    }
  }
  if (prop == DIPROP_RANGE) {
    if (size < (uint32_t)sizeof(com_proprange) ||
        !g_range(cpu, ph, (uint32_t)sizeof(com_proprange))) {
      WRET(cpu, 3, DIERR_INVALIDPARAM);
      return;
    }
    slot = (uint32_t)axis_slot(cpu, ph);
    st->range_min[slot] = (int32_t)g_ld32(cpu, ph + 16u);
    st->range_max[slot] = (int32_t)g_ld32(cpu, ph + 20u);
    st->have_range |= 1u << slot;
    WRET(cpu, 3, DI_OK);
    return;
  }
  if (prop == DIPROP_DEADZONE || prop == DIPROP_SATURATION) {
    if (size < (uint32_t)sizeof(com_propdword) ||
        !g_range(cpu, ph, (uint32_t)sizeof(com_propdword))) {
      WRET(cpu, 3, DIERR_INVALIDPARAM);
      return;
    }
    slot = (uint32_t)axis_slot(cpu, ph);
    if (prop == DIPROP_DEADZONE) {
      st->deadzone[slot] = g_ld32(cpu, ph + 16u);
      st->have_deadzone |= 1u << slot;
    } else {
      st->saturation[slot] = g_ld32(cpu, ph + 16u);
      st->have_saturation |= 1u << slot;
    }
    WRET(cpu, 3, DI_OK);
    return;
  }
  /* anything else (buffer size, axis mode, autocenter, ...) is accepted and
   * remembered as "default"; a 2002 game never reads it back. */
  com_guest_note_stub("IDirectInputDevice8.SetProperty(other)");
  WRET(cpu, 3, DI_OK);
}

void win_com32_IDirectInputDevice8_GetProperty(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  com_object *o = com_object_get(cpu, COM_THIS(cpu));
  uint32_t guid = COM_ARG(cpu, 1);
  uint32_t ph = COM_ARG(cpu, 2);
  uint32_t prop, size, slot;
  didev_state *st;
  if (!o || o->kind == COM_KIND_NONE) {
    WRET(cpu, 3, COM_E_POINTER);
    return;
  }
  if (!ph || !g_range(cpu, ph, (uint32_t)sizeof(com_propheader))) {
    WRET(cpu, 3, DIERR_INVALIDPARAM);
    return;
  }
  st = dev_state(o);
  size = g_ld32(cpu, ph);
  prop = property_number(cpu, guid);
  if (!size) size = (uint32_t)sizeof(com_proprange);
  if (prop == DIPROP_RANGE) {
    com_proprange r;
    uint32_t n = size;
    if (!g_range(cpu, ph, n < (uint32_t)sizeof r ? n : (uint32_t)sizeof r)) {
      WRET(cpu, 3, DIERR_INVALIDPARAM);
      return;
    }
    slot = (uint32_t)axis_slot(cpu, ph);
    memset(&r, 0, sizeof r);
    r.diph.dwSize = (uint32_t)sizeof r;
    r.diph.dwHeaderSize = (uint32_t)sizeof(com_propheader);
    r.diph.dwObj = g_ld32(cpu, ph + 8u);
    r.diph.dwHow = g_ld32(cpu, ph + 12u);
    r.lMin = (st->have_range & (1u << slot)) ? st->range_min[slot] : -1000;
    r.lMax = (st->have_range & (1u << slot)) ? st->range_max[slot] : 1000;
    if (n > (uint32_t)sizeof r) n = (uint32_t)sizeof r;
    com_gwrite(cpu, ph, &r, n);
    WRET(cpu, 3, DI_OK);
    return;
  }
  if (prop == DIPROP_DEADZONE || prop == DIPROP_SATURATION) {
    com_propdword d;
    uint32_t n = size;
    if (!g_range(cpu, ph, n < (uint32_t)sizeof d ? n : (uint32_t)sizeof d)) {
      WRET(cpu, 3, DIERR_INVALIDPARAM);
      return;
    }
    slot = (uint32_t)axis_slot(cpu, ph);
    memset(&d, 0, sizeof d);
    d.diph.dwSize = (uint32_t)sizeof d;
    d.diph.dwHeaderSize = (uint32_t)sizeof(com_propheader);
    d.diph.dwObj = g_ld32(cpu, ph + 8u);
    d.diph.dwHow = g_ld32(cpu, ph + 12u);
    if (prop == DIPROP_DEADZONE)
      d.dwData = (st->have_deadzone & (1u << slot)) ? st->deadzone[slot] : 0u;
    else
      d.dwData =
          (st->have_saturation & (1u << slot)) ? st->saturation[slot] : 10000u;
    if (n > (uint32_t)sizeof d) n = (uint32_t)sizeof d;
    com_gwrite(cpu, ph, &d, n);
    WRET(cpu, 3, DI_OK);
    return;
  }
  WRET(cpu, 3, DI_OK);
}

/* ====================================================================== */
/* 10. IDirectInputDevice8: acquisition and state                         */
/* ====================================================================== */
void win_com32_IDirectInputDevice8_Acquire(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  com_object *o = com_object_get(cpu, COM_THIS(cpu));
  didev_state *st;
  if (!o || o->kind == COM_KIND_NONE) {
    WRET(cpu, 1, COM_E_POINTER);
    return;
  }
  st = dev_state(o);
  st->acquired = 1;
  read_mouse_abs(cpu, &st->mouse_x, &st->mouse_y);
  {
    int ki = sr_kind_index(o->kind);
    if (ki >= 0 && sr_probe_on()) {
      g_diprobe[ki].acquire++;
      win32_logf("dinput-acquire: %s (#%u)\n", sr_kind_name(ki),
                 g_diprobe[ki].acquire);
    }
  }
  WRET(cpu, 1, DI_OK);
}

void win_com32_IDirectInputDevice8_Unacquire(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  com_object *o = com_object_get(cpu, COM_THIS(cpu));
  if (!o || o->kind == COM_KIND_NONE) {
    WRET(cpu, 1, COM_E_POINTER);
    return;
  }
  dev_state(o)->acquired = 0;
  {
    int ki = sr_kind_index(o->kind);
    if (ki >= 0 && sr_probe_on())
      win32_logf("dinput-unacquire: %s\n", sr_kind_name(ki));
  }
  WRET(cpu, 1, DI_OK);
}

void win_com32_IDirectInputDevice8_SetDataFormat(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  com_object *o = com_object_get(cpu, COM_THIS(cpu));
  uint32_t p = COM_ARG(cpu, 1);
  didev_state *st;
  if (!o || o->kind == COM_KIND_NONE) {
    WRET(cpu, 2, COM_E_POINTER);
    return;
  }
  if (p && g_range(cpu, p, (uint32_t)sizeof(com_dataformat))) {
    st = dev_state(o);
    st->fmt_size = g_ld32(cpu, p + 12u);       /* dwDataSize */
    st->fmt_numobjs = g_ld32(cpu, p + 16u);    /* dwNumObjs  */
    st->fmt_ptr = p;
    {
      int ki = sr_kind_index(o->kind);
      if (ki >= 0 && sr_probe_on()) {
        g_diprobe[ki].fmt++;
        g_diprobe[ki].fmt_size = st->fmt_size;
        g_diprobe[ki].fmt_objs = st->fmt_numobjs;
        win32_logf("dinput-format: %s (#%u) dwDataSize=%u dwNumObjs=%u\n",
                   sr_kind_name(ki), g_diprobe[ki].fmt,
                   (unsigned)st->fmt_size, (unsigned)st->fmt_numobjs);
      }
    }
  }
  WRET(cpu, 2, DI_OK);
}

void win_com32_IDirectInputDevice8_SetCooperativeLevel(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  com_object *o = com_object_get(cpu, COM_THIS(cpu));
  if (!o || o->kind == COM_KIND_NONE) {
    WRET(cpu, 3, COM_E_POINTER);
    return;
  }
  dev_state(o)->coop_hwnd = COM_ARG(cpu, 1);
  dev_state(o)->coop_flags = COM_ARG(cpu, 2);
  WRET(cpu, 3, DI_OK);
}

void win_com32_IDirectInputDevice8_SetEventNotification(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  com_object *o = com_object_get(cpu, COM_THIS(cpu));
  if (!o || o->kind == COM_KIND_NONE) {
    WRET(cpu, 2, COM_E_POINTER);
    return;
  }
  dev_state(o)->event_handle = COM_ARG(cpu, 1);
  WRET(cpu, 2, DI_OK);
}

/* Write `n` bytes of DI state, clamped to the caller's buffer and to the
 * data format size the engine installed.  Returns the number of bytes written
 * so the bring-up probe can digest exactly what the guest received. */
static uint32_t write_state(cpu_t *cpu, uint32_t dst, uint32_t cb,
                            const void *buf, uint32_t size,
                            uint32_t fmt_size) {
  uint32_t n = cb;
  if (n > size) n = size;
  if (fmt_size && n > fmt_size) n = fmt_size;
  if (!n) return 0;
  if (!g_range(cpu, dst, n)) return 0;
  memcpy(cpu->mem + dst, buf, n);
  return n;
}

/* The guest's keyboard state is the 256-entry DIK scancode array; build it from
 * the shim's virtual-key state (the same array win32_set_key_state writes). */
static void build_dik(cpu_t *cpu, uint8_t dik[256]) {
  uint8_t vk[256];
  if (!g_vk2dik_ready) build_vk2dik();
  read_vk_state(cpu, vk);
  memset(dik, 0, 256);
  for (unsigned v = 0; v < 256; v++) {
    uint8_t d;
    if (!(vk[v] & 0x80u)) continue;
    d = g_vk2dik[v];
    if (d) dik[d] = 0x80;
  }
}

/* DIMOUSESTATE button -> virtual key, in the layout the guest's data format
 * names (buttons 0..3 at 12..15, buttons 4..7 at 16..19). */
static const uint8_t g_mouse_btn_vk[8] = { 0x01, 0x02, 0x04, 0x05,
                                           0x06, 0x00, 0x00, 0x00 };

static uint8_t build_mouse_buttons(cpu_t *cpu) {
  uint8_t vk[256];
  uint8_t mask = 0;
  read_vk_state(cpu, vk);
  for (unsigned i = 0; i < 8; i++)
    if (g_mouse_btn_vk[i] && (vk[g_mouse_btn_vk[i]] & 0x80u)) mask |= (uint8_t)(1u << i);
  return mask;
}

static void fill_keyboard(cpu_t *cpu, uint32_t dst, uint32_t cb,
                          uint32_t fmt_size) {
  uint8_t dik[256];
  uint32_t n;
  build_dik(cpu, dik);
  n = write_state(cpu, dst, cb, dik, COM_DIKEYBOARD_SIZE, fmt_size);
  sr_probe_state(cpu, COM_KIND_DIDEV_KEYBOARD, dst, dik, n);
}

static void fill_mouse(cpu_t *cpu, didev_state *st, uint32_t dst, uint32_t cb,
                       uint32_t fmt_size) {
  uint8_t buf[COM_DIMOUSESTATE2_SIZE];
  int32_t ax, ay, dx, dy;
  uint32_t n;
  read_mouse_abs(cpu, &ax, &ay);
  dx = ax - st->mouse_x;
  dy = ay - st->mouse_y;
  st->mouse_x = ax;
  st->mouse_y = ay;
  memset(buf, 0, sizeof buf);
  memcpy(buf + 0, &dx, 4);           /* lX */
  memcpy(buf + 4, &dy, 4);           /* lY */
  /* lZ (wheel) stays 0: touch has no wheel */
  {
    uint8_t buttons = build_mouse_buttons(cpu);
    for (unsigned i = 0; i < 8; i++)
      if (buttons & (1u << i)) buf[12 + i] = 0x80;
  }
  n = write_state(cpu, dst, cb, buf, (uint32_t)sizeof buf, fmt_size);
  sr_probe_state(cpu, COM_KIND_DIDEV_MOUSE, dst, buf, n);
}

static void fill_joystick(cpu_t *cpu, uint32_t dst, uint32_t cb,
                          uint32_t fmt_size) {
  uint8_t buf[COM_DIJOYSTATE2_SIZE];
  const win32_joystick_state *js = joy_state();
  uint32_t n;
  memset(buf, 0, sizeof buf);
  for (int i = 0; i < 6; i++)
    memcpy(buf + 4 * i, &js->axis[i], 4);
  memcpy(buf + DIJOFS_SLIDER(0), &js->axis[6], 4);
  memcpy(buf + DIJOFS_SLIDER(1), &js->axis[7], 4);
  for (int i = 0; i < 4; i++)
    memcpy(buf + DIJOFS_POV(i), &js->pov[i], 4);
  for (int i = 0; i < 32; i++)
    if (js->buttons & (1u << i)) buf[DIJOFS_BUTTON(i)] = 0x80;
  n = write_state(cpu, dst, cb, buf, (uint32_t)sizeof buf, fmt_size);
  sr_probe_state(cpu, COM_KIND_DIDEV_JOYSTICK, dst, buf, n);
}

/* ====================================================================== */
/* 10b. Buffered input: state changes -> DIDEVICEOBJECTDATA               */
/* ====================================================================== */
/* Measured 2026-12-01 on the host harness (100 s run): the engine never calls
 * GetDeviceState -- it drains the buffered queue with
 *   GetDeviceData(cbObjectData=16, rgdod, pdwInOut=100, dwFlags=0)
 * once per input update, for the keyboard and the mouse.  Answering "0
 * elements" therefore meant the guest saw no input at all, even though the
 * Android layer was posting keys and pointer positions.
 *
 * The bridge below keeps the previously *reported* state per device and emits
 * one entry per difference, which is exactly what a real DirectInput buffer
 * would contain for the same transitions:
 *   keyboard: dwOfs = DIK scancode, dwData = 0x80 down / 0 up
 *   mouse:    dwOfs = DIMOFS_X/Y (0/4) with a signed delta, DIMOFS_BUTTONn
 *             (12..15, 16..19) with 0x80/0
 * Press+release inside one poll interval collapses into nothing (the state diff
 * cannot see it); at the engine's 50 Hz poll a human tap is many frames long.
 * Everything here is gated by the SREC_INPUT_DEV / SREC_INPUT_TOUCH switch:
 * with no switch set the old "0 elements" answer is preserved bit for bit. */
#define DI_EVENT_STRIDE 16u
#define DI_EVENT_MAX    4096u

static void emit_event(cpu_t *cpu, uint32_t dst, uint32_t index, uint32_t ofs,
                       uint32_t data, didev_state *st) {
  uint32_t base = dst + index * DI_EVENT_STRIDE;
  g_st32(cpu, base + 0u, ofs);
  g_st32(cpu, base + 4u, data);
  g_st32(cpu, base + 8u, (uint32_t)os_tick_ms());
  g_st32(cpu, base + 12u, st->ev_seq++);
}

/* Append one event; returns the new event count.  `dst == 0` is the count-only
 * mode (a NULL rgdod probe).  A full buffer stops the walk without advancing n,
 * so the caller can detect that the remainder must stay pending. */
static uint32_t ev_add(cpu_t *cpu, didev_state *st, uint32_t dst, uint32_t max,
                       uint32_t n, uint32_t ofs, uint32_t data) {
  if (dst) {
    if (n >= max) return n;
    emit_event(cpu, dst, n, ofs, data, st);
  }
  return n + 1;
}

static uint32_t kb_drain(cpu_t *cpu, didev_state *st, uint32_t dst,
                         uint32_t max, int peek) {
  uint8_t dik[256];
  uint32_t slot = st->snap_ptr;
  uint32_t p, n = 0;
  p = scratch(&slot, 256u);
  st->snap_ptr = slot;
  build_dik(cpu, dik);
  if (!p) return 0;
  if (!st->snap_valid) {
    memset(cpu->mem + p, 0, 256u);
    st->snap_valid = 1;
  }
  for (uint32_t i = 0; i < 256u; i++) {
    uint32_t before;
    if (dik[i] == cpu->mem[p + i]) continue;
    before = n;
    n = ev_add(cpu, st, dst, max, n, i, dik[i] ? 0x80u : 0u);
    if (n == before) break;              /* buffer full */
    if (!peek) cpu->mem[p + i] = dik[i];
  }
  return n;
}

static uint32_t mouse_drain(cpu_t *cpu, didev_state *st, uint32_t dst,
                            uint32_t max, int peek) {
  int32_t ax, ay, dx, dy;
  uint8_t buttons;
  uint32_t n = 0, before;
  int complete = 1;
  read_mouse_abs(cpu, &ax, &ay);
  dx = ax - st->mouse_x;
  dy = ay - st->mouse_y;
  buttons = build_mouse_buttons(cpu);
  if (dx) {
    before = n;
    n = ev_add(cpu, st, dst, max, n, 0u, (uint32_t)dx);   /* DIMOFS_X */
    if (n == before) complete = 0;
  }
  if (complete && dy) {
    before = n;
    n = ev_add(cpu, st, dst, max, n, 4u, (uint32_t)dy);   /* DIMOFS_Y */
    if (n == before) complete = 0;
  }
  for (unsigned i = 0; complete && i < 8u; i++) {
    uint32_t bit = 1u << i;
    uint32_t state = (buttons & bit) ? 0x80u : 0u;
    uint32_t prev = (st->last_buttons & bit) ? 0x80u : 0u;
    uint32_t ofs;
    if (state == prev) continue;
    ofs = i < 4u ? (12u + i) : (16u + (i - 4u));
    before = n;
    n = ev_add(cpu, st, dst, max, n, ofs, state);
    if (n == before) { complete = 0; break; }
  }
  if (!peek && complete) {
    st->mouse_x = ax;
    st->mouse_y = ay;
    st->last_buttons = buttons;
  }
  return n;
}

void win_com32_IDirectInputDevice8_GetDeviceState(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  com_object *o = com_object_get(cpu, COM_THIS(cpu));
  uint32_t cb = COM_ARG(cpu, 1);
  uint32_t dst = COM_ARG(cpu, 2);
  didev_state *st;
  int ki;
  if (!o || o->kind == COM_KIND_NONE) {
    WRET(cpu, 3, COM_E_POINTER);
    return;
  }
  ki = sr_kind_index(o->kind);
  if (ki >= 0 && sr_probe_on()) {
    if (!g_diprobe[ki].state) {
      g_diprobe[ki].state_cb = cb;
      win32_logf("dinput-poll-first: %s cbData=%u dst=%x fmt=%u\n",
                 sr_kind_name(ki), (unsigned)cb, (unsigned)dst,
                 (unsigned)dev_state(o)->fmt_size);
    }
    sr_inject_tick();
  }
  if (!dst) {
    /* A few titles pass NULL to "flush" the device; DirectInput tolerates it. */
    WRET(cpu, 3, DI_OK);
    return;
  }
  if (!g_range(cpu, dst, 1)) {
    WRET(cpu, 3, DIERR_INVALIDPARAM);
    return;
  }
  st = dev_state(o);
  switch (o->kind) {
    case COM_KIND_DIDEV_KEYBOARD:
      fill_keyboard(cpu, dst, cb, st->fmt_size);
      break;
    case COM_KIND_DIDEV_MOUSE:
      fill_mouse(cpu, st, dst, cb, st->fmt_size);
      break;
    case COM_KIND_DIDEV_JOYSTICK:
      fill_joystick(cpu, dst, cb, st->fmt_size);
      break;
    default:
      break;
  }
  WRET(cpu, 3, DI_OK);
}

void win_com32_IDirectInputDevice8_GetDeviceData(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  com_object *o = com_object_get(cpu, COM_THIS(cpu));
  uint32_t ra = (uint32_t)g_ld32(cpu, win_sp_);   /* guest return address */
  uint32_t cb = COM_ARG(cpu, 1);          /* cbObjectData */
  uint32_t rgdod = COM_ARG(cpu, 2);
  uint32_t pdwInOut = COM_ARG(cpu, 3);
  uint32_t flags = COM_ARG(cpu, 4);
  uint32_t in = pdwInOut ? g_ld32(cpu, pdwInOut) : 0;
  int ki;
  didev_state *st;
  uint32_t n, max, avail;
  int peek;
  if (!o || o->kind == COM_KIND_NONE) {
    WRET(cpu, 5, COM_E_POINTER);
    return;
  }
  ki = sr_kind_index(o->kind);
  st = dev_state(o);
  if (ki < 0 || !sr_probe_on()) {
    /* Pre-round behaviour: no buffered data, the caller gets "0 elements". */
    if (pdwInOut) g_st32(cpu, pdwInOut, 0);
    WRET(cpu, 5, DI_OK);
    return;
  }
  sr_inject_tick();
  g_diprobe[ki].data++;
  if (!g_diprobe[ki].data_in) g_diprobe[ki].data_in = in;
  if (!g_diprobe[ki].last_log ||
      os_tick_ms() - g_diprobe[ki].last_log >= 5000u) {
    g_diprobe[ki].last_log = (unsigned)os_tick_ms();
    win32_logf("dinput-buffered-stats %s: t=%u calls=%u events=%u "
               "last_out=%u last_ret=%x\n",
               sr_kind_name(ki), (unsigned)os_tick_ms(), g_diprobe[ki].data,
               g_diprobe[ki].events, g_diprobe[ki].last_out, (unsigned)ra);
  }
  if (cb && cb < DI_EVENT_STRIDE && rgdod) {
    /* The caller's element size is smaller than DIDEVICEOBJECTDATA: nothing can
     * be written safely. */
    win32_logf("dinput-data: %s cbObjectData=%u < 16, refusing\n",
               sr_kind_name(ki), (unsigned)cb);
    if (pdwInOut) g_st32(cpu, pdwInOut, 0);
    WRET(cpu, 5, DIERR_INVALIDPARAM);
    return;
  }
  peek = (flags & 1u) != 0;               /* DIGDD_PEEK */
  if (!rgdod) {
    /* Pending-element probe: report how many are queued, consume nothing. */
    n = o->kind == COM_KIND_DIDEV_KEYBOARD
            ? kb_drain(cpu, st, 0, 0, 1)
            : (o->kind == COM_KIND_DIDEV_MOUSE ? mouse_drain(cpu, st, 0, 0, 1)
                                               : 0);
    if (pdwInOut) g_st32(cpu, pdwInOut, n);
    WRET(cpu, 5, DI_OK);
    return;
  }
  max = in;
  if (max > DI_EVENT_MAX) max = DI_EVENT_MAX;
  avail = (uint32_t)((cpu->mem_size - rgdod) / DI_EVENT_STRIDE);
  if (max > avail) max = avail;
  if (o->kind == COM_KIND_DIDEV_KEYBOARD)
    n = kb_drain(cpu, st, rgdod, max, peek);
  else if (o->kind == COM_KIND_DIDEV_MOUSE)
    n = mouse_drain(cpu, st, rgdod, max, peek);
  else
    n = 0;
  if (n) {
    win32_logf("dinput-data: %s in=%u out=%u first=%x,%x ret=%x\n",
               sr_kind_name(ki), (unsigned)in, (unsigned)n,
               (unsigned)g_ld32(cpu, rgdod), (unsigned)g_ld32(cpu, rgdod + 4u),
               (unsigned)ra);
  }
  g_diprobe[ki].events += n;
  g_diprobe[ki].last_out = n;
  if (pdwInOut) g_st32(cpu, pdwInOut, n);
  WRET(cpu, 5, DI_OK);
}

void win_com32_IDirectInputDevice8_Poll(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  com_object *o = com_object_get(cpu, COM_THIS(cpu));
  int ki;
  if (!o || o->kind == COM_KIND_NONE) {
    WRET(cpu, 1, COM_E_POINTER);
    return;
  }
  ki = sr_kind_index(o->kind);
  if (ki >= 0 && sr_probe_on()) g_diprobe[ki].poll++;
  WRET(cpu, 1, DI_OK);
}

void win_com32_IDirectInputDevice8_Escape(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  com_guest_note_stub("IDirectInputDevice8.Escape");
  (void)COM_ARG(cpu, 1);
  WRET(cpu, 2, DI_OK);
}

/* ====================================================================== */
/* 11. Force feedback and the rest of IDirectInputDevice8                 */
/* ====================================================================== */
void win_com32_IDirectInputDevice8_CreateEffect(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  com_guest_note_stub("IDirectInputDevice8.CreateEffect");
  (void)COM_ARG(cpu, 1);
  (void)COM_ARG(cpu, 2);
  {
    uint32_t ppEffect = COM_ARG(cpu, 3);
    if (ppEffect) g_st32(cpu, ppEffect, 0);
  }
  (void)COM_ARG(cpu, 4);
  WRET(cpu, 5, DIERR_UNSUPPORTED);
}

COM_STUB(IDirectInputDevice8, EnumEffects, 4, DI_OK)
COM_STUB(IDirectInputDevice8, GetEffectInfo, 3, DI_OK)
COM_STUB(IDirectInputDevice8, EnumCreatedEffectObjects, 4, DI_OK)
COM_STUB(IDirectInputDevice8, SendDeviceData, 5, DI_OK)
COM_STUB(IDirectInputDevice8, EnumEffectsInFile, 5, DI_OK)
COM_STUB(IDirectInputDevice8, WriteEffectToFile, 5, DI_OK)
COM_STUB(IDirectInputDevice8, BuildActionMap, 4, DI_OK)
COM_STUB(IDirectInputDevice8, SetActionMap, 4, DI_OK)
COM_STUB(IDirectInputDevice8, GetImageInfo, 2, DI_OK)
COM_STUB(IDirectInputDevice8, Initialize, 4, DI_OK)
COM_STUB(IDirectInputDevice8, RunControlPanel, 3, DI_OK)

void win_com32_IDirectInputDevice8_GetForceFeedbackState(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  uint32_t p = COM_ARG(cpu, 1);
  if (p) g_st32(cpu, p, 0);
  WRET(cpu, 2, DI_OK);
}

void win_com32_IDirectInputDevice8_SendForceFeedbackCommand(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  (void)COM_ARG(cpu, 1);
  WRET(cpu, 2, DI_OK);
}

/* ====================================================================== */
/* 12. dinput.dll entry points                                            */
/* ====================================================================== */
/* DirectInputCreateA(HINSTANCE, DWORD version, LPDIRECTINPUTA *ppDI,
 *                    IUnknown *punkOuter)  -- the engine's only dinput import. */
static uint32_t create_root(cpu_t *cpu, int nargs, uint32_t ver, uint32_t ppOut,
                            uint32_t outer, int want_v8) {
  uint32_t obj;
  if (!ppOut) return DIERR_INVALIDPARAM;
  g_st32(cpu, ppOut, 0);
  if (outer) return DIERR_INVALIDPARAM;
  if (ver < 0x0300u) return DIERR_INVALIDPARAM;   /* OLDDIRECTINPUTVERSION */
  if (want_v8 && ver != 0x0800u) return DIERR_INVALIDPARAM;
  obj = dinput_root(cpu, want_v8 ? COM_KIND_DINPUT8 : COM_KIND_DINPUT7);
  if (!obj) return COM_E_FAIL;
  g_st32(cpu, ppOut, obj);
  (void)nargs;
  return DI_OK;
}

void win_dinput_DirectInputCreateA(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  uint32_t ver = COM_ARG(cpu, 1);
  uint32_t ppDI = COM_ARG(cpu, 2);
  uint32_t outer = COM_ARG(cpu, 3);
  WRET(cpu, 4, create_root(cpu, 4, ver, ppDI, outer, 0));
}

void win_dinput_DirectInputCreateW(cpu_t *cpu) {
  win_dinput_DirectInputCreateA(cpu);
}

/* DirectInputCreateEx(HINSTANCE, DWORD version, REFIID riid, LPVOID *ppvOut,
 *                     IUnknown *punkOuter) */
void win_dinput_DirectInputCreateEx(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  uint32_t ver = COM_ARG(cpu, 1);
  uint32_t riid = COM_ARG(cpu, 2);
  uint32_t ppv = COM_ARG(cpu, 3);
  uint32_t outer = COM_ARG(cpu, 4);
  com_guid iid;
  int want_v8 = 0;
  if (riid && com_guid_read(cpu, riid, &iid)) {
    want_v8 = com_guid_equal(&iid, &COM_IID_DINPUT8) ||
              com_guid_equal(&iid, &COM_IID_DINPUT8W);
  }
  WRET(cpu, 5, create_root(cpu, 5, ver, ppv, outer, want_v8));
}

/* DirectInput8Create(HINSTANCE, DWORD version, REFIID riid,
 *                    LPVOID *ppvOut, IUnknown *punkOuter) */
void win_dinput_DirectInput8Create(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  uint32_t ver = COM_ARG(cpu, 1);
  uint32_t riid = COM_ARG(cpu, 2);
  uint32_t ppv = COM_ARG(cpu, 3);
  uint32_t outer = COM_ARG(cpu, 4);
  com_guid iid;
  if (riid) {
    if (!com_guid_read(cpu, riid, &iid)) {
      WRET(cpu, 5, DIERR_INVALIDPARAM);
      return;
    }
    if (!com_guid_equal(&iid, &COM_IID_DINPUT8) &&
        !com_guid_equal(&iid, &COM_IID_DINPUT8W) &&
        !com_guid_equal(&iid, &COM_IID_UNKNOWN)) {
      WRET(cpu, 5, COM_E_NOINTERFACE);
      return;
    }
  }
  WRET(cpu, 5, create_root(cpu, 5, ver, ppv, outer, 1));
}
