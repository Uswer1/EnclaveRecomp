/* xwc_reader.c -- see xwc_reader.h for the container description. */
#include "xwc_reader.h"        /* also pulls in audio_platform.h */

#include "stb_vorbis_api.h"

#define RECORD_SIZE      0x30u
#define HEADER_SIZE      0x30u
#define MAX_DIR_RECORDS  (1u << 16)
#define OGG_PAGE_HDR     27u
#define VORBIS_ID_LEN    30
#define MAX_NAME         63

/* ====================================================================== */
/* little-endian loads                                                    */
/* ====================================================================== */

static uint32_t ld32(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
         ((uint32_t)p[3] << 24);
}
static void st32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)v;
  p[1] = (uint8_t)(v >> 8);
  p[2] = (uint8_t)(v >> 16);
  p[3] = (uint8_t)(v >> 24);
}

static int mem_eq(const uint8_t *a, const char *b, uint32_t n) {
  uint32_t i;
  for (i = 0; i < n; i++)
    if (a[i] != (uint8_t)b[i]) return 0;
  return 1;
}

/* ====================================================================== */
/* Ogg CRC                                                                */
/* ====================================================================== */
/* poly 0x04C11DB7, non-reflected, init 0, no final xor (RFC 3533).  The table
 * is built once, on first use; only page 0 of each re-framed stream needs it. */
static uint32_t g_crc_table[256];
static int g_crc_ready;

static void crc_init(void) {
  uint32_t i, j;
  for (i = 0; i < 256; i++) {
    uint32_t r = i << 24;
    for (j = 0; j < 8; j++)
      r = (r & 0x80000000u) ? (r << 1) ^ 0x04C11DB7u : (r << 1);
    g_crc_table[i] = r;
  }
  g_crc_ready = 1;
}

uint32_t xwc_ogg_crc(const uint8_t *buf, uint32_t n) {
  uint32_t c = 0, i;
  if (!g_crc_ready) crc_init();
  for (i = 0; i < n; i++)
    c = (c << 8) ^ g_crc_table[((c >> 24) & 0xffu) ^ buf[i]];
  return c;
}

/* ====================================================================== */
/* Vorbis / codec probing                                                 */
/* ====================================================================== */
int xwc_probe_vorbis(const uint8_t *blob, uint32_t len, int *id_offset,
                     int *channels, int *rate) {
  uint32_t limit = len < 4096 ? len : 4096;
  uint32_t i;
  int found = -1;
  if (!blob || len < VORBIS_ID_LEN) return -1;
  for (i = 0; i + 7 <= limit; i++) {
    if (blob[i] == 0x01 && mem_eq(blob + i + 1, "vorbis", 6)) { found = (int)i; break; }
  }
  if (found < 0) return -1;
  if ((uint32_t)found + 16u > len) return -1;
  {
    uint32_t ch = blob[found + 11];
    uint32_t sr = ld32(blob + found + 12);
    if (ch < 1 || ch > 8) return -1;
    if (sr < 4000 || sr > 384000) return -1;
    if (id_offset) *id_offset = found;
    if (channels) *channels = (int)ch;
    if (rate) *rate = (int)sr;
  }
  return 0;
}

int xwc_probe_codec(const uint8_t *blob, uint32_t len) {
  int id_off, ch, rate;
  if (!blob || len < 4) return XWC_CODEC_UNKNOWN;
  if (xwc_probe_vorbis(blob, len, &id_off, &ch, &rate) == 0) {
    /* Plain .ogg starts with the BOS page, engine-reframed samples have a
     * 16-byte engine header first. */
    if (len >= 4 && mem_eq(blob, "OggS", 4) && id_off > 0) return XWC_CODEC_OGG;
    return XWC_CODEC_VORBIS;
  }
  if (mem_eq(blob, "RIFF", 4)) return XWC_CODEC_RIFF;
  if (mem_eq(blob, "OggS", 4)) return XWC_CODEC_OGG;
  if ((blob[0] == 0xFF) && ((blob[1] & 0xE0u) == 0xE0u)) return XWC_CODEC_MPEG;
  return XWC_CODEC_UNKNOWN;
}

