/* codex.c - Codex CLI history: ~/.codex/sessions/YYYY/MM/DD/rollout-*.jsonl
 *          (and ~/.codex/archived_sessions)
 *
 * Codex writes a flat event log rather than one entry per message. Projects are
 * not directories here: every session records its own cwd, so discovery indexes
 * the session files by cwd first. Assistant turns are assembled from the
 * reasoning / function_call / agent_message events that precede each one. */

#include <stdlib.h>
#include <string.h>

#include "../agent.h"
#include "../fsutil.h"
#include "common.h"
#include "idmap.h"

#define SOURCE "codex"
#define UNKNOWN_CWD "<unknown-cwd>"

static const char *const CODEX_NON_ANON_KEYS[] = {"wall_time", "call_id", NULL};

static char *codex_source_path(void)
{
	return path_join(home_dir(), ".codex");
}

/* ---------- cwd index ---------- */

typedef struct {
	char *cwd;
	StrList files;
	long long bytes;
} CwdBucket;

typedef struct {
	CwdBucket *items;
	size_t len, cap;
} CwdIndex;

static CwdIndex g_index;
static int g_index_built;

static CwdBucket *index_bucket(CwdIndex *idx, const char *cwd)
{
	for (size_t i = 0; i < idx->len; i++)
		if (strcmp(idx->items[i].cwd, cwd) == 0)
			return &idx->items[i];
	if (idx->len == idx->cap) {
		idx->cap = idx->cap ? idx->cap * 2 : 16;
		idx->items = xrealloc(idx->items, idx->cap * sizeof *idx->items);
	}
	CwdBucket *b = &idx->items[idx->len++];
	b->cwd = strdup(cwd);
	sl_init(&b->files);
	b->bytes = 0;
	return b;
}

/* Reads only as far as the session_meta / turn_context entry that names the cwd. */
static char *read_session_cwd(const char *path)
{
	LineReader lr;
	if (lr_open(&lr, path) != 0)
		return NULL;

	char *result = NULL;
	Arena a;
	arena_init(&a);
	char *line;
	size_t len;
	int scanned = 0;
	while ((line = lr_next(&lr, &len)) && scanned < 40) {
		scanned++;
		if (len == 0)
			continue;
		Json *entry = json_parse(&a, line, len, NULL);
		if (!entry || entry->type != JS_OBJ)
			continue;
		const char *type = json_get_str(entry, "type");
		if (!type || (strcmp(type, "session_meta") != 0 && strcmp(type, "turn_context") != 0))
			continue;
		const char *cwd = json_get_str(json_get(entry, "payload"), "cwd");
		if (cwd && *cwd) {
			result = strdup(cwd);
			break;
		}
	}
	arena_free(&a);
	lr_close(&lr);
	return result;
}

/* Collects every *.jsonl under root, at any depth. */
static void collect_jsonl_recursive(const char *root, StrList *out)
{
	if (!path_is_dir(root))
		return;
	StrList files;
	sl_init(&files);
	list_dir_matching(root, NULL, ".jsonl", &files);
	for (size_t i = 0; i < files.len; i++)
		sl_push(out, files.items[i]);
	sl_free(&files);

	StrList dirs;
	sl_init(&dirs);
	list_dir(root, &dirs, 1, 0);
	for (size_t i = 0; i < dirs.len; i++) {
		char *sub = path_join(root, dirs.items[i]);
		collect_jsonl_recursive(sub, out);
		free(sub);
	}
	sl_free(&dirs);
}

static void build_index(void)
{
	if (g_index_built)
		return;
	g_index_built = 1;

	StrList files;
	sl_init(&files);
	char *base = codex_source_path();
	char *sessions = path_join(base, "sessions");
	char *archived = path_join(base, "archived_sessions");
	collect_jsonl_recursive(sessions, &files);
	collect_jsonl_recursive(archived, &files);
	free(sessions);
	free(archived);
	free(base);
	sl_sort(&files);

	for (size_t i = 0; i < files.len; i++) {
		char *cwd = read_session_cwd(files.items[i]);
		CwdBucket *b = index_bucket(&g_index, cwd ? cwd : UNKNOWN_CWD);
		sl_push(&b->files, files.items[i]);
		long long sz = path_size(files.items[i]);
		if (sz > 0)
			b->bytes += sz;
		free(cwd);
	}
	sl_free(&files);
}

