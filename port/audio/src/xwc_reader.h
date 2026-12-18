/* xwc_reader.h -- runtime reader for Enclave's `Sbz1\Waves_*.xwc` audio banks.
 *
 * The .xwc file is a Starbreeze `MOS DATAFILE2.0` container (CDataFile, see
 * port/formats/mosdf.py) with five directory entries:
 *
 *     VERSION   data size 0, the count dword holds the format version (3)
 *     WAVEDATA  the concatenated sample payloads (starts with 2048 bytes of
 *               '1234567890' filler written by the tooling)
 *     WAVEINFO  sample table: {u32 dataOffset, u32 dataSize, u32 nameLen,
 *               char name[nameLen]} with the name padded to 4 bytes; the
 *               entry's count dword is the number of records and
 *               off[k] + size[k] == off[k+1] holds for every consecutive pair
 *     WAVEDESC  count * 8-byte records (two per-sample dwords, kept as
 *               "word0/word1" metadata)
 *     SFXDESC   variable-length sound descriptors (names, volume, priority);
 *               not needed for playback, the sample name is in WAVEINFO
 *
 * Every sample payload is **Ogg Vorbis with the identification header left
 * unframed**: 16 bytes of engine header, the 30-byte Vorbis ID header, then
 * standard Ogg pages whose CRCs are intact.  To decode with a stock Vorbis
 * decoder we synthesise the missing BOS page 0 (one 30-byte packet, stream
 * serial copied from the first stored page, CRC computed with the standard
 * 0x04C11DB7 Ogg polynomial).  This is the C port of xwc.py::export_ogg().
 *
 * All payload reads go through audio_platform.h's af_* layer, so the bank is
 * read lazily: only the container index lives in RAM, a sample is read (and
 * re-framed) when a voice starts, and the most recent re-framed blob is cached
 * per bank so looping sounds restart without touching the filesystem.
 */
#ifndef ENCLAVE_XWC_READER_H
#define ENCLAVE_XWC_READER_H

#include <stdint.h>
#include <stddef.h>

#include "audio_platform.h"

/* Codec ids reported per sample (xwc_sample.codec). */
#define XWC_CODEC_UNKNOWN   0
#define XWC_CODEC_VORBIS    1   /* engine-reframed Vorbis (needs page 0)     */
#define XWC_CODEC_OGG       2   /* plain Ogg Vorbis container                */
#define XWC_CODEC_PCM16     3   /* raw little-endian signed 16-bit PCM       */
#define XWC_CODEC_RIFF      4   /* RIFF/WAVE (not decoded)                   */
#define XWC_CODEC_MPEG      5   /* MPEG audio frame sync (not decoded)       */

typedef struct xwc_sample {
  uint32_t data_offset;    /* relative to the WAVEDATA entry's data          */
  uint32_t data_size;      /* payload bytes                                  */
  uint32_t name_offset;     /* into xwc_bank.names                            */
  uint32_t word0, word1;   /* WAVEDESC record (purpose unproven)             */
  uint32_t rate;           /* Vorbis ID header rate, 0 when not parsed       */
  uint32_t frames;         /* source frames, 0 when not parsed               */
  uint16_t name_len;
  uint8_t  codec;
  uint8_t  channels;       /* 0 when not parsed                              */
} xwc_sample;

typedef struct xwc_bank {
  char        *path;
  audio_file   file;
  uint32_t     file_size;
  uint32_t     dir_offset;
  uint32_t     container_data_offset;   /* header's dataOffset field        */
  uint32_t     version;                 /* VERSION entry's count dword      */
  uint32_t     wavedata_off;            /* absolute file offset of WAVEDATA */
  uint32_t     wavedata_size;
  uint32_t     sample_count;
  xwc_sample  *samples;
  char        *names;                   /* packed sample names              */
  uint32_t     names_len;
  /* one-entry blob cache, touched only by the mixer thread */
  int32_t      cache_index;
  int32_t      cache_refs;              /* streams currently sharing it      */
  uint8_t     *cache_blob;
  uint32_t     cache_len;
  int          cache_frames;
  uint32_t     sfx_count;               /* descriptors found (diagnostics)  */
} xwc_bank;

/* ---------------------------------------------------------------------- */
/* Container                                                              */
/* ---------------------------------------------------------------------- */

