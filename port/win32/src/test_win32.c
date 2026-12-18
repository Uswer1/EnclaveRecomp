/* test_win32.c -- host unit test for the Win32 compatibility shim.
 *
 * Freestanding: it uses no CRT at all, only the shim itself plus the small OS
 * layer (src/os_port.c).  Every stub is invoked exactly the way generated code
 * invokes it: the guest return address and the stdcall arguments are pushed on
 * the simulated guest stack, the stub is called with the cpu, and afterwards
 * esp must be back where it started and pc must hold the return address.
 *
 * Every pointer handed to a stub is a *guest* address inside g_mem (never the
 * address of a host local), because that is what the guest would pass.
 *
 * Prints one PASS/FAIL line per check and exits 0 when everything passed.
 */
#include "win32_internal.h"

/* ---------------------------------------------------------------------- */
/* guest CPU                                                              */
/* ---------------------------------------------------------------------- */
#define TEST_MEM_SIZE (128u * 1024u * 1024u)
static uint8_t g_mem[TEST_MEM_SIZE];
static cpu_t g_test_cpu;
static cpu_t *cpu = &g_test_cpu;

#define RET_MAGIC 0xDEADBEEFu
static int g_bad_calls;

static void push32(cpu_t *c, uint32_t v) {
  c->esp -= 4;
  memcpy(c->mem + c->esp, &v, 4);
}

/* Invoke a stub on a given guest CPU.  Threads get their own CPU record so the
 * simulated stack can never race. */
static uint32_t calln_on(cpu_t *c, void (*fn)(cpu_t *), int nargs, ...) {
  uint32_t args[16];
  uint32_t saved = c->esp;
  va_list ap;
  va_start(ap, nargs);
  for (int i = 0; i < nargs; i++) args[i] = va_arg(ap, uint32_t);
  va_end(ap);
  for (int i = nargs - 1; i >= 0; i--) push32(c, args[i]);
  push32(c, RET_MAGIC);
  fn(c);
  if (c->esp != saved || c->pc != RET_MAGIC) g_bad_calls++;
  return c->eax;
}
#define calln(...) calln_on(cpu, __VA_ARGS__)

/* ---------------------------------------------------------------------- */
/* guest-side scratch: strings and out-parameters live in the guest heap  */
/* ---------------------------------------------------------------------- */
static uint32_t g_scratch, g_scratch_off;
static uint32_t g_scratch_size = 98304;

static uint32_t gtmp(unsigned size) {
  uint32_t p = g_scratch + g_scratch_off;
  g_scratch_off += (size + 15u) & ~15u;
  return p;
}
static uint32_t gstr(const char *s) {
  uint32_t p = gtmp((unsigned)strlen(s) + 1);
  memcpy(g_mem + p, s, strlen(s) + 1);
  return p;
}
static const char *from_g(uint32_t p) { return (const char *)(g_mem + p); }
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

/* ====================================================================== */
/* 1. heap                                                                */
/* ====================================================================== */
static void test_heap(void) {
  uint32_t heap, p, q, size;
  heap = calln(win_kernel32_GetProcessHeap, 0);
  CHECK(heap != 0, "heap: GetProcessHeap");
  p = calln(win_kernel32_HeapAlloc, 3, heap, HEAP_ZERO_MEMORY, 1024);
  CHECK(p != 0, "heap: HeapAlloc");
  CHECK(p > 0x10000u && p + 1024u <= TEST_MEM_SIZE, "heap: pointer is guest memory");
  {
    int zeroed = 1;
    for (unsigned i = 0; i < 1024; i++) if (g_mem[p + i]) zeroed = 0;
    CHECK(zeroed, "heap: HEAP_ZERO_MEMORY zeroes the block");
  }
  memset(g_mem + p, 0xAB, 1024);
  size = calln(win_kernel32_HeapSize, 3, heap, 0, p);
  CHECK(size >= 1024 && size < 1100, "heap: HeapSize");
  q = calln(win_kernel32_HeapReAlloc, 4, heap, 0, p, 4096);
  CHECK(q != 0, "heap: HeapReAlloc");
  CHECK(g_mem[q] == 0xAB && g_mem[q + 1023] == 0xAB, "heap: realloc preserves data");
  CHECK(calln(win_kernel32_HeapFree, 3, heap, 0, q) != 0, "heap: HeapFree");
  q = calln(win_kernel32_HeapAlloc, 3, heap, 0, 4096);
  CHECK(q == p || (q > 0x10000u && q < TEST_MEM_SIZE), "heap: reuse after free");
  calln(win_kernel32_HeapFree, 3, heap, 0, q);
  {
    uint32_t blocks[400];
    int ok = 1;
    for (int i = 0; i < 400; i++) {
      blocks[i] = calln(win_kernel32_HeapAlloc, 3, heap, 0, (uint32_t)(16 + i * 13));
      if (!blocks[i]) ok = 0;
      else g_mem[blocks[i]] = (uint8_t)i;
    }
    for (int i = 0; i < 400; i += 2)
      if (blocks[i]) calln(win_kernel32_HeapFree, 3, heap, 0, blocks[i]);
    for (int i = 1; i < 400; i += 2)
      if (blocks[i] && g_mem[blocks[i]] != (uint8_t)i) ok = 0;
    for (int i = 1; i < 400; i += 2) calln(win_kernel32_HeapFree, 3, heap, 0, blocks[i]);
    CHECK(ok, "heap: 400 alloc/free blocks keep their contents");
  }
  {
    uint32_t h2 = calln(win_kernel32_HeapCreate, 3, 0, 1u << 20, 4u << 20);
    CHECK(h2 != 0, "heap: HeapCreate");
    p = calln(win_kernel32_HeapAlloc, 3, h2, 0, 4096);
    CHECK(p != 0, "heap: alloc from a private heap");
    CHECK(calln(win_kernel32_HeapDestroy, 1, h2) != 0, "heap: HeapDestroy");
  }
}