static char *codex_display_name(const char *cwd)
{
	Sb sb;
	sb_init(&sb);
	if (strcmp(cwd, UNKNOWN_CWD) == 0) {
		sb_puts(&sb, SOURCE ":unknown");
	} else {
		const char *base = strrchr(cwd, '/');
		base = (base && base[1]) ? base + 1 : cwd;
		sb_printf(&sb, "%s:%s", SOURCE, base);
	}
	char *out = strdup(sb.ptr);
	sb_free(&sb);
	return out;
}

static void codex_discover(const Agent *self, ProjectList *out)
{
	build_index();
	for (size_t i = 0; i < g_index.len; i++) {
		CwdBucket *b = &g_index.items[i];
		if (b->files.len == 0)
			continue;
		char *display = codex_display_name(b->cwd);
		pl_push(out, self, b->cwd, display, (long long)b->files.len, b->bytes);
		free(display);
	}
}

/* ---------- session assembly ---------- */

typedef struct {
	SessionBuilder b;
	Json *pending_tool_uses;  /* array, flushed onto the next assistant message */
	Json *pending_thinking;   /* array of strings */
	Json *pending_user_parts; /* images awaiting the user text they belong to */
	const char *pending_user_timestamp;
	IdMap pending_results;    /* call_id -> result envelope */
	IdMap pending_uses;       /* call_id -> Json* tool_use */
	const char *model_provider;
	long long max_input_tokens;
	long long max_cached_input_tokens;
	long long max_output_tokens;
	char *raw_cwd;
} CodexState;

static int thinking_seen(CodexState *st, const char *text)
{
	for (size_t i = 0; i < json_arr_len(st->pending_thinking); i++) {
		Json *v = json_arr_at(st->pending_thinking, i);
		if (json_is_str_eq(v, text))
			return 1;
	}
	return 0;
}

static void add_thinking(CodexState *st, const char *text)
{
	if (!text || !*text || thinking_seen(st, text))
		return;
	json_arr_push(st->b.a, st->pending_thinking, json_new_str(st->b.a, text));
}

static const char *trim_dup(Arena *a, const char *s, size_t len)
{
	size_t start = 0, end = len;
	while (start < end && (s[start] == ' ' || s[start] == '\t' || s[start] == '\n' || s[start] == '\r'))
		start++;
	while (end > start && (s[end - 1] == ' ' || s[end - 1] == '\t' || s[end - 1] == '\n' || s[end - 1] == '\r'))
		end--;
	if (end == start)
		return NULL;
	return arena_strndup(a, s + start, end - start);
}

static const char *join_strings(Arena *a, Json *arr, const char *sep)
{
	if (json_arr_len(arr) == 0)
		return NULL;
	Sb sb;
	sb_init(&sb);
	for (size_t i = 0; i < arr->u.arr.len; i++) {
		if (i)
			sb_puts(&sb, sep);
		Json *v = arr->u.arr.items[i];
		if (v && v->type == JS_STR)
			sb_write(&sb, v->u.str.ptr, v->u.str.len);
	}
	const char *out = arena_strndup(a, sb.ptr, sb.len);
	sb_free(&sb);
	return out;
}

static void reset_pending(CodexState *st)
{
	st->pending_tool_uses = json_new_arr(st->b.a);
	st->pending_thinking = json_new_arr(st->b.a);
}

/* ---------- images ---------- */

/* Percent-encodes everything outside the unreserved set, keeping '/'. */
static void append_uri_path(Sb *sb, const char *path)
{
	static const char hex[] = "0123456789ABCDEF";
	for (const unsigned char *p = (const unsigned char *)path; *p; p++) {
		unsigned char c = *p;
		int safe = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
		           c == '-' || c == '.' || c == '_' || c == '~' || c == '/';
		if (safe) {
			sb_putc(sb, (char)c);
		} else {
			sb_putc(sb, '%');
			sb_putc(sb, hex[c >> 4]);
			sb_putc(sb, hex[c & 0xF]);
		}
	}
}

