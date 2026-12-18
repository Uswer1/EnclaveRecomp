/* Minimal freestanding C library for the recompiler runtime. */
#ifndef MINI_H
#define MINI_H
#include <stddef.h>
#include <stdint.h>

void *memcpy(void *dst, const void *src, size_t n);
void *memmove(void *dst, const void *src, size_t n);
void *memset(void *dst, int c, size_t n);
int memcmp(const void *a, const void *b, size_t n);
size_t strlen(const char *s);
int strcmp(const char *a, const char *b);
int strncmp(const char *a, const char *b, size_t n);
char *strncpy(char *d, const char *s, size_t n);
char *strcpy(char *d, const char *s);
void srec_logf(const char *fmt, ...);
void *srec_alloc(size_t n);
#endif