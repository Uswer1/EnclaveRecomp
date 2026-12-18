/* win_d3d8_head.c -- d3d8.dll shim.
 *
 * WHAT THE ENGINE IMPORTS
 *   RndrD3D8.dll and RndrGL.dll both import d3d8.dll!Direct3DCreate8.  RndrGL
 *   is the renderer that works in this port (it drives the OpenGL ES plug-in),
 *   but it still creates a D3D8 object to enumerate adapters, and the engine
 *   tries RndrD3D8 first on this build, so the object has to exist and behave
 *   like "no usable HAL here":
 *
 *     GetAdapterCount        -> 1
 *     GetAdapterIdentifier   -> a plausible identifier
 *     GetAdapterDisplayMode  -> the real screen size, D3DFMT_X8R8G8B8
 *     CheckDeviceType/Format -> D3DERR_NOTAVAILABLE
 *     GetDeviceCaps          -> D3DERR_NOTAVAILABLE
 *     CreateDevice           -> D3DERR_NOTAVAILABLE, *ppDevice = NULL,
 *                               logged once ("use RndrGL")
 *
 *   That is exactly the answer a Windows 2000 machine with no 3D driver gives,
 *   and the engine's renderer probe already handles it by falling back.
 */
#include "win32_internal.h"
#include "com_guest.h"

/* ====================================================================== */
/* 1. Vtable: IDirect3D8                                                 */
/* ====================================================================== */
static const com_method g_d3d8_methods[16] = {
  COM_METHOD(IUnknown, QueryInterface, 3),
  COM_METHOD(IUnknown, AddRef, 1),
  COM_METHOD(IUnknown, Release, 1),
  COM_METHOD(IDirect3D8, RegisterSoftwareDevice, 2),
  COM_METHOD(IDirect3D8, GetAdapterCount, 1),
  COM_METHOD(IDirect3D8, GetAdapterIdentifier, 4),
  COM_METHOD(IDirect3D8, GetAdapterModeCount, 2),
  COM_METHOD(IDirect3D8, EnumAdapterModes, 4),
  COM_METHOD(IDirect3D8, GetAdapterDisplayMode, 3),
  COM_METHOD(IDirect3D8, CheckDeviceType, 6),
  COM_METHOD(IDirect3D8, CheckDeviceFormat, 7),
  COM_METHOD(IDirect3D8, CheckDeviceMultiSampleType, 6),
  COM_METHOD(IDirect3D8, CheckDepthStencilMatch, 6),
  COM_METHOD(IDirect3D8, GetDeviceCaps, 4),
  COM_METHOD(IDirect3D8, GetAdapterMonitor, 2),
  COM_METHOD(IDirect3D8, CreateDevice, 7)
};

static int g_logged_not_available;

static void note_not_available(const char *what) {
  if (g_logged_not_available) return;
  g_logged_not_available = 1;
  win32_logf("d3d8: %s -> D3DERR_NOTAVAILABLE (this port renders through "
             "the OpenGL plug-in, RndrGL.dll)", what);
}

/* Screen size, through the display abstraction when a platform installed one. */
static void screen_size(int *w, int *h) {
  const win32_display_ops *ops = win32_display();
  *w = 640;
  *h = 480;
  if (ops && ops->screen_size) {
    int dw = 0, dh = 0;
    ops->screen_size(win32_display_user(), &dw, &dh);
    if (dw > 0 && dh > 0) {
      *w = dw;
      *h = dh;
    }
  }
}

/* ====================================================================== */
/* 2. IDirect3D8 methods                                                  */
/* ====================================================================== */
void win_com32_IDirect3D8_RegisterSoftwareDevice(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  com_guest_note_stub("IDirect3D8.RegisterSoftwareDevice");
  (void)COM_ARG(cpu, 1);
  WRET(cpu, 2, D3DERR_NOTAVAILABLE);
}

void win_com32_IDirect3D8_GetAdapterCount(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  WRET(cpu, 1, 1);
}

void win_com32_IDirect3D8_GetAdapterIdentifier(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  uint32_t adapter = COM_ARG(cpu, 1);
  uint32_t p = COM_ARG(cpu, 3);
  com_d3dadapter_identifier8 id;
  if (adapter != 0) {
    WRET(cpu, 4, D3DERR_INVALIDCALL);
    return;
  }
  if (!p || !g_range(cpu, p, (uint32_t)sizeof id)) {
    WRET(cpu, 4, D3DERR_INVALIDCALL);
    return;
  }
  memset(&id, 0, sizeof id);
  {
    static const char desc[] = "Enclave Android port (OpenGL ES renderer)";
    static const char drv[] = "RndrGL.dll";
    for (unsigned i = 0; desc[i] && i < sizeof id.Description - 1; i++)
      id.Description[i] = desc[i];
    for (unsigned i = 0; drv[i] && i < sizeof id.Driver - 1; i++)
      id.Driver[i] = drv[i];
  }
  id.VendorId = 0;
  id.DeviceId = 0;
  id.WHQLLevel = 0;
  com_gwrite(cpu, p, &id, (uint32_t)sizeof id);
  WRET(cpu, 4, D3D_OK);
}

