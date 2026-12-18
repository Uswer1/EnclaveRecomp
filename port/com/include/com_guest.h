/* com_guest.h -- guest-side COM objects and vtables for the Enclave port.
 *
 * The recompiled engine is a 2002 32-bit Windows program.  It reaches COM
 * methods exactly the way MSVC compiles them:
 *
 *     mov  eax, [esi]            ; esi = interface pointer (guest address)
 *     push argN
 *     ...
 *     push esi                   ; `this`
 *     call dword ptr [eax+4*n]   ; vtable slot n
 *
 * Inside the port that `call` lands in the import-thunk window, because the
 * value stored in the vtable is the guest address of a generated thunk
 * (port/srec/gen_imports.py allocates them at SREC_THUNK_BASE + index*16).
 * The thunk calls a C handler `win_com32_<Interface>_<Method>(cpu_t *)`, which
 * pops `this` plus its arguments with the ordinary stdcall macros.
 *
 * So the object layout the guest sees is only four words:
 *
 *     +0   uint32_t vtbl      guest address of the vtable (array of thunks)
 *     +4   uint32_t refcount
 *     +8   uint32_t kind      COM_KIND_* (host bookkeeping, harmless to read)
 *     +12  uint32_t handle    class-specific discriminator
 *
 * followed by a host-private area the guest never touches.  Everything lives
 * in a bump arena inside cpu->mem, so every pointer the engine receives is a
 * real 32-bit guest address that the rest of the shim (and the engine) can
 * dereference.
 *
 * ADDING A NEW INTERFACE
 *   1. add its methods to COM_METHOD_LIST below (one X(Interface, Method) line
 *      per method, in vtable order),
 *   2. write the handlers (`win_com32_<Interface>_<Method>`) in a .c file,
 *   3. describe a vtable as a `com_method[]` (name, handler, stdcall arg count
 *      *including this*) and call com_create_object(),
 *   4. regenerate port/com/gen/com_imports.json so the port maintainer can
 *      merge the new synthetic imports (see README.md).
 *
 * This header is intentionally self-contained: it needs nothing but the shim's
 * own headers, and no CRT.
 */
#ifndef COM_GUEST_H
#define COM_GUEST_H

#include <stdint.h>
#include <stddef.h>

#include "win32_internal.h"   /* cpu_t, guest memory helpers, WIN_BEGIN/WA/WRET */

