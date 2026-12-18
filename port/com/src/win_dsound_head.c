/* win_dsound_head.c -- DirectSound shim.
 *
 * WHAT THE ENGINE IMPORTS
 *   MSystem.dll imports DSOUND.dll ordinal 11, which is DirectSoundCreate8.
 *   The named export and the neighbouring ordinals are provided as aliases so
 *   the shim stays correct if a translation unit names the import instead.
 *
 * WHAT IS REAL
 *   CreateSoundBuffer allocates the sample memory *inside guest memory* and
 *   the whole Lock/Unlock/GetCurrentPosition/Play/Stop/SetVolume family works
 *   on it, so the engine's own mixing code (it locks, writes, unlocks, plays)
 *   behaves exactly as on Windows.  Playback itself belongs to the audio
 *   agent: install win32_dsound_set_backend() and the shim reports every
 *   buffer, play, stop and volume change (with the guest address of the
 *   sample data) so AAudio / OpenSL ES can consume the same bytes.
 *   Without a backend the shim is silent, never wrong.
 */
#include "win32_internal.h"
#include "com_guest.h"

/* ====================================================================== */
/* 1b. Temporary call trace (set DSOUND_TRACE to 0 for a quiet build)      */
/* ====================================================================== */
/* Every entry point logs its arguments and the answer it returned, plus the
 * stdcall pop count.  The pop count must equal the number of dwords the
 * caller pushed (arguments including `this`): pop one dword too many and the
 * caller's own `pop edi/esi/ebx` reads its saved registers one slot late, so
 * a *successful* call can still hand the engine a corrupted return value --
 * which is how GetFormat returning DS_OK produced a NULL from the engine's
 * DS_CreateBuffer helper (MSnd_DS.cpp:1394 "Failed to create primary
 * buffer."). */
#define DSOUND_TRACE 1

/* Runtime gate over the trace: the trace is extremely verbose (every call and
 * return of every buffer/3D-buffer/device entry point: ~175 lines per game
 * frame, 95 % of the device's in-game logcat).  That was tolerable at 0.9 fps
 * but not once the dispatcher probes were gated and the world runs 10x
 * faster.  The host keeps it on; the Android platform turns it off unless the
 * files/srec_dsound_trace marker is present. */
int win32_dsound_trace = 1;
/* Runtime A/B switch (host: SREC_NO_DSOUND=1): report "no driver" from
 * DirectSoundCreate8 so the engine skips audio entirely.  Used to tell
 * whether a crash lives in the engine's sound path (its streamed voices /
 * DS buffers) or elsewhere. */
int win32_dsound_refuse = 0;

#if DSOUND_TRACE
#define DS_ENTER(cpu)                                                       \
  do { if (win32_dsound_trace)                                             \
    win32_logf("ds: %s ret=%x this=%x a1=%x a2=%x a3=%x a4=%x a5=%x a6=%x",\
               __func__, (unsigned)g_ld32((cpu), win_sp_),                 \
               (unsigned)WA((cpu), 0), (unsigned)WA((cpu), 1),             \
               (unsigned)WA((cpu), 2), (unsigned)WA((cpu), 3),             \
               (unsigned)WA((cpu), 4), (unsigned)WA((cpu), 5),             \
               (unsigned)WA((cpu), 6)); } while (0)
#define DS_RET(cpu, n, v)                                                   \
  do {                                                                      \
    if (win32_dsound_trace)                                                 \
      win32_logf("ds:   <- %s hr=%08x pop=%u", __func__,                    \
                 (unsigned)(uint32_t)(v), (unsigned)(n));                   \
    WRET((cpu), (n), (v));                                                  \
  } while (0)
#else
#define DS_ENTER(cpu) ((void)0)
#define DS_RET(cpu, n, v) WRET((cpu), (n), (v))
#endif

/* ====================================================================== */
/* 1. Backend hook                                                        */
/* ====================================================================== */
static const win32_dsound_backend *g_backend;
static void *g_backend_user;

void win32_dsound_set_backend(const win32_dsound_backend *ops, void *user) {
  g_backend = ops;
  g_backend_user = user;
}

void *win32_dsound_backend_user(void) { return g_backend_user; }

/* ====================================================================== */
/* 2. Per-object state                                                    */
/* ====================================================================== */
typedef struct ds_state {
  uint32_t hwnd;
  uint32_t coop_level;
  uint32_t speaker_config;
} ds_state;

typedef struct dsbuf_state {
  uint32_t data;         /* guest address of the sample memory        */
  uint32_t bytes;        /* size of that memory in bytes              */
  uint32_t flags;        /* DSBCAPS_* from the DSBUFFERDESC           */
  uint32_t id;           /* id handed to the audio backend            */
  com_waveformatex fmt;
  int32_t volume;
  int32_t pan;
  uint32_t frequency;
  uint32_t playing;
  uint32_t looping;
  uint32_t start_ms;     /* os_tick_ms() at Play()                    */
  uint32_t start_offset; /* byte offset the buffer was at Play()      */
} dsbuf_state;

COM_ASSERT_STATE(ds_state);
COM_ASSERT_STATE(dsbuf_state);

static ds_state *ds_of(com_object *o) { return (ds_state *)com_object_state(o); }
static dsbuf_state *dsb_of(com_object *o) {
  return (dsbuf_state *)com_object_state(o);
}

static uint32_t g_next_buffer_id = 1;

#define DSBPLAY_LOOPING 1u
#define DSBLOCK_FROMWRITECURSOR 1u
#define DSBLOCK_ENTIREBUFFER 2u
#define DSERR_INVALIDCALL 0x88780096u
#define DSERR_OBJECTNOTFOUND 0x88781161u

/* QueryInterface overrides (section 9): the buffer answers the 3D listener
 * IID with a *separate* interface object, and the listener answers its own. */
static void dsbuf_query_interface(cpu_t *cpu);
static void ds3d_query_interface(cpu_t *cpu);
static void dsbuf_3d_query_interface(cpu_t *cpu);

/* ====================================================================== */
/* 3. Vtables                                                             */
/* ====================================================================== */
/* IDirectSound / IDirectSound8 share this vtable (the 8.x interface only
 * appends nothing to the IDirectSound methods a 2002 game uses). */
static const com_method g_dsound_methods[11] = {
  COM_METHOD(IUnknown, QueryInterface, 3),
  COM_METHOD(IUnknown, AddRef, 1),
  COM_METHOD(IUnknown, Release, 1),
  COM_METHOD(IDirectSound8, CreateSoundBuffer, 4),
  COM_METHOD(IDirectSound8, GetCaps, 2),
  COM_METHOD(IDirectSound8, DuplicateSoundBuffer, 3),
  COM_METHOD(IDirectSound8, SetCooperativeLevel, 3),
  COM_METHOD(IDirectSound8, Compact, 1),
  COM_METHOD(IDirectSound8, GetSpeakerConfig, 2),
  COM_METHOD(IDirectSound8, SetSpeakerConfig, 2),
  COM_METHOD(IDirectSound8, Initialize, 2)
};

/* IDirectSoundBuffer8.  Slots 0..19 are the IDirectSoundBuffer vtable a
 * DirectX 3/5 game uses, then GetObjectInPath. */
static const com_method g_dsbuffer_methods[21] = {
  { "IUnknown_QueryInterface", dsbuf_query_interface, 3 },
  COM_METHOD(IUnknown, AddRef, 1),
  COM_METHOD(IUnknown, Release, 1),
  COM_METHOD(IDirectSoundBuffer8, GetCaps, 2),
  COM_METHOD(IDirectSoundBuffer8, GetCurrentPosition, 3),
  COM_METHOD(IDirectSoundBuffer8, GetFormat, 4),
  COM_METHOD(IDirectSoundBuffer8, GetVolume, 2),
  COM_METHOD(IDirectSoundBuffer8, GetPan, 2),
  COM_METHOD(IDirectSoundBuffer8, GetFrequency, 2),
  COM_METHOD(IDirectSoundBuffer8, GetStatus, 2),
  COM_METHOD(IDirectSoundBuffer8, Initialize, 3),
  COM_METHOD(IDirectSoundBuffer8, Lock, 8),
  COM_METHOD(IDirectSoundBuffer8, Play, 4),
  COM_METHOD(IDirectSoundBuffer8, SetCurrentPosition, 2),
  COM_METHOD(IDirectSoundBuffer8, SetFormat, 2),
  COM_METHOD(IDirectSoundBuffer8, SetVolume, 2),
  COM_METHOD(IDirectSoundBuffer8, SetPan, 2),
  COM_METHOD(IDirectSoundBuffer8, SetFrequency, 2),
  COM_METHOD(IDirectSoundBuffer8, Stop, 1),
  COM_METHOD(IDirectSoundBuffer8, Unlock, 5),
  COM_METHOD(IDirectSoundBuffer8, GetObjectInPath, 5)
};

/* IDirectSound3DListener, the DirectX 8 vtable order: all getters, then all
 * setters, then CommitDeferredSettings.  The order was confirmed against the
 * engine's own call sites in MSystem (each is `push args...; push this;
 * call [vtbl+N]`):
 *   0x10 GetDistanceFactor  0x14 GetDopplerFactor   0x18 GetOrientation
 *   0x1c GetPosition        0x20 GetRolloffFactor   0x24 GetVelocity
 *   0x28 SetAllParameters   0x2c SetDistanceFactor  0x30 SetDopplerFactor
 *   0x34 SetOrientation     0x38 SetPosition        0x3c SetRolloffFactor
 *   0x40 SetVelocity        0x44 CommitDeferredSettings
 * The previous table interleaved Get/Set pairs and patched individual pop
 * counts to match observed pushes; slot 0x40 (SetVelocity, five pushed dwords)
 * still popped 2, so the listener position setter at MSystem 0x1008FCED left
 * three dwords on the stack and its caller returned into the vector's z float
 * (`dispatch to unmapped code` at load completion). */
