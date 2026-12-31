/* Antigravity CLI stores one JSONL transcript per conversation under brain/. */
#include <stdlib.h>
#include <string.h>

#include "../agent.h"
#include "../sqlite.h"
#include "common.h"
#include "idmap.h"

#define SOURCE "agy"
#define LOGS ".system_generated/logs/"

static char *agy_source_path(void)
{
	return path_join(home_dir(), ".gemini/antigravity-cli");
}

typedef struct {
	char *id, *path, *workspace;
	long long bytes;
} Transcript;

static Transcript *logs;
static size_t nlogs;

/* The prompt history names the workspace. Some conversations only appear in
 * the summary database, which stores a JSON array of workspace URIs. */
static void read_workspaces(const char *base, IdMap *by_id)
{
	char *path = path_join(base, "history.jsonl");
	LineReader lr;
	if (lr_open(&lr, path) == 0) {
		size_t len;
		char *line;
		while ((line = lr_next(&lr, &len))) {
			Arena a;
			arena_init(&a);
			Json *row = json_parse(&a, line, len, NULL);
			Transcript *t = idmap_get(by_id, json_get_str(row, "conversationId"));
			const char *ws = json_get_str(row, "workspace");
			if (t && !t->workspace && ws && *ws)
				t->workspace = strdup(ws);
			arena_free(&a);
		}
		lr_close(&lr);
	}
	free(path);

	path = path_join(base, "conversation_summaries.db");
	SqDb *db = sq_open(path);
	free(path);
	SqScan *sc = sq_scan(db, "conversation_summaries");
	int id = sq_col(sc, "conversation_id"), uris = sq_col(sc, "workspace_uris");
	while (sq_next(sc)) {
		Arena a;
		arena_init(&a);
		size_t n;
		const char *key = sq_text(sc, id, &n);
		Transcript *t = key ? idmap_get(by_id, arena_strndup(&a, key, n)) : NULL;
		if (t && !t->workspace) {
			const char *data = sq_text(sc, uris, &n);
			Json *arr = data ? json_parse(&a, data, n, NULL) : NULL;
			const char *ws = json_str(json_arr_at(arr, 0));
			if (ws && *ws)
				t->workspace = strdup(strncmp(ws, "file://", 7) == 0 ? ws + 7 : ws);
		}
		arena_free(&a);
	}
	sq_scan_free(sc);
	sq_close(db);
}

static void build_index(void)
{
	if (logs)
		return;
	char *base = agy_source_path();
	char *brain = path_join(base, "brain");
	StrList dirs = {0};
	list_dir(brain, &dirs, 1, 0);
	logs = xmalloc(dirs.len * sizeof *logs);
	IdMap by_id;
	idmap_init(&by_id);
	for (size_t i = 0; i < dirs.len; i++) {
		const char *id = dirs.items[i];
		char *path = path_join3(brain, id, LOGS "transcript_full.jsonl");
		if (path_size(path) <= 0) {
			free(path);
			path = path_join3(brain, id, LOGS "transcript.jsonl");
		}
		long long bytes = path_size(path);
		if (bytes <= 0) {
			free(path);
			continue;
		}
		Transcript *t = &logs[nlogs++];
		*t = (Transcript){strdup(id), path, NULL, bytes};
		idmap_put(&by_id, t->id, t);
	}
	if (nlogs)
		read_workspaces(base, &by_id);
	idmap_free(&by_id);
	sl_free(&dirs);
	free(brain);
	free(base);
}

static void agy_discover(const Agent *self, ProjectList *out)
{
	build_index();
	StrList used = {0};
	size_t first = out->len;
	for (size_t i = 0; i < nlogs; i++) {
		const char *ws = logs[i].workspace ? logs[i].workspace : "unknown";
		size_t k = first;
		while (k < out->len && strcmp(out->items[k].dir_name, ws) != 0)
			k++;
		if (k == out->len) {
			char *name = unique_project_name(SOURCE, ws, &used);
			pl_push(out, self, ws, name, 0, 0);
			free(name);
		}
		out->items[k].session_count++;
		out->items[k].total_size_bytes += logs[i].bytes;
	}
	sl_free(&used);
}