const char *xwc_codec_name(int codec) {
  switch (codec) {
    case XWC_CODEC_VORBIS: return "Vorbis (engine-reframed)";
    case XWC_CODEC_OGG:    return "Ogg Vorbis";
    case XWC_CODEC_PCM16:  return "PCM s16le";
    case XWC_CODEC_RIFF:   return "RIFF/WAVE";
    case XWC_CODEC_MPEG:   return "MPEG audio";
    default:               return "unknown";
  }
}

/* ====================================================================== */
/* Ogg page walking / re-framing                                          */
/* ====================================================================== */
/* Walk complete pages from `start`.  Returns the offset just past the last
 * complete page and stores the page count.  Mirrors xwc.py::_ogg_pages(). */
static uint32_t page_walk(const uint8_t *blob, uint32_t len, uint32_t start,
                          uint32_t *pages) {
  uint32_t p = start;
  uint32_t n = 0;
  while (p + OGG_PAGE_HDR <= len && mem_eq(blob + p, "OggS", 4)) {
    uint32_t nseg = blob[p + 26];
    uint32_t body = 0, i, total;
    if (p + OGG_PAGE_HDR + nseg > len) break;
    for (i = 0; i < nseg; i++) body += blob[p + OGG_PAGE_HDR + i];
    total = OGG_PAGE_HDR + nseg + body;
    if (p + total > len) break;
    p += total;
    n++;
  }
  if (pages) *pages = n;
  return p;
}

int xwc_reframe_ogg(const uint8_t *blob, uint32_t len, uint8_t **out,
                    uint32_t *out_len, xwc_ogg_info *info) {
  int id_off = 0, ch = 0, rate = 0;
  uint32_t pages_start, walk_end, body_bytes, total;
  uint32_t serial, n_pages = 0;
  uint8_t *ogg;

  if (out) *out = NULL;
  if (out_len) *out_len = 0;
  if (!blob || len < VORBIS_ID_LEN + 4) return -1;
  if (xwc_probe_vorbis(blob, len, &id_off, &ch, &rate) != 0) return -1;

  pages_start = (uint32_t)id_off + VORBIS_ID_LEN;
  walk_end = page_walk(blob, len, pages_start, &n_pages);
  if (n_pages == 0 || walk_end <= pages_start) {
    audio_logf(AUDIO_LOG_WARN,
               "xwc: sample has no Ogg pages after the ID header (id_off=%d)\n",
               id_off);
    return -1;
  }
  serial = ld32(blob + pages_start + 14);
  body_bytes = walk_end - pages_start;
  total = OGG_PAGE_HDR + 1u + VORBIS_ID_LEN + body_bytes;

  ogg = (uint8_t *)malloc(total);
  if (!ogg) return -1;

  /* --- synthesised BOS page 0: one 30-byte packet carrying the ID header --- */
  memcpy(ogg, "OggS", 4);
  ogg[4] = 0;             /* stream structure version */
  ogg[5] = 0x02;          /* BOS */
  memset(ogg + 6, 0, 8);  /* granule position 0 */
  st32(ogg + 14, serial);
  st32(ogg + 18, 0);      /* page sequence 0 */
  st32(ogg + 22, 0);      /* CRC placeholder */
  ogg[26] = 1;            /* one segment */
  ogg[27] = VORBIS_ID_LEN;
  memcpy(ogg + 28, blob + id_off, VORBIS_ID_LEN);
  st32(ogg + 22, xwc_ogg_crc(ogg, 28u + VORBIS_ID_LEN));

  memcpy(ogg + 28 + VORBIS_ID_LEN, blob + pages_start, body_bytes);

  if (info) {
    info->channels = ch;
    info->rate = rate;
    info->id_offset = id_off;
    info->pages = (int)n_pages + 1;
    info->serial = serial;
    info->total = total;
    info->dropped_trailer = len - walk_end;
  }
  if (out) *out = ogg; else free(ogg);
  if (out_len) *out_len = total;
  return 0;
}