static const com_method g_ds3dlistener_methods[18] = {
  { "IUnknown_QueryInterface", ds3d_query_interface, 3 },
  COM_METHOD(IUnknown, AddRef, 1),
  COM_METHOD(IUnknown, Release, 1),
  COM_METHOD(IDirectSound3DListener, GetAllParameters, 2),
  COM_METHOD(IDirectSound3DListener, GetDistanceFactor, 2),
  COM_METHOD(IDirectSound3DListener, GetDopplerFactor, 2),
  COM_METHOD(IDirectSound3DListener, GetOrientation, 3),
  COM_METHOD(IDirectSound3DListener, GetPosition, 2),
  COM_METHOD(IDirectSound3DListener, GetRolloffFactor, 2),
  COM_METHOD(IDirectSound3DListener, GetVelocity, 2),
  COM_METHOD(IDirectSound3DListener, SetAllParameters, 3),
  COM_METHOD(IDirectSound3DListener, SetDistanceFactor, 3),
  COM_METHOD(IDirectSound3DListener, SetDopplerFactor, 3),
  COM_METHOD(IDirectSound3DListener, SetOrientation, 8),
  COM_METHOD(IDirectSound3DListener, SetPosition, 5),
  COM_METHOD(IDirectSound3DListener, SetRolloffFactor, 3),
  COM_METHOD(IDirectSound3DListener, SetVelocity, 5),
  COM_METHOD(IDirectSound3DListener, CommitDeferredSettings, 1)
};

/* IDirectSound3DBuffer: standard DirectX 8 vtable order (IUnknown + 18). */
static const com_method g_ds3dbuffer_methods[21] = {
  { "IUnknown_QueryInterface", dsbuf_3d_query_interface, 3 },
  COM_METHOD(IUnknown, AddRef, 1),
  COM_METHOD(IUnknown, Release, 1),
  COM_METHOD(IDirectSound3DBuffer, GetAllParameters, 2),
  COM_METHOD(IDirectSound3DBuffer, GetConeAngles, 3),
  COM_METHOD(IDirectSound3DBuffer, GetConeOrientation, 2),
  COM_METHOD(IDirectSound3DBuffer, GetConeOutsideVolume, 2),
  COM_METHOD(IDirectSound3DBuffer, GetMaxDistance, 2),
  COM_METHOD(IDirectSound3DBuffer, GetMinDistance, 2),
  COM_METHOD(IDirectSound3DBuffer, GetMode, 2),
  COM_METHOD(IDirectSound3DBuffer, GetPosition, 2),
  COM_METHOD(IDirectSound3DBuffer, GetVelocity, 2),
  COM_METHOD(IDirectSound3DBuffer, SetAllParameters, 3),
  COM_METHOD(IDirectSound3DBuffer, SetConeAngles, 4),
  COM_METHOD(IDirectSound3DBuffer, SetConeOrientation, 5),
  COM_METHOD(IDirectSound3DBuffer, SetConeOutsideVolume, 3),
  COM_METHOD(IDirectSound3DBuffer, SetMaxDistance, 3),
  COM_METHOD(IDirectSound3DBuffer, SetMinDistance, 3),
  COM_METHOD(IDirectSound3DBuffer, SetMode, 3),
  COM_METHOD(IDirectSound3DBuffer, SetPosition, 5),
  COM_METHOD(IDirectSound3DBuffer, SetVelocity, 5)
};

/* ====================================================================== */
/* 4. Helpers                                                             */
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

static void dsbuf_destroy(cpu_t *cpu, com_object *o) {
  dsbuf_state *b = dsb_of(o);
  (void)cpu;
  if (g_backend && g_backend->stop) g_backend->stop(b->id);
  if (g_backend && g_backend->buffer_destroyed)
    g_backend->buffer_destroyed(b->id);
}

/* Sample-frame size of the buffer format. */
static uint32_t dsbuf_block(const dsbuf_state *b) {
  if (b->fmt.nBlockAlign) return b->fmt.nBlockAlign;
  if (b->fmt.nChannels && b->fmt.wBitsPerSample >= 8)
    return (uint32_t)b->fmt.nChannels * ((uint32_t)b->fmt.wBitsPerSample / 8u);
  return 1u;
}

/* Play cursor in bytes, always a whole sample frame (block aligned).
 * The engine's stream pump (MSystem 0x100938A0) writes decoded PCM at the
 * write cursor; a non-frame-aligned cursor shifts the whole ring by 1-3
 * bytes and the bridge, which reads on a frame grid, plays white noise. */
static uint32_t dsbuf_position(const dsbuf_state *b) {
  uint32_t block = dsbuf_block(b), total_frames, elapsed_ms;
  uint64_t frames;
  if (!b->playing || !b->bytes || !b->fmt.nSamplesPerSec)
    return b->start_offset;
  total_frames = b->bytes / block;
  if (!total_frames) return b->start_offset;
  elapsed_ms = (uint32_t)os_tick_ms() - b->start_ms;
  frames = (uint64_t)elapsed_ms * (uint64_t)b->fmt.nSamplesPerSec / 1000u;
  return (uint32_t)((((uint64_t)(b->start_offset / block) + frames) %
                     total_frames) * block);
}

/* Write cursor: play cursor plus DirectSound's write-ahead cushion (the pump
 * writes the next decoded block at the write cursor and treats the bytes
 * between play and write as already queued).  Whole frames. */
#define DS_WRITE_AHEAD_MS 20u
static uint32_t dsbuf_write_position(const dsbuf_state *b) {
  uint32_t block = dsbuf_block(b), total_frames, ahead_frames, elapsed_ms;
  uint64_t frames;
  if (!b->playing || !b->bytes || !b->fmt.nSamplesPerSec)
    return b->start_offset;
  total_frames = b->bytes / block;
  if (!total_frames) return b->start_offset;
  elapsed_ms = (uint32_t)os_tick_ms() - b->start_ms;
  frames = (uint64_t)elapsed_ms * (uint64_t)b->fmt.nSamplesPerSec / 1000u;
  ahead_frames = (uint32_t)b->fmt.nSamplesPerSec * DS_WRITE_AHEAD_MS / 1000u;
  if (ahead_frames >= total_frames) ahead_frames = total_frames / 2u;
  return (uint32_t)((((uint64_t)(b->start_offset / block) + frames +
                      ahead_frames) % total_frames) * block);
}

/* ====================================================================== */
/* 5. IDirectSound8 methods                                               */
/* ====================================================================== */

/* Guest vtables are built from import thunks by name, so overriding the C function of
 * `QueryInterface` in the method table has no effect on what the guest calls.  This hook
 * is consulted by the generic handler before it answers E_NOINTERFACE. */
static uint32_t ds3d_make_listener(cpu_t *cpu);
static uint32_t ds3d_make_buffer(cpu_t *cpu, uint32_t parent);
static const com_guid k_iid_ds3dlistener;
static const com_guid k_iid_ds3dbuffer;

static int dsound_qi_hook(cpu_t *cpu, uint32_t obj, uint32_t riid,
                          uint32_t *out_object) {
  com_object *o = com_object_get(cpu, obj);
  com_guid g;
  if (!o || !out_object) return 0;
  if (!com_guid_read(cpu, riid, &g)) return 0;
  if (o->kind == COM_KIND_DSBUFFER && com_guid_equal(&g, &k_iid_ds3dlistener)) {
    uint32_t l = ds3d_make_listener(cpu);
    win32_logf("QI hook: buffer %x -> listener %x (iid %08x)", (unsigned)obj,
               (unsigned)l, (unsigned)g.data1);
    if (!l) return 0;
    *out_object = l;
    return 1;
  }
  if (o->kind == COM_KIND_DSBUFFER && com_guid_equal(&g, &k_iid_ds3dbuffer)) {
    uint32_t b = ds3d_make_buffer(cpu, obj);
    win32_logf("QI hook: buffer %x -> 3D buffer %x (iid %08x)", (unsigned)obj,
               (unsigned)b, (unsigned)g.data1);
    if (!b) return 0;
    *out_object = b;
    return 1;
  }
  return 0;
}

static int g_dsound_qi_installed;

void win_dsound_install_qi_hook(void) {
  if (g_dsound_qi_installed) return;
  g_dsound_qi_installed = 1;
  com_guest_set_qi_hook(dsound_qi_hook);
}