#ifdef __cplusplus
extern "C" {
#endif

/* ====================================================================== */
/* 1. Guest arena and object layout                                       */
/* ====================================================================== */
/* 64 MiB at 0x30000000..0x34000000.  The loader maps the game modules well
 * below 0x20000000, the Win32 heap is at 0x40000000 and the guest stack at
 * 0x70000000, so this window is free in both the host harness and the APK. */
#define COM_ARENA_BASE   0x31000000u
#define COM_ARENA_SIZE   0x04000000u

/* The level load keeps every DirectSound buffer alive at once (133 Waves_1.xwc
 * buffers plus the per-level sounds), which overran the original 256-entry
 * table and made CreateSoundBuffer fail with E_FAIL (the engine then threw
 * CWaveContext and the guest halted in RtlUnwind).  4096 slots cost ~1.2 MiB
 * of the 64 MiB arena; the release path recycles slots, so this is a ceiling,
 * not a per-frame cost.  The live high-water mark is logged by com_guest.c so
 * the real requirement is visible without guessing again. */
#define COM_MAX_OBJECTS  4096
#define COM_MAX_CLASSES  48

/* Words of host-private state carried after the four guest-visible words.
 * Large enough for the DirectInput device (cooperative level, data format,
 * per-axis property cache) with room to spare. */
#define COM_OBJECT_STATE_WORDS 64

#define COM_OBJ_VTBL     0u
#define COM_OBJ_REFCOUNT 4u
#define COM_OBJ_KIND     8u
#define COM_OBJ_HANDLE   12u
#define COM_OBJ_SIZE     16u   /* bytes the guest can legitimately observe */

/* COM_KIND_*: what the object actually is.  The handlers dispatch on this, so
 * one thunk (`Release`, `QueryInterface`, ...) serves every interface. */
enum {
  COM_KIND_NONE = 0,
  COM_KIND_DINPUT7,        /* IDirectInput / IDirectInput2 / IDirectInput7 */
  COM_KIND_DINPUT8,        /* IDirectInput8                          */
  COM_KIND_DIDEV_KEYBOARD, /* IDirectInputDevice(2/7/8) - keyboard   */
  COM_KIND_DIDEV_MOUSE,
  COM_KIND_DIDEV_JOYSTICK,
  COM_KIND_DSOUND,         /* IDirectSound / IDirectSound8           */
  COM_KIND_DSBUFFER,       /* IDirectSoundBuffer / IDirectSoundBuffer8 */
  COM_KIND_D3D8,           /* IDirect3D8                             */
  COM_KIND_DS3DLISTENER,   /* IDirectSound3DListener                 */
  COM_KIND_DS3DBUFFER      /* IDirectSound3DBuffer / 8               */
};

/* Physical object, as it sits in cpu->mem.  Only the first four words are part
 * of the guest ABI; `magic`, `cls` and `state` are host bookkeeping. */
typedef struct com_object {
  uint32_t vtbl;        /* +0  guest vtable address                  */
  uint32_t refcount;    /* +4                                        */
  uint32_t kind;        /* +8  COM_KIND_*                            */
  uint32_t handle;      /* +12 class-specific discriminator          */
  uint32_t magic;       /* host: COM_OBJECT_MAGIC while alive        */
  uint32_t cls;         /* host: index into the class registry       */
  uint32_t state[COM_OBJECT_STATE_WORDS]; /* host: per-class state   */
} com_object;

#define COM_OBJECT_MAGIC 0x434F4D4Fu  /* 'COMO' */

/* ====================================================================== */
/* 2. Method registry, object construction, dispatch                     */
/* ====================================================================== */
typedef void (*com_method_fn)(cpu_t *cpu);

/* One vtable entry: the synthetic import name used to find the thunk, the C
 * handler, and the stdcall argument count *including `this`*. */
typedef struct com_method {
  const char *name;
  com_method_fn fn;
  uint8_t nargs;
} com_method;

/* Bind the shim to a guest CPU.  Optional: com_create_object() falls back to
 * the global win32_cpu set by win32_init().  Rebinding to a different CPU
 * resets the arena bookkeeping (the arena lives in that CPU's memory). */
void com_guest_bind(cpu_t *cpu);

/* Forget every object, class and allocation (unit tests, guest restart). */
void com_guest_reset(void);

/* Build a guest object with an n-entry vtable.  Returns the guest address of
 * the object, or 0 when the interface cannot be built (arena exhausted, or a
 * synthetic import is missing from the thunk table - see README.md). */
uint32_t com_create_object(const char *class_name, const com_method *methods,
                           int n);

/* Optional per-class destructor, called when the last reference goes away
 * (used by the DirectSound buffer to tell the audio backend).  Register it
 * once, after the first object of that class has been created. */
void com_guest_set_qi_hook(int (*fn)(cpu_t *, uint32_t, uint32_t, uint32_t *));
void com_guest_set_destroy_handler(const char *class_name,
                                   void (*fn)(cpu_t *cpu, com_object *o));

/* The synthetic "return address" pushed when a handler calls another stub
 * internally (see com_call_stub).  It is never dispatched: it only has to be
 * a value the shim's WEND can store in cpu->pc before we restore it. */
#define COM_FAKE_RET 0x00000FFBu

/* Validated accessors.  com_object_get() returns NULL for an address that is
 * not a live COM object (never dereferences guest memory without g_range()). */
com_object *com_object_get(cpu_t *cpu, uint32_t guest_addr);
static inline uint32_t com_object_kind(const com_object *o) {
  return o ? o->kind : (uint32_t)COM_KIND_NONE;
}
/* Host-private state area (COM_OBJECT_STATE_WORDS words) for the class. */
uint32_t *com_object_state(com_object *o);

/* `this` is always the first stdcall argument.  Use COM_THIS(cpu) inside a
 * handler (after WIN_BEGIN(cpu) so win_sp_ is in scope). */
#define COM_THIS(cpu) ((uint32_t)g_ld32((cpu), win_sp_ + 4u))
#define COM_ARG(cpu, n) WA((cpu), (n))   /* n = 0 is `this` */

/* Refcounting.  com_release() returns the new count (0 = object destroyed). */
uint32_t com_addref(com_object *o);
uint32_t com_release(com_object *o);

/* QueryInterface machinery: COM_QI_OK when the object supports the IID, and
 * the vtable to report for it (all our interfaces share one vtable per class). */
#define COM_QI_OK       0
#define COM_QI_NOIFACE  1
int com_query_interface(cpu_t *cpu, com_object *o, uint32_t riid_guest,
                        uint32_t *vtbl_out);

/* Registry lookups used by the handlers, the tests and the README generator. */
com_method_fn com_guest_slot_handler(uint32_t obj_guest, int slot);
int           com_guest_slot_nargs(uint32_t obj_guest, int slot);
const char   *com_guest_method_name(uint32_t obj_guest, int slot);
int           com_guest_vtable_size(uint32_t obj_guest);
const char   *com_guest_class_name(uint32_t obj_guest);
int           com_guest_live_objects(void);
uint32_t      com_guest_object_at(int index, const char **class_name);

/* Dispatch vtable slot `slot` of `obj_guest` to its C handler directly.
 *
 * The normal path is guest thunk -> handler (srec_invoke_thunk).  This entry
 * point is for a dispatcher that owns the vtable addresses itself (for example
 * port/audio's COM trampoline hook): the caller must already have pushed the
 * method's arguments *and* `this` on the guest stack exactly as the guest would
 * have, and the handler pops them (including the return address' frame) and
 * leaves cpu->pc at the guest return address.  Returns the handler's eax, or
 * COM_E_FAIL without touching the stack when the slot does not exist. */
uint32_t com_guest_dispatch(cpu_t *cpu, uint32_t obj_guest, int slot);

/* Resolve a synthetic import name ("IDirectInput8_CreateDevice") to its guest
 * thunk address, by scanning the port's generated import table.  Returns 0
 * when the port maintainer has not merged the name yet. */
uint32_t com_guest_thunk_addr(const char *name);

/* Override the thunk resolver (the default one scans g_import_tables). */
typedef uint32_t (*com_thunk_resolver)(const char *name);
void com_guest_set_thunk_resolver(com_thunk_resolver fn);

/* Arena allocation for buffers the guest receives (vtable storage, sound
 * buffer data, scratch).  Zero-filled, `align` a power of two. */
uint32_t com_guest_alloc(uint32_t bytes, unsigned align);
uint32_t com_guest_arena_base(void);
uint32_t com_guest_arena_used(void);

/* ====================================================================== */
/* 3. Calling back into guest code / into other stubs                     */
/* ====================================================================== */
/* Invoke a guest callback (the port's srec-based hook).  Returns the guest's
 * eax, or COM_NO_GUEST_CALL when the port installed no hook (host tests). */
#define COM_NO_GUEST_CALL 0xFFFFFFFFu
uint32_t com_call_guest(cpu_t *cpu, uint32_t guest_fn, const uint32_t *args,
                        int nargs);

/* Call another Win32 stub from inside a COM handler with a synthetic guest
 * frame (used to read GetKeyboardState / GetCursorPos).  Restores esp/pc. */
uint32_t com_call_stub(cpu_t *cpu, void (*fn)(cpu_t *), const uint32_t *args,
                       int nargs);

/* One-time trace of an "accepted but ignored" method (win32_trace_level >= 1
 * logs the first use of each distinct method). */
void com_guest_note_stub(const char *what);

/* ====================================================================== */
/* 4. Synthetic imports: every COM method that needs a guest-addressable   */
/*    thunk.  X(Interface, Method) -- the import name is "Interface_Method" */
/*    and the handler is win_com32_Interface_Method.                       */
/* ====================================================================== */
#define COM_METHOD_LIST(X)                              \
  X(IUnknown, QueryInterface)                           \
  X(IUnknown, AddRef)                                   \
  X(IUnknown, Release)                                  \
  /* ---- IDirectInput / IDirectInput2 / IDirectInput7 ---- */ \
  X(IDirectInput, CreateDevice)                         \
  X(IDirectInput, EnumDevices)                          \
  X(IDirectInput, GetDeviceStatus)                      \
  X(IDirectInput, RunControlPanel)                      \
  X(IDirectInput, Initialize)                           \
  X(IDirectInput, CreateDeviceEx)                       \
  /* ---- IDirectInput8 only ---- */                     \
  X(IDirectInput8, FindDevice)                          \
  X(IDirectInput8, EnumDevicesBySemantics)              \
  X(IDirectInput8, ConfigureDevices)                    \
  /* ---- IDirectInputDevice8 (superset of IDirectInputDevice..7) ---- */ \
  X(IDirectInputDevice8, GetCapabilities)               \
  X(IDirectInputDevice8, EnumObjects)                   \
  X(IDirectInputDevice8, GetProperty)                   \
  X(IDirectInputDevice8, SetProperty)                   \
  X(IDirectInputDevice8, Acquire)                       \
  X(IDirectInputDevice8, Unacquire)                     \
  X(IDirectInputDevice8, GetDeviceState)                \
  X(IDirectInputDevice8, GetDeviceData)                 \
  X(IDirectInputDevice8, SetDataFormat)                 \
  X(IDirectInputDevice8, SetEventNotification)          \
  X(IDirectInputDevice8, SetCooperativeLevel)           \
  X(IDirectInputDevice8, GetObjectInfo)                 \
  X(IDirectInputDevice8, GetDeviceInfo)                 \
  X(IDirectInputDevice8, RunControlPanel)               \
  X(IDirectInputDevice8, Initialize)                    \
  X(IDirectInputDevice8, CreateEffect)                  \
  X(IDirectInputDevice8, EnumEffects)                   \
  X(IDirectInputDevice8, GetEffectInfo)                 \
  X(IDirectInputDevice8, GetForceFeedbackState)         \
  X(IDirectInputDevice8, SendForceFeedbackCommand)      \
  X(IDirectInputDevice8, EnumCreatedEffectObjects)      \
  X(IDirectInputDevice8, Escape)                        \
  X(IDirectInputDevice8, Poll)                          \
  X(IDirectInputDevice8, SendDeviceData)                \
  X(IDirectInputDevice8, EnumEffectsInFile)             \
  X(IDirectInputDevice8, WriteEffectToFile)             \
  X(IDirectInputDevice8, BuildActionMap)                \
  X(IDirectInputDevice8, SetActionMap)                  \
  X(IDirectInputDevice8, GetImageInfo)                  \
  /* ---- IDirectSound8 ---- */                         \
  X(IDirectSound8, CreateSoundBuffer)                   \
  X(IDirectSound8, GetCaps)                             \
  X(IDirectSound8, DuplicateSoundBuffer)                \
  X(IDirectSound8, SetCooperativeLevel)                 \
  X(IDirectSound8, Compact)                             \
  X(IDirectSound8, GetSpeakerConfig)                    \
  X(IDirectSound8, SetSpeakerConfig)                    \
  X(IDirectSound8, Initialize)                          \
  /* ---- IDirectSoundBuffer8 ---- */                    \
  X(IDirectSoundBuffer8, GetCaps)                       \
  X(IDirectSoundBuffer8, GetCurrentPosition)            \
  X(IDirectSoundBuffer8, GetFormat)                     \
  X(IDirectSoundBuffer8, GetVolume)                     \
  X(IDirectSoundBuffer8, GetPan)                        \
  X(IDirectSoundBuffer8, GetFrequency)                  \
  X(IDirectSoundBuffer8, GetStatus)                     \
  X(IDirectSoundBuffer8, Initialize)                    \
  X(IDirectSoundBuffer8, Lock)                          \
  X(IDirectSoundBuffer8, Play)                          \
  X(IDirectSoundBuffer8, SetCurrentPosition)            \
  X(IDirectSoundBuffer8, SetFormat)                     \
  X(IDirectSoundBuffer8, SetVolume)                     \
  X(IDirectSoundBuffer8, SetPan)                        \
  X(IDirectSoundBuffer8, SetFrequency)                  \
  X(IDirectSoundBuffer8, Stop)                          \
  X(IDirectSoundBuffer8, Unlock)                        \
  X(IDirectSoundBuffer8, GetObjectInPath)               \
/* ---- IDirectSound3DListener (DX8 order: all getters, all setters, commit; win_dsound_head.c) ---- */ \
  X(IDirectSound3DListener, GetAllParameters         ) \
  X(IDirectSound3DListener, SetAllParameters         ) \
  X(IDirectSound3DListener, GetDistanceFactor        ) \
  X(IDirectSound3DListener, SetDistanceFactor        ) \
  X(IDirectSound3DListener, GetDopplerFactor         ) \
  X(IDirectSound3DListener, SetDopplerFactor         ) \
  X(IDirectSound3DListener, GetOrientation           ) \
  X(IDirectSound3DListener, SetOrientation           ) \
  X(IDirectSound3DListener, GetPosition              ) \
  X(IDirectSound3DListener, SetPosition              ) \
  X(IDirectSound3DListener, GetRolloffFactor         ) \
  X(IDirectSound3DListener, SetRolloffFactor         ) \
  X(IDirectSound3DListener, GetVelocity              ) \
  X(IDirectSound3DListener, SetVelocity              ) \
  X(IDirectSound3DListener, CommitDeferredSettings   ) \
  /* ---- IDirectSound3DBuffer (standard DirectX 8 order) ---- */ \
  X(IDirectSound3DBuffer, GetAllParameters           ) \
  X(IDirectSound3DBuffer, GetConeAngles              ) \
  X(IDirectSound3DBuffer, GetConeOrientation         ) \
  X(IDirectSound3DBuffer, GetConeOutsideVolume       ) \
  X(IDirectSound3DBuffer, GetMaxDistance             ) \
  X(IDirectSound3DBuffer, GetMinDistance             ) \
  X(IDirectSound3DBuffer, GetMode                    ) \
  X(IDirectSound3DBuffer, GetPosition                ) \
  X(IDirectSound3DBuffer, GetVelocity                ) \
  X(IDirectSound3DBuffer, SetAllParameters           ) \
  X(IDirectSound3DBuffer, SetConeAngles              ) \
  X(IDirectSound3DBuffer, SetConeOrientation         ) \
  X(IDirectSound3DBuffer, SetConeOutsideVolume       ) \
  X(IDirectSound3DBuffer, SetMaxDistance             ) \
  X(IDirectSound3DBuffer, SetMinDistance             ) \
  X(IDirectSound3DBuffer, SetMode                    ) \
  X(IDirectSound3DBuffer, SetPosition                ) \
  X(IDirectSound3DBuffer, SetVelocity                ) \
  /* ---- IDirect3D8 ---- */                            \
  X(IDirect3D8, RegisterSoftwareDevice)                 \
  X(IDirect3D8, GetAdapterCount)                        \
  X(IDirect3D8, GetAdapterIdentifier)                   \
  X(IDirect3D8, GetAdapterModeCount)                    \
  X(IDirect3D8, EnumAdapterModes)                       \
  X(IDirect3D8, GetAdapterDisplayMode)                  \
  X(IDirect3D8, CheckDeviceType)                        \
  X(IDirect3D8, CheckDeviceFormat)                      \
  X(IDirect3D8, CheckDeviceMultiSampleType)             \
  X(IDirect3D8, CheckDepthStencilMatch)                 \
  X(IDirect3D8, GetDeviceCaps)                          \
  X(IDirect3D8, GetAdapterMonitor)                      \
  X(IDirect3D8, CreateDevice)

#define COM_DECLARE_METHOD(iface, name) \
  void win_com32_##iface##_##name(cpu_t *cpu);
COM_METHOD_LIST(COM_DECLARE_METHOD)
#undef COM_DECLARE_METHOD

/* One entry of a com_method table.  nargs includes `this`. */
#define COM_METHOD(iface, name, nargs) \
  { #iface "_" #name, win_com32_##iface##_##name, (uint8_t)(nargs) }

/* An "accepted but ignored" method: pops its arguments and returns `ret`. */
#define COM_STUB(iface, name, nargs, ret)                              \
  void win_com32_##iface##_##name(cpu_t *cpu) {                        \
    WIN_BEGIN(cpu);                                                    \
    com_guest_note_stub(#iface "." #name);                             \
    WRET(cpu, nargs, ret);                                             \
  }

/* ====================================================================== */
/* 5. Guest ABI: GUIDs                                                    */
/* ====================================================================== */
typedef struct com_guid {
  uint32_t data1;
  uint16_t data2;
  uint16_t data3;
  uint8_t data4[8];
} com_guid;

#define COM_GUID_BYTES 16u

int com_guid_equal(const com_guid *a, const com_guid *b);
/* Read a guest GUID; returns 0 when the pointer is not readable. */
int com_guid_read(cpu_t *cpu, uint32_t addr, com_guid *out);
/* Write a GUID into guest memory (bounds checked). */
int com_guid_write(cpu_t *cpu, uint32_t addr, const com_guid *g);

extern const com_guid COM_GUID_SYSKEYBOARD;
extern const com_guid COM_GUID_SYSMOUSE;
extern const com_guid COM_GUID_JOYSTICK;
extern const com_guid COM_GUID_SYSJOYSTICK;
extern const com_guid COM_GUID_GAMEPAD;
extern const com_guid COM_IID_UNKNOWN;
extern const com_guid COM_IID_DINPUT;        /* IDirectInput   (A)          */
extern const com_guid COM_IID_DINPUT2;       /* IDirectInput2  (A)          */
extern const com_guid COM_IID_DINPUT7;       /* IDirectInput7  (A)          */
extern const com_guid COM_IID_DINPUT8;       /* IDirectInput8  (A)          */
extern const com_guid COM_IID_DINPUT8W;      /* IDirectInput8  (W)          */
extern const com_guid COM_IID_DIDEV;         /* IDirectInputDevice  (A)     */
extern const com_guid COM_IID_DIDEV2;        /* IDirectInputDevice2 (A)     */
extern const com_guid COM_IID_DIDEV7;        /* IDirectInputDevice7 (A)     */
extern const com_guid COM_IID_DIDEV8;        /* IDirectInputDevice8 (A)     */
extern const com_guid COM_IID_DIDEV8W;       /* IDirectInputDevice8 (W)     */
extern const com_guid COM_IID_DSOUND;        /* IDirectSound                */
extern const com_guid COM_IID_DSOUND8;       /* IDirectSound8               */
extern const com_guid COM_IID_DSBUFFER;      /* IDirectSoundBuffer          */
extern const com_guid COM_IID_DSBUFFER8;     /* IDirectSoundBuffer8         */
extern const com_guid COM_IID_D3D8;          /* IDirect3D8                  */

/* ====================================================================== */
/* 6. Guest ABI: HRESULTs and DirectInput constants                       */
/* ====================================================================== */
#define COM_S_OK           0x00000000u
#define COM_S_FALSE        0x00000001u
#define COM_E_NOTIMPL      0x80004001u
#define COM_E_NOINTERFACE  0x80004002u
#define COM_E_POINTER      0x80004003u
#define COM_E_FAIL         0x80004005u
#define COM_E_INVALIDARG   0x80070057u

/* DirectInput 8.  Only the sign of these matters to the engine (it uses
 * FAILED()), but the widely-known values are used where they are certain. */
#define DI_OK                    COM_S_OK
#define DI_NOTATTACHED           COM_S_FALSE
#define DI_BUFFEROVERFLOW        COM_S_FALSE
#define DIERR_INVALIDPARAM       0x80070057u
#define DIERR_NOTINITIALIZED     0x80070015u
#define DIERR_NOTACQUIRED        0x8007000Cu
#define DIERR_INPUTLOST          0x8007001Eu
#define DIERR_UNSUPPORTED        COM_E_FAIL
#define DIERR_DEVICENOTREG       COM_E_NOTIMPL   /* sign only; see README   */
#define DIERR_OBJECTNOTFOUND     COM_E_INVALIDARG
#define DIERR_NOTEXCLUSIVEACQUIRED COM_E_FAIL
#define DIERR_REPORTFULL         COM_E_FAIL

/* DirectInput device classes / types (DX8 encoding) */
#define DI8DEVCLASS_ALL          0
#define DI8DEVCLASS_DEVICE       1
#define DI8DEVCLASS_POINTER      2
#define DI8DEVCLASS_KEYBOARD     3
#define DI8DEVCLASS_GAMECTRL     4
#define DI8DEVTYPE_DEVICE        0x11
#define DI8DEVTYPE_MOUSE         0x12
#define DI8DEVTYPE_KEYBOARD      0x13
#define DI8DEVTYPE_JOYSTICK      0x14
#define DI8DEVTYPE_GAMEPAD       0x15
#define DI8DEVTYPE_DRIVING       0x16
#define DI8DEVTYPE_FLIGHT        0x17
/* DirectInput 3/5 spellings, still passed by 2002 code */
#define DIDEVTYPE_DEVICE         1
#define DIDEVTYPE_MOUSE          2
#define DIDEVTYPE_KEYBOARD       3
#define DIDEVTYPE_JOYSTICK       4

#define DIEDFL_ALLDEVICES        0x00000000u
#define DIEDFL_ATTACHEDONLY      0x00000001u
#define DIENUM_STOP              0
#define DIENUM_CONTINUE          1

#define DIDC_ATTACHED            0x00000001u
#define DIDC_EMULATED            0x00000004u
#define DIDC_POLLEDDEVICE        0x00000002u

#define DIDFT_ABSAXIS            0x00000002u
#define DIDFT_AXIS               0x00000003u
#define DIDFT_BUTTON             0x0000000Cu
#define DIDFT_POV                0x00000010u
#define DIDFT_COLLECTION         0x00000040u
#define DIDFT_OPTIONAL           0x80000000u
#define DIDFT_MAKEINSTANCE(n)    ((uint32_t)(n) << 8)
#define DIDFT_GETINSTANCE(id)    (((id) >> 8) & 0xFFu)
#define DIDFT_GETTYPE(id)        ((id) & 0xFFu)

#define DIDOI_ASPECTPOSITION     0x00000100u
#define DIDOI_ASPECTVELOCITY     0x00000200u

#define DIDF_ABSAXIS             1
#define DIDF_RELAXIS             2

#define DIPH_DEVICE              0
#define DIPH_BYOFFSET            1
#define DIPH_BYID                2
#define DIPH_BYUSAGE             3

#define DIPROP_BUFFERSIZE        1
#define DIPROP_AXISMODE          2
#define DIPROP_RANGE             4
#define DIPROP_DEADZONE          5
#define DIPROP_SATURATION        6
#define DIPROP_AUTOCENTER        9

#define DIPROPRANGE_NOMIN        ((int32_t)0x80000000)
#define DIPROPRANGE_NOMAX        ((int32_t)0x7FFFFFFF)

/* Offsets inside DIJOYSTATE / DIJOYSTATE2 (and the DIDFT object offsets). */
#define DIJOFS_X                 0
#define DIJOFS_Y                 4
#define DIJOFS_Z                 8
#define DIJOFS_RX                12
#define DIJOFS_RY                16
#define DIJOFS_RZ                20
#define DIJOFS_SLIDER(n)         (24 + 4 * (n))
#define DIJOFS_POV(n)            (32 + 4 * (n))
#define DIJOFS_BUTTON(n)         (48 + (n))

/* DirectSound */
#define DS_OK                    0x00000000u
#define DSERR_INVALIDPARAM       0x80070057u
#define DSERR_NODRIVER           0x88780078u
#define DSERR_ALLOCATED          0x8878000Au
#define DSERR_UNSUPPORTED        0x80004005u
#define DSERR_ALREADYINITIALIZED 0x88780082u

#define DSBCAPS_PRIMARYBUFFER    0x00000001u
#define DSBCAPS_STATIC           0x00000002u
#define DSBCAPS_CTRLVOLUME       0x00000080u
#define DSBCAPS_CTRLPAN          0x00000040u
#define DSBCAPS_CTRLFREQUENCY    0x00000020u
#define DSBCAPS_CTRLPOSITIONNOTIFY 0x00000100u
#define DSBCAPS_GETCURRENTPOSITION2 0x00010000u
#define DSBCAPS_GLOBALFOCUS      0x00008000u
#define DSBCAPS_LOCSOFTWARE      0x00000008u
#define DSBCAPS_LOCHARDWARE      0x00000004u

#define DSBSTATUS_PLAYING        0x00000001u
#define DSBSTATUS_BUFFERLOST     0x00000002u
#define DSBSTATUS_LOOPING        0x00000004u

#define DSSCL_NORMAL             1
#define DSSCL_PRIORITY           2
#define DSSCL_EXCLUSIVE          3
#define DSSCL_WRITEPRIMARY       4

#define DSBPAN_LEFT              (-10000)
#define DSBPAN_RIGHT             10000
#define DSBVOLUME_MAX            0
#define DSBVOLUME_MIN            (-10000)

/* Direct3D 8 */
#define D3D_OK                   0x00000000u
#define D3DERR_NOTAVAILABLE      0x8876086Au
#define D3DERR_NOTFOUND          0x88760869u
#define D3DERR_INVALIDCALL       0x8876086Cu
#define D3DERR_OUTOFVIDEOMEMORY  0x8876017Cu

#define D3DDEVTYPE_HAL           1
#define D3DDEVTYPE_REF           2
#define D3DDEVTYPE_SW            3
#define D3DFMT_UNKNOWN           0
#define D3DFMT_X8R8G8B8          22
#define D3DFMT_R5G6B5            23

/* ====================================================================== */
/* 7. Guest ABI: structures the shim writes.                              */
/*    Every field is a fixed-width integer or a char array, so the layout is */
/*    identical on the 32-bit guest and on the x86-64 host test build.      */
/* ====================================================================== */
#define COM_MAX_PATH 260

typedef struct com_deviceinstancea {   /* DIDEVICEINSTANCEA */
  uint32_t dwSize;                     /* 0   */
  com_guid guidInstance;               /* 4   */
  com_guid guidProduct;                /* 20  */
  uint32_t dwDevType;                  /* 36  */
  char tszInstanceName[COM_MAX_PATH];  /* 40  */
  char tszProductName[COM_MAX_PATH];   /* 300 */
  com_guid guidFFDriver;               /* 560 */
  uint16_t wUsagePage;                 /* 576 */
  uint16_t wUsage;                     /* 578 */
} com_deviceinstancea;                 /* 580 */

typedef struct com_objectinstancea {   /* DIDEVICEOBJECTINSTANCEA */
  uint32_t dwSize;                     /* 0   */
  com_guid guidType;                   /* 4   */
  uint32_t dwOfs;                      /* 20  */
  uint32_t dwType;                     /* 24  */
  uint32_t dwFlags;                    /* 28  */
  char tszName[COM_MAX_PATH];          /* 32  */
  uint32_t dwFFMaxForce;               /* 292 */
  uint32_t dwFFForceResolution;        /* 296 */
  uint16_t wCollectionNumber;          /* 300 */
  uint16_t wDesignatorIndex;           /* 302 */
  uint16_t wUsagePage;                 /* 304 */
  uint16_t wUsage;                     /* 306 */
  uint32_t dwDimension;                /* 308 */
  uint16_t wExponent;                  /* 312 */
  uint16_t wReportId;                  /* 314 */
} com_objectinstancea;                 /* 316 */

typedef struct com_devcaps {           /* DIDEVCAPS */
  uint32_t dwSize;                     /* 0  */
  uint32_t dwFlags;                    /* 4  */
  uint32_t dwDevType;                  /* 8  */
  uint32_t dwAxes;                     /* 12 */
  uint32_t dwButtons;                  /* 16 */
  uint32_t dwPOVs;                     /* 20 */
  uint32_t dwFFSamplePeriod;           /* 24 */
  uint32_t dwFFMinTimeResolution;      /* 28 */
  uint32_t dwFirmwareRevision;         /* 32 */
  uint32_t dwHardwareRevision;         /* 36 */
  uint32_t dwFFDriverVersion;          /* 40 */
} com_devcaps;                         /* 44 */

typedef struct com_propheader {        /* DIPROPHEADER */
  uint32_t dwSize;                     /* 0  */
  uint32_t dwHeaderSize;               /* 4  */
  uint32_t dwObj;                      /* 8  */
  uint32_t dwHow;                      /* 12 */
} com_propheader;                      /* 16 */

typedef struct com_proprange {         /* DIPROPRANGE */
  com_propheader diph;                 /* 0  */
  int32_t lMin;                        /* 16 */
  int32_t lMax;                        /* 20 */
} com_proprange;                       /* 24 */

typedef struct com_propdword {         /* DIPROPDWORD */
  com_propheader diph;                 /* 0  */
  uint32_t dwData;                     /* 16 */
} com_propdword;                       /* 20 */

typedef struct com_dataformat {        /* DIDATAFORMAT */
  uint32_t dwSize;                     /* 0  */
  uint32_t dwObjSize;                  /* 4  */
  uint32_t dwFlags;                    /* 8  */
  uint32_t dwDataSize;                 /* 12 */
  uint32_t dwNumObjs;                  /* 16 */
  uint32_t rgodf;                      /* 20 (guest address or 0) */
} com_dataformat;                      /* 24 */

/* DIJOYSTATE2 / DIMOUSESTATE2 are written field by field with boundary
 * checks, so only their size and the offsets above are needed. */
#define COM_DIJOYSTATE_SIZE   80u    /* DIJOYSTATE  (DirectInput 3/5) */
#define COM_DIJOYSTATE2_SIZE  272u   /* DIJOYSTATE2 (DirectInput 8)   */
#define COM_DIMOUSESTATE_SIZE 16u    /* DIMOUSESTATE  (4 buttons)     */
#define COM_DIMOUSESTATE2_SIZE 20u   /* DIMOUSESTATE2 (8 buttons)     */
#define COM_DIKEYBOARD_SIZE   256u

/* WAVEFORMATEX is the one DirectX structure that is *not* naturally aligned:
 * Microsoft declares it under pshpack1.h and sizeof(WAVEFORMATEX) == 18.  It
 * travels through the engine's own code (the mixer copies it), so the layout
 * has to match exactly. */
#pragma pack(push, 1)
typedef struct com_waveformatex {      /* WAVEFORMATEX */
  uint16_t wFormatTag;                 /* 0  */
  uint16_t nChannels;                  /* 2  */
  uint32_t nSamplesPerSec;             /* 4  */
  uint32_t nAvgBytesPerSec;            /* 8  */
  uint16_t nBlockAlign;                /* 12 */
  uint16_t wBitsPerSample;             /* 14 */
  uint16_t cbSize;                     /* 16 */
} com_waveformatex;                    /* 18 */
#pragma pack(pop)

typedef struct com_dsbufferdesc {      /* DSBUFFERDESC */
  uint32_t dwSize;                     /* 0  */
  uint32_t dwFlags;                    /* 4  */
  uint32_t dwBufferBytes;              /* 8  */
  uint32_t dwReserved;                 /* 12 */
  uint32_t lpwfxFormat;                /* 16 (guest address or 0) */
} com_dsbufferdesc;                    /* 20 */

typedef struct com_d3dadapter_identifier8 {  /* D3DADAPTER_IDENTIFIER8 */
  char Driver[512];                    /* 0    */
  char Description[512];               /* 512  */
  uint32_t DriverVersionLowPart;       /* 1024 */
  uint32_t DriverVersionHighPart;      /* 1028 */
  uint32_t VendorId;                   /* 1032 */
  uint32_t DeviceId;                   /* 1036 */
  uint32_t SubSysId;                   /* 1040 */
  uint32_t Revision;                   /* 1044 */
  com_guid DeviceIdentifier;           /* 1048 */
  uint32_t WHQLLevel;                  /* 1064 */
} com_d3dadapter_identifier8;          /* 1068 */

typedef struct com_d3ddisplaymode {    /* D3DDISPLAYMODE */
  uint32_t Width;                      /* 0  */
  uint32_t Height;                     /* 4  */
  uint32_t RefreshRate;                /* 8  */
  uint32_t Format;                     /* 12 */
} com_d3ddisplaymode;                  /* 16 */

/* Compile-time layout checks: these structures are written straight into
 * guest memory, so a mismatch would corrupt the engine's stack. */
#define COM_ASSERT_SIZE(tag, n) \
  typedef char com_size_assert_##tag[(sizeof(tag) == (n)) ? 1 : -1]
COM_ASSERT_SIZE(com_guid, 16);
COM_ASSERT_SIZE(com_object, 16 + 8 + 4 * COM_OBJECT_STATE_WORDS);
COM_ASSERT_SIZE(com_deviceinstancea, 580);
COM_ASSERT_SIZE(com_objectinstancea, 316);
COM_ASSERT_SIZE(com_devcaps, 44);
COM_ASSERT_SIZE(com_propheader, 16);
COM_ASSERT_SIZE(com_proprange, 24);
COM_ASSERT_SIZE(com_propdword, 20);
COM_ASSERT_SIZE(com_dataformat, 24);
COM_ASSERT_SIZE(com_waveformatex, 18);
COM_ASSERT_SIZE(com_dsbufferdesc, 20);
COM_ASSERT_SIZE(com_d3dadapter_identifier8, 1068);
COM_ASSERT_SIZE(com_d3ddisplaymode, 16);
#undef COM_ASSERT_SIZE

/* Copy `n` bytes into guest memory only when the whole range is valid.
 * Returns 1 on success.  Every write of a guest structure goes through this
 * (or through an equivalent g_range() check). */
static inline int com_gwrite(cpu_t *cpu, uint32_t addr, const void *src,
                             uint32_t n) {
  if (!n) return 1;
  if (!g_range(cpu, addr, n)) return 0;
  memcpy(cpu->mem + addr, src, n);
  return 1;
}

/* Compile-time check that a per-class state struct fits the private area. */
#define COM_ASSERT_STATE(type)                                            \
  typedef char com_state_size_assert_##type                               \
      [(sizeof(type) <= sizeof(((com_object *)0)->state)) ? 1 : -1]

/* ====================================================================== */
/* 8. The Win32/DirectX entry points this directory implements           */
/*    (WIN32_STUB is #undef'd at the end of win32.h, so spell it out.)    */
/* ====================================================================== */
/* dinput.dll.  The engine (MSystem.dll) imports DirectInputCreateA; the 8.x
 * entry points exist for completeness and share the same machinery. */
void win_dinput_DirectInputCreateA(cpu_t *cpu);
void win_dinput_DirectInputCreateW(cpu_t *cpu);
void win_dinput_DirectInputCreateEx(cpu_t *cpu);
void win_dinput_DirectInput8Create(cpu_t *cpu);

/* dsound.dll (ordinal 11 == DirectSoundCreate8, which is what MSystem.dll
 * imports; the named exports and the neighbouring ordinals are aliases). */
void win_dsound_DirectSoundCreate(cpu_t *cpu);
void win_dsound_DirectSoundCreate8(cpu_t *cpu);
void win_dsound_DirectSoundEnumerateA(cpu_t *cpu);
void win_dsound_DirectSoundEnumerateW(cpu_t *cpu);
void win_dsound_DirectSoundCaptureCreate(cpu_t *cpu);
void win_dsound_DirectSoundCaptureCreate8(cpu_t *cpu);
void win_dsound_DirectSoundCaptureEnumerateA(cpu_t *cpu);
void win_dsound_ord_1(cpu_t *cpu);
void win_dsound_ord_2(cpu_t *cpu);
void win_dsound_ord_6(cpu_t *cpu);
void win_dsound_ord_7(cpu_t *cpu);
void win_dsound_ord_11(cpu_t *cpu);
void win_dsound_ord_12(cpu_t *cpu);

/* d3d8.dll */
void win_d3d8_Direct3DCreate8(cpu_t *cpu);

/* ====================================================================== */
/* 9. Documented hooks for the platform / audio layers                    */
/* ====================================================================== */
/* Absolute pointer position in guest client coordinates.  The DirectInput
 * mouse reports the delta between successive polls; call this from the input
 * layer (touch handler) so mouse look works.  Without it the shim falls back
 * to GetCursorPos(), i.e. only SetCursorPos() moves the virtual mouse. */
void win32_dinput_mouse_position(int x, int y);

typedef struct win32_joystick_state {
  int32_t axis[8];      /* X, Y, Z, Rx, Ry, Rz, slider0, slider1 (-1000..1000) */
  uint32_t pov[4];      /* 0..35999, or 0xFFFFFFFF for centred */
  uint32_t buttons;     /* bit n = button n (up to 32) */
} win32_joystick_state;

/* Optional: feed a real gamepad into the joystick device.  The default state
 * is centred/neutral, which is what the engine sees when no pad is present. */
void win32_dinput_joystick_state(const win32_joystick_state *st);

/* Audio backend hook: the DirectSound shim keeps every sound buffer in real
 * guest memory (so Lock/Unlock and the engine's mixing code work), and calls
 * these callbacks so the audio agent can push the same bytes to AAudio /
 * OpenSL ES.  Leave the hook unset and playback is silent. */
typedef struct win32_dsound_backend {
  const char *name;
  void (*buffer_created)(uint32_t buffer_id, const com_waveformatex *fmt,
                         uint32_t bytes, uint32_t guest_data);
  void (*buffer_destroyed)(uint32_t buffer_id);
  void (*play)(uint32_t buffer_id, int looping);
  void (*stop)(uint32_t buffer_id);
  void (*set_volume)(uint32_t buffer_id, int32_t ds_volume); /* 0..-10000 */
  void (*set_frequency)(uint32_t buffer_id, uint32_t hz);
} win32_dsound_backend;

void win32_dsound_set_backend(const win32_dsound_backend *ops, void *user);
void *win32_dsound_backend_user(void);

#ifdef __cplusplus
}
#endif
#endif /* COM_GUEST_H */
