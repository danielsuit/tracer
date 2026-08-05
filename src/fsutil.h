/* fsutil.h - filesystem helpers: paths, mkdir -p, directory listing, JSONL reader. */
#ifndef TRACER_FSUTIL_H
#define TRACER_FSUTIL_H

#include <stddef.h>
#include <stdio.h>

#include "util.h"

/* A sorted list of owned strings. */
typedef struct {
	char **items;
	size_t len;
	size_t cap;
} StrList;

void sl_init(StrList *l);
void sl_push(StrList *l, const char *s);
void sl_push_owned(StrList *l, char *s);
void sl_free(StrList *l);
void sl_sort(StrList *l);
int sl_contains(const StrList *l, const char *s);
/* Splits a comma-separated list, trimming whitespace, skipping empties. */
void sl_split_commas(StrList *l, const char *s);

const char *home_dir(void);
/* Joins into a static-free heap string the caller owns. */
char *path_join(const char *a, const char *b);
char *path_join3(const char *a, const char *b, const char *c);
int path_exists(const char *path);
int path_is_dir(const char *path);
long long path_size(const char *path);
/* Creates path and all missing parents. Returns 0 on success. */
int mkdir_p(const char *path);

/* Lists directory entries (names only, no "." / ".."), sorted.
 * want_dirs/want_files select entry kinds. Returns 0 on success. */
int list_dir(const char *path, StrList *out, int want_dirs, int want_files);
/* Lists files in dir whose name matches prefix (may be NULL) and suffix (may be
 * NULL), sorted, as full paths. */
int list_dir_matching(const char *dir, const char *prefix, const char *suffix, StrList *out);

/* Reads a whole file into a heap buffer (NUL-terminated). Returns NULL on error. */
char *read_file(const char *path, size_t *out_len);

/* ---- Line reader for JSONL, handles arbitrarily long lines. ---- */
typedef struct {
	FILE *f;
	char *buf;
	size_t cap;
} LineReader;

int lr_open(LineReader *lr, const char *path);
void lr_close(LineReader *lr);
/* Returns pointer to the next line (newline stripped) or NULL at EOF.
 * The buffer is reused between calls. */
char *lr_next(LineReader *lr, size_t *out_len);

/* Replaces characters unsafe for filenames with '_'. Returns a heap string. */
char *sanitize_filename(const char *s);

#endif