void win_com32_IDirectSound8_CreateSoundBuffer(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  DS_ENTER(cpu);
  com_object *o = com_object_get(cpu, COM_THIS(cpu));
  uint32_t desc = COM_ARG(cpu, 1);
  uint32_t ppBuf = COM_ARG(cpu, 2);
  uint32_t outer = COM_ARG(cpu, 3);
  com_dsbufferdesc d;
  uint32_t bytes, addr, data = 0, handle;
  com_object *buf;
  dsbuf_state *b;
  if (!o || o->kind != COM_KIND_DSOUND) {
    DS_RET(cpu, 4, COM_E_POINTER);
    return;
  }
  if (!ppBuf) {
    DS_RET(cpu, 4, DSERR_INVALIDPARAM);
    return;
  }
  g_st32(cpu, ppBuf, 0);
  if (outer) {
    DS_RET(cpu, 4, DSERR_INVALIDPARAM);
    return;
  }
  if (!desc || !g_range(cpu, desc, (uint32_t)sizeof d)) {
    DS_RET(cpu, 4, DSERR_INVALIDPARAM);
    return;
  }
  memcpy(&d, cpu->mem + desc, sizeof d);
  bytes = d.dwBufferBytes;
  if (bytes == 0) bytes = 16384;       /* primary buffer: a real device-side ring,
                                        * not 64 bytes -- the play cursor must not
                                        * wrap thousands of times per second */
  if (bytes > 0x02000000u) {
    DS_RET(cpu, 4, DSERR_INVALIDPARAM);
    return;
  }
  /* Real, guest-addressable sample memory: the engine's Lock/Unlock writes
   * into this through the addresses we hand back. */
  data = com_guest_alloc(bytes, 16);
  if (!data) {
    DS_RET(cpu, 4, COM_E_FAIL);
    return;
  }
  handle = g_next_buffer_id++;
  addr = make_object(cpu, "IDirectSoundBuffer8", g_dsbuffer_methods, 21,
                     COM_KIND_DSBUFFER, handle);
  if (!addr) {
    DS_RET(cpu, 4, COM_E_FAIL);
    return;
  }
  buf = com_object_get(cpu, addr);
  b = dsb_of(buf);
  memset(b, 0, sizeof *b);
  b->data = data;
  b->bytes = bytes;
  b->flags = d.dwFlags;
  b->id = handle;
  b->volume = DSBVOLUME_MAX;
  b->pan = 0;
  b->frequency = 22050;
  if (d.lpwfxFormat && g_range(cpu, d.lpwfxFormat, (uint32_t)sizeof b->fmt)) {
    memcpy(&b->fmt, cpu->mem + d.lpwfxFormat, sizeof b->fmt);
  } else {
    /* A primary buffer (DSBCAPS_PRIMARYBUFFER) is created with no format:
     * the device picks one and GetFormat reports it.  A zeroed format makes
     * every derived byte-rate zero, which the engine's mixer then divides
     * by, so answer with the default hardware mix format instead. */
    b->fmt.wFormatTag = 1u;              /* WAVE_FORMAT_PCM            */
    b->fmt.nChannels = 2u;               /* stereo                     */
    b->fmt.nSamplesPerSec = 44100u;
    b->fmt.wBitsPerSample = 16u;
    b->fmt.nBlockAlign = 4u;
    b->fmt.nAvgBytesPerSec = 44100u * 4u;
    b->fmt.cbSize = 0u;
  }
  b->frequency = b->fmt.nSamplesPerSec ? b->fmt.nSamplesPerSec : 22050u;
  com_guest_set_destroy_handler("IDirectSoundBuffer8", dsbuf_destroy);
  if (g_backend && g_backend->buffer_created)
    g_backend->buffer_created(b->id, &b->fmt, b->bytes, b->data);
  g_st32(cpu, ppBuf, addr);
  DS_RET(cpu, 4, DS_OK);
}

void win_com32_IDirectSound8_GetCaps(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  DS_ENTER(cpu);
  uint32_t p = COM_ARG(cpu, 1);
  /* DSCAPS: dwSize, dwFlags, then the rate/buffer tables; a zeroed struct
   * with dwSize filled is a valid "software mixer, stereo" answer. */
  if (p && g_range(cpu, p, 4)) {
    uint32_t size = g_ld32(cpu, p);
    uint32_t caps[24];
    if (size > (uint32_t)sizeof caps) size = (uint32_t)sizeof caps;
    if (size < 8) size = 8;
    memset(caps, 0, sizeof caps);
    caps[0] = size;
    caps[1] = 0;                       /* DSCAPS_*: defaults are fine */
    com_gwrite(cpu, p, caps, size);
  }
  DS_RET(cpu, 2, DS_OK);
}

void win_com32_IDirectSound8_DuplicateSoundBuffer(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  DS_ENTER(cpu);
  {
    com_object *o = com_object_get(cpu, COM_THIS(cpu));
    com_object *src = com_object_get(cpu, COM_ARG(cpu, 1));
    uint32_t pp = COM_ARG(cpu, 2);
    uint32_t addr, handle;
    dsbuf_state *sb, *b;
    if (!o || o->kind != COM_KIND_DSOUND) {
      DS_RET(cpu, 3, COM_E_POINTER);
      return;
    }
    if (pp) g_st32(cpu, pp, 0);
    if (!pp || !src || src->kind != COM_KIND_DSBUFFER) {
      DS_RET(cpu, 3, DSERR_INVALIDPARAM);
      return;
    }
    /*
     * Real DirectSound duplicates the buffer object, not the sample memory:
     * the copy has independent playback state but reads the same sound data.
     * The guest data comes from the bump arena and is never freed, so sharing
     * the guest address is safe for as long as either object exists.
     */
    sb = dsb_of(src);
    handle = g_next_buffer_id++;
    addr = make_object(cpu, "IDirectSoundBuffer8", g_dsbuffer_methods, 21,
                       COM_KIND_DSBUFFER, handle);
    if (!addr) {
      DS_RET(cpu, 3, COM_E_FAIL);
      return;
    }
    b = dsb_of(com_object_get(cpu, addr));
    *b = *sb;
    b->id = handle;
    b->playing = 0;
    b->looping = 0;
    b->start_ms = 0;
    b->start_offset = 0;
    com_guest_set_destroy_handler("IDirectSoundBuffer8", dsbuf_destroy);
    if (g_backend && g_backend->buffer_created)
      g_backend->buffer_created(b->id, &b->fmt, b->bytes, b->data);
    g_st32(cpu, pp, addr);
    DS_RET(cpu, 3, DS_OK);
  }
}

void win_com32_IDirectSound8_SetCooperativeLevel(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  DS_ENTER(cpu);
  com_object *o = com_object_get(cpu, COM_THIS(cpu));
  if (!o || o->kind != COM_KIND_DSOUND) {
    DS_RET(cpu, 3, COM_E_POINTER);
    return;
  }
  ds_of(o)->hwnd = COM_ARG(cpu, 1);
  ds_of(o)->coop_level = COM_ARG(cpu, 2);
  DS_RET(cpu, 3, DS_OK);
}

void win_com32_IDirectSound8_Compact(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  DS_ENTER(cpu);
  DS_RET(cpu, 1, DS_OK);
}

void win_com32_IDirectSound8_GetSpeakerConfig(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  DS_ENTER(cpu);
  uint32_t p = COM_ARG(cpu, 1);
  /* DSSPEAKER_STEREO = 2, DSSPEAKER_CONFIG bits are the low byte. */
  if (p) g_st32(cpu, p, 2u);
  DS_RET(cpu, 2, DS_OK);
}

void win_com32_IDirectSound8_SetSpeakerConfig(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  DS_ENTER(cpu);
  com_object *o = com_object_get(cpu, COM_THIS(cpu));
  if (o) ds_of(o)->speaker_config = COM_ARG(cpu, 1);
  DS_RET(cpu, 2, DS_OK);
}

void win_com32_IDirectSound8_Initialize(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  DS_ENTER(cpu);
  (void)COM_ARG(cpu, 1);
  DS_RET(cpu, 2, DS_OK);
}

/* ====================================================================== */
/* 6. IDirectSoundBuffer8: caps, format, position                         */
/* ====================================================================== */
void win_com32_IDirectSoundBuffer8_GetCaps(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  DS_ENTER(cpu);
  com_object *o = com_object_get(cpu, COM_THIS(cpu));
  uint32_t p = COM_ARG(cpu, 1);
  uint32_t caps[5];
  dsbuf_state *b;
  if (!o || o->kind != COM_KIND_DSBUFFER) {
    DS_RET(cpu, 2, COM_E_POINTER);
    return;
  }
  b = dsb_of(o);
  memset(caps, 0, sizeof caps);
  caps[0] = (uint32_t)sizeof caps;      /* dwSize   */
  caps[1] = b->flags | DSBCAPS_CTRLVOLUME | DSBCAPS_CTRLPAN |
            DSBCAPS_CTRLFREQUENCY | DSBCAPS_GETCURRENTPOSITION2;
  caps[2] = b->bytes;                   /* dwBufferBytes */
  com_gwrite(cpu, p, caps, (uint32_t)sizeof caps);
  DS_RET(cpu, 2, DS_OK);
}

void win_com32_IDirectSoundBuffer8_GetCurrentPosition(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  DS_ENTER(cpu);
  com_object *o = com_object_get(cpu, COM_THIS(cpu));
  uint32_t pPlay = COM_ARG(cpu, 1);
  uint32_t pWrite = COM_ARG(cpu, 2);
  dsbuf_state *b;
  uint32_t pos;
  if (!o || o->kind != COM_KIND_DSBUFFER) {
    DS_RET(cpu, 3, COM_E_POINTER);
    return;
  }
  b = dsb_of(o);
  pos = dsbuf_position(b);
  if (pPlay) g_st32(cpu, pPlay, pos);
  if (pWrite) g_st32(cpu, pWrite, dsbuf_write_position(b));
  DS_RET(cpu, 3, DS_OK);
}

void win_com32_IDirectSoundBuffer8_GetFormat(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  DS_ENTER(cpu);
  com_object *o = com_object_get(cpu, COM_THIS(cpu));
  /* GetFormat(LPWAVEFORMATEX fmt, DWORD size_allocated, LPDWORD size_written) */
  uint32_t pFmt = COM_ARG(cpu, 1);
  uint32_t size_allocated = COM_ARG(cpu, 2);
  uint32_t pWritten = COM_ARG(cpu, 3);
  dsbuf_state *b;
  const uint32_t need = (uint32_t)sizeof(com_waveformatex);   /* 18 */
  if (!o || o->kind != COM_KIND_DSBUFFER) {
    DS_RET(cpu, 4, COM_E_POINTER);
    return;
  }
  b = dsb_of(o);
  if (pWritten) g_st32(cpu, pWritten, need);
  /* a NULL/zero size means the caller trusts us; a short buffer still learns the
   * required size through size_written, as on the real device */
  if (pFmt && (size_allocated == 0 || size_allocated >= need)) {
    com_gwrite(cpu, pFmt, &b->fmt, need);
    DS_RET(cpu, 4, DS_OK);
    return;
  }
  if (pFmt && size_allocated >= 16) {
    com_gwrite(cpu, pFmt, &b->fmt, size_allocated < need ? size_allocated : need);
    DS_RET(cpu, 4, DS_OK);
    return;
  }
  win32_logf("GetFormat(pFmt=%x size=%u written=%x) -> INVALIDPARAM",
             (unsigned)pFmt, (unsigned)size_allocated, (unsigned)pWritten);
  DS_RET(cpu, 4, DSERR_INVALIDPARAM);
}

