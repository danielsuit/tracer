/* claude.c - Claude Code history, read from ~/.claude/projects/
 *
 * Each project directory holds one JSONL file per session, plus optional
 * <session-id>/subagents/agent-*.jsonl files for subagent transcripts, which are
 * merged by timestamp into one extra session record. */

#include <stdlib.h>
#include <string.h>

#include "../agent.h"
#include "../clean.h"
#include "../fsutil.h"
#include "common.h"
#include "idmap.h"

#define SOURCE "claude"

static const char *const CLAUDE_NON_ANON_KEYS[] = {"sourceToolAssistantUUID", NULL};

static char *claude_projects_dir(void)
{
	return path_join(home_dir(), ".claude/projects");
}

static char *claude_source_path(void)
{
	return path_join(home_dir(), ".claude");
}

/* ---------- discovery ---------- */

/* Collects agent-*.jsonl at any depth under a subagents/ directory. Workflow
 * runs nest them two levels deeper, under subagents/workflows/wf_<id>, so a
 * flat listing silently misses those transcripts and the tokens they cost. */
static void collect_subagent_files(const char *dir, StrList *out)
{
	list_dir_matching(dir, "agent-", ".jsonl", out);

	StrList subdirs;
	sl_init(&subdirs);
	if (list_dir(dir, &subdirs, 1, 0) == 0) {
		for (size_t i = 0; i < subdirs.len; i++) {
			char *nested = path_join(dir, subdirs.items[i]);
			collect_subagent_files(nested, out);
			free(nested);
		}
	}
	sl_free(&subdirs);
}

/* Session directories holding subagent transcripts. Returns full paths. */
static void find_subagent_sessions(const char *project_dir, StrList *out)
{
	StrList dirs;
	sl_init(&dirs);
	if (list_dir(project_dir, &dirs, 1, 0) != 0) {
		sl_free(&dirs);
		return;
	}
	for (size_t i = 0; i < dirs.len; i++) {
		char *sub = path_join3(project_dir, dirs.items[i], "subagents");
		if (path_is_dir(sub)) {
			StrList agents;
			sl_init(&agents);
			collect_subagent_files(sub, &agents);
			if (agents.len)
				sl_push_owned(out, path_join(project_dir, dirs.items[i]));
			sl_free(&agents);
		}
		free(sub);
	}
	sl_free(&dirs);
	sl_sort(out);
}

static void claude_discover(const Agent *self, ProjectList *out)
{
	char *projects_dir = claude_projects_dir();
	StrList dirs;
	sl_init(&dirs);
	if (list_dir(projects_dir, &dirs, 1, 0) != 0) {
		sl_free(&dirs);
		free(projects_dir);
		return;
	}

	for (size_t i = 0; i < dirs.len; i++) {
		char *pdir = path_join(projects_dir, dirs.items[i]);

		StrList files;
		sl_init(&files);
		list_dir_matching(pdir, NULL, ".jsonl", &files);
		long long count = (long long)files.len;
		long long bytes = 0;
		for (size_t k = 0; k < files.len; k++) {
			long long sz = path_size(files.items[k]);
			if (sz > 0)
				bytes += sz;
		}
		sl_free(&files);

		StrList subs;
		sl_init(&subs);
		find_subagent_sessions(pdir, &subs);
		for (size_t k = 0; k < subs.len; k++) {
			char *sadir = path_join(subs.items[k], "subagents");
			StrList agents;
			sl_init(&agents);
			collect_subagent_files(sadir, &agents);
			for (size_t j = 0; j < agents.len; j++) {
				long long sz = path_size(agents.items[j]);
				if (sz > 0)
					bytes += sz;
			}
			count += (agents.len > 0);
			sl_free(&agents);
			free(sadir);
		}
		sl_free(&subs);

		if (count > 0) {
			char *display = claude_project_display_name(dirs.items[i]);
			pl_push(out, self, dirs.items[i], display, count, bytes);
			free(display);
		}
		free(pdir);
	}
	sl_free(&dirs);
	free(projects_dir);
}

