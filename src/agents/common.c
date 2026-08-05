#include "common.h"

#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../fsutil.h"

/* memmem is a POSIX 2008 / BSD extension; provide a fallback. */
static const void *find_bytes(const void *hay, size_t hlen, const void *needle, size_t nlen)
{
	if (nlen == 0)
		return hay;
	if (nlen > hlen)
		return NULL;
	const char *h = hay, *nd = needle;
	for (size_t i = 0; i + nlen <= hlen; i++)
		if (h[i] == nd[0] && memcmp(h + i, nd, nlen) == 0)
			return h + i;
	return NULL;
}

void sb_session_init(SessionBuilder *b, Arena *a, const char *session_id)
{
	memset(b, 0, sizeof *b);
	b->a = a;
	b->messages = json_new_arr(a);
	b->session_id = session_id;
}

void sb_session_note_time(SessionBuilder *b, const char *timestamp)
{
	if (!timestamp)
		return;
	if (!b->start_time)
		b->start_time = timestamp;
	b->end_time = timestamp;
}

Json *sb_session_finish(SessionBuilder *b, const char *project, const char *source)
{
	if (json_arr_len(b->messages) == 0)
		return NULL;

	Arena *a = b->a;
	Json *s = json_new_obj(a);
	json_obj_set(a, s, "session_id", json_new_str(a, b->session_id ? b->session_id : "unknown"));
	json_obj_set(a, s, "model", b->model ? json_new_str(a, b->model) : json_new_null(a));
	json_obj_set(a, s, "git_branch", b->git_branch ? json_new_str(a, b->git_branch) : json_new_null(a));
	if (b->agent_version)
		json_obj_set(a, s, "agent_version", json_new_str(a, b->agent_version));
	json_obj_set(a, s, "start_time", b->start_time ? json_new_str(a, b->start_time) : json_new_null(a));
	json_obj_set(a, s, "end_time", b->end_time ? json_new_str(a, b->end_time) : json_new_null(a));
	json_obj_set(a, s, "messages", b->messages);

	Json *stats = json_new_obj(a);
	json_obj_set(a, stats, "user_messages", json_new_int(a, b->user_messages));
	json_obj_set(a, stats, "assistant_messages", json_new_int(a, b->assistant_messages));
	json_obj_set(a, stats, "tool_uses", json_new_int(a, b->tool_uses));
	json_obj_set(a, stats, "input_tokens", json_new_int(a, b->input_tokens));
	json_obj_set(a, stats, "cached_input_tokens", json_new_int(a, b->cached_input_tokens));
	json_obj_set(a, stats, "cache_write_tokens", json_new_int(a, b->cache_write_tokens));
	json_obj_set(a, stats, "output_tokens", json_new_int(a, b->output_tokens));
	json_obj_set(a, s, "stats", stats);

	json_obj_set(a, s, "project", json_new_str(a, project));
	json_obj_set(a, s, "source", json_new_str(a, source));
	return s;
}

const char *normalize_timestamp(Arena *a, const Json *v)
{
	if (!v)
		return NULL;
	if (v->type == JS_STR)
		return v->u.str.len ? v->u.str.ptr : NULL;
	if (v->type == JS_NUM) {
		double ms = v->u.num.val;
		time_t secs = (time_t)(ms / 1000.0);
		int frac = (int)(ms - (double)secs * 1000.0);
		struct tm tmv;
		if (!gmtime_r(&secs, &tmv))
			return NULL;
		char buf[64];
		int n = snprintf(buf, sizeof buf, "%04d-%02d-%02dT%02d:%02d:%02d.%03d+00:00", tmv.tm_year + 1900,
		                 tmv.tm_mon + 1, tmv.tm_mday, tmv.tm_hour, tmv.tm_min, tmv.tm_sec, frac);
		return arena_strndup(a, buf, (size_t)n);
	}
	return NULL;
}

long long safe_int(const Json *v)
{
	if (!v)
		return 0;
	if (v->type == JS_NUM)
		return (long long)v->u.num.val;
	if (v->type == JS_BOOL)
		return v->u.boolean;
	return 0;
}

const char *join_text_blocks(Arena *a, const Json *blocks, const char *type_name, const char *field,
                             const char *sep)
{
	if (!blocks)
		return NULL;
	if (blocks->type == JS_STR)
		return blocks->u.str.len ? blocks->u.str.ptr : NULL;
	if (blocks->type != JS_ARR)
		return NULL;

	Sb out;
	sb_init(&out);
	int any = 0;
	for (size_t i = 0; i < blocks->u.arr.len; i++) {
		Json *b = blocks->u.arr.items[i];
		if (!b || b->type != JS_OBJ)
			continue;
		if (type_name && !json_key_is(b, "type", type_name))
			continue;
		Json *t = json_get(b, field);
		if (!t || t->type != JS_STR || t->u.str.len == 0)
			continue;
		if (any)
			sb_puts(&out, sep);
		sb_write(&out, t->u.str.ptr, t->u.str.len);
		any = 1;
	}
	const char *result = NULL;
	if (any)
		result = arena_strndup(a, out.ptr, out.len);
	sb_free(&out);
	return result;
}