/* ====================================================================== */
/* Bank open / index                                                      */
/* ====================================================================== */
static const uint8_t *rec_name(const uint8_t *rec) { return rec; }

static int rec_is(const uint8_t *rec, const char *name) {
  uint32_t i;
  for (i = 0; i < 16; i++) {
    char c = (char)rec[i];
    if (name[i] == 0) return c == 0;
    if (c != name[i]) return 0;
  }
  return 0;
}

typedef struct dir_entry {
  const uint8_t *name;
  uint32_t off, size, count, flags, tag, unk14, next, child;
} dir_entry;

static void parse_dir_record(const uint8_t *base, uint32_t at, dir_entry *e) {
  const uint8_t *r = base + at;
  e->name = rec_name(r);
  e->tag = ld32(r + 0x10);
  e->unk14 = ld32(r + 0x14);
  e->next = ld32(r + 0x18);
  e->child = ld32(r + 0x1c);
  e->off = ld32(r + 0x20);
  e->size = ld32(r + 0x24);
  e->count = ld32(r + 0x28);
  e->flags = ld32(r + 0x2c);
}


void xwc_close(xwc_bank *b) {
  if (!b) return;
  af_close(&b->file);
  free(b->samples);
  free(b->names);
  free(b->cache_blob);
  free(b->path);
  free(b);
}