/* ---------- tool result shaping ---------- */

static int is_blank_str(const char *s, size_t len)
{
	for (size_t i = 0; i < len; i++)
		if (s[i] != ' ' && s[i] != '\t' && s[i] != '\n' && s[i] != '\r')
			return 0;
	return 1;
}

static const char *trim_or_null(Arena *a, const char *s, size_t len)
{
	size_t start = 0, end = len;
	while (start < end && (s[start] == ' ' || s[start] == '\t' || s[start] == '\n' || s[start] == '\r'))
		start++;
	while (end > start && (s[end - 1] == ' ' || s[end - 1] == '\t' || s[end - 1] == '\n' || s[end - 1] == '\r'))
		end--;
	if (end == start)
		return NULL;
	if (start == 0 && end == len)
		return s;
	return arena_strndup(a, s + start, end - start);
}

/* A trimmed string, unless it is blank or a large binary payload. */
static const char *normalize_result_text(Arena *a, const Json *v)
{
	if (!v || v->type != JS_STR)
		return NULL;
	if (is_large_binary_string(v->u.str.ptr, v->u.str.len))
		return NULL;
	return trim_or_null(a, v->u.str.ptr, v->u.str.len);
}

static const char *extract_result_text(Arena *a, const Json *v)
{
	if (!v)
		return NULL;
	if (v->type == JS_STR)
		return normalize_result_text(a, v);
	if (v->type == JS_ARR) {
		Sb out;
		sb_init(&out);
		int any = 0;
		for (size_t i = 0; i < v->u.arr.len; i++) {
			Json *part = v->u.arr.items[i];
			if (!part || part->type != JS_OBJ || !json_key_is(part, "type", "text"))
				continue;
			const char *t = normalize_result_text(a, json_get(part, "text"));
			if (!t)
				continue;
			if (any)
				sb_puts(&out, "\n\n");
			sb_puts(&out, t);
			any = 1;
		}
		const char *result = any ? arena_strndup(a, out.ptr, out.len) : NULL;
		sb_free(&out);
		return result;
	}
	if (v->type != JS_OBJ)
		return NULL;
	static const char *const fields[] = {"stdout", "content", "text", NULL};
	for (int i = 0; fields[i]; i++) {
		const char *t = normalize_result_text(a, json_get(v, fields[i]));
		if (t)
			return t;
	}
	Json *file = json_get(v, "file");
	if (file && file->type == JS_OBJ)
		return normalize_result_text(a, json_get(file, "content"));
	return NULL;
}

static int obj_is_only_text_type(const Json *v)
{
	return v && v->type == JS_OBJ && v->u.obj.len == 1 && v->u.obj.items[0].klen == 4 &&
	       memcmp(v->u.obj.items[0].key, "type", 4) == 0 && json_is_str_eq(v->u.obj.items[0].val, "text");
}

/* Splits a tool_result content payload into plain text plus whatever structure
 * is left over once the text has been lifted out. */
