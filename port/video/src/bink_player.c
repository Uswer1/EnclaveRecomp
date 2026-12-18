/* bink_player.c -- Bink movie container reader, JPEG frame decoder and the
 * threaded player used by both the Android player and the engine shim.
 *
 * WHAT IS DECODED HERE
 *   The shipped .bik files are transcoded offline (tools/transcode.py, FFmpeg
 *   used as a build-time tool only) into a BKV1 file that holds one baseline
 *   JPEG per frame plus the movie's audio as 16-bit PCM.  Every frame this file
 *   returns was decoded by FFmpeg from the shipped .bik, and the dimensions /
 *   frame count in the container are checked against the .bik header by
 *   test/test_bink_player.exe.
 *
 * DEPENDENCIES
 *   third_party/stb_image.h (public domain / MIT) for JPEG, nothing else.
 *   POSIX/Android uses <pthread.h>; the freestanding Windows host test
 *   (BKV_FREESTANDING_WIN) imports kernel32 directly, matching the recipe
 *   port/win32/src/os_port.c and port/gles/test/build_test.py already use.
 */
#include "bink_video.h"

#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <stdlib.h>

#define STBI_ONLY_JPEG
#define STBI_NO_STDIO
#include "stb_image.h"

/* ==================================================================== */
/* Platform layer: file, clock, mutex, condition variable, thread        */
/* ==================================================================== */
#if defined(BKV_FREESTANDING_WIN)

/* kernel32 only -- the host test links kernel32.Lib and no CRT (see
 * test/build_host.py).  malloc/free/memcpy/... come from compat_host.c. */
#define BKVAPI __declspec(dllimport)
BKVAPI void *__stdcall CreateFileA(const char *, unsigned, unsigned, void *,
                                   unsigned, unsigned, void *);
BKVAPI int __stdcall ReadFile(void *, void *, unsigned, unsigned *, void *);
BKVAPI int __stdcall CloseHandle(void *);
BKVAPI int __stdcall SetFilePointerEx(void *, int64_t, int64_t *, unsigned);
BKVAPI void *__stdcall CreateThread(void *, unsigned,
                                    unsigned (__stdcall *)(void *), void *,
                                    unsigned, unsigned *);
BKVAPI unsigned __stdcall WaitForSingleObject(void *, unsigned);
BKVAPI void __stdcall Sleep(unsigned);
BKVAPI unsigned long long __stdcall GetTickCount64(void);
BKVAPI void __stdcall InitializeCriticalSection(void *);
BKVAPI void __stdcall EnterCriticalSection(void *);
BKVAPI void __stdcall LeaveCriticalSection(void *);
BKVAPI void __stdcall InitializeConditionVariable(void *);
BKVAPI int __stdcall SleepConditionVariableCS(void *, void *, unsigned);
BKVAPI void __stdcall WakeAllConditionVariable(void *);

/* Real heap allocation: host_libc.c's malloc() is HeapAlloc-backed, but its
 * free() is deliberately a no-op (the runtime arena is never freed).  The Bink
 * path allocates one RGBA frame per decoded frame, so a no-op free() would leak
 * ~1 MB per frame.  The decoder owns every allocation it frees, so it uses the
 * real Win32 heap directly; stb_image is wired to the same pair in stb_impl.c
 * (STBI_MALLOC etc.), which keeps the shared libc semantics untouched. */
BKVAPI void *__stdcall GetProcessHeap(void);
BKVAPI void *__stdcall HeapAlloc(void *, unsigned, size_t);
BKVAPI int __stdcall HeapFree(void *, unsigned, void *);
BKVAPI void *__stdcall HeapReAlloc(void *, unsigned, void *, size_t);

void *bkv_host_alloc(size_t n) {
  return HeapAlloc(GetProcessHeap(), 8u /* HEAP_ZERO_MEMORY */, n ? n : 1u);
}
void bkv_host_free(void *p) {
  if (p) HeapFree(GetProcessHeap(), 0, p);
}
void *bkv_host_realloc(void *p, size_t n) {
  if (!p) return bkv_host_alloc(n);
  return HeapReAlloc(GetProcessHeap(), 0, p, n ? n : 1u);
}