void win_com32_IDirectSoundBuffer8_GetVolume(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  DS_ENTER(cpu);
  com_object *o = com_object_get(cpu, COM_THIS(cpu));
  uint32_t p = COM_ARG(cpu, 1);
  if (!o || o->kind != COM_KIND_DSBUFFER) {
    DS_RET(cpu, 2, COM_E_POINTER);
    return;
  }
  if (p) g_st32(cpu, p, (uint32_t)dsb_of(o)->volume);
  DS_RET(cpu, 2, DS_OK);
}

void win_com32_IDirectSoundBuffer8_GetPan(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  DS_ENTER(cpu);
  com_object *o = com_object_get(cpu, COM_THIS(cpu));
  uint32_t p = COM_ARG(cpu, 1);
  if (!o || o->kind != COM_KIND_DSBUFFER) {
    DS_RET(cpu, 2, COM_E_POINTER);
    return;
  }
  if (p) g_st32(cpu, p, (uint32_t)dsb_of(o)->pan);
  DS_RET(cpu, 2, DS_OK);
}

void win_com32_IDirectSoundBuffer8_GetFrequency(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  DS_ENTER(cpu);
  com_object *o = com_object_get(cpu, COM_THIS(cpu));
  uint32_t p = COM_ARG(cpu, 1);
  if (!o || o->kind != COM_KIND_DSBUFFER) {
    DS_RET(cpu, 2, COM_E_POINTER);
    return;
  }
  if (p) g_st32(cpu, p, dsb_of(o)->frequency);
  DS_RET(cpu, 2, DS_OK);
}

void win_com32_IDirectSoundBuffer8_GetStatus(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  DS_ENTER(cpu);
  com_object *o = com_object_get(cpu, COM_THIS(cpu));
  uint32_t p = COM_ARG(cpu, 1);
  dsbuf_state *b;
  uint32_t st = 0;
  if (!o || o->kind != COM_KIND_DSBUFFER) {
    DS_RET(cpu, 2, COM_E_POINTER);
    return;
  }
  b = dsb_of(o);
  if (b->playing) st |= DSBSTATUS_PLAYING;
  if (b->looping) st |= DSBSTATUS_LOOPING;
  if (p) g_st32(cpu, p, st);
  DS_RET(cpu, 2, DS_OK);
}

void win_com32_IDirectSoundBuffer8_Initialize(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  DS_ENTER(cpu);
  (void)COM_ARG(cpu, 1);
  (void)COM_ARG(cpu, 2);
  DS_RET(cpu, 3, DS_OK);
}

/* ====================================================================== */
/* 7. IDirectSoundBuffer8: Lock/Unlock/Playback                           */
/* ====================================================================== */
void win_com32_IDirectSoundBuffer8_Lock(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  DS_ENTER(cpu);
  com_object *o = com_object_get(cpu, COM_THIS(cpu));
  uint32_t dwOffset = COM_ARG(cpu, 1);
  uint32_t dwBytes = COM_ARG(cpu, 2);
  uint32_t pp1 = COM_ARG(cpu, 3);
  uint32_t pcb1 = COM_ARG(cpu, 4);
  uint32_t pp2 = COM_ARG(cpu, 5);
  uint32_t pcb2 = COM_ARG(cpu, 6);
  uint32_t flags = COM_ARG(cpu, 7);
  dsbuf_state *b;
  uint32_t n1, n2;
  if (!o || o->kind != COM_KIND_DSBUFFER) {
    DS_RET(cpu, 8, COM_E_POINTER);
    return;
  }
  b = dsb_of(o);
  if (!b->bytes || !b->data) {
    DS_RET(cpu, 8, DSERR_INVALIDPARAM);
    return;
  }
  if (flags & DSBLOCK_ENTIREBUFFER) dwBytes = b->bytes;
  if (flags & DSBLOCK_FROMWRITECURSOR) dwOffset = dsbuf_write_position(b);
  if (dwOffset >= b->bytes) {
    DS_RET(cpu, 8, DSERR_INVALIDPARAM);
    return;
  }
  if (!dwBytes || dwBytes > b->bytes) dwBytes = b->bytes;
  n1 = b->bytes - dwOffset;
  if (n1 > dwBytes) n1 = dwBytes;
  n2 = dwBytes - n1;
  if (pp1) g_st32(cpu, pp1, b->data + dwOffset);
  if (pcb1) g_st32(cpu, pcb1, n1);
  if (pp2) g_st32(cpu, pp2, n2 ? b->data : 0u);
  if (pcb2) g_st32(cpu, pcb2, n2);
  DS_RET(cpu, 8, DS_OK);
}

void win_com32_IDirectSoundBuffer8_Unlock(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  DS_ENTER(cpu);
  com_object *o = com_object_get(cpu, COM_THIS(cpu));
  if (!o || o->kind != COM_KIND_DSBUFFER) {
    DS_RET(cpu, 5, COM_E_POINTER);
    return;
  }
  /* The data is guest memory: the engine already wrote it.  Nothing to copy;
   * the audio backend reads the same bytes. */
  (void)COM_ARG(cpu, 1);
  (void)COM_ARG(cpu, 2);
  (void)COM_ARG(cpu, 3);
  (void)COM_ARG(cpu, 4);
  DS_RET(cpu, 5, DS_OK);
}

void win_com32_IDirectSoundBuffer8_Play(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  DS_ENTER(cpu);
  com_object *o = com_object_get(cpu, COM_THIS(cpu));
  uint32_t flags = COM_ARG(cpu, 3);
  dsbuf_state *b;
  if (!o || o->kind != COM_KIND_DSBUFFER) {
    DS_RET(cpu, 4, COM_E_POINTER);
    return;
  }
  b = dsb_of(o);
  (void)COM_ARG(cpu, 1);
  (void)COM_ARG(cpu, 2);
  b->looping = (flags & DSBPLAY_LOOPING) ? 1u : 0u;
  if (!b->playing) {
    b->playing = 1;
    b->start_ms = (uint32_t)os_tick_ms();
    b->start_offset = b->start_offset % (b->bytes ? b->bytes : 1u);
  }
  if (g_backend && g_backend->play)
    g_backend->play(b->id, (int)b->looping);
  DS_RET(cpu, 4, DS_OK);
}

void win_com32_IDirectSoundBuffer8_SetCurrentPosition(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  DS_ENTER(cpu);
  com_object *o = com_object_get(cpu, COM_THIS(cpu));
  uint32_t pos = COM_ARG(cpu, 1);
  dsbuf_state *b;
  if (!o || o->kind != COM_KIND_DSBUFFER) {
    DS_RET(cpu, 2, COM_E_POINTER);
    return;
  }
  b = dsb_of(o);
  {
    uint32_t block = dsbuf_block(b), total_frames = b->bytes / block;
    if (total_frames) pos = (pos / block % total_frames) * block;
    else pos = 0;
  }
  b->start_offset = pos;
  b->start_ms = (uint32_t)os_tick_ms();
  DS_RET(cpu, 2, DS_OK);
}

void win_com32_IDirectSoundBuffer8_SetFormat(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  DS_ENTER(cpu);
  com_object *o = com_object_get(cpu, COM_THIS(cpu));
  uint32_t p = COM_ARG(cpu, 1);
  dsbuf_state *b;
  if (!o || o->kind != COM_KIND_DSBUFFER) {
    DS_RET(cpu, 2, COM_E_POINTER);
    return;
  }
  b = dsb_of(o);
  if (!p || !g_range(cpu, p, (uint32_t)sizeof b->fmt)) {
    DS_RET(cpu, 2, DSERR_INVALIDPARAM);
    return;
  }
  memcpy(&b->fmt, cpu->mem + p, sizeof b->fmt);
  b->frequency = b->fmt.nSamplesPerSec;
  DS_RET(cpu, 2, DS_OK);
}

void win_com32_IDirectSoundBuffer8_SetVolume(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  DS_ENTER(cpu);
  com_object *o = com_object_get(cpu, COM_THIS(cpu));
  dsbuf_state *b;
  if (!o || o->kind != COM_KIND_DSBUFFER) {
    DS_RET(cpu, 2, COM_E_POINTER);
    return;
  }
  b = dsb_of(o);
  b->volume = (int32_t)COM_ARG(cpu, 1);
  if (g_backend && g_backend->set_volume)
    g_backend->set_volume(b->id, b->volume);
  DS_RET(cpu, 2, DS_OK);
}

void win_com32_IDirectSoundBuffer8_SetPan(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  DS_ENTER(cpu);
  com_object *o = com_object_get(cpu, COM_THIS(cpu));
  if (!o || o->kind != COM_KIND_DSBUFFER) {
    DS_RET(cpu, 2, COM_E_POINTER);
    return;
  }
  dsb_of(o)->pan = (int32_t)COM_ARG(cpu, 1);
  DS_RET(cpu, 2, DS_OK);
}

void win_com32_IDirectSoundBuffer8_SetFrequency(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  DS_ENTER(cpu);
  com_object *o = com_object_get(cpu, COM_THIS(cpu));
  dsbuf_state *b;
  if (!o || o->kind != COM_KIND_DSBUFFER) {
    DS_RET(cpu, 2, COM_E_POINTER);
    return;
  }
  b = dsb_of(o);
  b->frequency = COM_ARG(cpu, 1);
  if (g_backend && g_backend->set_frequency)
    g_backend->set_frequency(b->id, b->frequency);
  DS_RET(cpu, 2, DS_OK);
}

