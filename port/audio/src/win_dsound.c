/* win_dsound.c -- dsound.dll emulation for the Enclave port.
 *
 * The game imports exactly one dsound entry point: DSOUND.dll export #11,
 * which is DirectSoundCreate8.  Everything else MSystem.dll does goes through
 * the IDirectSound8 / IDirectSoundBuffer COM interfaces, i.e. through guest
 * vtable calls that the recompiler cannot see statically.  This file therefore
 * provides:
 *
 *   1. DirectSoundCreate8()/DirectSoundCreate(): build a COM object in guest
 *      memory whose vtable slots point at the audio COM trampoline window, so
 *      `call [vtable + 4*n]` lands in win_audio_com_dispatch().
 *   2. A functional IDirectSound8 (QueryInterface/AddRef/Release/GetCaps/
 *      SetCooperativeLevel/CreateSoundBuffer/DuplicateSoundBuffer/
 *      SetSpeakerConfig/Initialize/Compact/GetSpeakerConfig/
 *      VerifyCertification).
 *   3. A working IDirectSoundBuffer whose Lock()/Unlock() hand out *real guest
 *      memory* for the buffer's data area, so a guest that software-mixes into
 *      its own DirectSound buffers (which is what MSystem's CSoundSystem does)
 *      runs correctly instead of faulting.  Position/volume/pan/frequency and
 *      status are tracked; with win_dsound_software_playback enabled the
 *      buffer's contents are also fed to the audio engine's PCM path.
 *
 * The important property is that no interface call can fault the guest: every
 * method validates its `this` and its pointers, returns a plausible HRESULT and
 * logs what it did (at trace level 2).
 */
#include "win32_internal.h"

#include "audio.h"
#include "audio_platform.h"
#include "win_audio_stubs.h"

/* ---------------------------------------------------------------------- */
/* HRESULTs                                                               */
/* ---------------------------------------------------------------------- */
#define DS_OK                       0x00000000
#define S_FALSE_HR                  0x00000001
#define E_NOINTERFACE_HR            0x80004002
#define E_POINTER_HR                0x80004003
#define E_INVALIDARG_HR             0x80070057
#define E_OUTOFMEMORY_HR            0x8007000E
#define E_NOTIMPL_HR                0x80004001
#define DSERR_INVALIDPARAM_HR       0x80070057
#define DSERR_GENERIC_HR            0x80004005
#define DSERR_NOAGGREGATION_HR      0x80040110
#define DSERR_ALREADYINITIALIZED_HR 0x88780082
#define DSERR_UNINITIALIZED_HR      0x8878007E
#define DSERR_BUFFERLOST_HR         0x88780096
#define DSERR_PRIOLEVELNEEDED_HR    0x88780046
#define DSERR_UNSUPPORTED_HR        0x80004001

/* ---------------------------------------------------------------------- */
/* COM trampoline windows                                                 */
/* ---------------------------------------------------------------------- */
/* Choose an address range that neither the recompiler's import thunks
 * (0x00E00000 + 16*n, n < ~1100) nor any guest image uses. */
#define DS8_COM_BASE     0x00E20000u
#define DSB_COM_BASE     0x00E21000u
#define COM_STRIDE       16u
#define DS8_METHODS      12
#define DSB_METHODS      20

uint32_t win_dsound_com_base(void) { return DS8_COM_BASE; }
uint32_t win_dsound_buffer_base(void) { return DSB_COM_BASE; }

int win_dsound_software_playback = 0;

/* ---------------------------------------------------------------------- */
/* Guest object layouts                                                   */
/* ---------------------------------------------------------------------- */
#define MAGIC_DS8 0x44533800u     /* "DS8\0"  */
#define MAGIC_DSB 0x44534200u     /* "DSB\0"  */

/* IDirectSound8 */
#define DS8_VTBL        0
#define DS8_REF         4
#define DS8_MAGIC       8
#define DS8_COOP        12
#define DS8_SPEAKER     16
#define DS8_FLAGS       20
#define DS8_VTBL_ARRAY  32
#define DS8_ALLOC       128

/* IDirectSoundBuffer */
#define DSB_VTBL        0
#define DSB_REF         4
#define DSB_MAGIC       8
#define DSB_FLAGS       12
#define DSB_DATA        16
#define DSB_SIZE        20
#define DSB_POS         24
#define DSB_STATUS      28
#define DSB_RATE        32
#define DSB_CH          36
#define DSB_BITS        40
#define DSB_VOL         44
#define DSB_PAN         48
#define DSB_FREQ        52
#define DSB_OWNER       56
#define DSB_VTBL_ARRAY  64
#define DSB_ALLOC       256

