#include "fsutil.h"

#include <dirent.h>
#include <errno.h>
#include <pwd.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

void sl_init(StrList *l)
{
	l->items = NULL;
	l->len = l->cap = 0;
}

void sl_push_owned(StrList *l, char *s)
{
	if (l->len == l->cap) {
		l->cap = l->cap ? l->cap * 2 : 16;
		l->items = xrealloc(l->items, l->cap * sizeof *l->items);
	}
	l->items[l->len++] = s;
}

void sl_push(StrList *l, const char *s)
{
	sl_push_owned(l, strdup(s));
}

void sl_free(StrList *l)
{
	for (size_t i = 0; i < l->len; i++)
		free(l->items[i]);
	free(l->items);
	sl_init(l);
}

static int cmp_str(const void *a, const void *b)
{
	return strcmp(*(const char *const *)a, *(const char *const *)b);
}

void sl_sort(StrList *l)
{
	if (l->len > 1)
		qsort(l->items, l->len, sizeof *l->items, cmp_str);
}

int sl_contains(const StrList *l, const char *s)
{
	for (size_t i = 0; i < l->len; i++)
		if (strcmp(l->items[i], s) == 0)
			return 1;
	return 0;
}

void sl_split_commas(StrList *l, const char *s)
{
	if (!s)
		return;
	while (*s) {
		while (*s == ',' || *s == ' ' || *s == '\t')
			s++;
		const char *start = s;
		while (*s && *s != ',')
			s++;
		const char *end = s;
		while (end > start && (end[-1] == ' ' || end[-1] == '\t'))
			end--;
		if (end > start) {
			char *item = xmalloc((size_t)(end - start) + 1);
			memcpy(item, start, (size_t)(end - start));
			item[end - start] = '\0';
			sl_push_owned(l, item);
		}
	}
}

const char *home_dir(void)
{
	static char *cached = NULL;
	if (cached)
		return cached;
	const char *h = getenv("HOME");
	if (!h || !*h) {
		struct passwd *pw = getpwuid(getuid());
		h = (pw && pw->pw_dir) ? pw->pw_dir : "/";
	}
	cached = strdup(h);
	return cached;
}

char *path_join(const char *a, const char *b)
{
	size_t la = strlen(a);
	while (la > 1 && a[la - 1] == '/')
		la--;
	while (*b == '/')
		b++;
	size_t lb = strlen(b);
	char *p = xmalloc(la + 1 + lb + 1);
	memcpy(p, a, la);
	p[la] = '/';
	memcpy(p + la + 1, b, lb);
	p[la + 1 + lb] = '\0';
	return p;
}

char *path_join3(const char *a, const char *b, const char *c)
{
	char *ab = path_join(a, b);
	char *abc = path_join(ab, c);
	free(ab);
	return abc;
}

int path_exists(const char *path)
{
	struct stat st;
	return stat(path, &st) == 0;
}