/* ====================================================================== */
/* 2. virtual memory                                                      */
/* ====================================================================== */
static void test_virtual(void) {
  uint32_t p = calln(win_kernel32_VirtualAlloc, 4, 0, 1u << 20,
                     MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
  CHECK(p != 0, "vm: VirtualAlloc 1MB");
  if (p) {
    int zeroed = 1;
    for (unsigned i = 0; i < (1u << 20); i += 4096) if (g_mem[p + i]) zeroed = 0;
    CHECK(zeroed, "vm: committed pages are zeroed");
    memset(g_mem + p, 0x5A, 1u << 20);
    {
      uint32_t slot = gtmp((unsigned)sizeof(MEMORY_BASIC_INFORMATION));
      MEMORY_BASIC_INFORMATION m2;
      uint32_t r = calln(win_kernel32_VirtualQuery, 3, p, slot,
                         (uint32_t)sizeof(MEMORY_BASIC_INFORMATION));
      gget(slot, &m2, sizeof m2);
      CHECK(r == (uint32_t)sizeof m2 && m2.State == MEM_COMMIT,
            "vm: VirtualQuery reports the region");
    }
    CHECK(calln(win_kernel32_VirtualFree, 3, p, 0, MEM_RELEASE) != 0,
          "vm: VirtualFree");
  }
  {
    uint32_t slot = gtmp(4);
    p = calln(win_kernel32_VirtualAlloc, 4, 0, 65536, MEM_COMMIT, PAGE_READWRITE);
    gput32(slot, 0);
    CHECK(calln(win_kernel32_VirtualProtect, 4, p, 65536, PAGE_READONLY,
                slot) != 0, "vm: VirtualProtect");
    CHECK(gget32(slot) == PAGE_READWRITE, "vm: VirtualProtect reports the old page flags");
    calln(win_kernel32_VirtualFree, 3, p, 0, MEM_RELEASE);
  }
}

/* ====================================================================== */
/* 3. files                                                               */
/* ====================================================================== */
static void test_files(void) {
  uint32_t h;
  char buf[512];
  static const char payload[] = "Enclave static recompilation file I/O test\n";
  unsigned plen = (unsigned)sizeof payload - 1;
  uint32_t naddr = gtmp(4), gbuf = gtmp(512);

  h = calln(win_kernel32_CreateFileA, 7, gstr("win32test\\t.bin"), GENERIC_WRITE,
            FILE_SHARE_READ, 0, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, 0);
  CHECK(h != INVALID_HANDLE_VALUE, "file: CreateFileA(CREATE_ALWAYS)");
  if (h == INVALID_HANDLE_VALUE) return;
  CHECK(calln(win_kernel32_WriteFile, 5, h, gstr(payload), plen, naddr, 0) != 0,
        "file: WriteFile");
  CHECK(gget32(naddr) == plen, "file: WriteFile reports the byte count");
  CHECK(calln(win_kernel32_CloseHandle, 1, h) != 0, "file: CloseHandle");

  h = calln(win_kernel32_CreateFileA, 7, gstr("win32test\\t.bin"),
            GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, 0, OPEN_EXISTING, 0, 0);
  CHECK(h != INVALID_HANDLE_VALUE, "file: CreateFileA(OPEN_EXISTING)");
  CHECK(calln(win_kernel32_GetFileSize, 2, h, 0) == plen, "file: GetFileSize");
  memset(g_mem + gbuf, 0, 512);
  CHECK(calln(win_kernel32_ReadFile, 5, h, gbuf, 511, naddr, 0) != 0,
        "file: ReadFile");
  CHECK(strcmp((const char *)(g_mem + gbuf), payload) == 0,
        "file: ReadFile returns the bytes written");
  {
    uint32_t pos = calln(win_kernel32_SetFilePointer, 4, h, (uint32_t)-4, 0, FILE_END);
    CHECK(pos == plen - 4, "file: SetFilePointer(FILE_END)");
    pos = calln(win_kernel32_SetFilePointer, 4, h, 0, 0, FILE_BEGIN);
    CHECK(pos == 0, "file: SetFilePointer(FILE_BEGIN)");
  }
  calln(win_kernel32_SetFilePointer, 4, h, 8, 0, FILE_BEGIN);
  CHECK(calln(win_kernel32_SetEndOfFile, 1, h) != 0, "file: SetEndOfFile");
  CHECK(calln(win_kernel32_GetFileSize, 2, h, 0) == 8, "file: size after truncation");
  CHECK(calln(win_kernel32_FlushFileBuffers, 1, h) != 0, "file: FlushFileBuffers");
  calln(win_kernel32_CloseHandle, 1, h);

  CHECK(calln(win_kernel32_GetFileAttributesA, 1, gstr("win32test\\t.bin")) !=
            INVALID_FILE_ATTRIBUTES, "file: GetFileAttributesA");
  CHECK(calln(win_kernel32_GetFileAttributesA, 1, gstr("win32test\\missing")) ==
            INVALID_FILE_ATTRIBUTES, "file: GetFileAttributesA on a missing file");
  CHECK(calln(win_kernel32_DeleteFileA, 1, gstr("win32test\\t.bin")) != 0,
        "file: DeleteFileA");

  CHECK(calln(win_kernel32_CreateDirectoryA, 2, gstr("win32test\\sub"), 0) != 0,
        "file: CreateDirectoryA");
  {
    uint32_t fh;
    h = calln(win_kernel32_CreateFileA, 7, gstr("win32test\\sub\\a.dat"),
              GENERIC_WRITE, FILE_SHARE_READ, 0, CREATE_ALWAYS, 0, 0);
    CHECK(h != INVALID_HANDLE_VALUE, "file: create a file for enumeration");
    calln(win_kernel32_WriteFile, 5, h, gstr("xyz"), 3, naddr, 0);
    calln(win_kernel32_CloseHandle, 1, h);
    fh = gtmp((unsigned)sizeof(WIN32_FIND_DATAA));
    h = calln(win_kernel32_FindFirstFileA, 2, gstr("win32test\\sub\\*.dat"), fh);
    CHECK(h != INVALID_HANDLE_VALUE, "file: FindFirstFileA(*.dat)");
    if (h != INVALID_HANDLE_VALUE) {
      WIN32_FIND_DATAA fd;
      gget(fh, &fd, sizeof fd);
      CHECK(strcmp((const char *)fd.cFileName, "a.dat") == 0,
            "file: FindFirstFileA name");
      CHECK(calln(win_kernel32_FindNextFileA, 2, h, fh) == 0,
            "file: FindNextFileA exhausts the pattern");
      calln(win_kernel32_FindClose, 1, h);
    }
  }
  /* the find test above created our sample file; remove the tree */
  calln(win_kernel32_DeleteFileA, 1, gstr("win32test\\sub\\a.dat"));
  CHECK(calln(win_kernel32_RemoveDirectoryA, 1, gstr("win32test\\sub")) != 0,
        "file: RemoveDirectoryA");
  (void)buf;
}

/* ====================================================================== */
/* 4. critical sections + threads                                         */
/* ====================================================================== */
#define CS_WORKERS 4
#define CS_ITERS 400
static uint32_t g_cs_mem;
static volatile int g_cs_counter;
static uint32_t g_thread_magic = 0x1234;
static cpu_t g_thread_cpus[CS_WORKERS];

static void test_thread_body(cpu_t *c, uint32_t start, uint32_t param) {
  cpu_t *mine;
  (void)c;
  if (start != g_thread_magic || param >= CS_WORKERS) return;
  mine = &g_thread_cpus[param];
  for (int i = 0; i < CS_ITERS; i++) {
    calln_on(mine, win_kernel32_EnterCriticalSection, 1, g_cs_mem);
    g_cs_counter++;
    calln_on(mine, win_kernel32_LeaveCriticalSection, 1, g_cs_mem);
  }
}

static void test_sync(void) {
  uint32_t threads[CS_WORKERS];
  int created = 1;
  win32_set_thread_body(test_thread_body);
  g_cs_mem = gtmp(32);
  calln(win_kernel32_InitializeCriticalSection, 1, g_cs_mem);
  g_cs_counter = 0;
  for (int i = 0; i < CS_WORKERS; i++) {
    memset(&g_thread_cpus[i], 0, sizeof g_thread_cpus[i]);
    g_thread_cpus[i].mem = g_mem;
    g_thread_cpus[i].mem_size = TEST_MEM_SIZE;
    g_thread_cpus[i].esp = 0x06000000u + (uint32_t)(i + 1) * 0x100000u;
  }
  for (int i = 0; i < CS_WORKERS; i++) {
    threads[i] = calln(win_kernel32_CreateThread, 6, 0, 0, g_thread_magic,
                       (uint32_t)i, 0, 0);
    if (!threads[i]) created = 0;
  }
  CHECK(created, "sync: CreateThread x4");
  for (int i = 0; i < CS_WORKERS; i++)
    if (threads[i]) calln(win_kernel32_WaitForSingleObject, 2, threads[i], INFINITE);
  CHECK(g_cs_counter == CS_WORKERS * CS_ITERS,
        "sync: critical section serialises 4 threads");
  for (int i = 0; i < CS_WORKERS; i++)
    if (threads[i]) calln(win_kernel32_CloseHandle, 1, threads[i]);
  calln(win_kernel32_DeleteCriticalSection, 1, g_cs_mem);

  {
    uint32_t ev = calln(win_kernel32_CreateEventA, 4, 0, 0, 0, 0);
    CHECK(ev != 0, "sync: CreateEventA(auto-reset)");
    CHECK(calln(win_kernel32_WaitForSingleObject, 2, ev, 0) == WAIT_TIMEOUT,
          "sync: non-signalled event times out");
    CHECK(calln(win_kernel32_SetEvent, 1, ev) != 0, "sync: SetEvent");
    CHECK(calln(win_kernel32_WaitForSingleObject, 2, ev, 0) == WAIT_OBJECT_0,
          "sync: signaled event is taken");
    CHECK(calln(win_kernel32_WaitForSingleObject, 2, ev, 0) == WAIT_TIMEOUT,
          "sync: auto-reset event clears itself");
    calln(win_kernel32_SetEvent, 1, ev);
    CHECK(calln(win_kernel32_ResetEvent, 1, ev) != 0, "sync: ResetEvent");
    calln(win_kernel32_CloseHandle, 1, ev);
  }
  {
    uint32_t m = calln(win_kernel32_CreateMutexA, 3, 0, 0, 0);
    CHECK(m != 0, "sync: CreateMutexA");
    CHECK(calln(win_kernel32_WaitForSingleObject, 2, m, 0) == WAIT_OBJECT_0,
          "sync: mutex acquire");
    CHECK(calln(win_kernel32_ReleaseMutex, 1, m) != 0, "sync: ReleaseMutex");
    calln(win_kernel32_CloseHandle, 1, m);
  }
  win32_set_thread_body(0);
}

/* ====================================================================== */
/* 5. registry                                                            */
/* ====================================================================== */
static uint32_t reg_open(const char *sub, int create) {
  uint32_t slot = gtmp(4);
  gput32(slot, 0);
  if (create) {
    uint32_t disp = gtmp(4);
    calln(win_advapi32_RegCreateKeyExA, 9, HKEY_CURRENT_USER, gstr(sub), 0, 0,
          REG_OPTION_NON_VOLATILE, KEY_ALL_ACCESS, 0, slot, disp);
  } else {
    calln(win_advapi32_RegOpenKeyExA, 5, HKEY_CURRENT_USER, gstr(sub), 0,
          KEY_READ, slot);
  }
  return gget32(slot);
}

static uint32_t reg_query_string(uint32_t hkey, const char *name, char *out,
                                 uint32_t cap) {
  uint32_t sizeaddr = gtmp(4), typeaddr = gtmp(4), dataaddr = gtmp(cap);
  uint32_t rc;
  gput32(sizeaddr, cap);
  gput32(typeaddr, 0);
  memset(g_mem + dataaddr, 0, cap);
  rc = calln(win_advapi32_RegQueryValueExA, 6, hkey, gstr(name), 0, typeaddr,
             dataaddr, sizeaddr);
  if (rc == ERROR_SUCCESS) {
    uint32_t n = gget32(sizeaddr);
    if (n > cap) n = cap;
    gget(dataaddr, out, n);
    out[cap - 1] = 0;
  }
  return rc;
}

static void test_registry(void) {
  uint32_t hk;
  char value[256];
  const char *path = "Software\\EnclaveTest";
  uint32_t dwordaddr = gtmp(4), typeaddr = gtmp(4), sizeaddr = gtmp(4),
           gotaddr = gtmp(4);

  hk = reg_open(path, 1);
  CHECK(hk != 0, "registry: RegCreateKeyExA");
  {
    const char *s = "Sbz1\\GameData";
    uint32_t rc = calln(win_advapi32_RegSetValueExA, 6, hk, gstr("DataPath"), 0,
                        REG_SZ, gstr(s), (uint32_t)strlen(s) + 1);
    CHECK(rc == ERROR_SUCCESS, "registry: RegSetValueExA(REG_SZ)");
    gput32(dwordaddr, 0x00112233u);
    rc = calln(win_advapi32_RegSetValueExA, 6, hk, gstr("Number"), 0, REG_DWORD,
               dwordaddr, 4);
    CHECK(rc == ERROR_SUCCESS, "registry: RegSetValueExA(REG_DWORD)");
  }
  memset(value, 0, sizeof value);
  CHECK(reg_query_string(hk, "DataPath", value, sizeof value) == ERROR_SUCCESS,
        "registry: RegQueryValueExA(REG_SZ)");
  CHECK(strcmp(value, "Sbz1\\GameData") == 0, "registry: string value round-trip");
  {
    gput32(sizeaddr, 4);
    gput32(gotaddr, 0);
    gput32(typeaddr, 0);
    CHECK(calln(win_advapi32_RegQueryValueExA, 6, hk, gstr("Number"), 0,
                typeaddr, gotaddr, sizeaddr) == ERROR_SUCCESS &&
              gget32(gotaddr) == 0x00112233u && gget32(typeaddr) == REG_DWORD,
          "registry: dword value round-trip");
  }
  calln(win_advapi32_RegCloseKey, 1, hk);

  /* persistence: flush, drop the in-memory hive, reload from the file */
  win32_reg_flush();
  win32_reg_free();
  win32_reg_init();
  hk = reg_open(path, 0);
  CHECK(hk != 0, "registry: reopen after reload");
  memset(value, 0, sizeof value);
  CHECK(reg_query_string(hk, "DataPath", value, sizeof value) == ERROR_SUCCESS &&
            strcmp(value, "Sbz1\\GameData") == 0,
        "registry: value survives a flush + reload");
  calln(win_advapi32_RegCloseKey, 1, hk);
  CHECK(calln(win_advapi32_RegDeleteKeyA, 2, HKEY_CURRENT_USER, gstr(path)) ==
            ERROR_SUCCESS, "registry: RegDeleteKeyA");
}

/* ====================================================================== */
/* 6. message queue / windows                                             */
/* ====================================================================== */
static void test_messages(void) {
  uint32_t hwnd, msg_addr;
  MSG m;
  uint32_t wc_addr = gtmp((unsigned)sizeof(WNDCLASSA));

  memset(g_mem + wc_addr, 0, sizeof(WNDCLASSA));
  {
    WNDCLASSA wc;
    memset(&wc, 0, sizeof wc);
    wc.style = 0;
    wc.lpfnWndProc = 0;                     /* no guest code in the host test */
    wc.lpszClassName = gstr("EnclaveWnd");
    gput(wc_addr, &wc, sizeof wc);
  }
  CHECK(calln(win_user32_RegisterClassA, 1, wc_addr) != 0, "msg: RegisterClassA");

  hwnd = calln(win_user32_CreateWindowExA, 12, 0, gstr("EnclaveWnd"),
               gstr("Enclave"), WS_OVERLAPPEDWINDOW, 0, 0, 640, 480, 0, 0, 0, 0);
  CHECK(hwnd != 0, "msg: CreateWindowExA");
  calln(win_user32_ShowWindow, 2, hwnd, SW_SHOWNORMAL);
  CHECK(calln(win_user32_IsWindow, 1, hwnd) != 0, "msg: IsWindow");
  CHECK(calln(win_user32_IsWindowVisible, 1, hwnd) != 0, "msg: IsWindowVisible");
  {
    uint32_t ra = gtmp((unsigned)sizeof(RECT));
    RECT r;
    gput(ra, &r, 0);
    calln(win_user32_GetClientRect, 2, hwnd, ra);
    gget(ra, &r, sizeof r);
    CHECK(r.right == 640 && r.bottom == 480, "msg: GetClientRect");
    calln(win_user32_GetWindowRect, 2, hwnd, ra);
    gget(ra, &r, sizeof r);
    CHECK(r.right - r.left == 640 && r.bottom - r.top == 480,
          "msg: GetWindowRect");
    CHECK(calln(win_user32_SetWindowTextA, 2, hwnd, gstr("Enclave (port)")) != 0,
          "msg: SetWindowTextA");
  }
  msg_addr = gtmp((unsigned)sizeof(MSG));
  gput(msg_addr, &m, 0);
  CHECK(calln(win_user32_PostMessageA, 4, hwnd, WM_USER + 7, 0x1111, 0x2222) != 0,
        "msg: PostMessageA");
  CHECK(calln(win_user32_PeekMessageA, 5, msg_addr, hwnd, 0, 0, PM_REMOVE) != 0,
        "msg: PeekMessageA sees the posted message");
  gget(msg_addr, &m, sizeof m);
  CHECK(m.hwnd == hwnd && m.message == WM_USER + 7 && m.wParam == 0x1111 &&
            m.lParam == 0x2222,
        "msg: message contents");
  CHECK(calln(win_user32_PeekMessageA, 5, msg_addr, hwnd, 0, 0, PM_NOREMOVE) == 0,
        "msg: queue is empty after PM_REMOVE");
  calln(win_user32_PostQuitMessage, 1, 3);
  CHECK(calln(win_user32_PeekMessageA, 5, msg_addr, 0, 0, 0, PM_REMOVE) != 0,
        "msg: WM_QUIT is queued");
  gget(msg_addr, &m, sizeof m);
  CHECK(m.message == WM_QUIT && m.wParam == 3, "msg: WM_QUIT contents");
  CHECK(calln(win_user32_DispatchMessageA, 1, msg_addr) == 0,
        "msg: DispatchMessageA on WM_QUIT");
  CHECK(calln(win_user32_DestroyWindow, 1, hwnd) != 0, "msg: DestroyWindow");
  CHECK(calln(win_user32_IsWindow, 1, hwnd) == 0, "msg: destroyed window is gone");
  /* timer */
  {
    uint32_t t = calln(win_user32_SetTimer, 4, hwnd, 1, 50, 0);
    CHECK(t != 0, "msg: SetTimer");
    CHECK(calln(win_user32_KillTimer, 2, hwnd, t) != 0, "msg: KillTimer");
  }
}

/* ====================================================================== */
/* 7. strings, code pages                                                 */
/* ====================================================================== */
static void test_strings(void) {
  uint32_t a = gstr("Enclave"), b = gstr("Enclave"), c = gstr("Zebra");
  char conv[64];
  uint32_t dbuf = gtmp(64), wbuf = gtmp(128);
  CHECK(calln(win_kernel32_lstrlenA, 1, a) == 7, "str: lstrlenA");
  CHECK(calln(win_kernel32_lstrcmpA, 2, a, b) == 0, "str: lstrcmpA equal");
  CHECK((int32_t)calln(win_kernel32_lstrcmpA, 2, a, c) < 0, "str: lstrcmpA less");
  CHECK(calln(win_kernel32_lstrcmpiA, 2, a, gstr("enclave")) == 0,
        "str: lstrcmpiA case-insensitive");
  calln(win_kernel32_lstrcpyA, 2, dbuf, a);
  CHECK(strcmp((const char *)(g_mem + dbuf), "Enclave") == 0, "str: lstrcpyA");
  calln(win_kernel32_lstrcatA, 2, dbuf, gstr(".exe"));
  CHECK(strcmp((const char *)(g_mem + dbuf), "Enclave.exe") == 0, "str: lstrcatA");
  calln(win_kernel32_lstrcpynA, 3, dbuf, a, 4);
  CHECK(strcmp((const char *)(g_mem + dbuf), "Enc") == 0, "str: lstrcpynA");
  {
    uint32_t n = calln(win_kernel32_MultiByteToWideChar, 6, CP_ACP, 0,
                       gstr("Hello World"), (uint32_t)-1, wbuf, 32);
    uint32_t m;
    CHECK(n == 12, "str: MultiByteToWideChar length (includes the NUL)");
    m = calln(win_kernel32_WideCharToMultiByte, 8, CP_ACP, 0, wbuf, (uint32_t)-1,
              dbuf, 64, 0, 0);
    gget(dbuf, conv, sizeof conv);
    CHECK(m == 12 && strcmp(conv, "Hello World") == 0,
          "str: WideCharToMultiByte round-trip");
  }
  {
    uint32_t n = calln(win_kernel32_MultiByteToWideChar, 6, CP_UTF8, 0,
                       gstr("a\xC3\xA9z"), (uint32_t)-1, wbuf, 32);
    uint16_t w[4];
    gget(wbuf, w, sizeof w);
    CHECK(n == 4 && w[0] == 'a' && w[1] == 0xE9 && w[2] == 'z' && w[3] == 0,
          "str: UTF-8 to UTF-16 conversion");
  }
  CHECK(calln(win_kernel32_GetACP, 0) == 1252, "str: GetACP");
  CHECK(calln(win_kernel32_CompareStringA, 6, 0x409, 0, gstr("abc"), 3,
              gstr("abc"), 3) == CSTR_EQUAL, "str: CompareStringA equal");
  CHECK(calln(win_kernel32_CompareStringA, 6, 0x409, NORM_IGNORECASE,
              gstr("ABC"), 3, gstr("abc"), 3) == CSTR_EQUAL,
        "str: CompareStringA case-insensitive");
}

/* ====================================================================== */
/* 8. paths and environment                                               */
/* ====================================================================== */
static void test_paths(void) {
  char buf[512];
  uint32_t d = gtmp(512);
  uint32_t n = calln(win_kernel32_GetCurrentDirectoryA, 2, 0, 0);
  CHECK(n >= 3, "path: GetCurrentDirectoryA length");
  memset(buf, 0, sizeof buf);
  calln(win_kernel32_GetCurrentDirectoryA, 2, 512, d);
  gget(d, buf, sizeof buf);
  CHECK(buf[0] == 'C' && buf[1] == ':' && buf[2] == '\\',
        "path: GetCurrentDirectoryA returns a drive path");
  CHECK(calln(win_kernel32_SetCurrentDirectoryA, 1, gstr("win32test")) != 0,
        "path: SetCurrentDirectoryA");
  memset(buf, 0, sizeof buf);
  calln(win_kernel32_GetCurrentDirectoryA, 2, 512, d);
  gget(d, buf, sizeof buf);
  CHECK(strcmp(buf, "C:\\win32test") == 0,
        "path: current directory reflects SetCurrentDirectoryA");
  calln(win_kernel32_SetCurrentDirectoryA, 1, gstr("C:\\"));
  memset(buf, 0, sizeof buf);
  calln(win_kernel32_GetCurrentDirectoryA, 2, 512, d);
  gget(d, buf, sizeof buf);
  CHECK(strcmp(buf, "C:\\") == 0, "path: SetCurrentDirectoryA back to root");
  memset(buf, 0, sizeof buf);
  {
    uint32_t len = calln(win_kernel32_GetFullPathNameA, 4,
                         gstr("Sbz1\\GameData\\x.dat"), 512, d, 0);
    gget(d, buf, sizeof buf);
    CHECK(len == 22 && strcmp(buf, "C:\\Sbz1\\GameData\\x.dat") == 0,
          "path: GetFullPathNameA");
  }
  memset(buf, 0, sizeof buf);
  calln(win_kernel32_GetModuleFileNameA, 3, 0, d, 512);
  gget(d, buf, sizeof buf);
  CHECK(strcmp(buf, "C:\\Enclave.exe") == 0, "path: GetModuleFileNameA");
  memset(buf, 0, sizeof buf);
  {
    uint32_t len = calln(win_kernel32_GetEnvironmentVariableA, 3, gstr("PATH"),
                         d, 512);
    gget(d, buf, sizeof buf);
    CHECK(len > 0 && buf[1] == ':', "path: GetEnvironmentVariableA(PATH)");
  }
  CHECK(calln(win_kernel32_GetCommandLineA, 0) != 0 &&
            strcmp((const char *)(g_mem + calln(win_kernel32_GetCommandLineA, 0)),
                   "Enclave.exe") == 0,
        "path: GetCommandLineA");
}

/* ====================================================================== */
/* 9. misc kernel API                                                     */
/* ====================================================================== */
static void test_misc(void) {
  uint32_t t0, t1;
  CHECK(calln(win_kernel32_GetVersion, 0) != 0, "misc: GetVersion");
  {
    uint32_t a = gtmp((unsigned)sizeof(OSVERSIONINFOA));
    OSVERSIONINFOA vi;
    memset(&vi, 0, sizeof vi);
    vi.dwOSVersionInfoSize = (DWORD)sizeof vi;
    gput(a, &vi, sizeof vi);
    CHECK(calln(win_kernel32_GetVersionExA, 1, a) != 0, "misc: GetVersionExA");
    gget(a, &vi, sizeof vi);
    CHECK(vi.dwMajorVersion == 5 && vi.dwPlatformId == VER_PLATFORM_WIN32_NT,
          "misc: version numbers");
  }
  {
    uint32_t a = gtmp((unsigned)sizeof(SYSTEM_INFO));
    SYSTEM_INFO si;
    memset(g_mem + a, 0, sizeof(SYSTEM_INFO));
    calln(win_kernel32_GetSystemInfo, 1, a);
    gget(a, &si, sizeof si);
    CHECK(si.dwPageSize == 4096 && si.dwNumberOfProcessors == 1,
          "misc: GetSystemInfo");
  }
  t0 = calln(win_kernel32_GetTickCount, 0);
  calln(win_kernel32_Sleep, 1, 50);
  t1 = calln(win_kernel32_GetTickCount, 0);
  CHECK(t1 >= t0 + 20, "misc: GetTickCount advances across Sleep");
  {
    uint32_t faddr = gtmp(8), c0addr = gtmp(8), c1addr = gtmp(8);
    uint64_t freq = 0, c0 = 0, c1 = 0;
    calln(win_kernel32_QueryPerformanceFrequency, 1, faddr);
    calln(win_kernel32_QueryPerformanceCounter, 1, c0addr);
    calln(win_kernel32_QueryPerformanceCounter, 1, c1addr);
    gget(faddr, &freq, 8);
    gget(c0addr, &c0, 8);
    gget(c1addr, &c1, 8);
    CHECK(freq > 0 && c1 >= c0, "misc: QueryPerformanceCounter/Frequency");
  }
  {
    uint32_t v = gtmp(4);
    gput32(v, 0);
    CHECK(calln(win_kernel32_InterlockedIncrement, 1, v) == 1,
          "misc: InterlockedIncrement");
    CHECK(calln(win_kernel32_InterlockedDecrement, 1, v) == 0,
          "misc: InterlockedDecrement");
  }
  {
    uint32_t slot = calln(win_kernel32_TlsAlloc, 0);
    CHECK(slot != 0xFFFFFFFFu, "misc: TlsAlloc");
    calln(win_kernel32_TlsSetValue, 2, slot, 0x1234);
    CHECK(calln(win_kernel32_TlsGetValue, 1, slot) == 0x1234,
          "misc: TlsSet/GetValue");
    calln(win_kernel32_TlsFree, 1, slot);
  }
  calln(win_kernel32_SetLastError, 1, 1234);
  CHECK(calln(win_kernel32_GetLastError, 0) == 1234,
        "misc: SetLastError/GetLastError");
  CHECK(calln(win_kernel32_IsBadReadPtr, 2, 0x1000, 4) == 0,
        "misc: IsBadReadPtr on guest memory");
  CHECK(calln(win_kernel32_IsBadReadPtr, 2, TEST_MEM_SIZE + 0x1000, 4) != 0,
        "misc: IsBadReadPtr outside guest memory");
  CHECK(calln(win_kernel32_LoadLibraryA, 1, gstr("MCCdyn.dll")) == 0,
        "misc: LoadLibraryA fails (modules are statically linked)");
  CHECK(calln(win_kernel32_GetProcAddress, 2, 0x400000u, gstr("Foo")) == 0,
        "misc: GetProcAddress fails");
  {
    uint32_t h = calln(win_kernel32_CreateFileA, 7, gstr("win32test\\map.bin"),
                       GENERIC_WRITE, 0, 0, CREATE_ALWAYS, 0, 0);
    uint32_t naddr = gtmp(4);
    CHECK(h != INVALID_HANDLE_VALUE, "misc: create the mapping file");
    calln(win_kernel32_WriteFile, 5, h, gstr("0123456789"), 10, naddr, 0);
    calln(win_kernel32_CloseHandle, 1, h);
    h = calln(win_kernel32_CreateFileA, 7, gstr("win32test\\map.bin"),
              GENERIC_READ | GENERIC_WRITE, 0, 0, OPEN_EXISTING, 0, 0);
    {
      uint32_t map = calln(win_kernel32_CreateFileMappingA, 6, h, 0,
                           PAGE_READWRITE, 0, 0, 0);
      CHECK(map != 0, "misc: CreateFileMappingA");
      if (map) {
        uint32_t view = calln(win_kernel32_MapViewOfFile, 5, map, 0, 0, 0, 0);
        CHECK(view != 0 && memcmp(g_mem + view, "0123456789", 10) == 0,
              "misc: MapViewOfFile sees the file contents");
        CHECK(calln(win_kernel32_UnmapViewOfFile, 1, view) != 0,
              "misc: UnmapViewOfFile");
      }
      calln(win_kernel32_CloseHandle, 1, map);
    }
    calln(win_kernel32_CloseHandle, 1, h);
    calln(win_kernel32_DeleteFileA, 1, gstr("win32test\\map.bin"));
  }
}

/* ====================================================================== */
/* main                                                                   */
/* ====================================================================== */
static int run_all(void) {
  memset(&g_test_cpu, 0, sizeof g_test_cpu);
  g_test_cpu.mem = g_mem;
  g_test_cpu.mem_size = TEST_MEM_SIZE;
  g_test_cpu.esp = 0x04000000u;      /* a guest stack in the middle of memory */
  win32_set_root("");                /* the host working directory is the root */
  win32_init(&g_test_cpu, 0, 0);
  g_scratch = calln(win_kernel32_HeapAlloc, 3,
                    calln(win_kernel32_GetProcessHeap, 0), 0, g_scratch_size);
  if (!g_scratch) {
    out("FAIL setup: cannot allocate guest scratch\n");
    return 1;
  }
  win32_logf("test: scratch at 0x%08x (%u bytes)", (unsigned)g_scratch,
             (unsigned)g_scratch_size);

  out("== enclave win32 shim unit test ==\n");
  test_heap();
  test_virtual();
  test_files();
  test_sync();
  test_registry();
  test_messages();
  test_strings();
  test_paths();
  test_misc();
  CHECK(g_bad_calls == 0,
        "abi: every stub restored esp and set pc to the return address");

  win32_shutdown();          /* flushes the hive one last time */
  calln(win_kernel32_DeleteFileA, 1, gstr("win32_registry.ini"));
  calln(win_kernel32_RemoveDirectoryA, 1, gstr("win32test"));
  calln(win_kernel32_DeleteFileA, 1, gstr("win32_registry.ini"));

  outf("== %d checks, %d failures ==\n", g_checks, g_fail);
  return g_fail == 0 ? 0 : 1;
}

#if defined(_WIN32)
void mainCRTStartup(void) {
  int rc = run_all();
  os_exit(rc);
}
#else
int main(void) { return run_all(); }
#endif