void win_com32_IDirectSoundBuffer8_Stop(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  DS_ENTER(cpu);
  com_object *o = com_object_get(cpu, COM_THIS(cpu));
  dsbuf_state *b;
  if (!o || o->kind != COM_KIND_DSBUFFER) {
    DS_RET(cpu, 1, COM_E_POINTER);
    return;
  }
  b = dsb_of(o);
  b->playing = 0;
  b->start_offset = dsbuf_position(b);
  if (g_backend && g_backend->stop) g_backend->stop(b->id);
  DS_RET(cpu, 1, DS_OK);
}

void win_com32_IDirectSoundBuffer8_GetObjectInPath(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  DS_ENTER(cpu);
  com_guest_note_stub("IDirectSoundBuffer8.GetObjectInPath");
  {
    uint32_t pp = COM_ARG(cpu, 4);
    if (pp) g_st32(cpu, pp, 0);
  }
  (void)COM_ARG(cpu, 1);
  (void)COM_ARG(cpu, 2);
  (void)COM_ARG(cpu, 3);
  DS_RET(cpu, 5, DSERR_OBJECTNOTFOUND);
}

/* ====================================================================== */
/* 8. dsound.dll entry points                                             */
/* ====================================================================== */
static uint32_t dsound_root(cpu_t *cpu) {
  uint32_t addr = make_object(cpu, "IDirectSound8", g_dsound_methods, 11,
                              COM_KIND_DSOUND, 0);
  com_object *o;
  if (!addr) return 0;
  o = com_object_get(cpu, addr);
  memset(ds_of(o), 0, sizeof(ds_state));
  ds_of(o)->speaker_config = 2;        /* DSSPEAKER_STEREO */
  if (g_backend && g_backend->name)
    win32_logf("dsound: DirectSoundCreate -> %s", g_backend->name);
  return addr;
}

/* DirectSoundCreate(LPGUID, LPDIRECTSOUND*, IUnknown*) */
static uint32_t dsound_create(cpu_t *cpu, int nargs, uint32_t ppDS,
                              uint32_t outer) {
  uint32_t obj;
  if (!ppDS) return DSERR_INVALIDPARAM;
  g_st32(cpu, ppDS, 0);
  if (outer) return DSERR_INVALIDPARAM;
  obj = dsound_root(cpu);
  if (!obj) return COM_E_FAIL;
  g_st32(cpu, ppDS, obj);
  (void)nargs;
  return DS_OK;
}

void win_dsound_DirectSoundCreate(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  DS_ENTER(cpu);
  (void)COM_ARG(cpu, 0);               /* device GUID: ignored, default device */
  DS_RET(cpu, 3, dsound_create(cpu, 3, COM_ARG(cpu, 1), COM_ARG(cpu, 2)));
}

/* 1 = report "no driver" so the engine can skip audio instead of failing.
 * The engine's sound system throws if its buffers cannot be set up, and the
 * half-built system then crashes the frame loop. */
#define DSOUND_REFUSE 0

void win_dsound_install_qi_hook(void);

void win_dsound_DirectSoundCreate8(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  win_dsound_install_qi_hook();
  DS_ENTER(cpu);
  (void)COM_ARG(cpu, 0);
  if (win32_dsound_refuse) {
    uint32_t out = COM_ARG(cpu, 2);
    if (out) g_st32(cpu, out, 0);
    win32_logf("DirectSoundCreate8 -> DSERR_NODRIVER (SREC_NO_DSOUND)\n");
    DS_RET(cpu, 3, DSERR_NODRIVER);
    return;
  }
#if DSOUND_REFUSE
  {
    uint32_t out = COM_ARG(cpu, 2);
    if (out) g_st32(cpu, out, 0);
    win32_logf("DirectSoundCreate8 -> DSERR_NODRIVER (audio disabled)");
    DS_RET(cpu, 3, DSERR_NODRIVER);
    return;
  }
#endif
  DS_RET(cpu, 3, dsound_create(cpu, 3, COM_ARG(cpu, 1), COM_ARG(cpu, 2)));
}

void win_dsound_ord_11(cpu_t *cpu) { win_dsound_DirectSoundCreate8(cpu); }
void win_dsound_ord_1(cpu_t *cpu) { win_dsound_DirectSoundCreate(cpu); }

/* The engine has never been seen to enumerate adapters (it passes a NULL
 * device GUID), but the entry point must exist and must not lie: there is no
 * adapter to report, so the callback is never invoked and DS_OK is returned. */
void win_dsound_DirectSoundEnumerateA(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  DS_ENTER(cpu);
  com_guest_note_stub("DirectSoundEnumerateA (no adapters)");
  (void)COM_ARG(cpu, 1);
  DS_RET(cpu, 2, DS_OK);
}

void win_dsound_DirectSoundEnumerateW(cpu_t *cpu) {
  win_dsound_DirectSoundEnumerateA(cpu);
}

void win_dsound_ord_2(cpu_t *cpu) { win_dsound_DirectSoundEnumerateA(cpu); }

/* Capture is not implemented: report "no driver" so the engine disables it. */
void win_dsound_DirectSoundCaptureCreate(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  DS_ENTER(cpu);
  uint32_t pp = COM_ARG(cpu, 1);
  if (pp) g_st32(cpu, pp, 0);
  (void)COM_ARG(cpu, 0);
  (void)COM_ARG(cpu, 2);
  DS_RET(cpu, 3, DSERR_NODRIVER);
}

void win_dsound_DirectSoundCaptureCreate8(cpu_t *cpu) {
  win_dsound_DirectSoundCaptureCreate(cpu);
}

void win_dsound_ord_12(cpu_t *cpu) { win_dsound_DirectSoundCaptureCreate(cpu); }

void win_dsound_DirectSoundCaptureEnumerateA(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  DS_ENTER(cpu);
  com_guest_note_stub("DirectSoundCaptureEnumerateA (no devices)");
  (void)COM_ARG(cpu, 1);
  DS_RET(cpu, 2, DS_OK);
}

void win_dsound_ord_7(cpu_t *cpu) { win_dsound_DirectSoundCaptureEnumerateA(cpu); }
void win_dsound_ord_6(cpu_t *cpu) { win_dsound_DirectSoundCaptureCreate(cpu); }

/* ====================================================================== */
/* 9. IDirectSound3DListener                                              */
/* ====================================================================== */
/* CSystemSound::CreatePrimary ends in MSystem's Make3D (0x10091c80): it does
 *
 *     primary->QueryInterface(IID_IDirectSound3DListener, &buffer->listener)
 *
 * and throws MSnd_DS.cpp:803 ("Create (QueryInterface)") when that fails,
 * which makes the engine terminate its sound thread and leaves the sound
 * system half-built.  A real DirectSound card hands out the listener for a
 * primary buffer created with DSBCAPS_CTRL3D, which is exactly how Enclave
 * creates its primary buffer (dwFlags = 0x11), so the shim must too.
 *
 * MSystem then calls, on the returned interface:
 *   slot 12 (vtable+0x30): SetDopplerFactor(1.0f, DS3D_DEFERRED)  (line 806)
 *   slot 15 (vtable+0x3c): SetRolloffFactor(1.0f, DS3D_DEFERRED)  (line 809)
 * These are the only two listener calls anywhere in MSystem and they do not
 * match the current dsound.h numbering, so g_ds3dlistener_methods follows
 * MSystem rather than the Windows SDK. */

static const com_guid k_iid_ds3dlistener = {
  0x279afa84u, 0x4981u, 0x11ceu,
  { 0xa5, 0x21, 0x00, 0x20, 0xaf, 0x0b, 0xe5, 0x60 }   /* {279AFA84-4981-11CE-A521-0020AF0BE560} */
};

static const com_guid k_iid_ds3dbuffer = {
  0x279afa86u, 0x4981u, 0x11ceu,
  { 0xa5, 0x21, 0x00, 0x20, 0xaf, 0x0b, 0xe5, 0x60 }   /* {279AFA86-4981-11CE-A521-0020AF0BE560} */
};

static const com_guid k_iid_dsbuffer = {
  0x279afa85u, 0x4981u, 0x11ceu,
  { 0xa5, 0x21, 0x00, 0x20, 0xaf, 0x0b, 0xe5, 0x60 }   /* {279AFA85-4981-11CE-A521-0020AF0BE560} */
};

static const com_guid k_iid_dsbuffer8 = {
  0x6825a449u, 0x7524u, 0x4d82u,
  { 0x92, 0x0f, 0x50, 0xe3, 0x6a, 0xb3, 0xab, 0x1e }   /* {6825A449-7524-4D82-920F-50E36AB3AB1E} */
};

typedef struct ds3d_state {
  float distance_factor;
  float doppler_factor;
  float rolloff_factor;
  float position[3];
  float velocity[3];
  float orient_front[3];
  float orient_top[3];
} ds3d_state;
COM_ASSERT_STATE(ds3d_state);

/* IDirectSound3DBuffer state.  The 3D interface is a companion object; it
 * remembers the buffer it came from so releasing either keeps the other's
 * lifetime coherent, like the real DirectSound object. */
typedef struct ds3dbuffer_state {
  float position[3];
  float velocity[3];
  float cone_orientation[3];
  uint32_t inside_cone_angle;
  uint32_t outside_cone_angle;
  int32_t cone_outside_volume;
  float min_distance;
  float max_distance;
  uint32_t mode;
  uint32_t parent;
} ds3dbuffer_state;
COM_ASSERT_STATE(ds3dbuffer_state);