int xwc_open(const char *path, xwc_bank **out) {
  xwc_bank *b;
  uint8_t hdr[HEADER_SIZE];
  uint32_t got = 0, dir_end, nrec, i;
  uint8_t *dir = NULL;
  uint32_t info_at = 0, data_at = 0, desc_at = 0, ver_at = 0;
  int rc = -1;

  if (!out) return -1;
  *out = NULL;
  b = (xwc_bank *)calloc(1, sizeof *b);
  if (!b) return -1;
  b->cache_index = -1;

  b->path = (char *)malloc(strlen(path) + 1);
  if (!b->path) goto fail;
  strcpy(b->path, path);

  if (!af_open(path, &b->file)) goto fail;
  b->file_size = (uint32_t)b->file.size;

  if (!af_read_at(&b->file, 0, hdr, HEADER_SIZE, &got) || got != HEADER_SIZE) {
    audio_logf(AUDIO_LOG_ERROR, "xwc: '%s' shorter than the 0x30 header\n", path);
    goto fail;
  }
  if (!mem_eq(hdr, "MOS DATAFILE2.0", 15) || hdr[15] != 0) {
    audio_logf(AUDIO_LOG_ERROR, "xwc: '%s' is not a MOS DATAFILE2.0 container\n",
               path);
    goto fail;
  }
  b->dir_offset = ld32(hdr + 0x18);
  b->container_data_offset = ld32(hdr + 0x20);
  if (b->dir_offset > b->file_size) {
    audio_logf(AUDIO_LOG_ERROR, "xwc: dir_offset 0x%x past EOF 0x%x\n",
               b->dir_offset, b->file_size);
    goto fail;
  }

  dir_end = b->container_data_offset ? b->container_data_offset : b->file_size;
  if (dir_end < b->dir_offset) goto fail;
  nrec = (dir_end - b->dir_offset) / RECORD_SIZE;
  if (nrec == 0 || nrec > MAX_DIR_RECORDS) {
    audio_logf(AUDIO_LOG_ERROR, "xwc: implausible directory size (%u records)\n",
               nrec);
    goto fail;
  }
  dir = (uint8_t *)malloc(nrec * RECORD_SIZE);
  if (!dir) goto fail;
  if (!af_read_at(&b->file, b->dir_offset, dir, nrec * RECORD_SIZE, &got) ||
      got != nrec * RECORD_SIZE) {
    audio_logf(AUDIO_LOG_ERROR, "xwc: cannot read the directory\n");
    goto fail;
  }

  for (i = 0; i < nrec; i++) {
    const uint8_t *r = dir + i * RECORD_SIZE;
    if (rec_is(r, "VERSION"))  ver_at = i * RECORD_SIZE + 1;
    else if (rec_is(r, "WAVEDATA")) data_at = i * RECORD_SIZE + 1;
    else if (rec_is(r, "WAVEINFO")) info_at = i * RECORD_SIZE + 1;
    else if (rec_is(r, "WAVEDESC")) desc_at = i * RECORD_SIZE + 1;
  }
  if (!info_at || !data_at) {
    audio_logf(AUDIO_LOG_ERROR, "xwc: '%s' lacks %s\n", path,
               !data_at ? "WAVEDATA" : "WAVEINFO");
    goto fail;
  }

  {
    dir_entry ent;
    if (ver_at) {
      parse_dir_record(dir, ver_at - 1, &ent);
      b->version = ent.count;
    }
    parse_dir_record(dir, data_at - 1, &ent);
    b->wavedata_off = ent.off;
    b->wavedata_size = ent.size;
    if (b->wavedata_off > b->file_size) {
      audio_logf(AUDIO_LOG_ERROR, "xwc: WAVEDATA offset past EOF\n");
      goto fail;
    }

    parse_dir_record(dir, info_at - 1, &ent);
    b->sample_count = ent.count;
    if (b->sample_count == 0) {
      audio_logf(AUDIO_LOG_WARN, "xwc: '%s' has no samples\n", path);
      b->sample_count = 0;
    }
    if (b->sample_count > 100000u) {
      audio_logf(AUDIO_LOG_ERROR, "xwc: sample count %u out of range\n",
                 b->sample_count);
      goto fail;
    }
    b->samples = (xwc_sample *)calloc(b->sample_count ? b->sample_count : 1,
                                      sizeof(xwc_sample));
    if (!b->samples) goto fail;
    /* names blob: worst case 64 bytes per sample */
    b->names_len = b->sample_count * 64u + 1u;
    b->names = (char *)calloc(1, b->names_len);
    if (!b->names) goto fail;

    {
      uint8_t *info = (uint8_t *)malloc(ent.size ? ent.size : 1);
      uint32_t p = 0, n = 0, name_used = 0;
      if (!info) goto fail;
      if (ent.size) {
        if (!af_read_at(&b->file, ent.off, info, ent.size, &got) ||
            got != ent.size) {
          free(info);
          audio_logf(AUDIO_LOG_ERROR, "xwc: cannot read WAVEINFO\n");
          goto fail;
        }
      }
      while (p + 12 <= ent.size && n < b->sample_count) {
        uint32_t off = ld32(info + p);
        uint32_t sz = ld32(info + p + 4);
        uint32_t nlen = ld32(info + p + 8);
        uint32_t padded;
        if (nlen > MAX_NAME) nlen = MAX_NAME;
        if (p + 12 + nlen > ent.size) break;
        padded = (ld32(info + p + 8) + 3u) & ~3u;
        b->samples[n].data_offset = off;
        b->samples[n].data_size = sz;
        b->samples[n].name_offset = name_used;
        b->samples[n].name_len = (uint16_t)nlen;
        memcpy(b->names + name_used, info + p + 12, nlen);
        b->names[name_used + nlen] = 0;
        name_used += nlen + 1;
        b->samples[n].codec = XWC_CODEC_UNKNOWN;
        p += 12 + padded;
        n++;
      }
      free(info);
      if (n != b->sample_count) {
        audio_logf(AUDIO_LOG_WARN,
                   "xwc: WAVEINFO parsed %u of %u records (size 0x%x)\n", n,
                   b->sample_count, ent.size);
        b->sample_count = n;
      }
    }
  }

  /* WAVEDESC: two dwords per sample, kept as opaque metadata. */
  if (desc_at) {
    dir_entry ent;
    parse_dir_record(dir, desc_at - 1, &ent);
    if (ent.count && ent.size) {
      uint32_t stride = ent.size / ent.count;
      uint8_t *desc = (uint8_t *)malloc(ent.size);
      if (desc && stride >= 8) {
        if (af_read_at(&b->file, ent.off, desc, ent.size, &got) &&
            got == ent.size) {
          uint32_t k;
          for (k = 0; k < ent.count && k < b->sample_count; k++) {
            b->samples[k].word0 = ld32(desc + k * stride);
            b->samples[k].word1 = ld32(desc + k * stride + 4);
          }
        }
      }
      free(desc);
    }
  }

  free(dir);
  *out = b;
  return 0;

fail:
  free(dir);
  af_close(&b->file);
  free(b->samples);
  free(b->names);
  free(b->path);
  free(b);
  return rc;
}

