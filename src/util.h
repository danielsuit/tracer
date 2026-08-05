/* util.h - allocation helpers, arena, growable byte buffer. */
#ifndef TRACER_UTIL_H
#define TRACER_UTIL_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

void die(const char *fmt, ...) __attribute__((noreturn, format(printf, 1, 2)));
void warn(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

void *xmalloc(size_t n);
void *xrealloc(void *p, size_t n);

/* ---- Arena: bump allocator, freed all at once. ---- */

typedef struct ArenaBlock ArenaBlock;

typedef struct {
	ArenaBlock *head;
	size_t allocated;
} Arena;

void arena_init(Arena *a);
void *arena_alloc(Arena *a, size_t n);
char *arena_strndup(Arena *a, const char *s, size_t n);
char *arena_strdup(Arena *a, const char *s);
void arena_free(Arena *a);

/* ---- Sb: growable byte buffer, always NUL-terminated. ---- */

typedef struct {
	char *ptr;
	size_t len;
	size_t cap;
} Sb;

void sb_init(Sb *sb);
void sb_free(Sb *sb);
void sb_clear(Sb *sb);
void sb_reserve(Sb *sb, size_t extra);
void sb_putc(Sb *sb, char c);
void sb_write(Sb *sb, const char *data, size_t len);
void sb_puts(Sb *sb, const char *s);
void sb_printf(Sb *sb, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

/* Formats a byte count as "1.4 MB" into buf. */
void human_bytes(long long n, char *buf, size_t cap);

/* Case-insensitive ASCII helpers. */
int ascii_lower(int c);
int str_ieq(const char *a, const char *b);
/* Case-insensitive search of needle in haystack[0..hlen). Returns offset or -1. */
long mem_ifind(const char *hay, size_t hlen, const char *needle, size_t nlen);

#endif