/* DS3DBUFFER, as dsound.h defines it (64 bytes). */
typedef struct ds3dbuffer {
  uint32_t dwSize;
  float vPosition[3];
  float vVelocity[3];
  uint32_t dwInsideConeAngle;
  uint32_t dwOutsideConeAngle;
  float vConeOrientation[3];
  int32_t lConeOutsideVolume;
  float flMinDistance;
  float flMaxDistance;
  uint32_t dwMode;
} ds3dbuffer;

/* DS3DLISTENER, as dsound.h defines it (GetAllParameters/SetAllParameters). */
typedef struct ds3dlistener {
  uint32_t dwSize;
  float flDistanceFactor;
  float flDopplerFactor;
  float flRolloffFactor;
  float vPosition[3];
  float vVelocity[3];
  float vOrientFront[3];
  float vOrientTop[3];
  uint32_t dwApply;
} ds3dlistener;

static ds3d_state *ds3d_of(com_object *o) {
  return (ds3d_state *)com_object_state(o);
}

static ds3d_state *ds3d_this(cpu_t *cpu, uint32_t self) {
  com_object *o = com_object_get(cpu, self);
  if (!o || o->kind != COM_KIND_DS3DLISTENER) return 0;
  return ds3d_of(o);
}

static ds3dbuffer_state *ds3dbuf_of(com_object *o) {
  return (ds3dbuffer_state *)com_object_state(o);
}

static ds3dbuffer_state *ds3dbuf_this(cpu_t *cpu, uint32_t self) {
  com_object *o = com_object_get(cpu, self);
  if (!o || o->kind != COM_KIND_DS3DBUFFER) return 0;
  return ds3dbuf_of(o);
}

static float ds_f32(uint32_t u) { float f; memcpy(&f, &u, sizeof f); return f; }
static uint32_t ds_u32(float f) { uint32_t u; memcpy(&u, &f, sizeof u); return u; }

static int ds_read_vec3(cpu_t *cpu, uint32_t p, float out[3]) {
  if (!p || !g_range(cpu, p, 12u)) return 0;
  memcpy(out, cpu->mem + p, 12u);
  return 1;
}
static void ds_write_vec3(cpu_t *cpu, uint32_t p, const float v[3]) {
  if (p && g_range(cpu, p, 12u)) com_gwrite(cpu, p, v, 12u);
}
static void ds_write_f32(cpu_t *cpu, uint32_t p, float f) {
  if (p && g_range(cpu, p, 4u)) com_gwrite(cpu, p, &f, 4u);
}

static uint32_t ds3d_make_listener(cpu_t *cpu) {
  uint32_t addr = make_object(cpu, "IDirectSound3DListener",
                              g_ds3dlistener_methods, 18,
                              COM_KIND_DS3DLISTENER, 0);
  com_object *o;
  ds3d_state *s;
  if (!addr) return 0;
  o = com_object_get(cpu, addr);
  s = ds3d_of(o);
  memset(s, 0, sizeof *s);
  s->distance_factor = 1.0f;
  s->doppler_factor = 1.0f;
  s->rolloff_factor = 1.0f;
  s->orient_front[2] = 1.0f;      /* DirectSound's defaults: +Z forward, +Y up */
  s->orient_top[1] = 1.0f;
  return addr;
}

static void ds3dbuf_destroy(cpu_t *cpu, com_object *o) {
  ds3dbuffer_state *s = ds3dbuf_of(o);
  if (s->parent) {
    com_object *parent = com_object_get(cpu, s->parent);
    s->parent = 0;
    if (parent) (void)com_release(parent);
  }
}

static uint32_t ds3d_make_buffer(cpu_t *cpu, uint32_t parent) {
  uint32_t addr = make_object(cpu, "IDirectSound3DBuffer8",
                              g_ds3dbuffer_methods, 21,
                              COM_KIND_DS3DBUFFER, 0);
  com_object *o, *p;
  ds3dbuffer_state *s;
  if (!addr) return 0;
  o = com_object_get(cpu, addr);
  s = ds3dbuf_of(o);
  memset(s, 0, sizeof *s);
  s->cone_orientation[2] = 1.0f;
  s->inside_cone_angle = 360u;
  s->outside_cone_angle = 360u;
  s->cone_outside_volume = 0;       /* DSBVOLUME_MAX */
  s->min_distance = 1.0f;
  s->max_distance = 1000000000.0f;
  s->parent = parent;
  p = parent ? com_object_get(cpu, parent) : 0;
  if (p) (void)com_addref(p);
  com_guest_set_destroy_handler("IDirectSound3DBuffer8", ds3dbuf_destroy);
  return addr;
}

static void dsbuf_3d_query_interface(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  uint32_t riid = COM_ARG(cpu, 1);
  uint32_t ppv = COM_ARG(cpu, 2);
  com_guid g;
  com_object *o = com_object_get(cpu, COM_THIS(cpu));
  if (ppv && com_guid_read(cpu, riid, &g)) {
    if (com_guid_equal(&g, &k_iid_ds3dbuffer)) {
      if (!o) {
        g_st32(cpu, ppv, 0);
        WRET(cpu, 3, COM_E_POINTER);
        return;
      }
      com_addref(o);
      g_st32(cpu, ppv, COM_THIS(cpu));
      WRET(cpu, 3, COM_S_OK);
      return;
    }
    if (o && o->kind == COM_KIND_DS3DBUFFER) {
      uint32_t parent = ds3dbuf_of(o)->parent;
      if (parent && (com_guid_equal(&g, &k_iid_dsbuffer) ||
                     com_guid_equal(&g, &k_iid_dsbuffer8))) {
        com_object *p = com_object_get(cpu, parent);
        if (p) {
          com_addref(p);
          g_st32(cpu, ppv, parent);
          WRET(cpu, 3, COM_S_OK);
          return;
        }
      }
    }
  }
  win_com32_IUnknown_QueryInterface(cpu);
}

/* IDirectSoundBuffer8::QueryInterface: add the 3D listener to the answers. */
static void dsbuf_query_interface(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  uint32_t riid = COM_ARG(cpu, 1);
  uint32_t ppv = COM_ARG(cpu, 2);
  com_guid g;
  {
    com_guid q;
    if (com_guid_read(cpu, riid, &q))
      win32_logf("QI on buffer: iid=%08x-%04x-%04x this=%x", (unsigned)q.data1,
                 (unsigned)q.data2, (unsigned)q.data3, (unsigned)COM_THIS(cpu));
    else
      win32_logf("QI on buffer: riid=%x unreadable this=%x", (unsigned)riid,
                 (unsigned)COM_THIS(cpu));
  }
  if (ppv && com_guid_read(cpu, riid, &g) &&
      com_guid_equal(&g, &k_iid_ds3dlistener)) {
    uint32_t l = ds3d_make_listener(cpu);
    win32_logf("QI on buffer: listener IID matched, created %x", (unsigned)l);
    if (!l) {
      g_st32(cpu, ppv, 0);
      WRET(cpu, 3, COM_E_FAIL);
      return;
    }
    g_st32(cpu, ppv, l);
    WRET(cpu, 3, COM_S_OK);
    return;
  }
  if (ppv && com_guid_read(cpu, riid, &g) &&
      com_guid_equal(&g, &k_iid_ds3dbuffer)) {
    uint32_t b = ds3d_make_buffer(cpu, COM_THIS(cpu));
    win32_logf("QI on buffer: 3D buffer IID matched, created %x",
               (unsigned)b);
    if (!b) {
      g_st32(cpu, ppv, 0);
      WRET(cpu, 3, COM_E_FAIL);
      return;
    }
    g_st32(cpu, ppv, b);
    WRET(cpu, 3, COM_S_OK);
    return;
  }
  win_com32_IUnknown_QueryInterface(cpu);   /* the generic IID table */
}

static void ds3d_query_interface(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  uint32_t riid = COM_ARG(cpu, 1);
  uint32_t ppv = COM_ARG(cpu, 2);
  com_guid g;
  com_object *o;
  if (ppv && com_guid_read(cpu, riid, &g) &&
      com_guid_equal(&g, &k_iid_ds3dlistener)) {
    o = com_object_get(cpu, COM_THIS(cpu));
    if (!o) {
      g_st32(cpu, ppv, 0);
      WRET(cpu, 3, COM_E_POINTER);
      return;
    }
    com_addref(o);
    g_st32(cpu, ppv, COM_THIS(cpu));
    WRET(cpu, 3, COM_S_OK);
    return;
  }
  win_com32_IUnknown_QueryInterface(cpu);
}

void win_com32_IDirectSound3DListener_GetAllParameters(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  DS_ENTER(cpu);
  {
    ds3d_state *s = ds3d_this(cpu, COM_THIS(cpu));
    uint32_t p = COM_ARG(cpu, 1);
    ds3dlistener d;
    if (!s) DS_RET(cpu, 2, COM_E_POINTER);
    if (p && g_range(cpu, p, (uint32_t)sizeof d)) {
      memset(&d, 0, sizeof d);
      d.dwSize = (uint32_t)sizeof d;
      d.flDistanceFactor = s->distance_factor;
      d.flDopplerFactor = s->doppler_factor;
      d.flRolloffFactor = s->rolloff_factor;
      memcpy(d.vPosition, s->position, sizeof d.vPosition);
      memcpy(d.vVelocity, s->velocity, sizeof d.vVelocity);
      memcpy(d.vOrientFront, s->orient_front, sizeof d.vOrientFront);
      memcpy(d.vOrientTop, s->orient_top, sizeof d.vOrientTop);
      com_gwrite(cpu, p, &d, (uint32_t)sizeof d);
    }
    DS_RET(cpu, 2, DS_OK);
  }
}

/* Diagnostic: the engine positions the 3D listener at the camera (and the 3D
 * buffers at the sounds' emitters).  Log listener position changes - with
 * W/S/A/D held in-game the camera must move, so this is a direct check that
 * the joined player's input reaches the world (no audio backend needed). */