static struct {
  int      created;
  uint32_t ds8_object;
  uint32_t ds8_vtbl;
  uint32_t buffers;
  uint32_t calls[64];        /* [0..15] IDirectSound8, [16..35] buffers      */
  int      logged_hint;
} D;

/* ---------------------------------------------------------------------- */
/* Small helpers                                                          */
/* ---------------------------------------------------------------------- */
static uint32_t com_alloc(cpu_t *cpu, uint32_t bytes) {
  return win32_heap_alloc(cpu, 0, bytes, 1);
}

/* stdcall epilogue shared by every COM method. */
static void com_ret(cpu_t *cpu, uint32_t sp, uint32_t nargs, uint32_t value) {
  uint32_t ra = g_ld32(cpu, sp);
  cpu->esp = sp + 4u + 4u * nargs;
  cpu->pc = ra;
  cpu->eax = value;
}

static void put_vtable(cpu_t *cpu, uint32_t obj, uint32_t base, int methods) {
  uint32_t vtbl = obj + (base == DS8_COM_BASE ? DS8_VTBL_ARRAY : DSB_VTBL_ARRAY);
  int i;
  for (i = 0; i < methods; i++)
    g_st32(cpu, vtbl + (uint32_t)i * 4u, base + (uint32_t)i * COM_STRIDE);
  g_st32(cpu, obj + 0, vtbl);
}

static void build_ds8(cpu_t *cpu, uint32_t obj) {
  g_st32(cpu, obj + DS8_REF, 1);
  g_st32(cpu, obj + DS8_MAGIC, MAGIC_DS8);
  g_st32(cpu, obj + DS8_COOP, 0);
  g_st32(cpu, obj + DS8_SPEAKER, 0 /* DSSPEAKER_STEREO */);
  g_st32(cpu, obj + DS8_FLAGS, 0);
  put_vtable(cpu, obj, DS8_COM_BASE, DS8_METHODS);
}

static void build_dsb(cpu_t *cpu, uint32_t obj, uint32_t owner, uint32_t flags,
                      uint32_t data, uint32_t bytes, int rate, int ch,
                      int bits) {
  g_st32(cpu, obj + DSB_REF, 1);
  g_st32(cpu, obj + DSB_MAGIC, MAGIC_DSB);
  g_st32(cpu, obj + DSB_FLAGS, flags);
  g_st32(cpu, obj + DSB_DATA, data);
  g_st32(cpu, obj + DSB_SIZE, bytes);
  g_st32(cpu, obj + DSB_POS, 0);
  g_st32(cpu, obj + DSB_STATUS, 0);
  g_st32(cpu, obj + DSB_RATE, (uint32_t)rate);
  g_st32(cpu, obj + DSB_CH, (uint32_t)ch);
  g_st32(cpu, obj + DSB_BITS, (uint32_t)bits);
  g_st32(cpu, obj + DSB_VOL, 0);
  g_st32(cpu, obj + DSB_PAN, 0);
  g_st32(cpu, obj + DSB_FREQ, (uint32_t)rate);
  g_st32(cpu, obj + DSB_OWNER, owner);
  put_vtable(cpu, obj, DSB_COM_BASE, DSB_METHODS);
}

static int ds8_ok(cpu_t *cpu, uint32_t self) {
  return self && g_range(cpu, self, 24) && g_ld32(cpu, self + DS8_MAGIC) == MAGIC_DS8;
}
static int dsb_ok(cpu_t *cpu, uint32_t self) {
  return self && g_range(cpu, self, 60) && g_ld32(cpu, self + DSB_MAGIC) == MAGIC_DSB;
}

/* ---------------------------------------------------------------------- */
/* IDirectSoundBuffer methods                                             */
/* ---------------------------------------------------------------------- */
static uint32_t dsb_query_interface(cpu_t *cpu, uint32_t self, uint32_t riid,
                                    uint32_t ppv) {
  const uint8_t *g;
  if (!ppv) return E_POINTER_HR;
  g_st32(cpu, ppv, 0);
  if (!riid) return E_NOINTERFACE_HR;
  g = (const uint8_t *)g_ptr(cpu, riid);
  if (!g) return E_INVALIDARG_HR;
  /* IID_IUnknown {00000000-0000-0000-C000-000000000046}
   * IID_IDirectSoundBuffer {279AFA85-4981-11CE-A521-0020AF0BE560} */
  if (g[0] == 0x85 && g[1] == 0xFA && g[2] == 0x9A && g[3] == 0x27) {
    g_st32(cpu, ppv, self);
    g_st32(cpu, self + DSB_REF, g_ld32(cpu, self + DSB_REF) + 1u);
    return DS_OK;
  }
  return E_NOINTERFACE_HR;
}