int path_is_dir(const char *path)
{
	struct stat st;
	return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

long long path_size(const char *path)
{
	struct stat st;
	if (stat(path, &st) != 0)
		return -1;
	return (long long)st.st_size;
}

int mkdir_p(const char *path)
{
	char *tmp = strdup(path);
	size_t len = strlen(tmp);
	while (len > 1 && tmp[len - 1] == '/')
		tmp[--len] = '\0';
	for (char *p = tmp + 1; *p; p++) {
		if (*p != '/')
			continue;
		*p = '\0';
		if (mkdir(tmp, 0755) != 0 && errno != EEXIST) {
			free(tmp);
			return -1;
		}
		*p = '/';
	}
	int rc = 0;
	if (mkdir(tmp, 0755) != 0 && errno != EEXIST)
		rc = -1;
	free(tmp);
	return rc;
}

int list_dir(const char *path, StrList *out, int want_dirs, int want_files)
{
	DIR *d = opendir(path);
	if (!d)
		return -1;
	struct dirent *e;
	while ((e = readdir(d))) {
		if (e->d_name[0] == '.' &&
		    (e->d_name[1] == '\0' || (e->d_name[1] == '.' && e->d_name[2] == '\0')))
			continue;
		char *full = path_join(path, e->d_name);
		int isdir = path_is_dir(full);
		free(full);
		if ((isdir && want_dirs) || (!isdir && want_files))
			sl_push(out, e->d_name);
	}
	closedir(d);
	sl_sort(out);
	return 0;
}

static int has_suffix(const char *s, const char *suffix)
{
	size_t ls = strlen(s), lf = strlen(suffix);
	return ls >= lf && strcmp(s + ls - lf, suffix) == 0;
}

int list_dir_matching(const char *dir, const char *prefix, const char *suffix, StrList *out)
{
	StrList names;
	sl_init(&names);
	if (list_dir(dir, &names, 0, 1) != 0) {
		sl_free(&names);
		return -1;
	}
	for (size_t i = 0; i < names.len; i++) {
		const char *n = names.items[i];
		if (prefix && strncmp(n, prefix, strlen(prefix)) != 0)
			continue;
		if (suffix && !has_suffix(n, suffix))
			continue;
		sl_push_owned(out, path_join(dir, n));
	}
	sl_free(&names);
	sl_sort(out);
	return 0;
}

char *read_file(const char *path, size_t *out_len)
{
	FILE *f = fopen(path, "rb");
	if (!f)
		return NULL;
	if (fseek(f, 0, SEEK_END) != 0) {
		fclose(f);
		return NULL;
	}
	long size = ftell(f);
	if (size < 0 || fseek(f, 0, SEEK_SET) != 0) {
		fclose(f);
		return NULL;
	}
	char *buf = xmalloc((size_t)size + 1);
	size_t got = fread(buf, 1, (size_t)size, f);
	fclose(f);
	buf[got] = '\0';
	if (out_len)
		*out_len = got;
	return buf;
}

/* ---- LineReader ---- */

int lr_open(LineReader *lr, const char *path)
{
	lr->f = fopen(path, "rb");
	if (!lr->f)
		return -1;
	lr->cap = 64 * 1024;
	lr->buf = xmalloc(lr->cap);
	return 0;
}

void lr_close(LineReader *lr)
{
	if (lr->f)
		fclose(lr->f);
	free(lr->buf);
	lr->f = NULL;
	lr->buf = NULL;
	lr->cap = 0;
}

char *lr_next(LineReader *lr, size_t *out_len)
{
	size_t len = 0;
	int c;
	for (;;) {
		c = getc_unlocked(lr->f);
		if (c == EOF) {
			if (len == 0)
				return NULL;
			break;
		}
		if (c == '\n')
			break;
		if (len + 2 > lr->cap) {
			lr->cap *= 2;
			lr->buf = xrealloc(lr->buf, lr->cap);
		}
		lr->buf[len++] = (char)c;
	}
	/* Strip a trailing CR from CRLF files. */
	if (len && lr->buf[len - 1] == '\r')
		len--;
	lr->buf[len] = '\0';
	if (out_len)
		*out_len = len;
	return lr->buf;
}

char *sanitize_filename(const char *s)
{
	size_t n = strlen(s);
	if (n == 0)
		return strdup("unnamed");
	if (n > 120)
		n = 120;
	char *out = xmalloc(n + 1);
	for (size_t i = 0; i < n; i++) {
		unsigned char c = (unsigned char)s[i];
		if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' ||
		    c == '_' || c == '.')
			out[i] = (char)c;
		else
			out[i] = '_';
	}
	out[n] = '\0';
	/* Never emit a name that is just dots. */
	int only_dots = 1;
	for (size_t i = 0; i < n; i++)
		if (out[i] != '.')
			only_dots = 0;
	if (only_dots) {
		free(out);
		return strdup("unnamed");
	}
	return out;
}