static Json *make_image_part(Arena *a, const char *type, const char *key, const char *value, size_t vlen,
                             const char *media_type)
{
	Json *source = json_new_obj(a);
	json_obj_set(a, source, "type", json_new_str(a, type));
	if (media_type)
		json_obj_set(a, source, "media_type", json_new_str(a, media_type));
	json_obj_set(a, source, key, json_new_strn(a, value, vlen));
	Json *part = json_new_obj(a);
	json_obj_set(a, part, "type", json_new_str(a, "image"));
	json_obj_set(a, part, "source", source);
	return part;
}

/* Turns a Codex image reference into the normalized image block. */
static Json *build_image_part(Arena *a, const char *url, size_t len)
{
	if (!url || len == 0)
		return NULL;

	if (len > 5 && memcmp(url, "data:", 5) == 0) {
		const char *marker = NULL;
		for (size_t i = 0; i + 8 <= len; i++) {
			if (memcmp(url + i, ";base64,", 8) == 0) {
				marker = url + i;
				break;
			}
		}
		if (marker) {
			const char *comma = memchr(url, ',', len);
			if (comma) {
				/* header is "data:<media-type>[;params]" */
				size_t header_len = (size_t)(comma - url);
				const char *mt_start = url + 5;
				size_t mt_len = header_len - 5;
				for (size_t i = 0; i < mt_len; i++) {
					if (mt_start[i] == ';') {
						mt_len = i;
						break;
					}
				}
				char *media_type = arena_strndup(a, mt_start, mt_len);
				return make_image_part(a, "base64", "data", comma + 1, len - (size_t)(comma + 1 - url),
				                       media_type);
			}
		}
	}
	return make_image_part(a, "url", "url", url, len, NULL);
}

/* Local image paths are recorded relative to the session cwd. */
static Json *build_local_image_part(Arena *a, const char *path, const char *cwd)
{
	Sb uri;
	sb_init(&uri);
	sb_puts(&uri, "file://");
	if (path[0] == '/' || strcmp(cwd, UNKNOWN_CWD) == 0) {
		append_uri_path(&uri, path);
	} else {
		append_uri_path(&uri, cwd);
		sb_putc(&uri, '/');
		append_uri_path(&uri, path);
	}
	Json *part = make_image_part(a, "url", "url", uri.ptr, uri.len, NULL);
	sb_free(&uri);
	return part;
}

static void queue_user_part(CodexState *st, Json *part, const char *timestamp)
{
	if (!part)
		return;
	json_arr_push(st->b.a, st->pending_user_parts, part);
	if (!st->pending_user_timestamp)
		st->pending_user_timestamp = timestamp;
}

/* Emits the queued images as a standalone user message when no user text
 * follows them. */
static void flush_pending_user_parts(CodexState *st, const char *timestamp)
{
	if (json_arr_len(st->pending_user_parts) == 0)
		return;
	Arena *a = st->b.a;
	const char *ts = st->pending_user_timestamp ? st->pending_user_timestamp : timestamp;

	Json *m = json_new_obj(a);
	json_obj_set(a, m, "role", json_new_str(a, "user"));
	json_obj_set(a, m, "content_parts", st->pending_user_parts);
	json_obj_set(a, m, "timestamp", ts ? json_new_str(a, ts) : json_new_null(a));
	json_arr_push(a, st->b.messages, m);
	st->b.user_messages++;
	sb_session_note_time(&st->b, ts);

	st->pending_user_parts = json_new_arr(a);
	st->pending_user_timestamp = NULL;
}

/* True for entries that continue the current user turn, so queued images are
 * held back rather than flushed. */
static int is_user_content_entry(Json *entry)
{
	const char *type = json_get_str(entry, "type");
	if (!type)
		return 0;
	Json *payload = json_get(entry, "payload");
	if (strcmp(type, "event_msg") == 0)
		return json_key_is(payload, "type", "user_message");
	if (strcmp(type, "response_item") == 0)
		return json_key_is(payload, "type", "message") && json_key_is(payload, "role", "user");
	return 0;
}

