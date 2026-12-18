/* bink_video.h -- Bink video playback for the Enclave static-recompilation port.
 *
 * Two layers:
 *
 *   1. bink_player.c  -- container reader + JPEG decoder + threaded player.
 *      A "movie" is the transcode of one shipped .bik produced offline by
 *      tools/transcode.py (MJPEG frames + 16-bit PCM audio, BKV1 container).
 *      Every pixel handed out is decoded from the frames FFmpeg decoded out of
 *      the shipped .bik, so what reaches the screen is real game video.
 *
 *   2. bink_android.c -- JNI + GLES presentation (full-screen textured quad on
 *      the port's existing EGL surface).
 *
 * The player is deliberately free of Android/EGL dependencies: the same code
 * runs on the host (test/test_bink_player.exe) and on the device, which is how
 * the decoder is verified.
 *
 * Threading contract: bink_player_open() spawns one decode worker.  The caller
 * calls bink_player_pump() on whatever thread owns the presentation surface
 * (the UI thread on Android, where the EGL context is current); pump() calls
 * the present callback only from that thread.  The worker never touches the
 * surface.
 */
#ifndef BINK_VIDEO_H
#define BINK_VIDEO_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------ limits */
#define BKV_MAX_DIM        4096   /* sanity bound on a decoded frame        */
#define BKV_MAGIC          "BKV1"
#define BKV_VERSION        1u
#define BKV_HEADER_BYTES   64

/* ==================================================================== */
/* .bik header probing (no transcode needed, used to verify dimensions)  */
/* ==================================================================== */
typedef struct bik_header {
  int      valid;          /* 1 when the "BIK?" magic and the frame-count
                              duplicate at +8/+16 agree                    */
  char     magic[5];       /* "BIKi", "BIKb", ... + NUL                    */
  uint32_t file_bytes;     /* the size field Bink writes at +4             */
  uint32_t frame_count;    /* +8, repeated at +16                          */
  uint32_t largest_frame;  /* +12                                          */
  uint32_t width, height;  /* +20, +24                                     */
  uint32_t fps;            /* +28 (integer frame rate as Bink stores it)   */
  uint32_t flags;          /* +32                                          */
} bik_header;

/* Reads the first 64 bytes of `path`.  Returns 0 on success, -1 otherwise. */
int bik_probe(const char *path, bik_header *out);

/* ==================================================================== */
/* BKV1 container (written by tools/transcode.py)                       */
/* ==================================================================== */
typedef struct bkv_info {
  int      width, height;
  int      frame_count;
  int      fps_num, fps_den;
  int      audio_rate, audio_channels, audio_bits;
  uint32_t audio_bytes;        /* 0 when the movie has no audio track      */
  int      has_audio;
  uint32_t source_frame_count; /* frame count read from the source .bik    */
} bkv_info;

typedef struct bkv_movie bkv_movie;

bkv_movie        *bkv_open(const char *path);
void              bkv_close(bkv_movie *m);
const bkv_info   *bkv_get_info(const bkv_movie *m);

/* Decode frame `index` (0-based) into tightly packed RGBA8 (w*h*4).
 * The pointer stays valid until the next decode on the same movie object or
 * bkv_close().  Returns 0 on success, -1 on a malformed container / bad JPEG. */
int bkv_decode_frame(bkv_movie *m, int index, const uint8_t **out_rgba);

/* Sequential PCM read (s16le interleaved).  Returns bytes read, 0 at end. */
int bkv_read_audio(bkv_movie *m, void *dst, int bytes);

/* Rewinds the audio cursor so a second play-through starts at the beginning. */
void bkv_rewind_audio(bkv_movie *m);

/* Maps a .bik path to its transcoded sidecar:
 *     "Sbz1/Videos/STD01_01.bik" -> "Sbz1/Videos/STD01_01.bkv"
 *     ".../STD01_01.bik"         -> ".../STD01_01.bik.bkv" (second try)
 * Returns 1 when a readable sidecar was found. */
int bkv_resolve_sidecar(const char *bik_path, char *out, size_t cap);

/* ==================================================================== */
/* Threaded player                                                      */
/* ==================================================================== */
typedef void (*bink_present_fn)(const uint8_t *rgba, int w, int h);

typedef struct bink_player_opts {
  int  loop;      /* restart at frame 0 after the last frame (default 0) */
  int  realtime;  /* pace the worker to fps (default 1); 0 = as fast as it
                     can decode, which the host test uses                    */
  int  start_fps_num, start_fps_den; /* 0/0 = use the container's rate      */
} bink_player_opts;

typedef struct bink_player bink_player;

/* `path` may name either a .bkv (used as is) or a .bik (the sidecar is
 * resolved with bkv_resolve_sidecar). */
bink_player *bink_player_open(const char *path, const bink_player_opts *opts);
void         bink_player_close(bink_player *p);

int          bink_player_width(const bink_player *p);
int          bink_player_height(const bink_player *p);
int          bink_player_frame_count(const bink_player *p);
int          bink_player_presented(const bink_player *p);
int          bink_player_finished(const bink_player *p);
void         bink_player_set_loop(bink_player *p, int loop);

/* Present the next decoded frame if one is ready (non-blocking).
 * Calls `present` on the calling thread.  Returns 1 when a frame was
 * presented, 0 when nothing was ready. */
int          bink_player_pump(bink_player *p, bink_present_fn present);

/* Blocking variant used by the host test: waits up to timeout_ms for a frame
 * and presents it.  Returns 1 when presented, 0 on timeout. */
int          bink_player_pump_wait(bink_player *p, bink_present_fn present,
                                   int timeout_ms);

/* Synchronous access for the engine shim: decodes frame `index` now and
 * returns its RGBA.  Does not disturb the worker's cursor.  The worker is
 * idled while this runs (the game owns the frame timeline through its own
 * BinkDoFrame/BinkCopyToBuffer calls, so leaving the worker running would just
 * waste CPU). */
int          bink_player_frame_rgba(bink_player *p, int index,
                                    const uint8_t **out_rgba);

/* Size of one RGBA frame in bytes, and the audio cursor helpers. */
int          bink_player_frame_bytes(const bink_player *p);

#ifdef __cplusplus
}
#endif

#endif /* BINK_VIDEO_H */
