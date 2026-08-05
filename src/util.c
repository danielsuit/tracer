#include "util.h"

#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

void die(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	fputs("tracer: fatal: ", stderr);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
	exit(1);
}

void warn(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	fputs("tracer: ", stderr);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
}

void *xmalloc(size_t n)
{
	void *p = malloc(n ? n : 1);
	if (!p)
		die("out of memory (%zu bytes)", n);
	return p;
}

void *xrealloc(void *p, size_t n)
{
	void *q = realloc(p, n ? n : 1);
	if (!q)
		die("out of memory (%zu bytes)", n);
	return q;
}

/* ---- Arena ---- */

#define ARENA_BLOCK_MIN (256u * 1024u)

struct ArenaBlock {
	ArenaBlock *next;
	size_t used;
	size_t cap;
	char data[];
};

void arena_init(Arena *a)
{
	a->head = NULL;
	a->allocated = 0;
}

void *arena_alloc(Arena *a, size_t n)
{
	n = (n + 15u) & ~(size_t)15u; /* 16-byte align */
	ArenaBlock *b = a->head;
	if (!b || b->cap - b->used < n) {
		size_t cap = n > ARENA_BLOCK_MIN ? n : ARENA_BLOCK_MIN;
		b = xmalloc(sizeof(*b) + cap);
		b->next = a->head;
		b->used = 0;
		b->cap = cap;
		a->head = b;
		a->allocated += cap;
	}
	void *p = b->data + b->used;
	b->used += n;
	return p;
}

char *arena_strndup(Arena *a, const char *s, size_t n)
{
	char *p = arena_alloc(a, n + 1);
	if (n)
		memcpy(p, s, n);
	p[n] = '\0';
	return p;
}

char *arena_strdup(Arena *a, const char *s)
{
	return arena_strndup(a, s, strlen(s));
}

void arena_free(Arena *a)
{
	ArenaBlock *b = a->head;
	while (b) {
		ArenaBlock *next = b->next;
		free(b);
		b = next;
	}
	a->head = NULL;
	a->allocated = 0;
}

/* ---- Sb ---- */

void sb_init(Sb *sb)
{
	sb->cap = 256;
	sb->ptr = xmalloc(sb->cap);
	sb->len = 0;
	sb->ptr[0] = '\0';
}

void sb_free(Sb *sb)
{
	free(sb->ptr);
	sb->ptr = NULL;
	sb->len = sb->cap = 0;
}

void sb_clear(Sb *sb)
{
	sb->len = 0;
	if (sb->ptr)
		sb->ptr[0] = '\0';
}

void sb_reserve(Sb *sb, size_t extra)
{
	if (sb->len + extra + 1 <= sb->cap)
		return;
	size_t cap = sb->cap ? sb->cap : 256;
	while (cap < sb->len + extra + 1)
		cap *= 2;
	sb->ptr = xrealloc(sb->ptr, cap);
	sb->cap = cap;
}

void sb_putc(Sb *sb, char c)
{
	sb_reserve(sb, 1);
	sb->ptr[sb->len++] = c;
	sb->ptr[sb->len] = '\0';
}

void sb_write(Sb *sb, const char *data, size_t len)
{
	if (!len)
		return;
	sb_reserve(sb, len);
	memcpy(sb->ptr + sb->len, data, len);
	sb->len += len;
	sb->ptr[sb->len] = '\0';
}

void sb_puts(Sb *sb, const char *s)
{
	sb_write(sb, s, strlen(s));
}

void sb_printf(Sb *sb, const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	char stackbuf[512];
	int n = vsnprintf(stackbuf, sizeof stackbuf, fmt, ap);
	va_end(ap);
	if (n < 0)
		return;
	if ((size_t)n < sizeof stackbuf) {
		sb_write(sb, stackbuf, (size_t)n);
		return;
	}
	sb_reserve(sb, (size_t)n);
	va_start(ap, fmt);
	vsnprintf(sb->ptr + sb->len, (size_t)n + 1, fmt, ap);
	va_end(ap);
	sb->len += (size_t)n;
}

/* ---- ASCII helpers ---- */

int ascii_lower(int c)
{
	return (c >= 'A' && c <= 'Z') ? c + 32 : c;
}

int str_ieq(const char *a, const char *b)
{
	while (*a && *b) {
		if (ascii_lower((unsigned char)*a) != ascii_lower((unsigned char)*b))
			return 0;
		a++;
		b++;
	}
	return *a == *b;
}

long mem_ifind(const char *hay, size_t hlen, const char *needle, size_t nlen)
{
	if (nlen == 0)
		return 0;
	if (nlen > hlen)
		return -1;
	int first = ascii_lower((unsigned char)needle[0]);
	for (size_t i = 0; i + nlen <= hlen; i++) {
		if (ascii_lower((unsigned char)hay[i]) != first)
			continue;
		size_t j = 1;
		while (j < nlen && ascii_lower((unsigned char)hay[i + j]) == ascii_lower((unsigned char)needle[j]))
			j++;
		if (j == nlen)
			return (long)i;
	}
	return -1;
}

void human_bytes(long long n, char *buf, size_t cap)
{
	static const char *const units[] = {"B", "KB", "MB", "GB", "TB"};
	double v = (double)n;
	int u = 0;
	while (v >= 1024.0 && u < 4) {
		v /= 1024.0;
		u++;
	}
	if (u == 0)
		snprintf(buf, cap, "%lld B", n);
	else
		snprintf(buf, cap, "%.1f %s", v, units[u]);
}