const char *xwc_sample_name(const xwc_bank *b, int index) {
  if (!b || index < 0 || (uint32_t)index >= b->sample_count) return "";
  return b->names + b->samples[index].name_offset;
}

int xwc_find_sample(const xwc_bank *b, const char *name) {
  uint32_t i;
  if (!b || !name) return -1;
  for (i = 0; i < b->sample_count; i++) {
    const char *n = b->names + b->samples[i].name_offset;
    if (strcmp(n, name) == 0) return (int)i;
  }
  return -1;
}

int xwc_read_sample_raw(xwc_bank *b, int index, uint8_t **out,
                        uint32_t *out_len) {
  xwc_sample *s;
  uint32_t off, len;
  uint8_t *buf;
  uint32_t got = 0;

  if (out) *out = NULL;
  if (out_len) *out_len = 0;
  if (!b || index < 0 || (uint32_t)index >= b->sample_count) return -1;
  s = &b->samples[index];
  if (!s->data_size) return -1;
  off = b->wavedata_off + s->data_offset;
  len = s->data_size;
  if (off >= b->file_size) return -1;
  if (off + len > b->file_size) len = b->file_size - off;   /* last sample pad */
  buf = (uint8_t *)malloc(len);
  if (!buf) return -1;
  if (!af_read_at(&b->file, off, buf, len, &got) || got != len) {
    free(buf);
    audio_logf(AUDIO_LOG_ERROR, "xwc: short read of sample %d (%s)\n", index,
               xwc_sample_name(b, index));
    return -1;
  }
  if (out) *out = buf; else free(buf);
  if (out_len) *out_len = len;
  return 0;
}

int xwc_sample_parse_vorbis(xwc_bank *b, int index) {
  xwc_sample *s;
  uint8_t head[4096];
  uint32_t want, got = 0, off;
  int id_off = 0, ch = 0, rate = 0;

  if (!b || index < 0 || (uint32_t)index >= b->sample_count) return -1;
  s = &b->samples[index];
  if (s->rate && s->channels) return 0;
  if (!s->data_size) return -1;
  off = b->wavedata_off + s->data_offset;
  want = s->data_size < sizeof head ? s->data_size : (uint32_t)sizeof head;
  if (off + want > b->file_size) return -1;
  if (!af_read_at(&b->file, off, head, want, &got) || got != want) return -1;
  if (xwc_probe_vorbis(head, want, &id_off, &ch, &rate) != 0) {
    s->codec = XWC_CODEC_UNKNOWN;
    return -1;
  }
  s->rate = (uint32_t)rate;
  s->channels = (uint8_t)ch;
  return 0;
}