static void ds3d_log_listener(const ds3d_state *s) {
  static float lx, ly, lz;
  static int have;
  static unsigned n;
  static unsigned calls;
  float dx = s->position[0] - lx, dy = s->position[1] - ly,
        dz = s->position[2] - lz;
  /* cutscene-agent: the 600-event cap was used up in cutcam2, hiding the
   * cutcam3 -> player-camera transition and any post-cutscene movement.
   * Heartbeat proves the setter still runs while the camera is static. */
  calls++;
  if ((calls % 600u) == 0u)
    win32_logf("ds3d-listener-hb: pos=(%d,%d,%d)/100 front=(%d,%d,%d)/100 "
               "calls=%u n=%u",
               (int)(s->position[0] * 100.0f), (int)(s->position[1] * 100.0f),
               (int)(s->position[2] * 100.0f),
               (int)(s->orient_front[0] * 100.0f),
               (int)(s->orient_front[1] * 100.0f),
               (int)(s->orient_front[2] * 100.0f), calls, n);
  if (dx < 0) dx = -dx;
  if (dy < 0) dy = -dy;
  if (dz < 0) dz = -dz;
  if (have && dx < 0.02f && dy < 0.02f && dz < 0.02f) return;
  if (n >= 4000u) return;
  have = 1;
  lx = s->position[0];
  ly = s->position[1];
  lz = s->position[2];
  n++;
  /* win32_logf has a mini formatter (no floats) - print thousandths as ints */
  win32_logf("ds3d-listener: pos=(%d,%d,%d)/100 front=(%d,%d,%d)/100 "
             "n=%u", (int)(lx * 100.0f), (int)(ly * 100.0f),
             (int)(lz * 100.0f), (int)(s->orient_front[0] * 100.0f),
             (int)(s->orient_front[1] * 100.0f),
             (int)(s->orient_front[2] * 100.0f), n);
}

void win_com32_IDirectSound3DListener_SetAllParameters(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  DS_ENTER(cpu);
  {
    ds3d_state *s = ds3d_this(cpu, COM_THIS(cpu));
    uint32_t p = COM_ARG(cpu, 1);
    ds3dlistener d;
    if (s && p && g_range(cpu, p, (uint32_t)sizeof d)) {
      memcpy(&d, cpu->mem + p, sizeof d);
      s->distance_factor = d.flDistanceFactor;
      s->doppler_factor = d.flDopplerFactor;
      s->rolloff_factor = d.flRolloffFactor;
      memcpy(s->position, d.vPosition, sizeof s->position);
      memcpy(s->velocity, d.vVelocity, sizeof s->velocity);
      memcpy(s->orient_front, d.vOrientFront, sizeof s->orient_front);
      memcpy(s->orient_top, d.vOrientTop, sizeof s->orient_top);
      ds3d_log_listener(s);
    }
    (void)COM_ARG(cpu, 2);              /* dwApply: applied immediately */
    DS_RET(cpu, 3, DS_OK);
  }
}

void win_com32_IDirectSound3DListener_GetDistanceFactor(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  DS_ENTER(cpu);
  {
    ds3d_state *s = ds3d_this(cpu, COM_THIS(cpu));
    if (!s) DS_RET(cpu, 2, COM_E_POINTER);
    ds_write_f32(cpu, COM_ARG(cpu, 1), s->distance_factor);
    DS_RET(cpu, 2, DS_OK);
  }
}

void win_com32_IDirectSound3DListener_SetDistanceFactor(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  DS_ENTER(cpu);
  {
    ds3d_state *s = ds3d_this(cpu, COM_THIS(cpu));
    if (s) s->distance_factor = ds_f32(COM_ARG(cpu, 1));
    (void)COM_ARG(cpu, 2);
    DS_RET(cpu, 3, DS_OK);
  }
}

void win_com32_IDirectSound3DListener_GetDopplerFactor(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  DS_ENTER(cpu);
  {
    ds3d_state *s = ds3d_this(cpu, COM_THIS(cpu));
    if (!s) DS_RET(cpu, 2, COM_E_POINTER);
    ds_write_f32(cpu, COM_ARG(cpu, 1), s->doppler_factor);
    DS_RET(cpu, 2, DS_OK);
  }
}

void win_com32_IDirectSound3DListener_SetDopplerFactor(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  DS_ENTER(cpu);
  {
    ds3d_state *s = ds3d_this(cpu, COM_THIS(cpu));
    if (s) s->doppler_factor = ds_f32(COM_ARG(cpu, 1));
    (void)COM_ARG(cpu, 2);
    DS_RET(cpu, 3, DS_OK);
  }
}

void win_com32_IDirectSound3DListener_GetOrientation(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  DS_ENTER(cpu);
  {
    ds3d_state *s = ds3d_this(cpu, COM_THIS(cpu));
    if (!s) DS_RET(cpu, 3, COM_E_POINTER);
    ds_write_vec3(cpu, COM_ARG(cpu, 1), s->orient_front);
    ds_write_vec3(cpu, COM_ARG(cpu, 2), s->orient_top);
    DS_RET(cpu, 3, DS_OK);
  }
}

void win_com32_IDirectSound3DListener_SetOrientation(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  DS_ENTER(cpu);
  {
    ds3d_state *s = ds3d_this(cpu, COM_THIS(cpu));
    if (s) {
      /* D3DVALUE by value: xFront, yFront, zFront, xTop, yTop, zTop, dwApply */
      s->orient_front[0] = ds_f32(COM_ARG(cpu, 1));
      s->orient_front[1] = ds_f32(COM_ARG(cpu, 2));
      s->orient_front[2] = ds_f32(COM_ARG(cpu, 3));
      s->orient_top[0] = ds_f32(COM_ARG(cpu, 4));
      s->orient_top[1] = ds_f32(COM_ARG(cpu, 5));
      s->orient_top[2] = ds_f32(COM_ARG(cpu, 6));
    }
    (void)COM_ARG(cpu, 7);
    DS_RET(cpu, 8, DS_OK);
  }
}

void win_com32_IDirectSound3DListener_GetPosition(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  DS_ENTER(cpu);
  {
    ds3d_state *s = ds3d_this(cpu, COM_THIS(cpu));
    if (!s) DS_RET(cpu, 2, COM_E_POINTER);
    ds_write_vec3(cpu, COM_ARG(cpu, 1), s->position);
    DS_RET(cpu, 2, DS_OK);
  }
}

void win_com32_IDirectSound3DListener_SetPosition(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  DS_ENTER(cpu);
  {
    ds3d_state *s = ds3d_this(cpu, COM_THIS(cpu));
    if (s) {
      /* D3DVALUE x, y, z, DWORD dwApply (all by value) */
      s->position[0] = ds_f32(COM_ARG(cpu, 1));
      s->position[1] = ds_f32(COM_ARG(cpu, 2));
      s->position[2] = ds_f32(COM_ARG(cpu, 3));
      ds3d_log_listener(s);
    }
    (void)COM_ARG(cpu, 4);
    DS_RET(cpu, 5, DS_OK);
  }
}

void win_com32_IDirectSound3DListener_GetRolloffFactor(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  DS_ENTER(cpu);
  {
    ds3d_state *s = ds3d_this(cpu, COM_THIS(cpu));
    if (!s) DS_RET(cpu, 2, COM_E_POINTER);
    ds_write_f32(cpu, COM_ARG(cpu, 1), s->rolloff_factor);
    DS_RET(cpu, 2, DS_OK);
  }
}

void com_guest_dump_objects(const char *why);
void win_com32_IDirectSound3DListener_SetRolloffFactor(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  DS_ENTER(cpu);
  {
    ds3d_state *s = ds3d_this(cpu, COM_THIS(cpu));
    if (s) s->rolloff_factor = ds_f32(COM_ARG(cpu, 1));
    (void)COM_ARG(cpu, 2);
    DS_RET(cpu, 3, DS_OK);
  }
}

void win_com32_IDirectSound3DListener_GetVelocity(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  DS_ENTER(cpu);
  {
    ds3d_state *s = ds3d_this(cpu, COM_THIS(cpu));
    if (!s) DS_RET(cpu, 2, COM_E_POINTER);
    ds_write_vec3(cpu, COM_ARG(cpu, 1), s->velocity);
    DS_RET(cpu, 2, DS_OK);
  }
}

void win_com32_IDirectSound3DListener_SetVelocity(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  DS_ENTER(cpu);
  {
    ds3d_state *s = ds3d_this(cpu, COM_THIS(cpu));
    if (s) {
      /* D3DVALUE x, y, z, DWORD dwApply (all by value) */
      s->velocity[0] = ds_f32(COM_ARG(cpu, 1));
      s->velocity[1] = ds_f32(COM_ARG(cpu, 2));
      s->velocity[2] = ds_f32(COM_ARG(cpu, 3));
    }
    (void)COM_ARG(cpu, 4);
    DS_RET(cpu, 5, DS_OK);
  }
}

void win_com32_IDirectSound3DListener_CommitDeferredSettings(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  DS_ENTER(cpu);
  /* CommitDeferredSettings(this): one pushed dword (this). */
  DS_RET(cpu, 1, DS_OK);
}

/* ====================================================================== */
/* 10. IDirectSound3DBuffer8                                              */
/* ====================================================================== */
/* These follow the DirectX 8 dsound.h order.  The values are kept in the
 * companion object so Get/Set round-trip; the audio bridge does not yet
 * attenuate by them, but the engine's sound setup completes and positions
 * are available to a later spatial mixing pass. */