typedef struct bkv_file   { void *h; }                  bkv_file;
typedef struct bkv_mutex  { unsigned char d[64]; }      bkv_mutex;
typedef struct bkv_cond   { unsigned char d[16]; }      bkv_cond;
typedef struct bkv_thread { void *h; }                  bkv_thread;

#define GENERIC_READ_      0x80000000u
#define FILE_SHARE_READ_   1u
#define OPEN_EXISTING_     3u
#define FILE_ATTRIB_NORMAL 0x80u
#define FILE_BEGIN_        0u
#define INFINITE_          0xFFFFFFFFu

static int bkv_fopen_read(bkv_file *f, const char *path) {
  f->h = CreateFileA(path, GENERIC_READ_, FILE_SHARE_READ_, 0, OPEN_EXISTING_,
                     FILE_ATTRIB_NORMAL, 0);
  return (f->h != 0 && f->h != (void *)(intptr_t)-1) ? 1 : 0;
}
static int bkv_fread_at(bkv_file *f, uint64_t off, void *dst, unsigned n) {
  unsigned got = 0;
  if (!SetFilePointerEx(f->h, (int64_t)off, 0, FILE_BEGIN_)) return 0;
  if (!ReadFile(f->h, dst, n, &got, 0)) return 0;
  return got == n;
}
static void bkv_fclose(bkv_file *f) { if (f->h) CloseHandle(f->h); f->h = 0; }

static void bkv_mutex_init(bkv_mutex *m) { InitializeCriticalSection(m->d); }
static void bkv_mutex_destroy(bkv_mutex *m) { (void)m; }
static void bkv_mutex_lock(bkv_mutex *m) { EnterCriticalSection(m->d); }
static void bkv_mutex_unlock(bkv_mutex *m) { LeaveCriticalSection(m->d); }
static void bkv_cond_init(bkv_cond *c) { InitializeConditionVariable(c->d); }
static void bkv_cond_destroy(bkv_cond *c) { (void)c; }
static void bkv_cond_wait(bkv_cond *c, bkv_mutex *m) {
  SleepConditionVariableCS(c->d, m->d, INFINITE_);
}
static int bkv_cond_timedwait(bkv_cond *c, bkv_mutex *m, int ms) {
  return SleepConditionVariableCS(c->d, m->d, (unsigned)ms) ? 0 : 1;
}
static void bkv_cond_broadcast(bkv_cond *c) { WakeAllConditionVariable(c->d); }
static int bkv_thread_start(bkv_thread *t, unsigned (__stdcall *fn)(void *),
                            void *arg) {
  t->h = CreateThread(0, 0, fn, arg, 0, 0);
  return t->h != 0;
}
static void bkv_thread_join(bkv_thread *t) {
  if (t->h) { WaitForSingleObject(t->h, INFINITE_); CloseHandle(t->h); t->h = 0; }
}
static void bkv_sleep_ms(int ms) { if (ms > 0) Sleep((unsigned)ms); }
static uint64_t bkv_now_ms(void) { return (uint64_t)GetTickCount64(); }
#define BKV_THREAD_RET unsigned __stdcall

#else /* POSIX: Android target, and any Linux/macOS host build */

#include <fcntl.h>
#include <unistd.h>
#include <pthread.h>
#include <time.h>
#include <errno.h>

typedef struct bkv_file   { int fd; }                   bkv_file;
typedef struct bkv_mutex  { pthread_mutex_t m; }        bkv_mutex;
typedef struct bkv_cond   { pthread_cond_t c; }         bkv_cond;
typedef struct bkv_thread { pthread_t t; int started; } bkv_thread;

static int bkv_fopen_read(bkv_file *f, const char *path) {
  f->fd = open(path, O_RDONLY);
  return f->fd >= 0;
}
static int bkv_fread_at(bkv_file *f, uint64_t off, void *dst, unsigned n) {
  unsigned char *p = (unsigned char *)dst;
  unsigned left = n;
  while (left) {
    ssize_t r = pread(f->fd, p, left, (off_t)off);
    if (r <= 0) return 0;
    p += r; left -= (unsigned)r; off += (uint64_t)r;
  }
  return 1;
}
static void bkv_fclose(bkv_file *f) { if (f->fd >= 0) { close(f->fd); f->fd = -1; } }