int xwc_sample_codec(xwc_bank *b, int index) {
  xwc_sample *s;
  uint8_t head[512];
  uint32_t want, got = 0, off;
  if (!b || index < 0 || (uint32_t)index >= b->sample_count) return XWC_CODEC_UNKNOWN;
  s = &b->samples[index];
  if (s->codec != XWC_CODEC_UNKNOWN) return s->codec;
  if (!s->data_size) return XWC_CODEC_UNKNOWN;
  off = b->wavedata_off + s->data_offset;
  want = s->data_size < sizeof head ? s->data_size : (uint32_t)sizeof head;
  if (off + want > b->file_size) return XWC_CODEC_UNKNOWN;
  if (!af_read_at(&b->file, off, head, want, &got) || got != want)
    return XWC_CODEC_UNKNOWN;
  s->codec = (uint8_t)xwc_probe_codec(head, want);
  return s->codec;
}

/* ====================================================================== */
/* Stream: payload -> Vorbis -> stereo s16 at the device rate              */
/* ====================================================================== */
#define STREAM_BUF_FRAMES 4096
#define STREAM_DEC_FRAMES 8192      /* >= the Vorbis maximum block size (4096) */

struct xwc_stream {
  xwc_bank *bank;
  int       index;
  stb_vorbis *v;
  uint8_t  *ogg;
  uint32_t  ogg_len;
  int       cached;          /* ogg points into bank->cache_blob            */
  int       src_ch;
  int       src_rate;
  int       dst_rate;
  uint32_t  step_q16;        /* source frames per output frame, 16.16       */
  uint32_t  pos_q16;         /* fractional read cursor, 16.16               */
  int16_t  *buf;             /* decoded stereo frames                       */
  int       buf_cap;
  int       buf_len;
  int16_t  *dec;             /* per-channel-interleaved decode scratch      */
  int       dec_cap;
  int       eof;
  int       loop;
  int       frames_out;
  unsigned  total_frames;    /* stb-reported source frames, 0 = unknown     */
};

static int stream_refill(xwc_stream *s) {
  int consumed, keep, space;

  consumed = (int)(s->pos_q16 >> 16);
  if (consumed > s->buf_len) consumed = s->buf_len;
  keep = s->buf_len - consumed;
  if (consumed > 0) {
    if (keep > 0)
      memmove(s->buf, s->buf + consumed * 2,
              (size_t)keep * 2 * sizeof(int16_t));
    s->buf_len = keep;
    s->pos_q16 -= (uint32_t)consumed << 16;
  }
  space = s->buf_cap - s->buf_len;
  if (space <= 0) return 1;   /* buffer already holds enough */

  for (;;) {
    int got, take;
    int request;
    if (s->eof) return (s->buf_len - (int)(s->pos_q16 >> 16)) >= 2;
    request = space < s->dec_cap ? space : s->dec_cap;
    /* stb writes into *our* interleaved scratch: get_frame_short() would
     * expect an array of channel pointers, which is not what we have. */
    got = stb_vorbis_get_frame_short_interleaved(s->v, s->src_ch, s->dec,
                                                 request * s->src_ch);
    if (got <= 0) {
      if (s->loop) {
        if (stb_vorbis_seek_start(s->v) != 0) {
          s->eof = 1;
          return (s->buf_len - (int)(s->pos_q16 >> 16)) >= 2;
        }
        continue;   /* decode the stream again into the free tail */
      }
      s->eof = 1;
      return (s->buf_len - (int)(s->pos_q16 >> 16)) >= 2;
    }
    take = got < space ? got : space;
    {
      int i;
      if (s->src_ch == 2) {
        memcpy(s->buf + s->buf_len * 2, s->dec,
               (size_t)take * 2 * sizeof(int16_t));
      } else if (s->src_ch == 1) {
        for (i = 0; i < take; i++) {
          s->buf[(s->buf_len + i) * 2 + 0] = s->dec[i];
          s->buf[(s->buf_len + i) * 2 + 1] = s->dec[i];
        }
      } else {
        for (i = 0; i < take; i++) {
          int c;
          int32_t l = 0, r = 0;
          for (c = 0; c < s->src_ch; c++) {
            int32_t v = s->dec[i * s->src_ch + c];
            if (c == 0) l += v;
            else if (c == 1) r += v;
            else { l += v / 2; r += v / 2; }
          }
          s->buf[(s->buf_len + i) * 2 + 0] = (int16_t)l;
          s->buf[(s->buf_len + i) * 2 + 1] = (int16_t)r;
        }
      }
    }
    s->buf_len += take;
    space -= take;
    if (space <= 0) break;
    if ((int)(s->pos_q16 >> 16) + 2 < s->buf_len) break;
  }
  return 1;
}