static void parse_result_content(Arena *a, Json *content, const char **out_text, Json **out_raw)
{
	*out_text = NULL;
	*out_raw = NULL;
	if (!content)
		return;

	if (content->type == JS_STR) {
		const char *t = normalize_result_text(a, content);
		if (t) {
			*out_text = t;
			return;
		}
		if (is_large_binary_string(content->u.str.ptr, content->u.str.len))
			*out_raw = content;
		return;
	}

	if (content->type == JS_ARR) {
		Sb text;
		sb_init(&text);
		int any = 0;
		Json *raw_parts = json_new_arr(a);
		for (size_t i = 0; i < content->u.arr.len; i++) {
			Json *part = content->u.arr.items[i];
			if (part && part->type == JS_OBJ && json_key_is(part, "type", "text")) {
				const char *pt = extract_result_text(a, part);
				if (pt) {
					if (any)
						sb_puts(&text, "\n\n");
					sb_puts(&text, pt);
					any = 1;
				}
				Json *raw_part = prune_empty(a, drop_duplicate_text(a, part, pt, NULL));
				if (raw_part && !obj_is_only_text_type(raw_part))
					json_arr_push(a, raw_parts, raw_part);
				continue;
			}
			json_arr_push(a, raw_parts, part);
		}
		if (any) {
			/* Must copy: trim_or_null can alias `text`, which is freed below. */
			const char *trimmed = trim_or_null(a, text.ptr, text.len);
			*out_text = trimmed ? arena_strdup(a, trimmed) : NULL;
		}
		sb_free(&text);
		*out_raw = prune_empty(a, raw_parts);
		return;
	}

	if (content->type == JS_OBJ) {
		const char *t = extract_result_text(a, content);
		*out_text = t;
		Json *raw = prune_empty(a, drop_duplicate_text(a, content, t, NULL));
		if (obj_is_only_text_type(raw))
			raw = NULL;
		*out_raw = raw;
		return;
	}

	*out_raw = prune_empty(a, content);
}

/* Collects base64 blobs already present in raw_content, so the same bytes are
 * not carried a second time inside toolUseResult. */
static void collect_b64_blobs(const Json *v, StrList *out)
{
	if (!v)
		return;
	if (v->type == JS_OBJ) {
		Json *src = json_get(v, "source");
		if (src && src->type == JS_OBJ && json_key_is(src, "type", "base64")) {
			const char *data = json_get_str(src, "data");
			if (data && *data)
				sl_push(out, data);
		}
		for (size_t i = 0; i < v->u.obj.len; i++)
			collect_b64_blobs(v->u.obj.items[i].val, out);
	} else if (v->type == JS_ARR) {
		for (size_t i = 0; i < v->u.arr.len; i++)
			collect_b64_blobs(v->u.arr.items[i], out);
	}
}

static Json *drop_matching_b64(Arena *a, Json *v, const StrList *blobs, const char *key)
{
	if (!v)
		return NULL;
	if (v->type == JS_OBJ) {
		for (size_t i = 0; i < v->u.obj.len; i++)
			v->u.obj.items[i].val =
			    drop_matching_b64(a, v->u.obj.items[i].val, blobs, v->u.obj.items[i].key);
		return v;
	}
	if (v->type == JS_ARR) {
		for (size_t i = 0; i < v->u.arr.len; i++)
			v->u.arr.items[i] = drop_matching_b64(a, v->u.arr.items[i], blobs, key);
		return v;
	}
	if (v->type == JS_STR && key && strcmp(key, "base64") == 0 && sl_contains(blobs, v->u.str.ptr))
		return json_new_null(a);
	return v;
}

static Json *sanitize_tool_use_result(Arena *a, Json *tur, const char *text, Json *raw_content)
{
	if (!tur)
		return NULL;

	if (tur->type == JS_STR) {
		if (is_large_binary_string(tur->u.str.ptr, tur->u.str.len)) {
			Json *o = json_new_obj(a);
			json_obj_set(a, o, "text", tur);
			return o;
		}
		const char *st = trim_or_null(a, tur->u.str.ptr, tur->u.str.len);
		if (!st || text_matches_tool_result(st, strlen(st), text))
			return NULL;
		Json *o = json_new_obj(a);
		json_obj_set(a, o, "text", json_new_str(a, st));
		return o;
	}

	StrList blobs;
	sl_init(&blobs);
	collect_b64_blobs(raw_content, &blobs);
	Json *sanitized = blobs.len ? drop_matching_b64(a, tur, &blobs, NULL) : tur;
	sl_free(&blobs);

	sanitized = drop_redundant_result_fields(a, sanitized);
	sanitized = drop_duplicate_text(a, sanitized, text, NULL);
	Json *pruned = prune_empty(a, sanitized);
	if (!pruned)
		return NULL;
	if (pruned->type == JS_OBJ)
		return pruned;
	Json *o = json_new_obj(a);
	json_obj_set(a, o, "value", pruned);
	return o;
}