/* ---- tool-result shaping ---- */

size_t next_line_break(const char *s, size_t len, size_t from, size_t *brk_len)
{
	for (size_t i = from; i < len; i++) {
		unsigned char c = (unsigned char)s[i];
		if (c == '\r') {
			*brk_len = (i + 1 < len && s[i + 1] == '\n') ? 2 : 1;
			return i;
		}
		if (c == '\n' || c == 0x0B || c == 0x0C || c == 0x1C || c == 0x1D || c == 0x1E) {
			*brk_len = 1;
			return i;
		}
		if (c == 0xC2 && i + 1 < len && (unsigned char)s[i + 1] == 0x85) { /* U+0085 NEL */
			*brk_len = 2;
			return i;
		}
		if (c == 0xE2 && i + 2 < len && (unsigned char)s[i + 1] == 0x80 &&
		    ((unsigned char)s[i + 2] == 0xA8 || (unsigned char)s[i + 2] == 0xA9)) { /* U+2028/9 */
			*brk_len = 3;
			return i;
		}
	}
	*brk_len = 0;
	return len;
}

/* Strips "  123→" line-number prefixes so a Read result compares equal to the
 * text extracted from it. */
static void normalize_comparable(const char *s, size_t n, Sb *out)
{
	size_t i = 0;
	/* trim leading/trailing whitespace */
	while (i < n && (s[i] == ' ' || s[i] == '\n' || s[i] == '\t' || s[i] == '\r'))
		i++;
	size_t end = n;
	while (end > i && (s[end - 1] == ' ' || s[end - 1] == '\n' || s[end - 1] == '\t' || s[end - 1] == '\r'))
		end--;

	int first = 1;
	while (i < end) {
		size_t brk_len = 0;
		size_t eol = next_line_break(s, end, i, &brk_len);
		size_t ls = i;
		while (ls < eol && (s[ls] == ' ' || s[ls] == '\t'))
			ls++;
		size_t digits = ls;
		while (digits < eol && s[digits] >= '0' && s[digits] <= '9')
			digits++;
		/* U+2192 RIGHTWARDS ARROW is 0xE2 0x86 0x92 */
		if (digits > ls && digits + 3 <= eol && (unsigned char)s[digits] == 0xE2 &&
		    (unsigned char)s[digits + 1] == 0x86 && (unsigned char)s[digits + 2] == 0x92)
			ls = digits + 3;
		else
			ls = i;
		if (!first)
			sb_putc(out, '\n');
		sb_write(out, s + ls, eol - ls);
		first = 0;
		i = eol < end ? eol + brk_len : end;
	}
	/* trim the assembled result */
	while (out->len && (out->ptr[out->len - 1] == ' ' || out->ptr[out->len - 1] == '\n'))
		out->len--;
	if (out->ptr)
		out->ptr[out->len] = '\0';
}

int text_matches_tool_result(const char *value, size_t vlen, const char *text)
{
	if (!text)
		return 0;
	size_t tlen = strlen(text);

	/* trim value */
	size_t vs = 0, ve = vlen;
	while (vs < ve && (value[vs] == ' ' || value[vs] == '\n' || value[vs] == '\t' || value[vs] == '\r'))
		vs++;
	while (ve > vs && (value[ve - 1] == ' ' || value[ve - 1] == '\n' || value[ve - 1] == '\t' ||
	                   value[ve - 1] == '\r'))
		ve--;
	size_t trimmed_len = ve - vs;

	if (trimmed_len == tlen && memcmp(value + vs, text, tlen) == 0)
		return 1;

	Sb cv, ct;
	sb_init(&cv);
	sb_init(&ct);
	normalize_comparable(value, vlen, &cv);
	normalize_comparable(text, tlen, &ct);
	int match = 0;
	if (cv.len && ct.len) {
		if (cv.len == ct.len && memcmp(cv.ptr, ct.ptr, cv.len) == 0)
			match = 1;
		else if (cv.len < ct.len && find_bytes(ct.ptr, ct.len, cv.ptr, cv.len))
			match = 1;
		else if (ct.len < cv.len && find_bytes(cv.ptr, cv.len, ct.ptr, ct.len))
			match = 1;
	} else if (cv.len == 0 && ct.len == 0) {
		match = 1;
	}
	sb_free(&cv);
	sb_free(&ct);
	if (match)
		return 1;

	/* "Error: <text>" wrapping */
	if (trimmed_len > 7 && memcmp(value + vs, "Error: ", 7) == 0) {
		size_t rs = vs + 7, re = ve;
		while (rs < re && (value[rs] == ' ' || value[rs] == '\n'))
			rs++;
		while (re > rs && (value[re - 1] == ' ' || value[re - 1] == '\n'))
			re--;
		if (re - rs == tlen && memcmp(value + rs, text, tlen) == 0)
			return 1;
	}
	return 0;
}