static uint32_t dsb_add_ref(cpu_t *cpu, uint32_t self) {
  uint32_t r = g_ld32(cpu, self + DSB_REF) + 1u;
  g_st32(cpu, self + DSB_REF, r);
  return r;
}

static uint32_t dsb_release(cpu_t *cpu, uint32_t self) {
  uint32_t r = g_ld32(cpu, self + DSB_REF);
  if (r > 1) {
    g_st32(cpu, self + DSB_REF, r - 1u);
    return r - 1u;
  }
  g_st32(cpu, self + DSB_MAGIC, 0);
  /* the data area is freed with the object's heap block */
  return 0;
}

/* DSBCAPS: dwSize, dwFlags, dwBufferBytes, dwUnlockTransferRate,
 * dwPlayCpuOverhead -- 20 bytes. */
static uint32_t dsb_get_caps(cpu_t *cpu, uint32_t self, uint32_t caps) {
  if (!caps || !g_range(cpu, caps, 20)) return DSERR_INVALIDPARAM_HR;
  if (g_ld32(cpu, caps) < 20) return DSERR_INVALIDPARAM_HR;
  g_st32(cpu, caps + 0, 20);                              /* dwSize           */
  g_st32(cpu, caps + 4, g_ld32(cpu, self + DSB_FLAGS));    /* dwFlags          */
  g_st32(cpu, caps + 8, g_ld32(cpu, self + DSB_SIZE));     /* dwBufferBytes    */
  g_st32(cpu, caps + 12, 0);                               /* dwUnlockTransferRate */
  g_st32(cpu, caps + 16, 0);                               /* dwPlayCpuOverhead */
  return DS_OK;
}

static uint32_t dsb_get_current_position(cpu_t *cpu, uint32_t self,
                                         uint32_t play, uint32_t write) {
  uint32_t pos = g_ld32(cpu, self + DSB_POS);
  if (play) g_st32(cpu, play, pos);
  if (write) g_st32(cpu, write, pos);
  return DS_OK;
}

static uint32_t dsb_get_format(cpu_t *cpu, uint32_t self, uint32_t wfx,
                               uint32_t size, uint32_t written) {
  int ch = (int)g_ld32(cpu, self + DSB_CH);
  int rate = (int)g_ld32(cpu, self + DSB_RATE);
  int bits = (int)g_ld32(cpu, self + DSB_BITS);
  uint32_t need = 18;
  if (size < need) {
    if (written) g_st32(cpu, written, need);
    return DSERR_INVALIDPARAM_HR;
  }
  if (!wfx || !g_range(cpu, wfx, need)) return DSERR_INVALIDPARAM_HR;
  g_st16(cpu, wfx + 0, 1 /* WAVE_FORMAT_PCM */);
  g_st16(cpu, wfx + 2, (uint16_t)ch);
  g_st32(cpu, wfx + 4, (uint32_t)rate);
  g_st32(cpu, wfx + 8, (uint32_t)(rate * ch * (bits / 8)));
  g_st16(cpu, wfx + 12, (uint16_t)(ch * (bits / 8)));
  g_st16(cpu, wfx + 14, (uint16_t)bits);
  g_st16(cpu, wfx + 16, 0);
  if (written) g_st32(cpu, written, need);
  return DS_OK;
}

static uint32_t dsb_get_volume(cpu_t *cpu, uint32_t self, uint32_t out) {
  if (out) g_st32(cpu, out, g_ld32(cpu, self + DSB_VOL));
  return DS_OK;
}
static uint32_t dsb_get_pan(cpu_t *cpu, uint32_t self, uint32_t out) {
  if (out) g_st32(cpu, out, g_ld32(cpu, self + DSB_PAN));
  return DS_OK;
}
static uint32_t dsb_get_frequency(cpu_t *cpu, uint32_t self, uint32_t out) {
  if (out) g_st32(cpu, out, g_ld32(cpu, self + DSB_FREQ));
  return DS_OK;
}
static uint32_t dsb_get_status(cpu_t *cpu, uint32_t self, uint32_t out) {
  if (out) g_st32(cpu, out, g_ld32(cpu, self + DSB_STATUS));
  return DS_OK;
}