void win_com32_IDirect3D8_GetAdapterModeCount(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  uint32_t adapter = COM_ARG(cpu, 1);
  WRET(cpu, 2, adapter == 0 ? 1u : 0u);
}

void win_com32_IDirect3D8_EnumAdapterModes(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  uint32_t adapter = COM_ARG(cpu, 1);
  uint32_t mode = COM_ARG(cpu, 2);
  uint32_t p = COM_ARG(cpu, 3);
  com_d3ddisplaymode dm;
  int w, h;
  if (adapter != 0 || mode != 0) {
    WRET(cpu, 4, D3DERR_INVALIDCALL);
    return;
  }
  if (!p || !g_range(cpu, p, (uint32_t)sizeof dm)) {
    WRET(cpu, 4, D3DERR_INVALIDCALL);
    return;
  }
  screen_size(&w, &h);
  dm.Width = (uint32_t)w;
  dm.Height = (uint32_t)h;
  dm.RefreshRate = 60;
  dm.Format = D3DFMT_X8R8G8B8;
  com_gwrite(cpu, p, &dm, (uint32_t)sizeof dm);
  WRET(cpu, 4, D3D_OK);
}

void win_com32_IDirect3D8_GetAdapterDisplayMode(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  uint32_t adapter = COM_ARG(cpu, 1);
  uint32_t p = COM_ARG(cpu, 2);
  com_d3ddisplaymode dm;
  int w, h;
  if (adapter != 0) {
    WRET(cpu, 3, D3DERR_INVALIDCALL);
    return;
  }
  if (!p || !g_range(cpu, p, (uint32_t)sizeof dm)) {
    WRET(cpu, 3, D3DERR_INVALIDCALL);
    return;
  }
  screen_size(&w, &h);
  dm.Width = (uint32_t)w;
  dm.Height = (uint32_t)h;
  dm.RefreshRate = 60;
  dm.Format = D3DFMT_X8R8G8B8;
  com_gwrite(cpu, p, &dm, (uint32_t)sizeof dm);
  WRET(cpu, 3, D3D_OK);
}

void win_com32_IDirect3D8_CheckDeviceType(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  note_not_available("CheckDeviceType");
  WRET(cpu, 6, D3DERR_NOTAVAILABLE);
}

void win_com32_IDirect3D8_CheckDeviceFormat(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  note_not_available("CheckDeviceFormat");
  WRET(cpu, 7, D3DERR_NOTAVAILABLE);
}

void win_com32_IDirect3D8_CheckDeviceMultiSampleType(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  note_not_available("CheckDeviceMultiSampleType");
  WRET(cpu, 6, D3DERR_NOTAVAILABLE);
}

void win_com32_IDirect3D8_CheckDepthStencilMatch(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  note_not_available("CheckDepthStencilMatch");
  WRET(cpu, 6, D3DERR_NOTAVAILABLE);
}

void win_com32_IDirect3D8_GetDeviceCaps(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  note_not_available("GetDeviceCaps");
  WRET(cpu, 4, D3DERR_NOTAVAILABLE);
}

void win_com32_IDirect3D8_GetAdapterMonitor(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  (void)COM_ARG(cpu, 1);
  WRET(cpu, 2, 0);
}

void win_com32_IDirect3D8_CreateDevice(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  uint32_t ppDevice = COM_ARG(cpu, 6);
  if (ppDevice) g_st32(cpu, ppDevice, 0);
  note_not_available("CreateDevice");
  WRET(cpu, 7, D3DERR_NOTAVAILABLE);
}

/* ====================================================================== */
/* 3. d3d8.dll entry point                                                */
/* ====================================================================== */
/* Direct3DCreate8(UINT SDKVersion) -> IDirect3D8*
 * Returns NULL only when the object cannot be built (arena exhausted); the
 * engine treats NULL as "d3d8 unusable", which is also a correct answer. */
void win_d3d8_Direct3DCreate8(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  uint32_t sdk = COM_ARG(cpu, 0);
  uint32_t addr = com_create_object("IDirect3D8", g_d3d8_methods, 16);
  com_object *o;
  (void)sdk;                           /* 220 for the DX8 SDK; not checked */
  if (!addr) {
    win32_logf("d3d8: Direct3DCreate8 -> NULL (COM arena unavailable)");
    WRET(cpu, 1, 0);
    return;
  }
  o = com_object_get(cpu, addr);
  o->kind = COM_KIND_D3D8;
  o->handle = 0;
  win32_logf("d3d8: Direct3DCreate8 -> IDirect3D8@%08x (adapter count 1, "
             "device creation unavailable)", (unsigned)addr);
  WRET(cpu, 1, addr);
}