static Json *merge_result_raw(Arena *a, Json *raw_content, Json *raw_result)
{
	if (!raw_content)
		return raw_result;
	if (!raw_result) {
		Json *o = json_new_obj(a);
		json_obj_set(a, o, "content", raw_content);
		return o;
	}
	Json *rr_text = json_get(raw_result, "text");
	if (raw_content->type == JS_STR && rr_text && rr_text->type == JS_STR &&
	    rr_text->u.str.len == raw_content->u.str.len &&
	    memcmp(rr_text->u.str.ptr, raw_content->u.str.ptr, raw_content->u.str.len) == 0) {
		Json *o = json_new_obj(a);
		json_obj_set(a, o, "content", raw_content);
		for (size_t i = 0; i < raw_result->u.obj.len; i++) {
			if (raw_result->u.obj.items[i].klen == 4 &&
			    memcmp(raw_result->u.obj.items[i].key, "text", 4) == 0)
				continue;
			json_obj_set(a, o, raw_result->u.obj.items[i].key, raw_result->u.obj.items[i].val);
		}
		return o;
	}
	Json *o = json_new_obj(a);
	json_obj_set(a, o, "content", raw_content);
	json_obj_set(a, o, "toolUseResult", raw_result);
	return o;
}

/* Builds {"output": {...}, "status": "success"|"error"} for one tool_result. */
static Json *build_tool_result(Arena *a, Json *block, Json *entry)
{
	const char *text = NULL;
	Json *raw_content = NULL;
	parse_result_content(a, json_get(block, "content"), &text, &raw_content);

	Json *tur = json_get(entry, "toolUseResult");
	if (!text)
		text = extract_result_text(a, tur);

	Json *raw_result = sanitize_tool_use_result(a, tur, text, raw_content);

	const char *src_uuid = json_get_str(entry, "sourceToolAssistantUUID");
	if (src_uuid && *src_uuid) {
		if (!raw_result)
			raw_result = json_new_obj(a);
		json_obj_set(a, raw_result, "sourceToolAssistantUUID", json_new_str(a, src_uuid));
	}

	Json *output = json_new_obj(a);
	if (text)
		json_obj_set(a, output, "text", json_new_str(a, text));
	Json *raw = merge_result_raw(a, raw_content, raw_result);
	if (raw)
		json_obj_set(a, output, "raw", raw);

	Json *result = json_new_obj(a);
	json_obj_set(a, result, "output", output);
	Json *is_err = json_get(block, "is_error");
	int errored = is_err && ((is_err->type == JS_BOOL && is_err->u.boolean) ||
	                        (is_err->type == JS_STR && is_err->u.str.len));
	json_obj_set(a, result, "status", json_new_str(a, errored ? "error" : "success"));
	return result;
}

/* ---------- session assembly ---------- */

typedef struct PendingUse {
	Json *tool_use;
	struct PendingUse *next;
} PendingUse;

/* Running maximum of one API response's usage counters. Claude Code writes a
 * separate row per content block, and rewrites the row as the response streams,
 * so the same message id appears many times: the input-side counters repeat
 * verbatim and output_tokens climbs. Summing every row inflates the totals by
 * roughly 2x, so each response is folded to the highest value seen per field. */
typedef struct {
	long long input, cached, cache_write, output;
} UsageMax;

typedef struct {
	SessionBuilder b;
	IdMap pending_results; /* tool_use_id -> Json* result */
	IdMap pending_uses;    /* tool_use_id -> PendingUse* */
	IdMap seen_usage;      /* message id -> UsageMax* */
} ClaudeState;