/* Emits an assistant message from whatever reasoning/tool calls have queued up,
 * optionally with the agent's visible reply text. */
static void emit_assistant(CodexState *st, const char *content, const char *timestamp, int include_thinking)
{
	Arena *a = st->b.a;
	const char *thinking = include_thinking ? join_strings(a, st->pending_thinking, "\n\n") : NULL;
	size_t n_tools = json_arr_len(st->pending_tool_uses);

	if (!content && !thinking && n_tools == 0)
		return;

	Json *m = json_new_obj(a);
	json_obj_set(a, m, "role", json_new_str(a, "assistant"));
	if (content)
		json_obj_set(a, m, "content", json_new_str(a, content));
	if (thinking)
		json_obj_set(a, m, "thinking", json_new_str(a, thinking));
	if (n_tools) {
		/* call_id is internal bookkeeping, not part of the record. */
		for (size_t i = 0; i < n_tools; i++)
			json_obj_remove(json_arr_at(st->pending_tool_uses, i), "_call_id");
		json_obj_set(a, m, "tool_uses", st->pending_tool_uses);
	}
	json_obj_set(a, m, "timestamp", timestamp ? json_new_str(a, timestamp) : json_new_null(a));
	json_arr_push(a, st->b.messages, m);
	st->b.assistant_messages++;
	st->b.tool_uses += (long long)n_tools;
	sb_session_note_time(&st->b, timestamp);
	reset_pending(st);
}

static void flush_pending(CodexState *st, const char *timestamp, int include_thinking)
{
	if (json_arr_len(st->pending_tool_uses) == 0 && json_arr_len(st->pending_thinking) == 0)
		return;
	emit_assistant(st, NULL, timestamp, include_thinking);
}

/* Codex exec results arrive as a text block with a header; split it apart. */
static Json *build_function_output(Arena *a, const char *raw, size_t rawlen)
{
	Json *out = json_new_obj(a);
	Sb body;
	sb_init(&body);
	int in_output = 0;
	int saw_output_line = 0;
	size_t i = 0;
	while (i < rawlen) {
		size_t brk_len = 0;
		size_t eol = next_line_break(raw, rawlen, i, &brk_len);
		size_t llen = eol - i;
		const char *line = raw + i;

		if (!in_output && llen >= 11 && memcmp(line, "Exit code: ", 11) == 0) {
			const char *v = trim_dup(a, line + 11, llen - 11);
			if (v) {
				char *endp = NULL;
				long code = strtol(v, &endp, 10);
				if (endp && *endp == '\0')
					json_obj_set(a, out, "exit_code", json_new_int(a, code));
				else
					json_obj_set(a, out, "exit_code", json_new_str(a, v));
			}
		} else if (!in_output && llen >= 11 && memcmp(line, "Wall time: ", 11) == 0) {
			const char *v = trim_dup(a, line + 11, llen - 11);
			if (v)
				json_obj_set(a, out, "wall_time", json_new_str(a, v));
		} else if (!in_output && llen == 7 && memcmp(line, "Output:", 7) == 0) {
			in_output = 1;
		} else if (in_output) {
			if (saw_output_line)
				sb_putc(&body, '\n');
			sb_write(&body, line, llen);
			saw_output_line = 1;
		}
		i = eol < rawlen ? eol + brk_len : rawlen;
	}
	/* An empty Output: section still records an (empty) output field. */
	if (saw_output_line) {
		const char *text = trim_dup(a, body.ptr, body.len);
		json_obj_set(a, out, "output", json_new_str(a, text ? text : ""));
	}
	sb_free(&body);
	return out;
}