xwc_stream *xwc_stream_open(xwc_bank *b, int index, int dst_rate) {
  xwc_stream *s;
  uint8_t *raw = NULL;
  uint32_t raw_len = 0;
  uint8_t *ogg = NULL;
  uint32_t ogg_len = 0;
  int codec, err = 0;
  int is_cached = 0;
  stb_vorbis *v;
  stb_vorbis_info vi;

  if (!b || index < 0 || (uint32_t)index >= b->sample_count) return NULL;
  if (dst_rate <= 0) dst_rate = 48000;

  codec = xwc_sample_codec(b, index);

  /* Share the cached blob when it already holds this sample. */
  if (b->cache_index == index && b->cache_blob) {
    ogg = b->cache_blob;
    ogg_len = b->cache_len;
    b->cache_refs++;
    is_cached = 1;
  }

  if (!ogg) {
    if (xwc_read_sample_raw(b, index, &raw, &raw_len) != 0) return NULL;
    if (codec == XWC_CODEC_OGG) {
      ogg = raw;
      ogg_len = raw_len;
      raw = NULL;
    } else if (codec == XWC_CODEC_VORBIS) {
      if (xwc_reframe_ogg(raw, raw_len, &ogg, &ogg_len, NULL) != 0) {
        free(raw);
        audio_logf(AUDIO_LOG_WARN, "xwc: cannot re-frame sample %d (%s)\n",
                   index, xwc_sample_name(b, index));
        return NULL;
      }
      free(raw);
      raw = NULL;
    } else {
      free(raw);
      audio_logf(AUDIO_LOG_WARN, "xwc: sample %d (%s) codec %s is not decodable\n",
                 index, xwc_sample_name(b, index), xwc_codec_name(codec));
      return NULL;
    }
    /* Install in the one-entry cache when nobody is using it; otherwise keep
     * this stream's copy private so the shared one stays alive. */
    if (b->cache_refs == 0) {
      free(b->cache_blob);
      b->cache_blob = ogg;
      b->cache_len = ogg_len;
      b->cache_index = index;
      b->cache_refs = 1;
      is_cached = 1;
    } else {
      is_cached = 0;
    }
  }

  v = stb_vorbis_open_memory(ogg, (int)ogg_len, &err, NULL);
  if (!v) {
    audio_logf(AUDIO_LOG_ERROR,
               "stb_vorbis: open failed for sample %d (%s), error %d\n", index,
               xwc_sample_name(b, index), err);
    if (is_cached) {
      if (b->cache_refs > 0) b->cache_refs--;
    } else {
      free(ogg);
    }
    return NULL;
  }
  vi = stb_vorbis_get_info(v);

  s = (xwc_stream *)calloc(1, sizeof *s);
  if (!s) {
    stb_vorbis_close(v);
    if (is_cached) {
      if (b->cache_refs > 0) b->cache_refs--;
    } else {
      free(ogg);
    }
    return NULL;
  }
  s->bank = b;
  s->index = index;
  s->v = v;
  s->ogg = ogg;
  s->ogg_len = ogg_len;
  s->cached = is_cached;
  s->src_ch = vi.channels > 0 ? vi.channels : 1;
  s->src_rate = vi.sample_rate > 0 ? vi.sample_rate : 44100;
  s->dst_rate = dst_rate;
  s->step_q16 = (uint32_t)(((uint64_t)s->src_rate << 16) / (uint32_t)dst_rate);
  if (s->step_q16 == 0) s->step_q16 = 1;
  s->buf_cap = STREAM_BUF_FRAMES;
  s->buf = (int16_t *)malloc((size_t)s->buf_cap * 2 * sizeof(int16_t));
  s->dec_cap = STREAM_DEC_FRAMES;
  s->dec = (int16_t *)malloc((size_t)s->dec_cap * (size_t)s->src_ch *
                             sizeof(int16_t));
  if (!s->buf || !s->dec) {
    xwc_stream_close(s);
    return NULL;
  }
  s->total_frames = stb_vorbis_stream_length_in_samples(v);
  s->frames_out = (int)s->total_frames;

  b->samples[index].rate = (uint32_t)s->src_rate;
  b->samples[index].channels = (uint8_t)(s->src_ch > 255 ? 255 : s->src_ch);
  if (!b->samples[index].frames) b->samples[index].frames = s->total_frames;

  /* prime the buffer so the first read has something to interpolate */
  stream_refill(s);
  return s;
}