static void bkv_mutex_init(bkv_mutex *m) { pthread_mutex_init(&m->m, 0); }
static void bkv_mutex_destroy(bkv_mutex *m) { pthread_mutex_destroy(&m->m); }
static void bkv_mutex_lock(bkv_mutex *m) { pthread_mutex_lock(&m->m); }
static void bkv_mutex_unlock(bkv_mutex *m) { pthread_mutex_unlock(&m->m); }
static void bkv_cond_init(bkv_cond *c) { pthread_cond_init(&c->c, 0); }
static void bkv_cond_destroy(bkv_cond *c) { pthread_cond_destroy(&c->c); }
static void bkv_cond_wait(bkv_cond *c, bkv_mutex *m) { pthread_cond_wait(&c->c, &m->m); }
static int bkv_cond_timedwait(bkv_cond *c, bkv_mutex *m, int ms) {
  struct timespec ts;
  clock_gettime(CLOCK_REALTIME, &ts);
  ts.tv_sec += ms / 1000;
  ts.tv_nsec += (long)(ms % 1000) * 1000000L;
  if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
  return pthread_cond_timedwait(&c->c, &m->m, &ts) == ETIMEDOUT ? 1 : 0;
}
static void bkv_cond_broadcast(bkv_cond *c) { pthread_cond_broadcast(&c->c); }
static int bkv_thread_start(bkv_thread *t, void *(*fn)(void *), void *arg) {
  t->started = pthread_create(&t->t, 0, fn, arg) == 0;
  return t->started;
}
static void bkv_thread_join(bkv_thread *t) {
  if (t->started) { pthread_join(t->t, 0); t->started = 0; }
}
static void bkv_sleep_ms(int ms) {
  struct timespec ts;
  if (ms <= 0) return;
  ts.tv_sec = ms / 1000;
  ts.tv_nsec = (long)(ms % 1000) * 1000000L;
  nanosleep(&ts, 0);
}
static uint64_t bkv_now_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000u + (uint64_t)(ts.tv_nsec / 1000000L);
}
#define BKV_THREAD_RET void *

#endif

#if defined(BKV_FREESTANDING_WIN)
/* Route this file's own allocations through the real heap (see the allocator
 * note in the platform block).  The macros are defined after the platform code
 * and before every container allocation below, and they never leave this TU. */
#define malloc(n)     bkv_host_alloc(n)
#define calloc(n, s)  bkv_host_alloc((size_t)(n) * (size_t)(s))
#define realloc(p, n) bkv_host_realloc((p), (n))
#define free(p)       bkv_host_free(p)
#endif

#define BKV_MIN(a, b) ((a) < (b) ? (a) : (b))

/* ==================================================================== */
/* .bik header probing                                                   */
/* ==================================================================== */
static uint32_t bkv_le32(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
         ((uint32_t)p[3] << 24);
}

int bik_probe(const char *path, bik_header *out) {
  uint8_t h[64];
  bkv_file f;
  if (!out) return -1;
  memset(out, 0, sizeof *out);
  if (!bkv_fopen_read(&f, path)) return -1;
  if (!bkv_fread_at(&f, 0, h, sizeof h)) { bkv_fclose(&f); return -1; }
  bkv_fclose(&f);

  out->magic[0] = (char)h[0]; out->magic[1] = (char)h[1];
  out->magic[2] = (char)h[2]; out->magic[3] = (char)h[3];
  out->magic[4] = 0;
  out->file_bytes    = bkv_le32(h + 4);
  out->frame_count   = bkv_le32(h + 8);
  out->largest_frame = bkv_le32(h + 12);
  out->width         = bkv_le32(h + 20);
  out->height        = bkv_le32(h + 24);
  out->fps           = bkv_le32(h + 28);
  out->flags         = bkv_le32(h + 32);

  out->valid = (h[0] == 'B' && h[1] == 'I' && h[2] == 'K' &&
                bkv_le32(h + 8) == bkv_le32(h + 16) &&
                out->frame_count > 0 && out->width > 0 && out->height > 0 &&
                out->width <= BKV_MAX_DIM && out->height <= BKV_MAX_DIM);
  return out->valid ? 0 : -1;
}