static Json *build_structured_output(Arena *a, Json *parts)
{
	Json *out = json_new_obj(a);
	Sb text;
	sb_init(&text);
	int any = 0;
	Json *raw_parts = json_new_arr(a);
	for (size_t i = 0; i < parts->u.arr.len; i++) {
		Json *part = parts->u.arr.items[i];
		if (part && part->type == JS_OBJ) {
			const char *pt = json_get_str(part, "type");
			if (pt && (strcmp(pt, "text") == 0 || strcmp(pt, "output_text") == 0)) {
				Json *tv = json_get(part, "text");
				const char *t = tv && tv->type == JS_STR ? trim_dup(a, tv->u.str.ptr, tv->u.str.len) : NULL;
				if (t) {
					if (any)
						sb_puts(&text, "\n\n");
					sb_puts(&text, t);
					any = 1;
				}
			} else if (pt && strcmp(pt, "input_image") == 0) {
				Json *url = json_get(part, "image_url");
				if (url && url->type == JS_STR && url->u.str.len) {
					Json *img = build_image_part(a, url->u.str.ptr, url->u.str.len);
					if (img) {
						json_arr_push(a, raw_parts, img);
						continue;
					}
				}
			}
		}
		json_arr_push(a, raw_parts, part);
	}
	if (any)
		json_obj_set(a, out, "text", json_new_strn(a, text.ptr, text.len));
	sb_free(&text);
	if (json_arr_len(raw_parts)) {
		Json *raw = json_new_obj(a);
		json_obj_set(a, raw, "content", raw_parts);
		json_obj_set(a, out, "raw", raw);
	}
	return out;
}

static Json *build_codex_result(Arena *a, Json *payload)
{
	const char *ptype = json_get_str(payload, "type");
	if (!ptype)
		return NULL;

	Json *out = NULL;
	if (strcmp(ptype, "function_call_output") == 0) {
		Json *raw = json_get(payload, "output");
		if (raw && raw->type == JS_ARR)
			out = build_structured_output(a, raw);
		else if (raw && raw->type == JS_STR)
			out = build_function_output(a, raw->u.str.ptr, raw->u.str.len);
		else if (raw) {
			out = json_new_obj(a);
			json_obj_set(a, out, "raw", raw);
		} else {
			out = json_new_obj(a);
		}
	} else if (strcmp(ptype, "custom_tool_call_output") == 0) {
		out = json_new_obj(a);
		Json *raw = json_get(payload, "output");
		Json *parsed = NULL;
		if (raw && raw->type == JS_STR)
			parsed = json_parse(a, raw->u.str.ptr, raw->u.str.len, NULL);
		if (parsed && parsed->type == JS_OBJ) {
			Json *text = json_get(parsed, "output");
			if (text && text->type == JS_STR && text->u.str.len)
				json_obj_set(a, out, "output", text);
			Json *meta = json_get(parsed, "metadata");
			if (meta && meta->type == JS_OBJ) {
				Json *ec = json_get(meta, "exit_code");
				if (ec)
					json_obj_set(a, out, "exit_code", ec);
				Json *dur = json_get(meta, "duration_seconds");
				if (dur)
					json_obj_set(a, out, "duration_seconds", dur);
			}
		} else if (raw && raw->type == JS_STR && raw->u.str.len) {
			json_obj_set(a, out, "output", raw);
		}
	} else {
		return NULL;
	}

	Json *result = json_new_obj(a);
	json_obj_set(a, result, "output", out);
	json_obj_set(a, result, "status", json_new_str(a, "success"));
	return result;
}

static void register_tool_use(CodexState *st, Json *tool_use, const char *call_id)
{
	if (!call_id || !*call_id)
		return;
	Json *ready = idmap_take(&st->pending_results, call_id);
	if (ready) {
		apply_tool_result(st->b.a, tool_use, ready);
		return;
	}
	idmap_put(&st->pending_uses, call_id, tool_use);
}

static void attach_result(CodexState *st, const char *call_id, Json *result)
{
	Json *waiting = idmap_take(&st->pending_uses, call_id);
	if (waiting)
		apply_tool_result(st->b.a, waiting, result);
	else
		idmap_put(&st->pending_results, call_id, result);
}

/* Codex stores tool arguments as an embedded JSON string. */
static Json *parse_tool_arguments(Arena *a, Json *args)
{
	if (!args)
		return json_new_obj(a);
	if (args->type == JS_OBJ)
		return args;
	if (args->type == JS_STR) {
		Json *parsed = json_parse(a, args->u.str.ptr, args->u.str.len, NULL);
		if (parsed && parsed->type == JS_OBJ)
			return parsed;
		Json *o = json_new_obj(a);
		json_obj_set(a, o, "raw", args);
		return o;
	}
	Json *o = json_new_obj(a);
	json_obj_set(a, o, "raw", args);
	return o;
}