/* Adds only the growth over what this response has already contributed. */
static void note_usage(ClaudeState *st, const char *msg_id, Json *usage)
{
	long long in = safe_int(json_get(usage, "input_tokens"));
	long long cached = safe_int(json_get(usage, "cache_read_input_tokens"));
	long long cwrite = safe_int(json_get(usage, "cache_creation_input_tokens"));
	long long out = safe_int(json_get(usage, "output_tokens"));

	UsageMax *seen = msg_id && *msg_id ? idmap_get(&st->seen_usage, msg_id) : NULL;
	if (!seen) {
		st->b.input_tokens += in;
		st->b.cached_input_tokens += cached;
		st->b.cache_write_tokens += cwrite;
		st->b.output_tokens += out;
		if (msg_id && *msg_id) {
			UsageMax *u = arena_alloc(st->b.a, sizeof *u);
			u->input = in;
			u->cached = cached;
			u->cache_write = cwrite;
			u->output = out;
			idmap_put(&st->seen_usage, msg_id, u);
		}
		return;
	}

	if (in > seen->input) {
		st->b.input_tokens += in - seen->input;
		seen->input = in;
	}
	if (cached > seen->cached) {
		st->b.cached_input_tokens += cached - seen->cached;
		seen->cached = cached;
	}
	if (cwrite > seen->cache_write) {
		st->b.cache_write_tokens += cwrite - seen->cache_write;
		seen->cache_write = cwrite;
	}
	if (out > seen->output) {
		st->b.output_tokens += out - seen->output;
		seen->output = out;
	}
}

static void attach_tool_results(ClaudeState *st, Json *entry)
{
	Arena *a = st->b.a;
	Json *msg = json_get(entry, "message");
	Json *content = json_get(msg, "content");
	if (!content || content->type != JS_ARR)
		return;

	for (size_t i = 0; i < content->u.arr.len; i++) {
		Json *block = content->u.arr.items[i];
		if (!block || block->type != JS_OBJ || !json_key_is(block, "type", "tool_result"))
			continue;
		const char *id = json_get_str(block, "tool_use_id");
		if (!id || !*id)
			continue;

		Json *result = build_tool_result(a, block, entry);
		PendingUse *waiting = idmap_take(&st->pending_uses, id);
		if (waiting) {
			for (PendingUse *p = waiting; p; p = p->next)
				apply_tool_result(a, p->tool_use, result);
		} else {
			idmap_put(&st->pending_results, id, result);
		}
	}
}

static void handle_user_entry(ClaudeState *st, Json *entry, const char *timestamp)
{
	Arena *a = st->b.a;
	attach_tool_results(st, entry);

	Json *msg = json_get(entry, "message");
	Json *content = json_get(msg, "content");
	const char *text = NULL;
	size_t tlen = 0;
	if (content && content->type == JS_STR) {
		text = content->u.str.ptr;
		tlen = content->u.str.len;
	} else if (content && content->type == JS_ARR) {
		text = join_text_blocks(a, content, "text", "text", "\n");
		tlen = text ? strlen(text) : 0;
	}
	if (!text || tlen == 0 || is_blank_str(text, tlen))
		return;

	Json *m = json_new_obj(a);
	json_obj_set(a, m, "role", json_new_str(a, "user"));
	json_obj_set(a, m, "content", json_new_strn(a, text, tlen));
	/* A compact summary replaces the context that preceded it, so anything
	 * reconstructing per-request context size has to reset here rather than
	 * treating the transcript as one monotonically growing prefix. */
	Json *is_compact = json_get(entry, "isCompactSummary");
	if (is_compact && is_compact->type == JS_BOOL && is_compact->u.boolean)
		json_obj_set(a, m, "compact_summary", json_new_bool(a, 1));
	json_obj_set(a, m, "timestamp", timestamp ? json_new_str(a, timestamp) : json_new_null(a));
	json_arr_push(a, st->b.messages, m);
	st->b.user_messages++;
	sb_session_note_time(&st->b, timestamp);
}