/* ==================================================================== */
/* BKV1 container                                                        */
/* ==================================================================== */
struct bkv_movie {
  bkv_file   file;
  bkv_info   info;
  uint32_t   table_offset;
  uint32_t   frames_offset;
  uint32_t   frames_bytes;
  uint32_t   file_bytes;
  uint32_t  *sizes;      /* info.frame_count entries */
  uint8_t   *chunk;      /* one compressed JPEG */
  uint32_t   chunk_cap;
  uint8_t   *rgba;       /* last decoded frame, info.w*h*4 */
  uint32_t   audio_pos;
};

static int bkv_read_header(bkv_movie *m, const char *path) {
  uint8_t h[BKV_HEADER_BYTES];
  if (!bkv_fopen_read(&m->file, path)) return -1;
  if (!bkv_fread_at(&m->file, 0, h, sizeof h)) return -1;
  if (memcmp(h, BKV_MAGIC, 4) != 0) return -1;
  if (bkv_le32(h + 4) != BKV_VERSION) return -1;

  m->info.width       = (int)bkv_le32(h + 8);
  m->info.height      = (int)bkv_le32(h + 12);
  m->info.frame_count = (int)bkv_le32(h + 16);
  m->info.fps_num     = (int)bkv_le32(h + 20);
  m->info.fps_den     = (int)bkv_le32(h + 24);
  m->info.audio_rate  = (int)bkv_le32(h + 28);
  m->info.audio_channels = (int)bkv_le32(h + 32);
  m->info.audio_bits  = (int)bkv_le32(h + 36);
  m->table_offset     = bkv_le32(h + 40);
  m->frames_offset    = bkv_le32(h + 44);
  m->info.audio_bytes = bkv_le32(h + 48);
  m->file_bytes       = bkv_le32(h + 52);
  m->info.source_frame_count = bkv_le32(h + 56);
  m->info.has_audio   = m->info.audio_bytes > 0;

  if (m->info.width <= 0 || m->info.height <= 0 ||
      m->info.width > BKV_MAX_DIM || m->info.height > BKV_MAX_DIM)
    return -1;
  if (m->info.frame_count <= 0 || m->info.frame_count > 1000000) return -1;
  if (m->file_bytes < BKV_HEADER_BYTES) return -1;
  if (m->table_offset < BKV_HEADER_BYTES || m->frames_offset < m->table_offset)
    return -1;

  m->sizes = (uint32_t *)malloc((size_t)m->info.frame_count * sizeof(uint32_t));
  if (!m->sizes) return -1;
  if (!bkv_fread_at(&m->file, m->table_offset, m->sizes,
                    (unsigned)m->info.frame_count * 4u))
    return -1;

  m->frames_bytes = 0;
  for (int i = 0; i < m->info.frame_count; i++) {
    if (m->sizes[i] == 0 || m->sizes[i] > 16u * 1024u * 1024u) return -1;
    m->frames_bytes += m->sizes[i];
  }
  if ((uint64_t)m->frames_offset + m->frames_bytes +
          (uint64_t)m->info.audio_bytes > (uint64_t)m->file_bytes)
    return -1;

  /* frame rate sanity: broken .bik fps fields are normalised by the
   * transcoder; a container with no usable rate falls back to 24/1. */
  if (m->info.fps_num <= 0 || m->info.fps_den <= 0 ||
      m->info.fps_num > 1000 || m->info.fps_den > 1000) {
    m->info.fps_num = 24; m->info.fps_den = 1;
  }
  m->chunk_cap = m->sizes[0];
  m->chunk = (uint8_t *)malloc(m->chunk_cap);
  if (!m->chunk) return -1;
  m->rgba = (uint8_t *)malloc((size_t)m->info.width * m->info.height * 4u);
  if (!m->rgba) return -1;
  m->audio_pos = 0;
  return 0;
}