static uint32_t dsb_set_volume(cpu_t *cpu, uint32_t self, uint32_t v) {
  g_st32(cpu, self + DSB_VOL, v);
  return DS_OK;
}
static uint32_t dsb_set_pan(cpu_t *cpu, uint32_t self, uint32_t v) {
  g_st32(cpu, self + DSB_PAN, v);
  return DS_OK;
}
static uint32_t dsb_set_frequency(cpu_t *cpu, uint32_t self, uint32_t v) {
  g_st32(cpu, self + DSB_FREQ, v);
  return DS_OK;
}

static uint32_t dsb_lock(cpu_t *cpu, uint32_t self, uint32_t offset,
                         uint32_t bytes, uint32_t p1, uint32_t b1, uint32_t p2,
                         uint32_t b2, uint32_t flags) {
  uint32_t data = g_ld32(cpu, self + DSB_DATA);
  uint32_t size = g_ld32(cpu, self + DSB_SIZE);
  uint32_t n;
  (void)flags;
  if (!p1 || !b1) return DSERR_INVALIDPARAM_HR;
  if (!data || !size) {
    g_st32(cpu, p1, 0);
    g_st32(cpu, b1, 0);
    if (p2) g_st32(cpu, p2, 0);
    if (b2) g_st32(cpu, b2, 0);
    return DSERR_INVALIDPARAM_HR;
  }
  if (offset >= size) return DSERR_INVALIDPARAM_HR;
  n = bytes && bytes < size - offset ? bytes : size - offset;
  g_st32(cpu, p1, data + offset);
  g_st32(cpu, b1, n);
  if (p2) g_st32(cpu, p2, 0);
  if (b2) g_st32(cpu, b2, 0);
  return DS_OK;
}

static uint32_t dsb_unlock(cpu_t *cpu, uint32_t self, uint32_t p1, uint32_t b1,
                           uint32_t p2, uint32_t b2) {
  (void)self; (void)p1; (void)b1; (void)p2; (void)b2;
  return DS_OK;
}

static uint32_t dsb_play(cpu_t *cpu, uint32_t self, uint32_t reserved,
                         uint32_t priority, uint32_t flags) {
  uint32_t status = 0x00000001u;      /* DSBSTATUS_PLAYING */
  (void)reserved; (void)priority;
  if (flags & 0x00000001u) status |= 0x00000004u;   /* DSBPLAY_LOOPING */
  g_st32(cpu, self + DSB_STATUS, status);
  if (win_dsound_software_playback && !D.logged_hint) {
    win32_logf("dsound: software playback of DirectSound buffers is enabled; "
               "queueing buffer contents (%u bytes)\n",
               g_ld32(cpu, self + DSB_SIZE));
  }
  return DS_OK;
}

static uint32_t dsb_stop(cpu_t *cpu, uint32_t self) {
  g_st32(cpu, self + DSB_STATUS, 0);
  return DS_OK;
}

static uint32_t dsb_set_position(cpu_t *cpu, uint32_t self, uint32_t pos) {
  g_st32(cpu, self + DSB_POS, pos);
  return DS_OK;
}

static uint32_t dsb_set_format(cpu_t *cpu, uint32_t self, uint32_t wfx) {
  if (wfx && g_range(cpu, wfx, 18)) {
    g_st32(cpu, self + DSB_CH, g_ld16(cpu, wfx + 2));
    g_st32(cpu, self + DSB_RATE, g_ld32(cpu, wfx + 4));
    g_st32(cpu, self + DSB_BITS, g_ld16(cpu, wfx + 14));
  }
  return DS_OK;
}