/* Open and index a bank.  Returns 0 on success, -1 on failure (and logs).
 * `*out` receives a malloc'ed bank that must be freed with xwc_close(). */
int  xwc_open(const char *path, xwc_bank **out);

/* Close and free a bank (including the cached blob). */
void xwc_close(xwc_bank *b);

/* Index of `name` in the bank's WAVEINFO table, -1 when absent. */
int  xwc_find_sample(const xwc_bank *b, const char *name);

/* Sample name or "" (never NULL). */
const char *xwc_sample_name(const xwc_bank *b, int index);

/* Read the raw payload of one sample into a malloc'ed buffer.
 * Returns 0 on success and fills out/out_len; the caller frees the buffer. */
int  xwc_read_sample_raw(xwc_bank *b, int index, uint8_t **out,
                         uint32_t *out_len);

/* Classify (and cache) a sample's codec.  Reads the first bytes of the
 * payload on first use; returns an XWC_CODEC_* value. */
int  xwc_sample_codec(xwc_bank *b, int index);

/* Parse the Vorbis identification header of one sample (reads up to 4 KiB of
 * it).  Fills rate/channels/frames in the sample table.  Returns 0 on
 * success, -1 when the sample is not Vorbis. */
int  xwc_sample_parse_vorbis(xwc_bank *b, int index);

/* ---------------------------------------------------------------------- */
/* Ogg re-framing                                                         */
/* ---------------------------------------------------------------------- */

typedef struct xwc_ogg_info {
  int      channels;
  int      rate;
  int      id_offset;         /* offset of the ID header inside the blob     */
  int      pages;             /* pages in the rebuilt stream                 */
  uint32_t serial;
  uint32_t total;             /* rebuilt stream length in bytes              */
  uint32_t dropped_trailer;   /* bytes after the last complete page          */
} xwc_ogg_info;

/* Rebuild a playable Ogg stream from one engine sample blob.
 * Returns 0 on success and a malloc'ed stream in out/out_len.
 * `info` may be NULL. */
int xwc_reframe_ogg(const uint8_t *blob, uint32_t len, uint8_t **out,
                    uint32_t *out_len, xwc_ogg_info *info);

/* Standard Ogg page CRC (poly 0x04C11DB7, non-reflected, init 0). */
uint32_t xwc_ogg_crc(const uint8_t *buf, uint32_t n);

/* ---------------------------------------------------------------------- */
/* Streaming decode + resampling                                          */
/* ---------------------------------------------------------------------- */
typedef struct xwc_stream xwc_stream;

/* Open a decoded stream for one sample at a target device rate.  Reads the
 * payload, re-frames it and opens stb_vorbis -- this is the only call that
 * blocks, and it must therefore only be used on the mixer thread.
 * Returns NULL on failure (and logs). */
xwc_stream *xwc_stream_open(xwc_bank *b, int index, int dst_rate);

/* Decode/resample `frames` interleaved **stereo** s16 frames.
 * Returns the number of frames written (0 at end of stream). */
int  xwc_stream_read(xwc_stream *s, int16_t *out, int frames);

/* Non-zero once a non-looping stream reached its end. */
int  xwc_stream_eof(const xwc_stream *s);

/* Enable looping (rewinds at the end of the stream, seamlessly enough for
 * game SFX/ambience). */
void xwc_stream_set_loop(xwc_stream *s, int loop);

/* Restart from the first sample. */
void xwc_stream_rewind(xwc_stream *s);

/* Source (Vorbis) format of the stream. */
int  xwc_stream_src_rate(const xwc_stream *s);
int  xwc_stream_src_channels(const xwc_stream *s);

/* Total source frames (0 when unknown). */
int  xwc_stream_total_frames(const xwc_stream *s);

void xwc_stream_close(xwc_stream *s);

/* ---------------------------------------------------------------------- */
/* Diagnostics / tests                                                    */
/* ---------------------------------------------------------------------- */
/* Human-readable codec name. */
const char *xwc_codec_name(int codec);

/* Classify a blob without touching a bank (used by the tests). */
int xwc_probe_codec(const uint8_t *blob, uint32_t len);

/* Parse the Vorbis ID header out of a blob.  Returns 0 on success. */
int xwc_probe_vorbis(const uint8_t *blob, uint32_t len, int *id_offset,
                     int *channels, int *rate);

#endif /* ENCLAVE_XWC_READER_H */