int bkv_resolve_sidecar(const char *bik_path, char *out, size_t cap) {
  char cand[1024];
  size_t len;
  bkv_file probe;
  if (!bik_path || !out || cap < 8) return 0;
  len = strlen(bik_path);

  /* a .bkv path is used as is; a .bik path maps to <base>.bkv, then
   * <path>.bkv (the transcoder writes the first form). */
  if (len > 4 && bik_path[len - 4] == '.' &&
      (bik_path[len - 3] == 'b' || bik_path[len - 3] == 'B') &&
      (bik_path[len - 2] == 'i' || bik_path[len - 2] == 'I') &&
      (bik_path[len - 1] == 'k' || bik_path[len - 1] == 'K')) {
    if (len - 4 + 5 < cap) {
      memcpy(cand, bik_path, len - 4);
      memcpy(cand + len - 4, ".bkv", 5);
      if (bkv_fopen_read(&probe, cand)) { bkv_fclose(&probe);
        memcpy(out, cand, len - 4 + 5); return 1; }
    }
    if (len + 5 <= cap) {
      memcpy(cand, bik_path, len);
      memcpy(cand + len, ".bkv", 5);
      if (bkv_fopen_read(&probe, cand)) { bkv_fclose(&probe);
        memcpy(out, cand, len + 5); return 1; }
    }
    return 0;
  }
  if (len + 1 > cap) return 0;
  if (!bkv_fopen_read(&probe, bik_path)) return 0;
  bkv_fclose(&probe);
  memcpy(out, bik_path, len + 1);
  return 1;
}

bkv_movie *bkv_open(const char *path) {
  char real[1024];
  bkv_movie *m;
  if (!path || !*path) return 0;
  if (!bkv_resolve_sidecar(path, real, sizeof real)) return 0;
  m = (bkv_movie *)calloc(1, sizeof *m);
  if (!m) return 0;
#if defined(BKV_FREESTANDING_WIN)
  m->file.h = 0;
#else
  m->file.fd = -1;
#endif
  if (bkv_read_header(m, real) != 0) { bkv_close(m); return 0; }
  return m;
}

void bkv_close(bkv_movie *m) {
  if (!m) return;
  bkv_fclose(&m->file);
  free(m->sizes);
  free(m->chunk);
  free(m->rgba);
  free(m);
}

const bkv_info *bkv_get_info(const bkv_movie *m) { return m ? &m->info : 0; }

static int bkv_movie_read_frame(bkv_movie *m, int index) {
  uint64_t off = m->frames_offset;
  uint32_t size;
  if (index < 0 || index >= m->info.frame_count) return -1;
  for (int i = 0; i < index; i++) off += m->sizes[i];
  size = m->sizes[index];
  if (size > m->chunk_cap) {
    uint8_t *bigger = (uint8_t *)malloc(size);
    if (!bigger) return -1;
    free(m->chunk);
    m->chunk = bigger;
    m->chunk_cap = size;
  }
  if (!bkv_fread_at(&m->file, off, m->chunk, size)) return -1;
  return (int)size;
}

int bkv_decode_frame(bkv_movie *m, int index, const uint8_t **out_rgba) {
  int size, w = 0, h = 0, comp = 0;
  unsigned char *px;
  if (!m) return -1;
  size = bkv_movie_read_frame(m, index);
  if (size <= 0) return -1;
  px = stbi_load_from_memory(m->chunk, size, &w, &h, &comp, 4);
  if (!px) return -1;
  if (w != m->info.width || h != m->info.height) { stbi_image_free(px); return -1; }
  free(m->rgba);
  m->rgba = (uint8_t *)px;          /* stb_image owns it; free() on the next frame */
  if (out_rgba) *out_rgba = m->rgba;
  return 0;
}

int bkv_read_audio(bkv_movie *m, void *dst, int bytes) {
  uint32_t off;
  if (!m || !m->info.has_audio || bytes <= 0) return 0;
  if (m->audio_pos >= m->info.audio_bytes) return 0;
  if ((uint32_t)bytes > m->info.audio_bytes - m->audio_pos)
    bytes = (int)(m->info.audio_bytes - m->audio_pos);
  /* frame sizes are the only variable-length section; audio starts after all
   * frame payloads, which is where the header points. */
  off = m->frames_offset + m->frames_bytes + m->audio_pos;
  if (!bkv_fread_at(&m->file, off, dst, (unsigned)bytes)) return 0;
  m->audio_pos += (uint32_t)bytes;
  return bytes;
}

void bkv_rewind_audio(bkv_movie *m) { if (m) m->audio_pos = 0; }

/* ==================================================================== */
/* Threaded player                                                       */
/* ==================================================================== */
#define BINK_SLOTS 3
enum { SLOT_FREE = 0, SLOT_FILLING, SLOT_READY, SLOT_PRESENTING };

typedef struct bink_slot {
  uint8_t *rgba;
  int      state;
  int      index;
} bink_slot;

struct bink_player {
  bkv_movie  *movie;
  bkv_info    info;