Json *prune_empty(Arena *a, Json *v)
{
	if (!v)
		return NULL;
	if (v->type == JS_NULL)
		return NULL;
	if (v->type == JS_STR)
		return v->u.str.len ? v : NULL;
	if (v->type == JS_ARR) {
		Json *out = json_new_arr(a);
		for (size_t i = 0; i < v->u.arr.len; i++) {
			Json *c = prune_empty(a, v->u.arr.items[i]);
			if (c)
				json_arr_push(a, out, c);
		}
		return out->u.arr.len ? out : NULL;
	}
	if (v->type == JS_OBJ) {
		Json *out = json_new_obj(a);
		for (size_t i = 0; i < v->u.obj.len; i++) {
			Json *c = prune_empty(a, v->u.obj.items[i].val);
			if (!c)
				continue;
			/* Preserve original key order; keys are unique in practice. */
			if (out->u.obj.len == out->u.obj.cap) {
				size_t cap = out->u.obj.cap ? out->u.obj.cap * 2 : 8;
				JsonMember *items = arena_alloc(a, cap * sizeof *items);
				if (out->u.obj.len)
					memcpy(items, out->u.obj.items, out->u.obj.len * sizeof *items);
				out->u.obj.items = items;
				out->u.obj.cap = cap;
			}
			out->u.obj.items[out->u.obj.len++] = (JsonMember){.key = v->u.obj.items[i].key,
			                                                  .klen = v->u.obj.items[i].klen,
			                                                  .val = c};
		}
		return out->u.obj.len ? out : NULL;
	}
	return v;
}

Json *drop_duplicate_text(Arena *a, Json *v, const char *text, const char *key)
{
	if (!v || !text)
		return v;
	if (v->type == JS_OBJ) {
		for (size_t i = 0; i < v->u.obj.len; i++)
			v->u.obj.items[i].val =
			    drop_duplicate_text(a, v->u.obj.items[i].val, text, v->u.obj.items[i].key);
		return v;
	}
	if (v->type == JS_ARR) {
		/* Array items are checked unconditionally: the enclosing key does not
		 * carry over, so any string element that restates the output is dropped. */
		for (size_t i = 0; i < v->u.arr.len; i++)
			v->u.arr.items[i] = drop_duplicate_text(a, v->u.arr.items[i], text, NULL);
		return v;
	}
	if (v->type == JS_STR) {
		int eligible = !key || strcmp(key, "stdout") == 0 || strcmp(key, "content") == 0 ||
		               strcmp(key, "text") == 0;
		if (eligible && text_matches_tool_result(v->u.str.ptr, v->u.str.len, text))
			return json_new_null(a);
	}
	return v;
}

Json *drop_redundant_result_fields(Arena *a, Json *v)
{
	if (!v)
		return NULL;
	if (v->type == JS_ARR) {
		for (size_t i = 0; i < v->u.arr.len; i++)
			v->u.arr.items[i] = drop_redundant_result_fields(a, v->u.arr.items[i]);
		return v;
	}
	if (v->type != JS_OBJ)
		return v;

	int is_create = json_key_is(v, "type", "create");
	Json *out = json_new_obj(a);
	for (size_t i = 0; i < v->u.obj.len; i++) {
		const char *k = v->u.obj.items[i].key;
		/* These repeat content already present in the assistant's tool input. */
		if (strcmp(k, "oldString") == 0 || strcmp(k, "newString") == 0 ||
		    strcmp(k, "structuredPatch") == 0)
			continue;
		if (is_create && strcmp(k, "content") == 0)
			continue;
		json_obj_set(a, out, k, drop_redundant_result_fields(a, v->u.obj.items[i].val));
	}
	return out;
}

void apply_tool_result(Arena *a, Json *tool_use, Json *result)
{
	if (!tool_use || !result)
		return;
	Json *output = json_get(result, "output");
	if (output && !(output->type == JS_OBJ && output->u.obj.len == 0))
		json_obj_set(a, tool_use, "output", output);
	Json *status = json_get(result, "status");
	if (status)
		json_obj_set(a, tool_use, "status", status);
}