int xwc_stream_read(xwc_stream *s, int16_t *out, int frames) {
  int produced = 0;
  if (!s || !out || frames <= 0) return 0;
  while (produced < frames) {
    int idx = (int)(s->pos_q16 >> 16);
    uint32_t frac = s->pos_q16 & 0xFFFFu;
    int32_t l0, l1, r0, r1;
    if (idx + 1 >= s->buf_len) {
      stream_refill(s);
      idx = (int)(s->pos_q16 >> 16);
      frac = s->pos_q16 & 0xFFFFu;
      if (idx + 1 >= s->buf_len) break;   /* end of stream */
    }
    l0 = s->buf[idx * 2 + 0];
    r0 = s->buf[idx * 2 + 1];
    if (frac == 0) {
      out[produced * 2 + 0] = (int16_t)l0;
      out[produced * 2 + 1] = (int16_t)r0;
    } else {
      l1 = s->buf[(idx + 1) * 2 + 0];
      r1 = s->buf[(idx + 1) * 2 + 1];
      out[produced * 2 + 0] =
          (int16_t)(l0 + (((int64_t)(l1 - l0) * (int64_t)frac) >> 16));
      out[produced * 2 + 1] =
          (int16_t)(r0 + (((int64_t)(r1 - r0) * (int64_t)frac) >> 16));
    }
    produced++;
    s->pos_q16 += s->step_q16;
  }
  return produced;
}

int xwc_stream_eof(const xwc_stream *s) { return s ? s->eof : 1; }
void xwc_stream_set_loop(xwc_stream *s, int loop) { if (s) s->loop = loop; }

void xwc_stream_rewind(xwc_stream *s) {
  if (!s) return;
  stb_vorbis_seek_start(s->v);
  s->pos_q16 = 0;
  s->buf_len = 0;
  s->eof = 0;
  stream_refill(s);
}

int xwc_stream_src_rate(const xwc_stream *s) { return s ? s->src_rate : 0; }
int xwc_stream_src_channels(const xwc_stream *s) { return s ? s->src_ch : 0; }
int xwc_stream_total_frames(const xwc_stream *s) { return s ? s->frames_out : 0; }

void xwc_stream_close(xwc_stream *s) {
  if (!s) return;
  if (s->v) stb_vorbis_close(s->v);
  if (s->cached) {
    /* the blob stays in the bank cache for cheap loop restarts */
    if (s->bank && s->bank->cache_refs > 0) s->bank->cache_refs--;
  } else {
    free(s->ogg);
  }
  free(s->buf);
  free(s->dec);
  free(s);
}