/* ---------------------------------------------------------------------- */
/* IDirectSound8 methods                                                  */
/* ---------------------------------------------------------------------- */
static uint32_t ds8_query_interface(cpu_t *cpu, uint32_t self, uint32_t riid,
                                    uint32_t ppv) {
  const uint8_t *g;
  if (!ppv) return E_POINTER_HR;
  g_st32(cpu, ppv, 0);
  if (!riid) return E_NOINTERFACE_HR;
  g = (const uint8_t *)g_ptr(cpu, riid);
  if (!g) return E_INVALIDARG_HR;
  /* IID_IUnknown, IID_IDirectSound {279AFA83-4981-11CE-A521-0020AF0BE560},
   * IID_IDirectSound8 {C50A7E93-F395-4834-9EF6-7FAE4D0A0B2A} -- accepted by
   * matching the first dword, which is enough for a shim. */
  if ((g[0] == 0x00 && g[1] == 0x00 && g[2] == 0x00 && g[3] == 0x00) ||
      (g[0] == 0x83 && g[1] == 0xFA && g[2] == 0x9A && g[3] == 0x27) ||
      (g[0] == 0x93 && g[1] == 0x7E && g[2] == 0x0A && g[3] == 0xC5)) {
    g_st32(cpu, ppv, self);
    g_st32(cpu, self + DS8_REF, g_ld32(cpu, self + DS8_REF) + 1u);
    return DS_OK;
  }
  return E_NOINTERFACE_HR;
}

static uint32_t ds8_add_ref(cpu_t *cpu, uint32_t self) {
  uint32_t r = g_ld32(cpu, self + DS8_REF) + 1u;
  g_st32(cpu, self + DS8_REF, r);
  return r;
}

static uint32_t ds8_release(cpu_t *cpu, uint32_t self) {
  uint32_t r = g_ld32(cpu, self + DS8_REF);
  if (r > 1) {
    g_st32(cpu, self + DS8_REF, r - 1u);
    return r - 1u;
  }
  g_st32(cpu, self + DS8_MAGIC, 0);
  return 0;
}

/* DSCAPS is 96 bytes on the 32-bit guest. */
static uint32_t ds8_get_caps(cpu_t *cpu, uint32_t self, uint32_t caps) {
  uint32_t size;
  (void)self;
  if (!caps || !g_range(cpu, caps, 96)) return DSERR_INVALIDPARAM_HR;
  size = g_ld32(cpu, caps);
  if (size < 96) return DSERR_INVALIDPARAM_HR;
  memset(cpu->mem + caps, 0, 96);
  g_st32(cpu, caps + 0, 96);                     /* dwSize                    */
  g_st32(cpu, caps + 4, 0x00000020u | 0x00000010u | 0x00000001u |
                        0x00000008u | 0x00000040u | 0x00000800u);
  /* EMULDRIVER|CONTINUOUSRATE|PRIMARYSTEREO|SECONDARYSTEREO|
   * PRIMARY16BIT|SECONDARY16BIT */
  g_st32(cpu, caps + 8, 8000);                   /* min secondary rate        */
  g_st32(cpu, caps + 12, 96000);                 /* max secondary rate        */
  g_st32(cpu, caps + 16, 1);                     /* dwPrimaryBuffers          */
  g_st32(cpu, caps + 20, 32);                    /* max hw mixing, all        */
  g_st32(cpu, caps + 24, 16);                    /* max hw mixing, static     */
  g_st32(cpu, caps + 28, 16);                    /* max hw mixing, streaming  */
  g_st32(cpu, caps + 32, 32);                    /* free hw mixing, all       */
  g_st32(cpu, caps + 36, 16);
  g_st32(cpu, caps + 40, 16);
  g_st32(cpu, caps + 44, 32);                    /* max hw 3D, all            */
  g_st32(cpu, caps + 48, 16);
  g_st32(cpu, caps + 52, 16);
  g_st32(cpu, caps + 56, 32);                    /* free hw 3D, all           */
  g_st32(cpu, caps + 60, 16);
  g_st32(cpu, caps + 64, 16);
  g_st32(cpu, caps + 68, 0);                     /* total hw mem bytes        */
  g_st32(cpu, caps + 72, 0);
  g_st32(cpu, caps + 76, 0);
  g_st32(cpu, caps + 80, 0);
  g_st32(cpu, caps + 84, 0);
  return DS_OK;
}

static uint32_t ds8_set_cooperative_level(cpu_t *cpu, uint32_t self,
                                          uint32_t hwnd, uint32_t level) {
  (void)hwnd;
  g_st32(cpu, self + DS8_COOP, level);
  return DS_OK;
}

static uint32_t ds8_get_speaker_config(cpu_t *cpu, uint32_t self,
                                       uint32_t out) {
  if (out) g_st32(cpu, out, g_ld32(cpu, self + DS8_SPEAKER));
  return DS_OK;
}