static void handle_assistant_entry(ClaudeState *st, Json *entry, const char *timestamp, int include_thinking)
{
	Arena *a = st->b.a;
	Json *msg_data = json_get(entry, "message");

	/* message.id is present on every assistant row; requestId only on some. */
	const char *msg_id = json_get_str(msg_data, "id");
	if (!msg_id || !*msg_id)
		msg_id = json_get_str(entry, "requestId");

	/* Billed before anything is inspected: a response that produced only an
	 * empty thinking block still cost tokens, and dropping it for having no
	 * visible content would understate the totals. */
	Json *usage = json_get(msg_data, "usage");
	if (usage && usage->type == JS_OBJ)
		note_usage(st, msg_id, usage);

	Json *blocks = json_get(msg_data, "content");
	if (!blocks || blocks->type != JS_ARR)
		return;

	Sb text, thinking;
	sb_init(&text);
	sb_init(&thinking);
	int have_text = 0, have_thinking = 0;
	Json *tool_uses = json_new_arr(a);

	for (size_t i = 0; i < blocks->u.arr.len; i++) {
		Json *block = blocks->u.arr.items[i];
		if (!block || block->type != JS_OBJ)
			continue;
		const char *btype = json_get_str(block, "type");
		if (!btype)
			continue;

		if (strcmp(btype, "text") == 0) {
			Json *tv = json_get(block, "text");
			const char *t = tv && tv->type == JS_STR ? trim_or_null(a, tv->u.str.ptr, tv->u.str.len) : NULL;
			if (t) {
				if (have_text)
					sb_puts(&text, "\n\n");
				sb_puts(&text, t);
				have_text = 1;
			}
		} else if (strcmp(btype, "thinking") == 0 && include_thinking) {
			Json *tv = json_get(block, "thinking");
			const char *t = tv && tv->type == JS_STR ? trim_or_null(a, tv->u.str.ptr, tv->u.str.len) : NULL;
			if (t) {
				if (have_thinking)
					sb_puts(&thinking, "\n\n");
				sb_puts(&thinking, t);
				have_thinking = 1;
			}
		} else if (strcmp(btype, "tool_use") == 0) {
			Json *tu = json_new_obj(a);
			Json *name = json_get(block, "name");
			json_obj_set(a, tu, "tool", name ? name : json_new_null(a));
			Json *input = json_get(block, "input");
			if (!input)
				input = json_new_obj(a);
			if (input->type != JS_OBJ) {
				Json *wrapped = json_new_obj(a);
				json_obj_set(a, wrapped, "raw", input);
				input = wrapped;
			}
			json_obj_set(a, tu, "input", input);

			const char *id = json_get_str(block, "id");
			if (id && *id) {
				Json *ready = idmap_take(&st->pending_results, id);
				if (ready) {
					apply_tool_result(a, tu, ready);
				} else {
					PendingUse *node = arena_alloc(a, sizeof *node);
					node->tool_use = tu;
					node->next = idmap_get(&st->pending_uses, id);
					idmap_put(&st->pending_uses, id, node);
				}
			}
			json_arr_push(a, tool_uses, tu);
		}
	}

	size_t n_tools = json_arr_len(tool_uses);
	if (!have_text && !have_thinking && n_tools == 0) {
		sb_free(&text);
		sb_free(&thinking);
		return;
	}

	if (!st->b.model) {
		const char *model = json_get_str(msg_data, "model");
		if (model && *model)
			st->b.model = model;
	}
	Json *m = json_new_obj(a);
	json_obj_set(a, m, "role", json_new_str(a, "assistant"));
	/* Rows sharing a request_id came from one API response, so consumers can
	 * regroup them into turns and count requests. */
	if (msg_id && *msg_id)
		json_obj_set(a, m, "request_id", json_new_str(a, msg_id));
	if (have_text)
		json_obj_set(a, m, "content", json_new_strn(a, text.ptr, text.len));
	if (have_thinking)
		json_obj_set(a, m, "thinking", json_new_strn(a, thinking.ptr, thinking.len));
	if (n_tools)
		json_obj_set(a, m, "tool_uses", tool_uses);
	json_obj_set(a, m, "timestamp", timestamp ? json_new_str(a, timestamp) : json_new_null(a));
	json_arr_push(a, st->b.messages, m);
	st->b.assistant_messages++;
	st->b.tool_uses += (long long)n_tools;
	sb_session_note_time(&st->b, timestamp);

	sb_free(&text);
	sb_free(&thinking);
}