static void handle_response_item(CodexState *st, Json *entry, const char *timestamp, int include_thinking)
{
	Arena *a = st->b.a;
	Json *payload = json_get(entry, "payload");
	const char *itype = json_get_str(payload, "type");
	if (!itype)
		return;

	/* A user turn's images arrive here; the text arrives as a later event_msg. */
	if (strcmp(itype, "message") == 0 && json_key_is(payload, "role", "user")) {
		Json *content = json_get(payload, "content");
		for (size_t i = 0; i < json_arr_len(content); i++) {
			Json *part = json_arr_at(content, i);
			if (!part || part->type != JS_OBJ || !json_key_is(part, "type", "input_image"))
				continue;
			Json *url = json_get(part, "image_url");
			if (url && url->type == JS_STR && url->u.str.len)
				queue_user_part(st, build_image_part(a, url->u.str.ptr, url->u.str.len), timestamp);
		}
		return;
	}

	if (strcmp(itype, "function_call") == 0 || strcmp(itype, "custom_tool_call") == 0) {
		Json *tu = json_new_obj(a);
		Json *name = json_get(payload, "name");
		json_obj_set(a, tu, "tool", name ? name : json_new_null(a));
		if (strcmp(itype, "custom_tool_call") == 0) {
			Json *raw_input = json_get(payload, "input");
			if (raw_input && raw_input->type == JS_STR) {
				Json *in = json_new_obj(a);
				json_obj_set(a, in, "patch", raw_input);
				json_obj_set(a, tu, "input", in);
			} else {
				json_obj_set(a, tu, "input", parse_tool_arguments(a, raw_input));
			}
		} else {
			json_obj_set(a, tu, "input", parse_tool_arguments(a, json_get(payload, "arguments")));
		}
		const char *call_id = json_get_str(payload, "call_id");
		if (call_id)
			json_obj_set(a, tu, "_call_id", json_new_str(a, call_id));
		register_tool_use(st, tu, call_id);
		json_arr_push(a, st->pending_tool_uses, tu);
		return;
	}

	if (strcmp(itype, "function_call_output") == 0 || strcmp(itype, "custom_tool_call_output") == 0) {
		const char *call_id = json_get_str(payload, "call_id");
		if (!call_id || !*call_id)
			return;
		Json *result = build_codex_result(a, payload);
		if (result)
			attach_result(st, call_id, result);
		return;
	}

	if (strcmp(itype, "reasoning") == 0 && include_thinking) {
		Json *summary = json_get(payload, "summary");
		for (size_t i = 0; i < json_arr_len(summary); i++) {
			Json *s = json_arr_at(summary, i);
			if (!s || s->type != JS_OBJ)
				continue;
			Json *tv = json_get(s, "text");
			if (tv && tv->type == JS_STR)
				add_thinking(st, trim_dup(a, tv->u.str.ptr, tv->u.str.len));
		}
	}
}

static void handle_user_message(CodexState *st, Json *payload, const char *timestamp, int include_thinking)
{
	Arena *a = st->b.a;
	flush_pending(st, timestamp, include_thinking);

	Json *content = json_get(payload, "message");
	const char *text = content && content->type == JS_STR
	                       ? trim_dup(a, content->u.str.ptr, content->u.str.len)
	                       : NULL;

	/* Images queued from the matching response_item belong to this message; if
	 * there are none, the event may carry its own image references. */
	Json *parts = st->pending_user_parts;
	if (json_arr_len(parts) == 0) {
		parts = json_new_arr(a);
		Json *images = json_get(payload, "images");
		for (size_t i = 0; i < json_arr_len(images); i++) {
			Json *u = json_arr_at(images, i);
			if (u && u->type == JS_STR && u->u.str.len) {
				Json *img = build_image_part(a, u->u.str.ptr, u->u.str.len);
				if (img)
					json_arr_push(a, parts, img);
			}
		}
		Json *locals = json_get(payload, "local_images");
		for (size_t i = 0; i < json_arr_len(locals); i++) {
			Json *pth = json_arr_at(locals, i);
			if (pth && pth->type == JS_STR && pth->u.str.len)
				json_arr_push(a, parts, build_local_image_part(a, pth->u.str.ptr, st->raw_cwd));
		}
	}

	st->pending_user_parts = json_new_arr(a);
	st->pending_user_timestamp = NULL;

	if (!text && json_arr_len(parts) == 0)
		return;

	Json *m = json_new_obj(a);
	json_obj_set(a, m, "role", json_new_str(a, "user"));
	if (text)
		json_obj_set(a, m, "content", json_new_str(a, text));
	if (json_arr_len(parts))
		json_obj_set(a, m, "content_parts", parts);
	json_obj_set(a, m, "timestamp", timestamp ? json_new_str(a, timestamp) : json_new_null(a));
	json_arr_push(a, st->b.messages, m);
	st->b.user_messages++;
	sb_session_note_time(&st->b, timestamp);
}