void win_com32_IDirectSound3DBuffer_GetAllParameters(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  DS_ENTER(cpu);
  {
    ds3dbuffer_state *s = ds3dbuf_this(cpu, COM_THIS(cpu));
    ds3dbuffer d;
    uint32_t p = COM_ARG(cpu, 1);
    if (!s) DS_RET(cpu, 2, COM_E_POINTER);
    memset(&d, 0, sizeof d);
    d.dwSize = (uint32_t)sizeof d;
    memcpy(d.vPosition, s->position, sizeof d.vPosition);
    memcpy(d.vVelocity, s->velocity, sizeof d.vVelocity);
    d.dwInsideConeAngle = s->inside_cone_angle;
    d.dwOutsideConeAngle = s->outside_cone_angle;
    memcpy(d.vConeOrientation, s->cone_orientation, sizeof d.vConeOrientation);
    d.lConeOutsideVolume = s->cone_outside_volume;
    d.flMinDistance = s->min_distance;
    d.flMaxDistance = s->max_distance;
    d.dwMode = s->mode;
    if (p && g_range(cpu, p, (uint32_t)sizeof d))
      com_gwrite(cpu, p, &d, (uint32_t)sizeof d);
    DS_RET(cpu, 2, DS_OK);
  }
}

void win_com32_IDirectSound3DBuffer_GetConeAngles(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  DS_ENTER(cpu);
  {
    ds3dbuffer_state *s = ds3dbuf_this(cpu, COM_THIS(cpu));
    if (!s) DS_RET(cpu, 3, COM_E_POINTER);
    if (COM_ARG(cpu, 1)) g_st32(cpu, COM_ARG(cpu, 1), s->inside_cone_angle);
    if (COM_ARG(cpu, 2)) g_st32(cpu, COM_ARG(cpu, 2), s->outside_cone_angle);
    DS_RET(cpu, 3, DS_OK);
  }
}

void win_com32_IDirectSound3DBuffer_GetConeOrientation(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  DS_ENTER(cpu);
  {
    ds3dbuffer_state *s = ds3dbuf_this(cpu, COM_THIS(cpu));
    if (!s) DS_RET(cpu, 2, COM_E_POINTER);
    ds_write_vec3(cpu, COM_ARG(cpu, 1), s->cone_orientation);
    DS_RET(cpu, 2, DS_OK);
  }
}

void win_com32_IDirectSound3DBuffer_GetConeOutsideVolume(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  DS_ENTER(cpu);
  {
    ds3dbuffer_state *s = ds3dbuf_this(cpu, COM_THIS(cpu));
    if (!s) DS_RET(cpu, 2, COM_E_POINTER);
    if (COM_ARG(cpu, 1)) g_st32(cpu, COM_ARG(cpu, 1),
                                (uint32_t)s->cone_outside_volume);
    DS_RET(cpu, 2, DS_OK);
  }
}

void win_com32_IDirectSound3DBuffer_GetMaxDistance(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  DS_ENTER(cpu);
  {
    ds3dbuffer_state *s = ds3dbuf_this(cpu, COM_THIS(cpu));
    if (!s) DS_RET(cpu, 2, COM_E_POINTER);
    ds_write_f32(cpu, COM_ARG(cpu, 1), s->max_distance);
    DS_RET(cpu, 2, DS_OK);
  }
}

void win_com32_IDirectSound3DBuffer_GetMinDistance(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  DS_ENTER(cpu);
  {
    ds3dbuffer_state *s = ds3dbuf_this(cpu, COM_THIS(cpu));
    if (!s) DS_RET(cpu, 2, COM_E_POINTER);
    ds_write_f32(cpu, COM_ARG(cpu, 1), s->min_distance);
    DS_RET(cpu, 2, DS_OK);
  }
}

void win_com32_IDirectSound3DBuffer_GetMode(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  DS_ENTER(cpu);
  {
    ds3dbuffer_state *s = ds3dbuf_this(cpu, COM_THIS(cpu));
    if (!s) DS_RET(cpu, 2, COM_E_POINTER);
    if (COM_ARG(cpu, 1)) g_st32(cpu, COM_ARG(cpu, 1), s->mode);
    DS_RET(cpu, 2, DS_OK);
  }
}

void win_com32_IDirectSound3DBuffer_GetPosition(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  DS_ENTER(cpu);
  {
    ds3dbuffer_state *s = ds3dbuf_this(cpu, COM_THIS(cpu));
    if (!s) DS_RET(cpu, 2, COM_E_POINTER);
    ds_write_vec3(cpu, COM_ARG(cpu, 1), s->position);
    DS_RET(cpu, 2, DS_OK);
  }
}

void win_com32_IDirectSound3DBuffer_GetVelocity(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  DS_ENTER(cpu);
  {
    ds3dbuffer_state *s = ds3dbuf_this(cpu, COM_THIS(cpu));
    if (!s) DS_RET(cpu, 2, COM_E_POINTER);
    ds_write_vec3(cpu, COM_ARG(cpu, 1), s->velocity);
    DS_RET(cpu, 2, DS_OK);
  }
}

void win_com32_IDirectSound3DBuffer_SetAllParameters(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  DS_ENTER(cpu);
  {
    ds3dbuffer_state *s = ds3dbuf_this(cpu, COM_THIS(cpu));
    ds3dbuffer d;
    uint32_t p = COM_ARG(cpu, 1);
    if (s && p && g_range(cpu, p, (uint32_t)sizeof d)) {
      memcpy(&d, cpu->mem + p, sizeof d);
      memcpy(s->position, d.vPosition, sizeof s->position);
      memcpy(s->velocity, d.vVelocity, sizeof s->velocity);
      s->inside_cone_angle = d.dwInsideConeAngle;
      s->outside_cone_angle = d.dwOutsideConeAngle;
      memcpy(s->cone_orientation, d.vConeOrientation,
             sizeof s->cone_orientation);
      s->cone_outside_volume = d.lConeOutsideVolume;
      s->min_distance = d.flMinDistance;
      s->max_distance = d.flMaxDistance;
      s->mode = d.dwMode;
    }
    (void)COM_ARG(cpu, 2);
    DS_RET(cpu, 3, DS_OK);
  }
}

void win_com32_IDirectSound3DBuffer_SetConeAngles(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  DS_ENTER(cpu);
  {
    ds3dbuffer_state *s = ds3dbuf_this(cpu, COM_THIS(cpu));
    if (s) {
      s->inside_cone_angle = COM_ARG(cpu, 1);
      s->outside_cone_angle = COM_ARG(cpu, 2);
    }
    (void)COM_ARG(cpu, 3);
    DS_RET(cpu, 4, DS_OK);
  }
}

void win_com32_IDirectSound3DBuffer_SetConeOrientation(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  DS_ENTER(cpu);
  {
    ds3dbuffer_state *s = ds3dbuf_this(cpu, COM_THIS(cpu));
    if (s) {
      s->cone_orientation[0] = ds_f32(COM_ARG(cpu, 1));
      s->cone_orientation[1] = ds_f32(COM_ARG(cpu, 2));
      s->cone_orientation[2] = ds_f32(COM_ARG(cpu, 3));
    }
    (void)COM_ARG(cpu, 4);
    DS_RET(cpu, 5, DS_OK);
  }
}

void win_com32_IDirectSound3DBuffer_SetConeOutsideVolume(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  DS_ENTER(cpu);
  {
    ds3dbuffer_state *s = ds3dbuf_this(cpu, COM_THIS(cpu));
    if (s) s->cone_outside_volume = (int32_t)COM_ARG(cpu, 1);
    (void)COM_ARG(cpu, 2);
    DS_RET(cpu, 3, DS_OK);
  }
}

void win_com32_IDirectSound3DBuffer_SetMaxDistance(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  DS_ENTER(cpu);
  {
    ds3dbuffer_state *s = ds3dbuf_this(cpu, COM_THIS(cpu));
    if (s) s->max_distance = ds_f32(COM_ARG(cpu, 1));
    (void)COM_ARG(cpu, 2);
    DS_RET(cpu, 3, DS_OK);
  }
}

void win_com32_IDirectSound3DBuffer_SetMinDistance(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  DS_ENTER(cpu);
  {
    ds3dbuffer_state *s = ds3dbuf_this(cpu, COM_THIS(cpu));
    if (s) s->min_distance = ds_f32(COM_ARG(cpu, 1));
    (void)COM_ARG(cpu, 2);
    DS_RET(cpu, 3, DS_OK);
  }
}

void win_com32_IDirectSound3DBuffer_SetMode(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  DS_ENTER(cpu);
  {
    ds3dbuffer_state *s = ds3dbuf_this(cpu, COM_THIS(cpu));
    if (s) s->mode = COM_ARG(cpu, 1);
    (void)COM_ARG(cpu, 2);
    DS_RET(cpu, 3, DS_OK);
  }
}

void win_com32_IDirectSound3DBuffer_SetPosition(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  DS_ENTER(cpu);
  {
    ds3dbuffer_state *s = ds3dbuf_this(cpu, COM_THIS(cpu));
    if (s) {
      s->position[0] = ds_f32(COM_ARG(cpu, 1));
      s->position[1] = ds_f32(COM_ARG(cpu, 2));
      s->position[2] = ds_f32(COM_ARG(cpu, 3));
    }
    (void)COM_ARG(cpu, 4);
    DS_RET(cpu, 5, DS_OK);
  }
}

void win_com32_IDirectSound3DBuffer_SetVelocity(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  DS_ENTER(cpu);
  {
    ds3dbuffer_state *s = ds3dbuf_this(cpu, COM_THIS(cpu));
    if (s) {
      s->velocity[0] = ds_f32(COM_ARG(cpu, 1));
      s->velocity[1] = ds_f32(COM_ARG(cpu, 2));
      s->velocity[2] = ds_f32(COM_ARG(cpu, 3));
    }
    (void)COM_ARG(cpu, 4);
    DS_RET(cpu, 5, DS_OK);
  }
}