static void apply_entry(ClaudeState *st, Json *entry, int include_thinking)
{
	st->b.saw_entry = 1;

	/* Entries carrying a cwd also carry the session-level metadata. */
	if (json_get_str(entry, "cwd")) {
		const char *branch = json_get_str(entry, "gitBranch");
		if (branch && *branch)
			st->b.git_branch = branch;
		const char *version = json_get_str(entry, "version");
		if (version && *version)
			st->b.agent_version = version;
		const char *sid = json_get_str(entry, "sessionId");
		if (sid && *sid)
			st->b.session_id = sid;
	}

	const char *timestamp = normalize_timestamp(st->b.a, json_get(entry, "timestamp"));
	const char *type = json_get_str(entry, "type");
	if (!type)
		return;
	if (strcmp(type, "user") == 0)
		handle_user_entry(st, entry, timestamp);
	else if (strcmp(type, "assistant") == 0)
		handle_assistant_entry(st, entry, timestamp, include_thinking);
}

/* ---------- file readers ---------- */

static Json *parse_session_file(Arena *a, const char *path, const char *session_id, const char *project,
                                int include_thinking)
{
	LineReader lr;
	if (lr_open(&lr, path) != 0)
		return NULL;

	ClaudeState st;
	sb_session_init(&st.b, a, session_id);
	idmap_init(&st.pending_results);
	idmap_init(&st.pending_uses);
	idmap_init(&st.seen_usage);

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
		apply_entry(&st, entry, include_thinking);
	}
	lr_close(&lr);
	idmap_free(&st.pending_results);
	idmap_free(&st.pending_uses);
	idmap_free(&st.seen_usage);

	return sb_session_finish(&st.b, project, SOURCE);
}

/* Merges every agent-*.jsonl in a session's subagents/ directory, ordered by
 * timestamp, into one session record. */