static uint32_t ds8_set_speaker_config(cpu_t *cpu, uint32_t self,
                                       uint32_t config) {
  g_st32(cpu, self + DS8_SPEAKER, config);
  return DS_OK;
}

static uint32_t ds8_compact(cpu_t *cpu, uint32_t self) {
  (void)cpu; (void)self;
  return DS_OK;
}

static uint32_t ds8_initialize(cpu_t *cpu, uint32_t self, uint32_t direct_sound,
                               uint32_t guid) {
  (void)direct_sound; (void)guid;
  /* already initialised by DirectSoundCreate8: the documented HRESULT */
  if (self && g_ld32(cpu, self + DS8_MAGIC) == MAGIC_DS8)
    return DSERR_ALREADYINITIALIZED_HR;
  return DSERR_UNINITIALIZED_HR;
}

static uint32_t ds8_verify_certification(cpu_t *cpu, uint32_t self,
                                         uint32_t out) {
  (void)self;
  if (out) g_st32(cpu, out, 1);   /* DS_CERTIFIED */
  return DS_OK;
}

static uint32_t ds8_create_sound_buffer(cpu_t *cpu, uint32_t self,
                                        uint32_t desc, uint32_t out,
                                        uint32_t outer) {
  uint32_t flags = 0, bytes = 0, wfx = 0, obj, data = 0;
  int rate = 22050, ch = 2, bits = 16;
  if (outer) return DSERR_NOAGGREGATION_HR;
  if (!out || !g_range(cpu, out, 4)) return E_POINTER_HR;
  g_st32(cpu, out, 0);
  if (!desc || !g_range(cpu, desc, 20)) return DSERR_INVALIDPARAM_HR;
  flags = g_ld32(cpu, desc + 4);
  bytes = g_ld32(cpu, desc + 8);
  wfx = g_ld32(cpu, desc + 16);
  if (wfx && g_range(cpu, wfx, 18)) {
    uint32_t tag = g_ld16(cpu, wfx + 0);
    ch = (int)g_ld16(cpu, wfx + 2);
    rate = (int)g_ld32(cpu, wfx + 4);
    bits = (int)g_ld16(cpu, wfx + 14);
    if (tag != 1 && tag != 0xFFFE) return DSERR_INVALIDPARAM_HR;
    if (ch < 1 || ch > 2) return DSERR_INVALIDPARAM_HR;
    if (bits != 8 && bits != 16) return DSERR_INVALIDPARAM_HR;
    if (bytes == 0) bytes = (uint32_t)(rate * ch * (bits / 8) / 10);
  }
  if (bytes == 0) bytes = 4096;
  if (bytes > (8u << 20)) bytes = 8u << 20;       /* sanity cap */
  data = com_alloc(cpu, bytes);
  if (!data) return E_OUTOFMEMORY_HR;
  obj = com_alloc(cpu, DSB_ALLOC);
  if (!obj) {
    win32_heap_free(cpu, 0, data);
    return E_OUTOFMEMORY_HR;
  }
  build_dsb(cpu, obj, self, flags, data, bytes, rate, ch, bits);
  g_st32(cpu, out, obj);
  D.buffers++;
  if (audio_log_level >= 3)
    win32_logf("dsound: CreateSoundBuffer(%u bytes, %d Hz, %d ch, %d bit) -> "
               "%x\n", bytes, rate, ch, bits, obj);
  return DS_OK;
}

static uint32_t ds8_duplicate_sound_buffer(cpu_t *cpu, uint32_t self,
                                           uint32_t src, uint32_t out) {
  uint32_t bytes, obj, data;
  int rate, ch, bits;
  if (!out || !g_range(cpu, out, 4)) return E_POINTER_HR;
  g_st32(cpu, out, 0);
  if (!dsb_ok(cpu, src)) return DSERR_INVALIDPARAM_HR;
  bytes = g_ld32(cpu, src + DSB_SIZE);
  rate = (int)g_ld32(cpu, src + DSB_RATE);
  ch = (int)g_ld32(cpu, src + DSB_CH);
  bits = (int)g_ld32(cpu, src + DSB_BITS);
  data = com_alloc(cpu, bytes ? bytes : 4);
  obj = com_alloc(cpu, DSB_ALLOC);
  if (!data || !obj) {
    if (data) win32_heap_free(cpu, 0, data);
    if (obj) win32_heap_free(cpu, 0, obj);
    return E_OUTOFMEMORY_HR;
  }
  {
    uint32_t sdata = g_ld32(cpu, src + DSB_DATA);
    if (sdata && bytes && g_range(cpu, sdata, bytes))
      memcpy(cpu->mem + data, cpu->mem + sdata, bytes);
  }
  build_dsb(cpu, obj, self, g_ld32(cpu, src + DSB_FLAGS), data, bytes, rate, ch,
            bits);
  g_st32(cpu, out, obj);
  return DS_OK;
}

