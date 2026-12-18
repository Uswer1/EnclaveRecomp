/* test_com.c -- host unit test for the guest-COM / DirectInput / DirectSound
 *               / Direct3D8 shims.
 *
 * Built freestanding for x86-64 Windows (see build_test.py) and linked against
 * the *real* recompilation runtime (port/srec/runtime/srec_core.c), because the
 * whole point of this test is to exercise the real dispatch path:
 *
 *     engine:  call dword ptr [esi]          (esi = interface pointer)
 *     port:    vtable[slot] == guest thunk address
 *     runtime: srec_is_thunk() / srec_invoke_thunk()
 *     shim:    win_com32_<Interface>_<Method>(cpu) -> WRET pops `this`+args
 *
 * The only thing stubbed is the *content* of guest code: there is no engine
 * here, so a "guest callback" (EnumDevices) is a host function installed
 * through win32_set_guest_call(), which validates the guest structure exactly
 * as a callback would.
 *
 * Prints PASS/FAIL per check and exits 0 when everything passed.
 */
#include "win32_internal.h"
#include "com_guest.h"
#include "imports_gen.h"
#include "fpu.h"

/* The test links the real dispatch/FPU helpers but never runs generated guest
 * code, so the loader/module queries can be inert. */
uint32_t srec_module_base(const char *name) { (void)name; return 0; }
uint32_t srec_export_in_module(uint32_t base, const char *name) {
  (void)base; (void)name; return 0;
}
const char *srec_module_name(uint32_t base) { (void)base; return 0; }

/* Renderer statistics referenced by the dispatch-loop census; the COM test
 * does not compile the GL layer, so they simply stay zero. */
unsigned glc_imm_begin_total, glc_imm_end_total;
unsigned glc_imm_mode_quads, glc_imm_mode_tris;
unsigned srec_gl_draws, srec_gl_indices, srec_gl_states;
unsigned srec_gl_tex_calls, srec_gl_tex_bytes;
int srec_bink_capture(uint32_t *pc, uint32_t *ecx, uint32_t *esi,
                      uint32_t *edi) {
  (void)pc; (void)ecx; (void)esi; (void)edi;
  return 0;
}

/* ---------------------------------------------------------------------- */
/* guest CPU and memory                                                   */
/* ---------------------------------------------------------------------- */
/* The COM arena lives at 0x30000000, so guest memory must cover it.  2 GiB
 * committed lazily is what the real host harness uses as well. */
#define GUEST_MEM_SIZE 0x80000000u
#define GUEST_STACK_TOP 0x70000000u
#define GUEST_HEAP_BASE 0x40000000u
#define GUEST_HEAP_SIZE 0x10000000u

/* The test's own out-parameter/scratch window, just above the COM arena. */
#define TEST_SCRATCH_BASE 0x35000000u
#define TEST_SCRATCH_SIZE 0x00100000u

__declspec(dllimport) void *__stdcall VirtualAlloc(void *addr, size_t size,
                                                   unsigned type,
                                                   unsigned protect);

static cpu_t g_test_cpu;
static cpu_t *cpu = &g_test_cpu;
static uint8_t *g_mem;
static uint32_t g_scratch_off;

#define RET_MAGIC 0xDEADBEEFu
static int g_bad_calls;

/* ---------------------------------------------------------------------- */
/* guest scratch                                                          */
/* ---------------------------------------------------------------------- */
static uint32_t gtmp(unsigned size) {
  uint32_t p = TEST_SCRATCH_BASE + g_scratch_off;
  g_scratch_off += (size + 15u) & ~15u;
  return p;
}
static uint32_t gstr(const char *s) {
  uint32_t p = gtmp((unsigned)strlen(s) + 1);
  memcpy(g_mem + p, s, strlen(s) + 1);
  return p;
}
static void gput(uint32_t addr, const void *src, unsigned n) {
  memcpy(g_mem + addr, src, n);
}
static void gget(uint32_t addr, void *dst, unsigned n) {
  memcpy(dst, g_mem + addr, n);
}
static void gput32(uint32_t addr, uint32_t v) { memcpy(g_mem + addr, &v, 4); }
static uint32_t gget32(uint32_t addr) {
  uint32_t v = 0;
  memcpy(&v, g_mem + addr, 4);
  return v;
}

/* ---------------------------------------------------------------------- */
/* reporting                                                              */
/* ---------------------------------------------------------------------- */
static int g_fail, g_checks;
static void out(const char *s) { os_write_stdout(s, (unsigned)strlen(s)); }
static void outf(const char *fmt, ...) {
  char buf[512];
  va_list ap;
  va_start(ap, fmt);
  win32_vformat(buf, sizeof buf, fmt, ap);
  va_end(ap);
  out(buf);
}
static void check(int cond, const char *name, const char *detail) {
  g_checks++;
  if (cond) {
    outf("PASS %s\n", name);
  } else {
    g_fail++;
    outf("FAIL %s%s%s\n", name, detail && *detail ? " -- " : "",
         detail ? detail : "");
  }
}
#define CHECK(cond, name) check((cond) ? 1 : 0, (name), "")
#define CHECKM(cond, name, msg) check((cond) ? 1 : 0, (name), (msg))

/* ---------------------------------------------------------------------- */
/* stub invocation, exactly like generated code does it                   */
/* ---------------------------------------------------------------------- */
static void push32(cpu_t *c, uint32_t v) { c->esp -= 4; gput32(c->esp, v); }

/* Call a win_* stub: push args (last first), push a fake return address, call
 * it.  Afterwards esp must be back where it started and pc must be the return
 * address -- that is the stdcall contract the engine relies on. */
static uint32_t calln(void (*fn)(cpu_t *), int nargs, ...) {
  uint32_t args[16];
  uint32_t saved = cpu->esp;
  va_list ap;
  va_start(ap, nargs);
  for (int i = 0; i < nargs; i++) args[i] = va_arg(ap, uint32_t);
  va_end(ap);
  for (int i = nargs - 1; i >= 0; i--) push32(cpu, args[i]);
  push32(cpu, RET_MAGIC);
  fn(cpu);
  if (cpu->esp != saved || cpu->pc != RET_MAGIC) g_bad_calls++;
  return cpu->eax;
}

/* Dispatch a vtable slot through the real thunk machinery:
 *   obj -> [obj] -> vtable -> vtable[slot] -> srec_invoke_thunk()
 * argument 0 is always `this` (the object). */