static Json *parse_subagent_session(Arena *a, const char *session_dir, const char *project,
                                    int include_thinking)
{
	char *sub = path_join(session_dir, "subagents");
	StrList files;
	sl_init(&files);
	collect_subagent_files(sub, &files);
	free(sub);
	if (files.len == 0) {
		sl_free(&files);
		return NULL;
	}

	const char *base = strrchr(session_dir, '/');
	base = base ? base + 1 : session_dir;
	/* When the parent session also has a root transcript, the merged subagent
	 * record needs a distinct id so the two do not collide. */
	int suffix_needed;
	{
		char *parent = strdup(session_dir);
		char *slash = strrchr(parent, '/');
		if (slash)
			*slash = '\0';
		Sb name;
		sb_init(&name);
		sb_printf(&name, "%s.jsonl", base);
		char *root_file = path_join(parent, name.ptr);
		suffix_needed = path_exists(root_file);
		free(root_file);
		sb_free(&name);
		free(parent);
	}

	/* One buffered entry per file; repeatedly take the earliest timestamp. */
	typedef struct {
		LineReader lr;
		Json *entry;
		const char *ts;
		int open;
	} Stream;
	Stream *streams = xmalloc(files.len * sizeof *streams);
	size_t nstreams = 0;

	ClaudeState st;
	sb_session_init(&st.b, a, arena_strdup(a, base));
	idmap_init(&st.pending_results);
	idmap_init(&st.pending_uses);
	idmap_init(&st.seen_usage);

	for (size_t i = 0; i < files.len; i++) {
		Stream *s = &streams[nstreams];
		if (lr_open(&s->lr, files.items[i]) != 0)
			continue;
		s->open = 1;
		s->entry = NULL;
		s->ts = "";
		nstreams++;
	}

	/* Fills a stream's buffered entry, or closes it at EOF. */
	for (;;) {
		for (size_t i = 0; i < nstreams; i++) {
			Stream *s = &streams[i];
			while (s->open && !s->entry) {
				size_t len;
				char *line = lr_next(&s->lr, &len);
				if (!line) {
					lr_close(&s->lr);
					s->open = 0;
					break;
				}
				if (len == 0)
					continue;
				const char *err = NULL;
				Json *entry = json_parse(a, line, len, &err);
				if (!entry || entry->type != JS_OBJ)
					continue;
				s->entry = entry;
				const char *ts = json_get_str(entry, "timestamp");
				s->ts = ts ? ts : "";
			}
		}

		long pick = -1;
		for (size_t i = 0; i < nstreams; i++) {
			if (!streams[i].entry)
				continue;
			if (pick < 0 || strcmp(streams[i].ts, streams[pick].ts) < 0)
				pick = (long)i;
		}
		if (pick < 0)
			break;
		apply_entry(&st, streams[pick].entry, include_thinking);
		streams[pick].entry = NULL;
	}

	for (size_t i = 0; i < nstreams; i++)
		if (streams[i].open)
			lr_close(&streams[i].lr);
	free(streams);
	sl_free(&files);
	idmap_free(&st.pending_results);
	idmap_free(&st.pending_uses);
	idmap_free(&st.seen_usage);

	if (!st.b.saw_entry)
		return NULL;

	/* Entries carry the parent session's id; distinguish the merged record. */
	if (suffix_needed) {
		Sb id;
		sb_init(&id);
		sb_printf(&id, "%s:subagents", st.b.session_id);
		st.b.session_id = arena_strndup(a, id.ptr, id.len);
		sb_free(&id);
	}
	return sb_session_finish(&st.b, project, SOURCE);
}

static void claude_parse_project(const Agent *self, const Project *p, const ParseOpts *opts, SessionSink sink,
                                 void *ctx)
{
	(void)self;
	char *projects_dir = claude_projects_dir();
	char *pdir = path_join(projects_dir, p->dir_name);
	free(projects_dir);
	if (!path_is_dir(pdir)) {
		free(pdir);
		return;
	}

	StrList files;
	sl_init(&files);
	list_dir_matching(pdir, NULL, ".jsonl", &files);
	for (size_t i = 0; i < files.len; i++) {
		const char *name = strrchr(files.items[i], '/');
		name = name ? name + 1 : files.items[i];
		size_t nlen = strlen(name);
		char stem[256];
		size_t copy = nlen > 6 ? nlen - 6 : nlen; /* drop ".jsonl" */
		if (copy >= sizeof stem)
			copy = sizeof stem - 1;
		memcpy(stem, name, copy);
		stem[copy] = '\0';

		Arena a;
		arena_init(&a);
		Json *session = parse_session_file(&a, files.items[i], arena_strdup(&a, stem), p->display_name,
		                                   opts->include_thinking);
		if (session)
			sink(ctx, session, &a);
		arena_free(&a);
	}
	sl_free(&files);

	StrList subs;
	sl_init(&subs);
	find_subagent_sessions(pdir, &subs);
	for (size_t i = 0; i < subs.len; i++) {
		Arena a;
		arena_init(&a);
		Json *session = parse_subagent_session(&a, subs.items[i], p->display_name, opts->include_thinking);
		if (session)
			sink(ctx, session, &a);
		arena_free(&a);
	}
	sl_free(&subs);
	free(pdir);
}

const Agent agent_claude = {
    .name = SOURCE,
    .label = "Claude Code",
    .source_path = claude_source_path,
    .discover = claude_discover,
    .parse_project = claude_parse_project,
    .non_anon_keys = CLAUDE_NON_ANON_KEYS,
};