static void handle_event(CodexState *st, Json *entry, const char *timestamp, int include_thinking)
{
	Arena *a = st->b.a;
	Json *payload = json_get(entry, "payload");
	const char *etype = json_get_str(payload, "type");
	if (!etype)
		return;

	if (strcmp(etype, "token_count") == 0) {
		Json *info = json_get(payload, "info");
		Json *total = json_get(info, "total_token_usage");
		if (total && total->type == JS_OBJ) {
			/* Codex reports running totals, and its input_tokens is
			 * inclusive of cached_input_tokens. */
			long long in = safe_int(json_get(total, "input_tokens"));
			long long cached = safe_int(json_get(total, "cached_input_tokens"));
			long long out = safe_int(json_get(total, "output_tokens"));
			if (in > st->max_input_tokens)
				st->max_input_tokens = in;
			if (cached > st->max_cached_input_tokens)
				st->max_cached_input_tokens = cached;
			if (out > st->max_output_tokens)
				st->max_output_tokens = out;
		}
		return;
	}
	if (strcmp(etype, "agent_reasoning") == 0 && include_thinking) {
		Json *tv = json_get(payload, "text");
		if (tv && tv->type == JS_STR)
			add_thinking(st, trim_dup(a, tv->u.str.ptr, tv->u.str.len));
		return;
	}
	if (strcmp(etype, "user_message") == 0) {
		handle_user_message(st, payload, timestamp, include_thinking);
		return;
	}
	if (strcmp(etype, "agent_message") == 0) {
		Json *content = json_get(payload, "message");
		const char *text = content && content->type == JS_STR
		                       ? trim_dup(a, content->u.str.ptr, content->u.str.len)
		                       : NULL;
		emit_assistant(st, text, timestamp, include_thinking);
		return;
	}
}