  bkv_mutex   mx;
  bkv_cond    cv;
  bink_slot   slots[BINK_SLOTS];
  bkv_thread  thread;
  int         thread_started;

  int         stop;
  int         paused;      /* the engine path owns the timeline while set */
  int         worker_idle;
  int         loop;
  int         realtime;
  int         finished;
  int         next_frame;
  int         presented;
  int         errors;

  uint32_t    frame_bytes;
  double      frame_ms;
  double      next_due_ms;

  bkv_mutex   io_mx;       /* serialises bkv_decode_frame() on the movie */
};

static bink_slot *find_slot(bink_player *p, int state) {
  for (int i = 0; i < BINK_SLOTS; i++)
    if (p->slots[i].state == state) return &p->slots[i];
  return 0;
}

static BKV_THREAD_RET worker_main(void *arg) {
  bink_player *p = (bink_player *)arg;
  for (;;) {
    bink_slot *slot;
    int frame;
    const uint8_t *rgba = 0;
    int ok;

    bkv_mutex_lock(&p->mx);
    for (;;) {
      if (p->stop) { p->worker_idle = 1; bkv_cond_broadcast(&p->cv);
        bkv_mutex_unlock(&p->mx); return 0; }
      if (p->paused) {
        p->worker_idle = 1;
        bkv_cond_wait(&p->cv, &p->mx);
        p->worker_idle = 0;
        continue;
      }
      slot = find_slot(p, SLOT_FREE);
      if (slot) break;
      bkv_cond_wait(&p->cv, &p->mx);
    }
    p->worker_idle = 0;
    slot->state = SLOT_FILLING;

    frame = p->next_frame;
    if (frame >= p->info.frame_count) {
      if (p->loop) {
        frame = 0;
        p->next_due_ms = (double)bkv_now_ms();
      } else {
        slot->state = SLOT_FREE;
        p->finished = 1;
        bkv_cond_broadcast(&p->cv);
        bkv_mutex_unlock(&p->mx);
        return 0;
      }
    }
    p->next_frame = frame + 1;
    bkv_mutex_unlock(&p->mx);

    /* real-time pacing: the frame should not appear before it is due */
    if (p->realtime) {
      double wait = p->next_due_ms - (double)bkv_now_ms();
      if (wait > 0) bkv_sleep_ms((int)(wait + 0.5));
      p->next_due_ms += p->frame_ms;
      if (p->next_due_ms < (double)bkv_now_ms() - 250.0)
        p->next_due_ms = (double)bkv_now_ms();   /* far behind: catch up */
    }

    bkv_mutex_lock(&p->io_mx);
    ok = bkv_decode_frame(p->movie, frame, &rgba) == 0;
    if (ok) memcpy(slot->rgba, rgba, p->frame_bytes);
    bkv_mutex_unlock(&p->io_mx);

    bkv_mutex_lock(&p->mx);
    if (ok) { slot->index = frame; slot->state = SLOT_READY; }
    else    { slot->state = SLOT_FREE; p->errors++; }
    bkv_cond_broadcast(&p->cv);
    bkv_mutex_unlock(&p->mx);
  }
}

bink_player *bink_player_open(const char *path, const bink_player_opts *opts) {
  bink_player *p;
  bkv_movie *m = bkv_open(path);
  if (!m) return 0;
  p = (bink_player *)calloc(1, sizeof *p);
  if (!p) { bkv_close(m); return 0; }
  p->movie = m;
  p->info = *bkv_get_info(m);
  p->frame_bytes = (uint32_t)p->info.width * (uint32_t)p->info.height * 4u;
  p->loop = opts ? opts->loop : 0;
  p->realtime = opts ? opts->realtime : 1;
  if (opts && opts->start_fps_num > 0 && opts->start_fps_den > 0) {
    p->info.fps_num = opts->start_fps_num;
    p->info.fps_den = opts->start_fps_den;
  }
  p->frame_ms = 1000.0 * (double)p->info.fps_den / (double)p->info.fps_num;
  p->next_due_ms = (double)bkv_now_ms();

  bkv_mutex_init(&p->mx);
  bkv_mutex_init(&p->io_mx);
  bkv_cond_init(&p->cv);
  for (int i = 0; i < BINK_SLOTS; i++) {
    p->slots[i].rgba = (uint8_t *)malloc(p->frame_bytes);
    p->slots[i].state = SLOT_FREE;
    if (!p->slots[i].rgba) { bink_player_close(p); return 0; }
  }
  if (!bkv_thread_start(&p->thread, worker_main, p)) {
    bink_player_close(p);
    return 0;
  }
  p->thread_started = 1;
  return p;
}