static uint32_t call_slot(cpu_t *c, uint32_t obj, int slot, int nargs, ...) {
  uint32_t args[10];
  uint32_t saved, vtbl, target;
  va_list ap;
  args[0] = obj;
  va_start(ap, nargs);
  for (int i = 1; i < nargs && i < 10; i++) args[i] = va_arg(ap, uint32_t);
  va_end(ap);
  vtbl = gget32(obj);
  target = gget32(vtbl + 4u * (uint32_t)slot);
  if (!srec_is_thunk(target)) {
    g_bad_calls++;
    outf("  ! vtable slot %d of %08x is not an import thunk (%08x)\n", slot,
         (unsigned)obj, (unsigned)target);
    return 0xFFFFFFFFu;
  }
  saved = c->esp;
  for (int i = nargs - 1; i >= 0; i--) push32(c, args[i]);
  push32(c, RET_MAGIC);
  srec_invoke_thunk(c, target);
  if (c->esp != saved || c->pc != RET_MAGIC) g_bad_calls++;
  return c->eax;
}

/* ---------------------------------------------------------------------- */
/* synthetic import table, as the merged imports_gen.c would contain      */
/* ---------------------------------------------------------------------- */
#define THUNK_DECL(iface, name)                            \
  static void thunk_##iface##_##name(cpu_t *c) {           \
    win_com32_##iface##_##name(c);                         \
  }
COM_METHOD_LIST(THUNK_DECL)
#undef THUNK_DECL

/* __COUNTER__ gives each entry its index, so the address is
 * SREC_THUNK_BASE + index*SREC_THUNK_STRIDE -- the same allocation rule
 * gen_imports.py uses for the real import table. */