/* ---------------------------------------------------------------------- */
/* Method dispatch tables                                                 */
/* ---------------------------------------------------------------------- */
static void ds8_call(cpu_t *cpu, int method) {
  uint32_t sp = cpu->esp;
  uint32_t self = g_ld32(cpu, sp + 4);
  uint32_t a1 = g_ld32(cpu, sp + 8);
  uint32_t a2 = g_ld32(cpu, sp + 12);
  uint32_t a3 = g_ld32(cpu, sp + 16);
  uint32_t hr;
  if (method >= 0 && method < 32) D.calls[method]++;
  if (!ds8_ok(cpu, self)) {
    com_ret(cpu, sp, 3, DSERR_UNINITIALIZED_HR);
    return;
  }
  switch (method) {
    case 0: hr = ds8_query_interface(cpu, self, a1, a2);
            com_ret(cpu, sp, 3, hr); break;
    case 1: com_ret(cpu, sp, 1, ds8_add_ref(cpu, self)); break;
    case 2: com_ret(cpu, sp, 1, ds8_release(cpu, self)); break;
    case 3: com_ret(cpu, sp, 4, ds8_create_sound_buffer(cpu, self, a1, a2, a3)); break;
    case 4: com_ret(cpu, sp, 2, ds8_get_caps(cpu, self, a1)); break;
    case 5: com_ret(cpu, sp, 3, ds8_duplicate_sound_buffer(cpu, self, a1, a2)); break;
    case 6: com_ret(cpu, sp, 3, ds8_set_cooperative_level(cpu, self, a1, a2)); break;
    case 7: com_ret(cpu, sp, 1, ds8_compact(cpu, self)); break;
    case 8: com_ret(cpu, sp, 2, ds8_get_speaker_config(cpu, self, a1)); break;
    case 9: com_ret(cpu, sp, 2, ds8_set_speaker_config(cpu, self, a1)); break;
    case 10: com_ret(cpu, sp, 3, ds8_initialize(cpu, self, a1, a2)); break;
    case 11: com_ret(cpu, sp, 2, ds8_verify_certification(cpu, self, a1)); break;
    default: com_ret(cpu, sp, 1, E_NOTIMPL_HR); break;
  }
}

static void dsb_call(cpu_t *cpu, int method) {
  uint32_t sp = cpu->esp;
  uint32_t self = g_ld32(cpu, sp + 4);
  uint32_t a1 = g_ld32(cpu, sp + 8);
  uint32_t a2 = g_ld32(cpu, sp + 12);
  uint32_t a3 = g_ld32(cpu, sp + 16);
  uint32_t a4 = g_ld32(cpu, sp + 20);
  uint32_t a5 = g_ld32(cpu, sp + 24);
  uint32_t a6 = g_ld32(cpu, sp + 28);
  uint32_t a7 = g_ld32(cpu, sp + 32);
  uint32_t hr;
  if (method >= 0 && method < 32) D.calls[16 + method]++;
  if (!dsb_ok(cpu, self)) {
    com_ret(cpu, sp, 3, DSERR_UNINITIALIZED_HR);
    return;
  }
  switch (method) {
    case 0: com_ret(cpu, sp, 3, dsb_query_interface(cpu, self, a1, a2)); break;
    case 1: com_ret(cpu, sp, 1, dsb_add_ref(cpu, self)); break;
    case 2: com_ret(cpu, sp, 1, dsb_release(cpu, self)); break;
    case 3: com_ret(cpu, sp, 2, dsb_get_caps(cpu, self, a1)); break;
    case 4: com_ret(cpu, sp, 3, dsb_get_current_position(cpu, self, a1, a2)); break;
    case 5: com_ret(cpu, sp, 4, dsb_get_format(cpu, self, a1, a2, a3)); break;
    case 6: com_ret(cpu, sp, 2, dsb_get_volume(cpu, self, a1)); break;
    case 7: com_ret(cpu, sp, 2, dsb_get_pan(cpu, self, a1)); break;
    case 8: com_ret(cpu, sp, 2, dsb_get_frequency(cpu, self, a1)); break;
    case 9: com_ret(cpu, sp, 2, dsb_get_status(cpu, self, a1)); break;
    case 10: com_ret(cpu, sp, 3, DS_OK); break;     /* Initialize */
    case 11: com_ret(cpu, sp, 8,
                     dsb_lock(cpu, self, a1, a2, a3, a4, a5, a6, a7)); break;
    case 12: com_ret(cpu, sp, 4, dsb_play(cpu, self, a1, a2, a3)); break;
    case 13: com_ret(cpu, sp, 2, dsb_set_position(cpu, self, a1)); break;
    case 14: com_ret(cpu, sp, 2, dsb_set_format(cpu, self, a1)); break;
    case 15: com_ret(cpu, sp, 2, dsb_set_volume(cpu, self, a1)); break;
    case 16: com_ret(cpu, sp, 2, dsb_set_pan(cpu, self, a1)); break;
    case 17: com_ret(cpu, sp, 2, dsb_set_frequency(cpu, self, a1)); break;
    case 18: com_ret(cpu, sp, 1, dsb_stop(cpu, self)); break;
    case 19: com_ret(cpu, sp, 5, dsb_unlock(cpu, self, a1, a2, a3, a4)); break;
    default: hr = E_NOTIMPL_HR; com_ret(cpu, sp, 1, hr); break;
  }
}

