#ifndef PNG_WRITE_H
#define PNG_WRITE_H

#include <stdint.h>

/* Writes an RGBA8 buffer as a PNG.  Returns 1 on success. */
int png_write_rgba(const char *path, int w, int h, const uint8_t *rgba);

#endif