/* Strip the CLI's metadata following the actual request. */
static Json *user_content(Arena *a, Json *content)
{
	const char *s = json_str(content);
	if (!s || strncmp(s, "<USER_REQUEST>", 14) != 0)
		return content;
	s += 14;
	const char *end = strstr(s, "</USER_REQUEST>");
	if (!end)
		return content;
	if (*s == '\n')
		s++;
	if (end > s && end[-1] == '\n')
		end--;
	return json_new_strn(a, s, (size_t)(end - s));
}

static Json *parse_transcript(Arena *a, const Transcript *t, const char *project, const ParseOpts *opts)
{
	LineReader lr;
	if (lr_open(&lr, t->path) != 0)
		return NULL;
	SessionBuilder b;
	sb_session_init(&b, a, t->id);
	Json *tools = NULL;
	size_t next = 0, len;
	char *line;
	while ((line = lr_next(&lr, &len))) {
		Json *row = json_parse(a, line, len, NULL);
		const char *ts = normalize_timestamp(a, json_get(row, "created_at"));
		Json *content = json_get(row, "content");

		/* GENERIC results follow a planner response in tool call order. */
		if (json_key_is(row, "type", "GENERIC")) {
			Json *tool = json_arr_at(tools, next++);
			if (!tool)
				continue;
			Json *output = json_new_obj(a);
			json_obj_set(a, output, "text", content);
			json_obj_set(a, output, "exit_code", json_get(row, "exit_code"));
			json_obj_set(a, output, "error", json_get(row, "error"));
			json_obj_set(a, tool, "output", output);
			Json *status = json_get(row, "status");
			if (json_is_str_eq(status, "DONE"))
				status = json_new_str(a, "success");
			else if (json_is_str_eq(status, "ERROR"))
				status = json_new_str(a, "error");
			json_obj_set(a, tool, "status", status);
			sb_session_note_time(&b, ts);
			continue;
		}

		int user = json_key_is(row, "type", "USER_INPUT");
		if (!user && !json_key_is(row, "type", "PLANNER_RESPONSE"))
			continue;
		tools = NULL;
		next = 0;
		Json *thinking = NULL;
		if (user) {
			content = user_content(a, content);
		} else {
			if (!b.model)
				b.model = json_get_str(row, "model");
			b.input_tokens += safe_int(json_get(row, "input_tokens"));
			b.cached_input_tokens += safe_int(json_get(row, "cache_read_tokens"));
			b.output_tokens += safe_int(json_get(row, "output_tokens"));
			if (opts->include_thinking)
				thinking = json_get(row, "thinking");
			Json *calls = json_get(row, "tool_calls");
			for (size_t i = 0; i < json_arr_len(calls); i++) {
				Json *call = json_arr_at(calls, i);
				if (!json_get_str(call, "name"))
					continue;
				if (!tools)
					tools = json_new_arr(a);
				Json *tool = json_new_obj(a);
				json_obj_set(a, tool, "tool", json_get(call, "name"));
				json_obj_set(a, tool, "input", json_get(call, "args"));
				json_arr_push(a, tools, tool);
				b.tool_uses++;
			}
		}
		if (!json_strlen(content) && !json_strlen(thinking) && !tools)
			continue;
		Json *m = json_new_obj(a);
		json_obj_set(a, m, "role", json_new_str(a, user ? "user" : "assistant"));
		json_obj_set(a, m, "content", content);
		json_obj_set(a, m, "thinking", thinking);
		json_obj_set(a, m, "tool_uses", tools);
		json_obj_set(a, m, "timestamp", ts ? json_new_str(a, ts) : json_new_null(a));
		json_arr_push(a, b.messages, m);
		sb_session_note_time(&b, ts);
		if (user)
			b.user_messages++;
		else
			b.assistant_messages++;
	}
	lr_close(&lr);
	return sb_session_finish(&b, project, SOURCE);
}

static void agy_parse_project(const Agent *self, const Project *p, const ParseOpts *opts,
                              SessionSink sink, void *ctx)
{
	for (size_t i = 0; i < nlogs; i++) {
		if (strcmp(logs[i].workspace ? logs[i].workspace : "unknown", p->dir_name) != 0)
			continue;
		Arena a;
		arena_init(&a);
		Json *session = parse_transcript(&a, &logs[i], p->display_name, opts);
		if (session)
			sink(ctx, session, &a);
		arena_free(&a);
	}
}

const Agent agent_agy = {
    .name = SOURCE,
    .label = "Antigravity",
    .source_path = agy_source_path,
    .discover = agy_discover,
    .parse_project = agy_parse_project,
};