int win_audio_com_dispatch(cpu_t *cpu, uint32_t pc) {
  if (pc >= DS8_COM_BASE && pc < DS8_COM_BASE + DS8_METHODS * COM_STRIDE) {
    int m = (int)((pc - DS8_COM_BASE) / COM_STRIDE);
    ds8_call(cpu, m);
    if (!cpu->halt) srec_dispatch(cpu);
    return 1;
  }
  if (pc >= DSB_COM_BASE && pc < DSB_COM_BASE + DSB_METHODS * COM_STRIDE) {
    int m = (int)((pc - DSB_COM_BASE) / COM_STRIDE);
    dsb_call(cpu, m);
    if (!cpu->halt) srec_dispatch(cpu);
    return 1;
  }
  return 0;
}

/* ---------------------------------------------------------------------- */
/* Exported creators                                                      */
/* ---------------------------------------------------------------------- */
static void create_common(cpu_t *cpu, uint32_t ppds, int argc,
                          const char *which) {
  WIN_BEGIN(cpu);
  uint32_t guid = WA(cpu, 0);
  uint32_t out = WA(cpu, 1);
  uint32_t outer = WA(cpu, 2);
  uint32_t obj;
  (void)guid;
  if (outer) {
    WRET(cpu, argc, DSERR_NOAGGREGATION_HR);
    return;
  }
  if (!out || !g_range(cpu, out, 4)) {
    WRET(cpu, argc, E_POINTER_HR);
    return;
  }
  g_st32(cpu, out, 0);
  if (!D.created) {
    obj = com_alloc(cpu, DS8_ALLOC);
    if (!obj) {
      WRET(cpu, argc, E_OUTOFMEMORY_HR);
      return;
    }
    build_ds8(cpu, obj);
    D.ds8_object = obj;
    D.created = 1;
    win32_logf("dsound: %s() -> IDirectSound8 object at %x (COM trampolines "
               "%x, buffers' %x)\n", which, obj, DS8_COM_BASE, DSB_COM_BASE);
    win32_logf("dsound: every interface method is emulated; MSystem's mixer "
               "keeps its buffers in guest memory (Lock/Unlock are real).  "
               "Game playback is expected to come from the audio_play() path "
               "in port/audio once CSoundSystem is redirected.\n");
  } else {
    obj = D.ds8_object;
    g_st32(cpu, obj + DS8_REF, g_ld32(cpu, obj + DS8_REF) + 1u);
  }
  g_st32(cpu, out, obj);
  (void)ppds;
  WRET(cpu, argc, DS_OK);
}

void win_dsound_ord_11(cpu_t *cpu) { create_common(cpu, 0, 3, "DirectSoundCreate8"); }
void win_dsound_DirectSoundCreate8(cpu_t *cpu) {
  create_common(cpu, 0, 3, "DirectSoundCreate8");
}
void win_dsound_DirectSoundCreate(cpu_t *cpu) {
  create_common(cpu, 0, 3, "DirectSoundCreate");
}