char *unique_project_name(const char *source, const char *dir, StrList *used)
{
	/* Offsets of the path separators, so the name can be extended one
	 * component at a time from the right. */
	size_t len = strlen(dir);
	Sb name;
	sb_init(&name);

	size_t start = len;
	char *result = NULL;
	for (;;) {
		/* Move `start` back to just after the previous separator. */
		size_t next = start;
		while (next > 0 && dir[next - 1] == '/')
			next--;
		while (next > 0 && dir[next - 1] != '/')
			next--;
		if (next == start && start == 0)
			break;

		sb_clear(&name);
		sb_puts(&name, source);
		sb_putc(&name, ':');
		size_t end = len;
		while (end > next && dir[end - 1] == '/')
			end--;
		sb_write(&name, dir + next, end - next);

		if (name.len > strlen(source) + 1 && !sl_contains(used, name.ptr)) {
			result = strdup(name.ptr);
			break;
		}
		if (next == 0)
			break;
		start = next;
	}

	if (!result) {
		/* The whole path is already taken, or there was nothing to name it
		 * after; fall back to something unique rather than merging projects. */
		sb_clear(&name);
		sb_printf(&name, "%s:%s", source, dir[0] ? dir : "unknown");
		for (int n = 2; sl_contains(used, name.ptr); n++) {
			sb_clear(&name);
			sb_printf(&name, "%s:%s (%d)", source, dir[0] ? dir : "unknown", n);
		}
		result = strdup(name.ptr);
	}

	sl_push(used, result);
	sb_free(&name);
	return result;
}

/* ---- Claude project names ---- */

char *claude_project_display_name(const char *dir_name)
{
	/* Directory names are the absolute cwd with '/' replaced by '-'. Strip the
	 * home prefix so the label is the project path, not the machine layout. */
	StrList parts;
	sl_init(&parts);
	const char *p = dir_name;
	while (*p == '-')
		p++;
	const char *start = p;
	for (;; p++) {
		if (*p == '-' || *p == '\0') {
			char *seg = xmalloc((size_t)(p - start) + 1);
			memcpy(seg, start, (size_t)(p - start));
			seg[p - start] = '\0';
			sl_push_owned(&parts, seg);
			if (*p == '\0')
				break;
			start = p + 1;
		}
	}

	long home_idx = -1;
	for (size_t i = 0; i < parts.len; i++) {
		if (strcmp(parts.items[i], "Users") == 0 || strcmp(parts.items[i], "home") == 0) {
			home_idx = (long)i;
			break;
		}
	}

	static const char *const common_dirs[] = {"Documents", "Downloads", "Desktop", NULL};
	size_t first = 0;
	int have_meaningful = 0;
	if (home_idx >= 0) {
		size_t after_user = (size_t)home_idx + 2; /* skip "Users", "<name>" */
		int is_common = 0;
		if (parts.len > after_user)
			for (int k = 0; common_dirs[k]; k++)
				if (strcmp(parts.items[after_user], common_dirs[k]) == 0)
					is_common = 1;
		if (parts.len > after_user + 1 && is_common) {
			first = after_user + 1;
			have_meaningful = 1;
		} else if (parts.len > after_user && !is_common) {
			first = after_user;
			have_meaningful = 1;
		}
	} else if (parts.len) {
		first = 0;
		have_meaningful = 1;
	}

	Sb out;
	sb_init(&out);
	if (have_meaningful) {
		for (size_t i = first; i < parts.len; i++) {
			if (i > first)
				sb_putc(&out, '-');
			sb_puts(&out, parts.items[i]);
		}
	}
	if (out.len == 0 && home_idx >= 0) {
		size_t after_user = (size_t)home_idx + 2;
		if (parts.len == after_user + 1) {
			int is_common = 0;
			for (int k = 0; common_dirs[k]; k++)
				if (strcmp(parts.items[after_user], common_dirs[k]) == 0)
					is_common = 1;
			if (is_common)
				sb_printf(&out, "~%s", parts.items[after_user]);
		}
		if (out.len == 0 && parts.len == after_user)
			sb_puts(&out, "~home");
	}
	if (out.len == 0) {
		const char *q = dir_name;
		while (*q == '-')
			q++;
		size_t l = strlen(q);
		while (l && q[l - 1] == '-')
			l--;
		if (l)
			sb_write(&out, q, l);
		else
			sb_puts(&out, "unknown");
	}

	char *result = strdup(out.ptr);
	sb_free(&out);
	sl_free(&parts);
	return result;
}