void bink_player_close(bink_player *p) {
  if (!p) return;
  if (p->thread_started) {
    bkv_mutex_lock(&p->mx);
    p->stop = 1;
    bkv_cond_broadcast(&p->cv);
    bkv_mutex_unlock(&p->mx);
    bkv_thread_join(&p->thread);
    p->thread_started = 0;
  }
  bkv_cond_destroy(&p->cv);
  bkv_mutex_destroy(&p->mx);
  bkv_mutex_destroy(&p->io_mx);
  for (int i = 0; i < BINK_SLOTS; i++) free(p->slots[i].rgba);
  bkv_close(p->movie);
  free(p);
}

int bink_player_width(const bink_player *p)  { return p ? p->info.width : 0; }
int bink_player_height(const bink_player *p) { return p ? p->info.height : 0; }
int bink_player_frame_count(const bink_player *p) { return p ? p->info.frame_count : 0; }
int bink_player_frame_bytes(const bink_player *p) { return p ? (int)p->frame_bytes : 0; }
int bink_player_presented(const bink_player *p) { return p ? p->presented : 0; }
int bink_player_finished(const bink_player *p) { return p ? p->finished : 0; }

void bink_player_set_loop(bink_player *p, int loop) {
  if (!p) return;
  bkv_mutex_lock(&p->mx);
  p->loop = loop;
  bkv_cond_broadcast(&p->cv);
  bkv_mutex_unlock(&p->mx);
}

int bink_player_pump(bink_player *p, bink_present_fn present) {
  bink_slot *slot;
  if (!p) return 0;
  bkv_mutex_lock(&p->mx);
  slot = find_slot(p, SLOT_READY);
  if (!slot) { bkv_mutex_unlock(&p->mx); return 0; }
  slot->state = SLOT_PRESENTING;
  bkv_mutex_unlock(&p->mx);

  if (present) present(slot->rgba, p->info.width, p->info.height);

  bkv_mutex_lock(&p->mx);
  slot->state = SLOT_FREE;
  p->presented++;
  bkv_cond_broadcast(&p->cv);
  bkv_mutex_unlock(&p->mx);
  return 1;
}

int bink_player_pump_wait(bink_player *p, bink_present_fn present,
                          int timeout_ms) {
  uint64_t deadline;
  if (!p) return 0;
  if (bink_player_pump(p, present)) return 1;
  deadline = bkv_now_ms() + (uint64_t)(timeout_ms > 0 ? timeout_ms : 0);
  for (;;) {
    int left;
    bkv_mutex_lock(&p->mx);
    if (find_slot(p, SLOT_READY) || p->finished || p->stop) {
      bkv_mutex_unlock(&p->mx);
      return bink_player_pump(p, present);
    }
    left = (int)(deadline - bkv_now_ms());
    if (left <= 0) { bkv_mutex_unlock(&p->mx); return 0; }
    bkv_cond_timedwait(&p->cv, &p->mx, left > 50 ? 50 : left);
    bkv_mutex_unlock(&p->mx);
    if (bink_player_pump(p, present)) return 1;
  }
}

int bink_player_frame_rgba(bink_player *p, int index, const uint8_t **out_rgba) {
  int rc;
  if (!p) return -1;
  if (p->thread_started) {
    /* park the worker so both paths never use the movie at the same time */
    bkv_mutex_lock(&p->mx);
    p->paused = 1;
    bkv_cond_broadcast(&p->cv);
    while (!p->worker_idle && !p->stop) bkv_cond_wait(&p->cv, &p->mx);
    bkv_mutex_unlock(&p->mx);
  }
  bkv_mutex_lock(&p->io_mx);
  rc = bkv_decode_frame(p->movie, index, out_rgba);
  bkv_mutex_unlock(&p->io_mx);
  if (p->thread_started) {
    bkv_mutex_lock(&p->mx);
    p->paused = 0;
    bkv_cond_broadcast(&p->cv);
    bkv_mutex_unlock(&p->mx);
  }
  return rc;
}