static Json *parse_session_file(Arena *a, const char *path, const char *target_cwd, const char *project,
                                int include_thinking)
{
	LineReader lr;
	if (lr_open(&lr, path) != 0)
		return NULL;

	const char *stem;
	{
		const char *base = strrchr(path, '/');
		base = base ? base + 1 : path;
		size_t blen = strlen(base);
		if (blen > 6 && strcmp(base + blen - 6, ".jsonl") == 0)
			blen -= 6;
		stem = arena_strndup(a, base, blen);
	}

	CodexState st;
	memset(&st, 0, sizeof st);
	sb_session_init(&st.b, a, stem);
	reset_pending(&st);
	st.pending_user_parts = json_new_arr(a);
	idmap_init(&st.pending_results);
	idmap_init(&st.pending_uses);
	st.raw_cwd = strdup(UNKNOWN_CWD);

	const char *last_timestamp = NULL;
	char *line;
	size_t len;
	long lineno = 0;
	while ((line = lr_next(&lr, &len))) {
		lineno++;
		if (len == 0)
			continue;
		const char *err = NULL;
		Json *entry = json_parse(a, line, len, &err);
		if (!entry) {
			warn("%s:%ld: skipping malformed JSON (%s)", path, lineno, err);
			continue;
		}
		if (entry->type != JS_OBJ)
			continue;
		st.b.saw_entry = 1;

		const char *timestamp = normalize_timestamp(a, json_get(entry, "timestamp"));
		if (json_arr_len(st.pending_user_parts) && !is_user_content_entry(entry))
			flush_pending_user_parts(&st, last_timestamp ? last_timestamp : timestamp);
		if (timestamp)
			last_timestamp = timestamp;
		const char *type = json_get_str(entry, "type");
		if (!type)
			continue;

		if (strcmp(type, "session_meta") == 0) {
			Json *payload = json_get(entry, "payload");
			const char *cwd = json_get_str(payload, "cwd");
			if (cwd && *cwd) {
				free(st.raw_cwd);
				st.raw_cwd = strdup(cwd);
			}
			const char *id = json_get_str(payload, "id");
			if (id && *id && st.b.session_id == stem)
				st.b.session_id = id;
			if (!st.model_provider) {
				const char *mp = json_get_str(payload, "model_provider");
				if (mp && *mp)
					st.model_provider = mp;
			}
			const char *branch = json_get_str(json_get(payload, "git"), "branch");
			if (branch && *branch && !st.b.git_branch)
				st.b.git_branch = branch;
			const char *ver = json_get_str(payload, "cli_version");
			if (ver && *ver && !st.b.agent_version)
				st.b.agent_version = ver;
		} else if (strcmp(type, "turn_context") == 0) {
			Json *payload = json_get(entry, "payload");
			const char *cwd = json_get_str(payload, "cwd");
			if (cwd && *cwd) {
				free(st.raw_cwd);
				st.raw_cwd = strdup(cwd);
			}
			if (!st.b.model) {
				const char *model = json_get_str(payload, "model");
				if (model && *model)
					st.b.model = model;
			}
		} else if (strcmp(type, "response_item") == 0) {
			handle_response_item(&st, entry, timestamp, include_thinking);
		} else if (strcmp(type, "event_msg") == 0) {
			handle_event(&st, entry, timestamp, include_thinking);
		}
	}
	lr_close(&lr);

	int cwd_matches = strcmp(st.raw_cwd, target_cwd) == 0;
	free(st.raw_cwd);
	idmap_free(&st.pending_results);
	idmap_free(&st.pending_uses);
	if (!cwd_matches)
		return NULL;

	st.b.cached_input_tokens = st.max_cached_input_tokens;
	st.b.input_tokens = st.max_input_tokens - st.max_cached_input_tokens;
	if (st.b.input_tokens < 0)
		st.b.input_tokens = st.max_input_tokens; /* cached not inclusive after all */
	st.b.output_tokens = st.max_output_tokens;
	flush_pending_user_parts(&st, st.b.end_time ? st.b.end_time : last_timestamp);
	flush_pending(&st, st.b.end_time ? st.b.end_time : last_timestamp, include_thinking);

	if (!st.b.model) {
		if (st.model_provider) {
			Sb sb;
			sb_init(&sb);
			sb_printf(&sb, "%s-codex", st.model_provider);
			st.b.model = arena_strndup(a, sb.ptr, sb.len);
			sb_free(&sb);
		} else {
			st.b.model = "codex-unknown";
		}
	}
	return sb_session_finish(&st.b, project, SOURCE);
}

static void codex_parse_project(const Agent *self, const Project *p, const ParseOpts *opts, SessionSink sink,
                                void *ctx)
{
	(void)self;
	build_index();
	CwdBucket *bucket = NULL;
	for (size_t i = 0; i < g_index.len; i++)
		if (strcmp(g_index.items[i].cwd, p->dir_name) == 0)
			bucket = &g_index.items[i];
	if (!bucket)
		return;

	for (size_t i = 0; i < bucket->files.len; i++) {
		Arena a;
		arena_init(&a);
		Json *session = parse_session_file(&a, bucket->files.items[i], p->dir_name, p->display_name,
		                                   opts->include_thinking);
		if (session)
			sink(ctx, session, &a);
		arena_free(&a);
	}
}

const Agent agent_codex = {
    .name = SOURCE,
    .label = "Codex CLI",
    .source_path = codex_source_path,
    .discover = codex_discover,
    .parse_project = codex_parse_project,
    .non_anon_keys = CODEX_NON_ANON_KEYS,
};