#define THUNK_ENTRY(iface, name)                                     \
  { SREC_THUNK_BASE + (uint32_t)(__COUNTER__) * SREC_THUNK_STRIDE,   \
    thunk_##iface##_##name },
const srec_thunk_entry g_thunks[] = { COM_METHOD_LIST(THUNK_ENTRY) };
#undef THUNK_ENTRY

const unsigned g_thunk_count =
    (unsigned)(sizeof g_thunks / sizeof g_thunks[0]);

#define THUNK_NAME(iface, name) #iface "_" #name,
static const char *const g_thunk_names[] = { COM_METHOD_LIST(THUNK_NAME) };
#undef THUNK_NAME

/* g_import_tables is filled in at run time (descs are mutable storage). */
static srec_import_desc g_test_descs[sizeof g_thunks / sizeof g_thunks[0]];
const srec_import_table g_import_tables[] = {
  { "com32", g_test_descs, (unsigned)(sizeof g_thunks / sizeof g_thunks[0]) }
};
const unsigned g_import_table_count = 1;

/* srec_core.c wants these; the test never dispatches generated code. */
static void unreachable_block(cpu_t *c) { c->halt = 1; }
const srec_fn_entry g_funcs[] = { { 0x7FFFFFFFu, unreachable_block } };
const unsigned g_func_count = 1;

/* srec_core.c asks the optional COM-trampoline hook (provided by port/audio in
 * the real build) in front of the import thunks.  This test links neither, so
 * answer "not mine" and let srec_is_thunk() handle the vtable entries. */
int win_audio_com_dispatch_probe(uint32_t pc) {
  (void)pc;
  return 0;
}
int win_audio_com_dispatch(cpu_t *c, uint32_t pc) {
  (void)c;
  (void)pc;
  return 0;
}

/* mini.c / srec_core.c platform hooks */
void srec_os_write(const char *s, size_t n) {
  os_write_stdout(s, (unsigned)n);
}
void *srec_os_alloc(size_t n) { return os_alloc_native((unsigned)n, 1); }
uint64_t srec_os_ticks(void) {
  uint64_t f = os_perf_freq();
  return f ? (os_perf_counter() * 1000000000ull) / f : os_perf_counter();
}

/* ---------------------------------------------------------------------- */
/* guest callback stand-in (EnumDevices / EnumObjects)                    */
/* ---------------------------------------------------------------------- */
/* Guest code addresses do not exist in a host test, so a "callback" is any
 * pointer below this marker; the hook validates the arguments the way the
 * engine's callback would and counts the calls. */
#define TEST_CB_ADDR 0x00500000u

static int g_cb_calls;
static int g_cb_bad;
static uint32_t g_cb_last_devtype;
static char g_cb_last_name[COM_MAX_PATH];
static com_guid g_cb_first_guid;

/* interfaces the test keeps alive between sections */
static uint32_t g_di8;
static uint32_t g_di7;
static uint32_t g_keyboard;

static uint32_t test_guest_call(cpu_t *c, uint32_t fn, const uint32_t *args,
                                unsigned nargs) {
  (void)c;
  if (fn != TEST_CB_ADDR) return 0;       /* decline: not our callback */
  g_cb_calls++;
  if (nargs != 2) {
    g_cb_bad++;
    return DIENUM_CONTINUE;
  }
  if (args[0] && g_range(c, args[0], (uint32_t)sizeof(com_deviceinstancea))) {
    com_deviceinstancea inst;
    memcpy(&inst, c->mem + args[0], sizeof inst);
    g_cb_last_devtype = inst.dwDevType;
    for (unsigned i = 0; i < COM_MAX_PATH; i++) {
      g_cb_last_name[i] = inst.tszInstanceName[i];
      if (!inst.tszInstanceName[i]) break;
    }
    if (g_cb_calls == 1) g_cb_first_guid = inst.guidInstance;
    if (inst.dwSize != (uint32_t)sizeof inst || !inst.tszInstanceName[0] ||
        !inst.tszProductName[0])
      g_cb_bad++;
  } else {
    g_cb_bad++;
  }
  return DIENUM_CONTINUE;
}

/* ====================================================================== */
/* 1. set-up checks                                                       */
/* ====================================================================== */
static void setup(void) {
  const char *cls = 0;
  memset(&g_test_cpu, 0, sizeof g_test_cpu);
  g_test_cpu.mem = g_mem;
  g_test_cpu.mem_size = GUEST_MEM_SIZE;
  g_test_cpu.esp = GUEST_STACK_TOP - 0x10000u;
  g_test_cpu.ebp = g_test_cpu.esp;
  g_test_cpu.fs_base = 0x00003000u;
  g_test_cpu.fpu.fcw = 0x037F;

  win32_set_root("");
  win32_init(cpu, GUEST_HEAP_BASE, GUEST_HEAP_SIZE);
  win32_set_guest_call(test_guest_call);
  com_guest_bind(cpu);

  /* the synthetic import table the merged gen_imports.py would emit */
  for (unsigned i = 0; i < g_thunk_count; i++) {
    g_test_descs[i].name = g_thunk_names[i];
    g_test_descs[i].ordinal = 0;
    g_test_descs[i].thunk = (uint16_t)i;
  }

  out("== enclave guest COM / dinput / dsound / d3d8 unit test ==\n");
  outf("   synthetic COM imports: %u\n", g_thunk_count);
  CHECK(com_guest_arena_base() == COM_ARENA_BASE, "setup: COM arena base");
  CHECK(com_guest_object_at(0, &cls) == 0, "setup: no objects yet");
  CHECK(g_thunk_count >= 70, "setup: synthetic COM imports registered");
}

/* ====================================================================== */
/* 2. DirectInput8Create + vtable walk + QueryInterface                   */
/* ====================================================================== */
static void check_vtable(uint32_t obj, const char *what, int expect_slots) {
  uint32_t vtbl = gget32(obj);
  int ok_range = g_range(cpu, vtbl, (uint32_t)expect_slots * 4u);
  int ok_thunks = 1, ok_names = 1;
  char detail[128];
  for (int i = 0; i < expect_slots; i++) {
    uint32_t t = gget32(vtbl + 4u * (uint32_t)i);
    if (!srec_is_thunk(t)) ok_thunks = 0;
    if (com_guest_thunk_addr(com_guest_method_name(obj, i)) != t) ok_names = 0;
  }
  win32_format(detail, sizeof detail, "%s vtable at %08x", what,
               (unsigned)vtbl);
  CHECK(vtbl >= COM_ARENA_BASE && ok_range, "com: vtable lives in guest memory");
  CHECKM(ok_thunks, "com: every vtable slot is an import thunk", detail);
  CHECKM(ok_names, "com: slot -> handler registry agrees with the thunk table",
         detail);
  CHECKM(com_guest_vtable_size(obj) == expect_slots,
         "com: expected number of vtable slots", detail);
}

static void test_dinput_root(void) {
  com_guid iid8 = COM_IID_DINPUT8;
  com_guid iid3d = COM_IID_D3D8;
  uint32_t p_iid = gtmp(16), p_out = gtmp(4), p_dev = gtmp(4);
  uint32_t rc, q, r2;

  gput(p_iid, &iid8, 16);
  rc = calln(win_dinput_DirectInput8Create, 5, 0u /*hinst*/, 0x0800u /*ver*/,
             p_iid, p_out, 0u);
  g_di8 = gget32(p_out);
  CHECK(rc == COM_S_OK, "dinput: DirectInput8Create returns DI_OK");
  CHECKM(g_di8 != 0, "dinput: *ppDI is non-NULL", "");
  CHECKM(g_di8 >= COM_ARENA_BASE && g_di8 < COM_ARENA_BASE + COM_ARENA_SIZE,
         "dinput: IDirectInput8 pointer is a guest COM address", "");
  CHECK(com_object_kind(com_object_get(cpu, g_di8)) == COM_KIND_DINPUT8,
        "dinput: object kind is IDirectInput8");
  CHECK(gget32(g_di8 + COM_OBJ_REFCOUNT) == 1, "dinput: refcount starts at 1");
  check_vtable(g_di8, "IDirectInput8", 11);

  /* QueryInterface(IID_IDirectInput8A) -> same object, +1 ref */
  q = call_slot(cpu, g_di8, 0, 3, p_iid, p_out);
  CHECK(q == COM_S_OK, "dinput: QueryInterface(IID_IDirectInput8A) -> S_OK");
  CHECK(gget32(p_out) == g_di8, "dinput: QI returns the same object");
  CHECK(gget32(g_di8 + COM_OBJ_REFCOUNT) == 2, "dinput: QI bumps the refcount");
  (void)call_slot(cpu, g_di8, 2, 1);            /* Release */
  CHECK(gget32(g_di8 + COM_OBJ_REFCOUNT) == 1, "dinput: Release drops it again");

  /* QueryInterface for something we are not */
  gput(p_iid, &iid3d, 16);
  q = call_slot(cpu, g_di8, 0, 3, p_iid, p_out);
  CHECK(q == COM_E_NOINTERFACE, "dinput: QI(foreign IID) -> E_NOINTERFACE");
  CHECK(gget32(p_out) == 0, "dinput: QI zeroes the out pointer on failure");
  gput(p_iid, &iid8, 16);

  /* CreateDevice(GUID_SysKeyboard) */
  {
    com_guid kb = COM_GUID_SYSKEYBOARD;
    uint32_t guid = gtmp(16);
    gput(guid, &kb, 16);
    rc = call_slot(cpu, g_di8, 3, 4, guid, p_dev, 0u);
    CHECK(rc == DI_OK, "dinput: CreateDevice(GUID_SysKeyboard) -> DI_OK");
    g_keyboard = gget32(p_dev);
    CHECK(com_object_kind(com_object_get(cpu, g_keyboard)) ==
              COM_KIND_DIDEV_KEYBOARD,
          "dinput: keyboard device object has the keyboard kind");
    check_vtable(g_keyboard, "IDirectInputDevice8", 32);
  }

  /* An unknown GUID must be rejected, not crash */
  {
    com_guid bogus = { 0x12345678u, 0x1111, 0x2222,
                       { 1, 2, 3, 4, 5, 6, 7, 8 } };
    uint32_t guid = gtmp(16);
    gput(guid, &bogus, 16);
    rc = call_slot(cpu, g_di8, 3, 4, guid, p_dev, 0u);
    CHECK(rc == DIERR_DEVICENOTREG,
          "dinput: CreateDevice(unknown GUID) -> DIERR_DEVICENOTREG");
    CHECK(gget32(p_dev) == 0, "dinput: failed CreateDevice does not leak a ptr");
  }

  /* QI on a device for the DirectInput 7 device IID (the engine's ABI) */
  {
    com_guid iid7 = COM_IID_DIDEV7;
    uint32_t guid = gtmp(16);
    gput(guid, &iid7, 16);
    q = call_slot(cpu, g_keyboard, 0, 3, guid, p_out);
    CHECK(q == COM_S_OK, "dinput: device QI(IID_IDirectInputDevice7A) -> S_OK");
    CHECK(gget32(p_out) == g_keyboard,
          "dinput: device QI returns the same (superset) object");
    (void)call_slot(cpu, g_keyboard, 2, 1);
  }

  /* DirectInputCreateA -- the import the engine really uses */
  {
    uint32_t ppdi = gtmp(4);
    r2 = calln(win_dinput_DirectInputCreateA, 4, 0u, 0x0700u, ppdi, 0u);
    g_di7 = gget32(ppdi);
    CHECK(r2 == DI_OK, "dinput: DirectInputCreateA(0x0700) -> DI_OK");
    CHECK(com_object_kind(com_object_get(cpu, g_di7)) == COM_KIND_DINPUT7,
          "dinput: DirectInputCreateA builds the DirectInput7 root");
    check_vtable(g_di7, "IDirectInput7", 9);
    CHECK(com_guest_thunk_addr("IDirectInput_CreateDeviceEx") ==
              gget32(gget32(g_di7) + 4u * 8u),
          "dinput: v7 slot 8 is CreateDeviceEx (not FindDevice)");
    rc = calln(win_dinput_DirectInputCreateA, 4, 0u, 0x0200u, ppdi, 0u);
    CHECK(rc != DI_OK, "dinput: DirectInputCreateA(0x0200) rejects old versions");
  }
}

/* ====================================================================== */
/* 3. keyboard / mouse device state                                       */
/* ====================================================================== */
static uint32_t g_keyboard;

static uint32_t make_device(const com_guid *guid) {
  uint32_t p = gtmp(16), out = gtmp(4);
  gput(p, guid, 16);
  if (call_slot(cpu, g_di8, 3, 4, p, out, 0u) != DI_OK) return 0;
  return gget32(out);
}

static void set_data_format(uint32_t dev, uint32_t data_size) {
  com_dataformat fmt;
  uint32_t p = gtmp((uint32_t)sizeof fmt);
  memset(&fmt, 0, sizeof fmt);
  fmt.dwSize = (uint32_t)sizeof fmt;
  fmt.dwObjSize = 16;
  fmt.dwFlags = DIDF_ABSAXIS;
  fmt.dwDataSize = data_size;
  fmt.dwNumObjs = 1;
  gput(p, &fmt, sizeof fmt);
  (void)call_slot(cpu, dev, 11, 2, p);
}

static void test_keyboard(void) {
  uint32_t buf = gtmp(COM_DIKEYBOARD_SIZE);
  uint32_t state1[8], state2[8];
  uint32_t rc, dev;

  dev = g_keyboard;
  CHECK(dev != 0, "dinput: keyboard device available");

  set_data_format(dev, COM_DIKEYBOARD_SIZE);
  rc = call_slot(cpu, dev, 7, 1);            /* Acquire */
  CHECK(rc == DI_OK, "dinput: keyboard Acquire -> DI_OK");

  /* The Android input layer publishes key state through win32_set_key_state;
   * this is the path a touch/gamepad press takes. */
  win32_set_key_state('W', 1);
  win32_set_key_state(VK_ESCAPE, 1);
  memset(g_mem + buf, 0xCC, COM_DIKEYBOARD_SIZE);
  rc = call_slot(cpu, dev, 9, 3, (uint32_t)COM_DIKEYBOARD_SIZE, buf);
  CHECK(rc == DI_OK, "dinput: keyboard GetDeviceState -> DI_OK");
  CHECK(g_mem[buf + 0x11] == 0x80, "dinput: DIK_W (0x11) is down");
  CHECK(g_mem[buf + 0x01] == 0x80, "dinput: DIK_ESCAPE (0x01) is down");
  CHECK(g_mem[buf + 0x1E] == 0x00 && g_mem[buf + 0x39] == 0x00,
        "dinput: keys that are up report 0");
  memcpy(state1, g_mem + buf, sizeof state1);

  /* stable across polls */
  rc = call_slot(cpu, dev, 9, 3, (uint32_t)COM_DIKEYBOARD_SIZE, buf);
  memcpy(state2, g_mem + buf, sizeof state2);
  CHECK(rc == DI_OK && memcmp(state1, state2, sizeof state1) == 0,
        "dinput: keyboard state is stable across two polls");

  /* release propagates too */
  win32_set_key_state('W', 0);
  (void)call_slot(cpu, dev, 9, 3, (uint32_t)COM_DIKEYBOARD_SIZE, buf);
  CHECK(g_mem[buf + 0x11] == 0x00, "dinput: releasing W clears DIK_W");
  win32_set_key_state(VK_ESCAPE, 0);
  (void)call_slot(cpu, dev, 9, 3, (uint32_t)COM_DIKEYBOARD_SIZE, buf);
  CHECK(g_mem[buf + 0x01] == 0x00, "dinput: releasing Escape clears DIK_ESCAPE");

  /* capabilities + info */
  {
    com_devcaps caps;
    uint32_t p = gtmp((uint32_t)sizeof caps);
    memset(&caps, 0, sizeof caps);
    gput(p, &caps, sizeof caps);          /* dwSize = 0 -> full struct */
    gput32(p, (uint32_t)sizeof caps);
    rc = call_slot(cpu, dev, 3, 2, p);
    gget(p, &caps, sizeof caps);
    CHECK(rc == DI_OK && caps.dwDevType == DI8DEVTYPE_KEYBOARD &&
              caps.dwButtons == 0,
          "dinput: keyboard GetCapabilities (DIDEVCAPS)");
  }
  {
    com_deviceinstancea inst;
    uint32_t p = gtmp((uint32_t)sizeof inst);
    gput32(p, (uint32_t)sizeof inst);
    rc = call_slot(cpu, dev, 15, 2, p);
    gget(p, &inst, sizeof inst);
    CHECK(rc == DI_OK && !strcmp(inst.tszInstanceName, "Keyboard") &&
              com_guid_equal(&inst.guidInstance, &COM_GUID_SYSKEYBOARD),
          "dinput: keyboard GetDeviceInfo names the device");
  }
  {
    uint32_t inout = gtmp(4);
    gput32(inout, 16);
    rc = call_slot(cpu, dev, 10, 5, 16u, 0u, inout, 0u);
    CHECK(rc == DI_OK && gget32(inout) == 0,
          "dinput: GetDeviceData reports 0 buffered elements");
  }
  {
    com_objectinstancea oi;
    uint32_t p = gtmp((uint32_t)sizeof oi);
    gput32(p, (uint32_t)sizeof oi);
    rc = call_slot(cpu, dev, 14, 4, p, 0x0000200Cu /*DIDFT_BUTTON|inst 0x20*/,
                   2u /*DIPH_BYID*/);
    gget(p, &oi, sizeof oi);
    CHECK(rc == DI_OK && oi.dwOfs == 0x20,
          "dinput: GetObjectInfo(DIPH_BYID) finds the key offset");
  }
  (void)call_slot(cpu, dev, 8, 1);          /* Unacquire */
  (void)call_slot(cpu, dev, 2, 1);          /* Release */
  g_keyboard = 0;
}

static void test_mouse(void) {
  uint32_t dev = make_device(&COM_GUID_SYSMOUSE);
  uint32_t buf = gtmp(COM_DIMOUSESTATE2_SIZE);
  int32_t v[3];
  uint32_t rc;

  CHECK(dev != 0, "dinput: CreateDevice(GUID_SysMouse) -> object");
  if (!dev) return;
  set_data_format(dev, COM_DIMOUSESTATE_SIZE);
  (void)call_slot(cpu, dev, 7, 1);          /* Acquire */

  win32_dinput_mouse_position(100, 50);
  (void)call_slot(cpu, dev, 9, 3, (uint32_t)COM_DIMOUSESTATE_SIZE, buf);
  win32_dinput_mouse_position(110, 47);
  rc = call_slot(cpu, dev, 9, 3, (uint32_t)COM_DIMOUSESTATE_SIZE, buf);
  gget(buf, v, 12);
  CHECK(rc == DI_OK, "dinput: mouse GetDeviceState -> DI_OK");
  CHECK(v[0] == 10 && v[1] == -3,
        "dinput: mouse reports the position delta as lX/lY");

  win32_set_key_state(VK_LBUTTON, 1);
  (void)call_slot(cpu, dev, 9, 3, (uint32_t)COM_DIMOUSESTATE2_SIZE, buf);
  CHECK(g_mem[buf + 12] == 0x80, "dinput: mouse left button is down");
  win32_set_key_state(VK_LBUTTON, 0);
  (void)call_slot(cpu, dev, 9, 3, (uint32_t)COM_DIMOUSESTATE2_SIZE, buf);
  CHECK(g_mem[buf + 12] == 0x00, "dinput: mouse left button releases");

  /* the 16-byte DIMOUSESTATE format must not be overrun */
  {
    uint8_t guard[32];
    memset(guard, 0x5A, sizeof guard);
    gput(buf, guard, sizeof guard);
    (void)call_slot(cpu, dev, 9, 3, (uint32_t)COM_DIMOUSESTATE_SIZE, buf);
    gget(buf, guard, sizeof guard);
    CHECK(guard[16] == 0x5A && guard[31] == 0x5A,
          "dinput: GetDeviceState honours the data-format size");
  }
  (void)call_slot(cpu, dev, 2, 1);          /* Release */
}

/* ====================================================================== */
/* 4. joystick: DIJOYSTATE2 + properties                                  */
/* ====================================================================== */
static void test_joystick(void) {
  uint32_t dev = make_device(&COM_GUID_JOYSTICK);
  uint32_t buf = gtmp(COM_DIJOYSTATE2_SIZE);
  win32_joystick_state js;
  uint32_t rc, p, guid;
  com_proprange range, got;
  com_propdword dz, gotdz;
  com_guid prop_range = { 4, 0, 0, { 0xC0, 0, 0, 0, 0, 0, 0, 0x46 } };
  com_guid prop_dz = { 5, 0, 0, { 0xC0, 0, 0, 0, 0, 0, 0, 0x46 } };

  CHECK(dev != 0, "dinput: CreateDevice(GUID_Joystick) -> object");
  if (!dev) return;
  set_data_format(dev, COM_DIJOYSTATE2_SIZE);
  (void)call_slot(cpu, dev, 7, 1);

  memset(&js, 0, sizeof js);
  for (int i = 0; i < 4; i++) js.pov[i] = 0xFFFFFFFFu;
  js.axis[0] = 500;
  js.buttons = 1u | (1u << 5);
  win32_dinput_joystick_state(&js);

  memset(g_mem + buf, 0, COM_DIJOYSTATE2_SIZE);
  rc = call_slot(cpu, dev, 9, 3, (uint32_t)COM_DIJOYSTATE2_SIZE, buf);
  CHECK(rc == DI_OK, "dinput: joystick GetDeviceState -> DI_OK");
  CHECK((int32_t)gget32(buf + 0) == 500, "dinput: DIJOYSTATE2 lX comes from the hook");
  CHECK(gget32(buf + 32) == 0xFFFFFFFFu, "dinput: centred POV is -1");
  CHECK(g_mem[buf + 48] == 0x80 && g_mem[buf + 53] == 0x80 &&
            g_mem[buf + 49] == 0x00,
        "dinput: joystick buttons land on rgbButtons[]");
  {
    uint32_t again[COM_DIJOYSTATE2_SIZE / 4];
    uint32_t first[COM_DIJOYSTATE2_SIZE / 4];
    memcpy(first, g_mem + buf, sizeof first);
    (void)call_slot(cpu, dev, 9, 3, (uint32_t)COM_DIJOYSTATE2_SIZE, buf);
    memcpy(again, g_mem + buf, sizeof again);
    CHECK(memcmp(first, again, sizeof first) == 0,
          "dinput: joystick state is stable across two polls");
  }

  /* capabilities: a full pad */
  {
    com_devcaps caps;
    p = gtmp((uint32_t)sizeof caps);
    gput32(p, (uint32_t)sizeof caps);
    rc = call_slot(cpu, dev, 3, 2, p);
    gget(p, &caps, sizeof caps);
    CHECK(rc == DI_OK && caps.dwAxes == 6 && caps.dwButtons == 32 &&
              caps.dwPOVs == 4,
          "dinput: joystick GetCapabilities reports axes/buttons/POVs");
  }

  /* SetProperty(DIPROP_RANGE) then GetProperty must echo it back: 2002 games
   * validate the range before using the axis. */
  guid = gtmp(16);
  gput(guid, &prop_range, 16);
  p = gtmp((uint32_t)sizeof range);
  memset(&range, 0, sizeof range);
  range.diph.dwSize = (uint32_t)sizeof range;
  range.diph.dwHeaderSize = (uint32_t)sizeof(com_propheader);
  range.diph.dwObj = DIJOFS_X;
  range.diph.dwHow = DIPH_BYOFFSET;
  range.lMin = -1000;
  range.lMax = 1000;
  gput(p, &range, sizeof range);
  rc = call_slot(cpu, dev, 6, 3, guid, p);
  CHECK(rc == DI_OK, "dinput: SetProperty(DIPROP_RANGE) -> DI_OK");

  memset(&got, 0, sizeof got);
  gput(p, &got, sizeof got);
  gput32(p, (uint32_t)sizeof got);
  rc = call_slot(cpu, dev, 5, 3, guid, p);
  gget(p, &got, sizeof got);
  CHECK(rc == DI_OK && got.lMin == -1000 && got.lMax == 1000,
        "dinput: GetProperty(DIPROP_RANGE) echoes the range");

  /* and the same for the dead zone */
  gput(guid, &prop_dz, 16);
  p = gtmp((uint32_t)sizeof dz);
  memset(&dz, 0, sizeof dz);
  dz.diph.dwSize = (uint32_t)sizeof dz;
  dz.diph.dwHeaderSize = (uint32_t)sizeof(com_propheader);
  dz.diph.dwObj = DIJOFS_X;
  dz.diph.dwHow = DIPH_BYOFFSET;
  dz.dwData = 2500;
  gput(p, &dz, sizeof dz);
  rc = call_slot(cpu, dev, 6, 3, guid, p);
  CHECK(rc == DI_OK, "dinput: SetProperty(DIPROP_DEADZONE) -> DI_OK");
  memset(&gotdz, 0, sizeof gotdz);
  gput32(p, (uint32_t)sizeof gotdz);
  rc = call_slot(cpu, dev, 5, 3, guid, p);
  gget(p, &gotdz, sizeof gotdz);
  CHECK(rc == DI_OK && gotdz.dwData == 2500,
        "dinput: GetProperty(DIPROP_DEADZONE) echoes the value");

  (void)call_slot(cpu, dev, 2, 1);
}

/* ====================================================================== */
/* 5. EnumDevices: the guest callback sees a correct 32-bit struct        */
/* ====================================================================== */
static void test_enum_devices(void) {
  uint32_t rc;
  g_cb_calls = 0;
  g_cb_bad = 0;
  rc = call_slot(cpu, g_di8, 4, 5, 0u /*all devices*/, TEST_CB_ADDR,
                 0x1234u /*pvRef*/, 0u /*flags*/);
  CHECK(rc == DI_OK, "dinput: EnumDevices -> DI_OK");
  CHECK(g_cb_calls == 3, "dinput: EnumDevices calls the guest callback 3x");
  CHECK(g_cb_bad == 0, "dinput: every DIDEVICEINSTANCEA is well formed");
  CHECK(com_guid_equal(&g_cb_first_guid, &COM_GUID_SYSKEYBOARD),
        "dinput: first enumerated device is the keyboard GUID");

  /* filtered enumeration uses the same callback */
  g_cb_calls = 0;
  rc = call_slot(cpu, g_di8, 4, 5, (uint32_t)DI8DEVTYPE_MOUSE, TEST_CB_ADDR, 0u,
                 0u);
  CHECK(rc == DI_OK && g_cb_calls == 1 && g_cb_last_devtype == DI8DEVTYPE_MOUSE,
        "dinput: EnumDevices(DI8DEVTYPE_MOUSE) filters to the mouse");

  /* EnumDevicesBySemantics shares the enumeration */
  g_cb_calls = 0;
  rc = call_slot(cpu, g_di8, 9, 6, 0u, 0u, TEST_CB_ADDR, 0u, 0u);
  CHECK(rc == DI_OK && g_cb_calls == 3,
        "dinput: EnumDevicesBySemantics enumerates the same devices");
}

/* ====================================================================== */
/* 6. vtable ABI: every declared method pops its own arguments            */
/* ====================================================================== */
static void test_vtable_abi(void) {
  uint32_t dev = make_device(&COM_GUID_JOYSTICK);
  int slots, bad = 0;
  if (!dev) {
    CHECK(0, "com: ABI walk needs a device object");
    return;
  }
  slots = com_guest_vtable_size(dev);
  CHECK(slots == 32, "com: IDirectInputDevice8 has 32 vtable slots");
  /* Slots 3..31: invoke each with its declared argument count (all-zero
   * arguments; every handler validates guest pointers). */
  for (int slot = 3; slot < slots; slot++) {
    uint32_t before = cpu->esp;
    int nargs = com_guest_slot_nargs(dev, slot);
    (void)call_slot(cpu, dev, slot, nargs, 0u, 0u, 0u, 0u, 0u, 0u, 0u);
    if (cpu->esp != before) bad++;
  }
  CHECKM(bad == 0, "com: every device method restores the guest stack", "");
  CHECK(g_bad_calls == 0, "com: no handler corrupted pc/esp (device walk)");
  /* The registry dispatch entry point: same handler, chosen by slot in C
   * instead of by a guest thunk (for dispatchers that own the vtable). */
  {
    uint32_t before = cpu->esp;
    uint32_t r;
    push32(cpu, dev);                 /* `this` */
    push32(cpu, RET_MAGIC);           /* return address */
    r = com_guest_dispatch(cpu, dev, 25 /* Poll */);
    CHECK(r == DI_OK && cpu->esp == before && cpu->pc == RET_MAGIC,
          "com: com_guest_dispatch() routes a slot to its C handler");
  }
  /* IUnknown: QI with a null out pointer, then AddRef/Release */
  CHECK(call_slot(cpu, dev, 0, 3, 0u, 0u) == COM_E_POINTER,
        "com: QueryInterface(NULL out) -> E_POINTER");
  (void)call_slot(cpu, dev, 1, 1);
  CHECK(gget32(dev + COM_OBJ_REFCOUNT) >= 1, "com: AddRef increases the count");
  (void)call_slot(cpu, dev, 2, 1);
  (void)call_slot(cpu, dev, 2, 1);
  CHECK(com_object_get(cpu, dev) == 0, "com: Release to zero frees the object");
}

/* ====================================================================== */
/* 7. DirectSound                                                        */
/* ====================================================================== */
static void test_dsound(void) {
  uint32_t p = gtmp(4), ds, buf, rc;
  com_dsbufferdesc desc;
  com_waveformatex wfx;
  uint32_t desc_p, wfx_p, out1 = gtmp(4), out2 = gtmp(4), n1 = gtmp(4),
           n2 = gtmp(4), pos = gtmp(4), status = gtmp(4), vol = gtmp(4),
           freq = gtmp(4);

  rc = calln(win_dsound_ord_11, 3, 0u /*device GUID*/, p, 0u);
  ds = gget32(p);
  CHECK(rc == DS_OK, "dsound: DirectSoundCreate8 (ordinal 11) -> DS_OK");
  CHECK(ds != 0 && com_object_kind(com_object_get(cpu, ds)) == COM_KIND_DSOUND,
        "dsound: IDirectSound8 object created");
  check_vtable(ds, "IDirectSound8", 11);
  CHECK(com_guest_thunk_addr("IDirectSound8_CreateSoundBuffer") ==
            gget32(gget32(ds) + 4u * 3u),
        "dsound: vtable slot 3 is CreateSoundBuffer");

  memset(&wfx, 0, sizeof wfx);
  wfx.wFormatTag = 1;                  /* WAVE_FORMAT_PCM */
  wfx.nChannels = 2;
  wfx.nSamplesPerSec = 22050;
  wfx.wBitsPerSample = 16;
  wfx.nBlockAlign = 4;
  wfx.nAvgBytesPerSec = 22050 * 4;
  wfx_p = gtmp((uint32_t)sizeof wfx);
  gput(wfx_p, &wfx, sizeof wfx);

  desc_p = gtmp((uint32_t)sizeof desc);
  memset(&desc, 0, sizeof desc);
  desc.dwSize = (uint32_t)sizeof desc;
  desc.dwFlags = DSBCAPS_CTRLVOLUME | DSBCAPS_CTRLPAN;
  desc.dwBufferBytes = 4096;
  desc.lpwfxFormat = wfx_p;
  gput(desc_p, &desc, sizeof desc);

  rc = call_slot(cpu, ds, 3, 4, desc_p, p, 0u);
  buf = gget32(p);
  CHECK(rc == DS_OK && buf != 0, "dsound: CreateSoundBuffer -> DS_OK");
  CHECK(com_object_kind(com_object_get(cpu, buf)) == COM_KIND_DSBUFFER,
        "dsound: sound buffer object created");
  check_vtable(buf, "IDirectSoundBuffer8", 21);

  /* Lock hands out real guest memory the engine can write. */
  rc = call_slot(cpu, buf, 11, 8, 0u, 1024u, out1, n1, out2, n2, 0u);
  CHECK(rc == DS_OK, "dsound: Lock(0,1024) -> DS_OK");
  CHECK(gget32(out1) >= COM_ARENA_BASE && gget32(n1) == 1024u &&
            gget32(n2) == 0u,
        "dsound: Lock returns a guest pointer and the requested length");
  {
    uint32_t dp = gget32(out1);
    for (unsigned i = 0; i < 16; i++) g_mem[dp + i] = (uint8_t)(0x40 + i);
    CHECK(g_mem[dp + 15] == 0x4F, "dsound: buffer memory is writable guest RAM");
  }
  CHECK(call_slot(cpu, buf, 19, 5, gget32(out1), 1024u, 0u, 0u) == DS_OK,
        "dsound: Unlock -> DS_OK");

  /* A lock that wraps the end splits into two blocks, like real DirectSound. */
  rc = call_slot(cpu, buf, 11, 8, 3000u, 2000u, out1, n1, out2, n2, 0u);
  CHECK(rc == DS_OK && gget32(n1) == 1096u && gget32(n2) == 904u &&
            gget32(out2) != 0,
        "dsound: Lock across the buffer end splits into two blocks");

  /* Play/Stop/status/position */
  rc = call_slot(cpu, buf, 12, 4, 0u, 0u, 1u /*DSBPLAY_LOOPING*/);
  CHECK(rc == DS_OK, "dsound: Play(looping) -> DS_OK");
  (void)call_slot(cpu, buf, 9, 2, status);
  CHECK(gget32(status) & DSBSTATUS_PLAYING,
        "dsound: GetStatus reports DSBSTATUS_PLAYING");
  CHECK(gget32(status) & DSBSTATUS_LOOPING,
        "dsound: GetStatus reports DSBSTATUS_LOOPING");
  (void)call_slot(cpu, buf, 4, 3, pos, pos + 4u);
  CHECK(gget32(pos) < 4096u, "dsound: GetCurrentPosition is in range");
  (void)call_slot(cpu, buf, 18, 1);
  (void)call_slot(cpu, buf, 9, 2, status);
  CHECK(!(gget32(status) & DSBSTATUS_PLAYING),
        "dsound: Stop clears DSBSTATUS_PLAYING");

  /* volume / frequency / format echo */
  (void)call_slot(cpu, buf, 15, 2, (uint32_t)(int32_t)-1500);
  (void)call_slot(cpu, buf, 6, 2, vol);
  CHECK((int32_t)gget32(vol) == -1500, "dsound: SetVolume/GetVolume echo");
  (void)call_slot(cpu, buf, 17, 2, 44100u);
  (void)call_slot(cpu, buf, 8, 2, freq);
  CHECK(gget32(freq) == 44100u, "dsound: SetFrequency/GetFrequency echo");
  {
    com_waveformatex got;
    uint32_t size_p = gtmp(4);
    gput32(size_p, (uint32_t)sizeof got);
    rc = call_slot(cpu, buf, 5, 4, wfx_p, size_p, 0u);
    gget(wfx_p, &got, sizeof got);
    CHECK(rc == DS_OK && gget32(size_p) == (uint32_t)sizeof got &&
              got.nSamplesPerSec == 22050 && got.nChannels == 2,
          "dsound: GetFormat returns the WAVEFORMATEX");
  }

  /* DuplicateSoundBuffer: independent playback state over shared guest data. */
  {
    uint32_t dup_p = gtmp(4), dup, l1 = gtmp(4), l2 = gtmp(4),
             n1d = gtmp(4), n2d = gtmp(4);
    uint32_t orig_l1 = gtmp(4), orig_l2 = gtmp(4), on1 = gtmp(4),
             on2 = gtmp(4);
    rc = call_slot(cpu, buf, 12, 4, 0u, 0u, 1u /*DSBPLAY_LOOPING*/);
    CHECK(rc == DS_OK, "dsound: Play before duplicate -> DS_OK");
    rc = call_slot(cpu, buf, 11, 8, 0u, 64u, orig_l1, on1, orig_l2, on2);
    CHECK(rc == DS_OK, "dsound: lock original before duplicate -> DS_OK");
    (void)call_slot(cpu, buf, 19, 5, gget32(orig_l1), 64u, 0u, 0u);
    rc = call_slot(cpu, ds, 5, 3, buf, dup_p);
    dup = gget32(dup_p);
    CHECK(rc == DS_OK && dup != 0 && dup != buf,
          "dsound: DuplicateSoundBuffer -> DS_OK, new buffer object");
    if (dup) {
      CHECK(com_object_kind(com_object_get(cpu, dup)) == COM_KIND_DSBUFFER,
            "dsound: duplicate has IDirectSoundBuffer8 kind");
      check_vtable(dup, "IDirectSoundBuffer8 duplicate", 21);
      (void)call_slot(cpu, dup, 9, 2, status);
      CHECK(!(gget32(status) & DSBSTATUS_PLAYING),
            "dsound: duplicate starts stopped");
      (void)call_slot(cpu, buf, 9, 2, status);
      CHECK(gget32(status) & DSBSTATUS_PLAYING,
            "dsound: original keeps playing after duplicate");
      rc = call_slot(cpu, dup, 11, 8, 0u, 64u, l1, n1d, l2, n2d);
      CHECK(rc == DS_OK && gget32(l1) == gget32(orig_l1) &&
                gget32(n1d) == 64u,
            "dsound: duplicate shares the original sample memory");
      (void)call_slot(cpu, dup, 19, 5, gget32(l1), 64u, 0u, 0u);
      (void)call_slot(cpu, dup, 2, 1);
    }
  }

  /* capture must report "no driver" rather than pretend */
  {
    uint32_t cap = gtmp(4);
    rc = calln(win_dsound_DirectSoundCaptureCreate, 3, 0u, cap, 0u);
    CHECK(rc == DSERR_NODRIVER && gget32(cap) == 0,
          "dsound: DirectSoundCaptureCreate -> DSERR_NODRIVER");
  }

  (void)call_slot(cpu, buf, 2, 1);
  (void)call_slot(cpu, ds, 2, 1);
}

/* ====================================================================== */
/* 8. Direct3D 8                                                          */
/* ====================================================================== */
static void test_d3d8(void) {
  uint32_t d3d = calln(win_d3d8_Direct3DCreate8, 1, 220u);
  uint32_t rc, p;

  CHECK(d3d != 0, "d3d8: Direct3DCreate8 returns an IDirect3D8");
  if (!d3d) return;
  CHECK(com_object_kind(com_object_get(cpu, d3d)) == COM_KIND_D3D8,
        "d3d8: object kind is IDirect3D8");
  check_vtable(d3d, "IDirect3D8", 16);

  CHECK(call_slot(cpu, d3d, 4, 1) == 1, "d3d8: GetAdapterCount -> 1");

  {
    com_d3ddisplaymode dm;
    p = gtmp((uint32_t)sizeof dm);
    memset(&dm, 0, sizeof dm);
    gput(p, &dm, sizeof dm);
    rc = call_slot(cpu, d3d, 8, 3, 0u, p);
    gget(p, &dm, sizeof dm);
    CHECK(rc == D3D_OK && dm.Width > 0 && dm.Height > 0 &&
              dm.Format == D3DFMT_X8R8G8B8,
          "d3d8: GetAdapterDisplayMode fills D3DDISPLAYMODE");
  }
  {
    com_d3dadapter_identifier8 id;
    p = gtmp((uint32_t)sizeof id);
    memset(&id, 0, sizeof id);
    gput(p, &id, sizeof id);
    rc = call_slot(cpu, d3d, 5, 4, 0u, 0u, p);
    gget(p, &id, sizeof id);
    CHECK(rc == D3D_OK && id.Description[0] != 0,
          "d3d8: GetAdapterIdentifier fills the description");
  }
  /* The port renders through the OpenGL plug-in: CreateDevice must fail
   * cleanly (D3DERR_NOTAVAILABLE) and must not hand back a pointer. */
  {
    uint32_t ppDev = gtmp(4);
    gput32(ppDev, 0xDEADBEEFu);
    rc = call_slot(cpu, d3d, 15, 7, 0u, D3DDEVTYPE_HAL, 0u, 0u, 0u, ppDev);
    CHECK(rc == D3DERR_NOTAVAILABLE,
          "d3d8: CreateDevice -> D3DERR_NOTAVAILABLE (RndrGL fallback)");
    CHECK(gget32(ppDev) == 0,
          "d3d8: failed CreateDevice zeroes the device pointer");
    rc = call_slot(cpu, d3d, 9, 6, 0u, D3DDEVTYPE_HAL, 22u, 22u, 1u);
    CHECK(rc == D3DERR_NOTAVAILABLE,
          "d3d8: CheckDeviceType -> D3DERR_NOTAVAILABLE");
  }
  (void)call_slot(cpu, d3d, 2, 1);
}

/* ====================================================================== */
/* main                                                                   */
/* ====================================================================== */
static int run_all(void) {
  g_mem = (uint8_t *)VirtualAlloc(0, GUEST_MEM_SIZE, 0x00001000u | 0x00002000u,
                                  0x04u);
  if (!g_mem) {
    out("FAIL setup: cannot reserve guest memory\n");
    return 1;
  }
  memset(g_mem, 0, TEST_SCRATCH_SIZE + 0x1000u);   /* pages we touch directly */
  setup();

  test_dinput_root();
  test_keyboard();
  test_mouse();
  test_joystick();
  test_enum_devices();
  test_vtable_abi();
  test_dsound();
  test_d3d8();

  /* Tear the root objects down; the object table must drain. */
  if (g_di8) (void)call_slot(cpu, g_di8, 2, 1);
  if (g_di7) (void)call_slot(cpu, g_di7, 2, 1);
  CHECK(com_guest_live_objects() == 0,
        "com: every object was released (no leaked interfaces)");
  CHECK(g_bad_calls == 0,
        "abi: every call restored esp and set pc to the return address");

  outf("== %d checks, %d failures ==\n", g_checks, g_fail);
  return g_fail == 0 ? 0 : 1;
}

void mainCRTStartup(void) { os_exit(run_all()); }
