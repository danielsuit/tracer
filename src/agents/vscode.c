/* vscode.c - VS Code Copilot Chat history:
 *     <Code>/User/workspaceStorage/<hash>/chatSessions/<session>.json
 *
 * Unlike Cursor, which forked the editor and moved its chats into the
 * key-value store, stock VS Code writes one JSON document per conversation
 * next to the workspace it belongs to. Each document is a list of requests,
 * and a request pairs the user's prompt with the stream of parts the model
 * produced: markdown, reasoning, tool invocations and file edits interleaved
 * with UI bookkeeping.
 *
 * Only the parts that are conversation survive into the export. The stream also
 * carries undo stops, progress messages, inline file references and
 * pre-invocation placeholders, all of which describe how the transcript was
 * drawn rather than what was said.
 */

#include <stdlib.h>
#include <string.h>

#include "../agent.h"
#include "../fsutil.h"
#include "common.h"

#define SOURCE "vscode"
#define UNKNOWN_WS "<unknown-workspace>"

static const char *const VSCODE_NON_ANON_KEYS[] = {"toolCallId", "requestId", "responseId", NULL};

/* ---------- locating the application ---------- */

/* Stable, Insiders and VSCodium share a layout; take whichever is installed. */
static char *vscode_source_path(void)
{
	static const char *const CANDIDATES[] = {"Library/Application Support/Code",
	                                         "Library/Application Support/Code - Insiders",
	                                         "Library/Application Support/VSCodium",
	                                         ".config/Code",
	                                         ".config/Code - Insiders",
	                                         ".config/VSCodium",
	                                         NULL};
	for (int i = 0; CANDIDATES[i]; i++) {
		char *p = path_join(home_dir(), CANDIDATES[i]);
		if (path_is_dir(p))
			return p;
		free(p);
	}
	return path_join(home_dir(), CANDIDATES[0]);
}

/* Decodes a file:// URI into a plain path. */
static char *uri_to_path(const char *uri)
{
	if (!uri)
		return NULL;
	if (strncmp(uri, "file://", 7) == 0)
		uri += 7;
	else if (strstr(uri, "://"))
		return NULL; /* a remote or virtual workspace has no local path */

	Sb out;
	sb_init(&out);
	for (const char *p = uri; *p; p++) {
		if (*p == '%' && p[1] && p[2]) {
			const char *digits = "0123456789abcdef";
			const char *hi = strchr(digits, ascii_lower(p[1]));
			const char *lo = strchr(digits, ascii_lower(p[2]));
			if (hi && lo) {
				sb_putc(&out, (char)((hi - digits) * 16 + (lo - digits)));
				p += 2;
				continue;
			}
		}
		sb_putc(&out, *p);
	}
	char *r = out.len ? strdup(out.ptr) : NULL;
	sb_free(&out);
	return r;
}

/* ---------- index ---------- */

typedef struct {
	char *folder;
	StrList files;
	long long bytes;
} FolderBucket;

static FolderBucket *g_buckets;
static size_t g_nbuckets, g_cap_buckets;
static int g_index_built;

static FolderBucket *bucket_for(const char *folder)
{
	for (size_t i = 0; i < g_nbuckets; i++)
		if (strcmp(g_buckets[i].folder, folder) == 0)
			return &g_buckets[i];
	if (g_nbuckets == g_cap_buckets) {
		g_cap_buckets = g_cap_buckets ? g_cap_buckets * 2 : 16;
		g_buckets = xrealloc(g_buckets, g_cap_buckets * sizeof *g_buckets);
	}
	FolderBucket *b = &g_buckets[g_nbuckets++];
	b->folder = strdup(folder);
	sl_init(&b->files);
	b->bytes = 0;
	return b;
}

/* Reads the folder a workspace directory was opened on. */
static char *workspace_folder(const char *wdir)
{
	char *meta = path_join(wdir, "workspace.json");
	size_t len = 0;
	char *text = read_file(meta, &len);
	free(meta);
	if (!text)
		return NULL;

	Arena a;
	arena_init(&a);
	Json *j = json_parse(&a, text, len, NULL);
	const char *folder = json_get_str(j, "folder");
	if (!folder)
		folder = json_get_str(j, "workspace"); /* a multi-root .code-workspace */
	char *path = uri_to_path(folder);
	arena_free(&a);
	free(text);
	return path;
}

static void build_index(void)
{
	if (g_index_built)
		return;
	g_index_built = 1;

	char *base = vscode_source_path();
	char *root = path_join(base, "User/workspaceStorage");
	free(base);

	StrList dirs;
	sl_init(&dirs);
	list_dir(root, &dirs, 1, 0);
	for (size_t i = 0; i < dirs.len; i++) {
		char *wdir = path_join(root, dirs.items[i]);
		char *chats = path_join(wdir, "chatSessions");

		StrList files;
		sl_init(&files);
		list_dir_matching(chats, NULL, ".json", &files);
		free(chats);

		if (files.len) {
			char *folder = workspace_folder(wdir);
			FolderBucket *b = bucket_for(folder ? folder : UNKNOWN_WS);
			free(folder);
			for (size_t k = 0; k < files.len; k++) {
				sl_push(&b->files, files.items[k]);
				long long sz = path_size(files.items[k]);
				if (sz > 0)
					b->bytes += sz;
			}
		}
		sl_free(&files);
		free(wdir);
	}
	sl_free(&dirs);
	free(root);
}

static void vscode_discover(const Agent *self, ProjectList *out)
{
	build_index();
	StrList used;
	sl_init(&used);
	for (size_t i = 0; i < g_nbuckets; i++) {
		FolderBucket *b = &g_buckets[i];
		if (b->files.len == 0)
			continue;
		char *display = strcmp(b->folder, UNKNOWN_WS) == 0
		                    ? strdup(SOURCE ":unknown")
		                    : unique_project_name(SOURCE, b->folder, &used);
		pl_push(out, self, b->folder, display, (long long)b->files.len, b->bytes);
		free(display);
	}
	sl_free(&used);
}

/* ---------- response parts ---------- */

/* A rendered string is stored either bare or wrapped as {"value": ...},
 * depending on which VS Code wrote the entry. */
static const char *rendered(Json *v)
{
	if (!v)
		return NULL;
	if (v->type == JS_STR)
		return v->u.str.len ? v->u.str.ptr : NULL;
	return json_get_str(v, "value");
}

/* Markdown reaches the log as {"value": "...", "supportHtml": ...} with no
 * "kind" of its own; everything else is tagged. */
static const char *markdown_text(Json *part)
{
	const char *kind = json_get_str(part, "kind");
	if (kind && strcmp(kind, "markdownContent") != 0)
		return NULL;
	return rendered(json_get(part, "value"));
}

/* Pulls the arguments out of the tool-specific block, whose shape depends on
 * which tool ran. */
static Json *tool_input(Arena *a, Json *part)
{
	Json *tsd = json_get(part, "toolSpecificData");
	const char *kind = json_get_str(tsd, "kind");
	if (kind) {
		if (strcmp(kind, "input") == 0) {
			Json *raw = json_get(tsd, "rawInput");
			if (raw)
				return raw;
		} else if (strcmp(kind, "terminal") == 0) {
			Json *cmd = json_get(tsd, "commandLine");
			Json *in = json_new_obj(a);
			/* The model proposes a command and the user may edit it before it
			 * runs; the edited form is what actually executed. */
			Json *line = json_get(cmd, "toolEdited");
			if (!line || line->type == JS_NULL)
				line = json_get(cmd, "original");
			if (line)
				json_obj_set(a, in, "command", line);
			Json *lang = json_get(tsd, "language");
			if (lang)
				json_obj_set(a, in, "language", lang);
			return in;
		} else if (strcmp(kind, "todoList") == 0) {
			Json *in = json_new_obj(a);
			Json *list = json_get(tsd, "todoList");
			if (list)
				json_obj_set(a, in, "todoList", list);
			return in;
		}
	}
	/* No structured arguments were kept; the rendered description is all there
	 * is, and it names the file or the query. */
	const char *msg = rendered(json_get(part, "invocationMessage"));
	Json *in = json_new_obj(a);
	if (msg && *msg)
		json_obj_set(a, in, "message", json_new_str(a, msg));
	return in;
}

static Json *build_tool_use(Arena *a, Json *part)
{
	Json *tu = json_new_obj(a);
	Json *id = json_get(part, "toolId");
	json_obj_set(a, tu, "tool", id ? id : json_new_null(a));
	json_obj_set(a, tu, "input", tool_input(a, part));

	Json *output = json_new_obj(a);
	Json *details = json_get(part, "resultDetails");
	if (details)
		json_obj_set(a, output, "result", details);
	const char *past = rendered(json_get(part, "pastTenseMessage"));
	if (past && *past)
		json_obj_set(a, output, "summary", json_new_str(a, past));
	Json *pruned = prune_empty(a, output);
	if (pruned)
		json_obj_set(a, tu, "output", pruned);

	Json *complete = json_get(part, "isComplete");
	int ok = !complete || complete->type != JS_BOOL || complete->u.boolean;
	json_obj_set(a, tu, "status", json_new_str(a, ok ? "success" : "error"));
	return tu;
}

/* A textEditGroup is the edit the model actually applied. The tool invocation
 * that produced it records only that a file was edited, so without this the
 * changed text would be missing from the export entirely. */
static Json *build_edit_use(Arena *a, Json *part)
{
	Json *tu = json_new_obj(a);
	json_obj_set(a, tu, "tool", json_new_str(a, "applyEdits"));

	Json *in = json_new_obj(a);
	Json *uri = json_get(part, "uri");
	const char *file = json_get_str(uri, "fsPath");
	if (!file)
		file = json_get_str(uri, "path");
	if (file)
		json_obj_set(a, in, "file", json_new_str(a, file));
	json_obj_set(a, tu, "input", in);

	Json *edits = json_get(part, "edits");
	if (edits) {
		Json *out = json_new_obj(a);
		json_obj_set(a, out, "edits", edits);
		json_obj_set(a, tu, "output", out);
	}
	json_obj_set(a, tu, "status", json_new_str(a, "success"));
	return tu;
}

/* ---------- session assembly ---------- */

static Json *parse_session_file(Arena *a, const char *path, const char *project, int include_thinking)
{
	size_t len = 0;
	char *text = read_file(path, &len);
	if (!text)
		return NULL;
	const char *err = NULL;
	Json *doc = json_parse(a, text, len, &err);
	free(text);
	if (!doc || doc->type != JS_OBJ) {
		warn("%s: skipping malformed chat session (%s)", path, err ? err : "not an object");
		return NULL;
	}

	const char *session_id = json_get_str(doc, "sessionId");
	if (!session_id || !*session_id) {
		const char *base = strrchr(path, '/');
		base = base ? base + 1 : path;
		size_t blen = strlen(base);
		if (blen > 5 && strcmp(base + blen - 5, ".json") == 0)
			blen -= 5;
		session_id = arena_strndup(a, base, blen);
	}

	SessionBuilder b;
	sb_session_init(&b, a, session_id);

	Json *requests = json_get(doc, "requests");
	for (size_t i = 0; i < json_arr_len(requests); i++) {
		Json *req = json_arr_at(requests, i);
		if (!req || req->type != JS_OBJ)
			continue;

		const char *model = json_get_str(req, "modelId");
		if (model && *model)
			b.model = model;
		const char *timestamp = normalize_timestamp(a, json_get(req, "timestamp"));

		/* the prompt */
		const char *prompt = json_get_str(json_get(req, "message"), "text");
		if (prompt && *prompt) {
			Json *m = json_new_obj(a);
			json_obj_set(a, m, "role", json_new_str(a, "user"));
			json_obj_set(a, m, "content", json_new_str(a, prompt));
			json_obj_set(a, m, "timestamp", timestamp ? json_new_str(a, timestamp) : json_new_null(a));
			json_arr_push(a, b.messages, m);
			b.user_messages++;
			sb_session_note_time(&b, timestamp);
		}

		/* the reply */
		Sb content, thinking;
		sb_init(&content);
		sb_init(&thinking);
		Json *tool_uses = json_new_arr(a);

		Json *response = json_get(req, "response");
		for (size_t k = 0; k < json_arr_len(response); k++) {
			Json *part = json_arr_at(response, k);
			if (!part || part->type != JS_OBJ)
				continue;
			const char *kind = json_get_str(part, "kind");

			if (kind && strcmp(kind, "thinking") == 0) {
				if (!include_thinking)
					continue;
				const char *t = json_get_str(part, "value");
				if (t && *t) {
					if (thinking.len)
						sb_puts(&thinking, "\n\n");
					sb_puts(&thinking, t);
				}
			} else if (kind && strcmp(kind, "toolInvocationSerialized") == 0) {
				json_arr_push(a, tool_uses, build_tool_use(a, part));
			} else if (kind && strcmp(kind, "textEditGroup") == 0) {
				json_arr_push(a, tool_uses, build_edit_use(a, part));
			} else if (kind && strcmp(kind, "inlineReference") == 0) {
				/* A file mentioned mid-sentence. Dropping it would leave a gap
				 * in the surrounding prose, so put the name back. */
				const char *name = json_get_str(part, "name");
				if (!name) {
					Json *uri = json_get(json_get(part, "inlineReference"), "uri");
					if (!uri)
						uri = json_get(part, "inlineReference");
					name = json_get_str(uri, "fsPath");
					if (!name)
						name = json_get_str(uri, "path");
				}
				if (name && *name)
					sb_puts(&content, name);
			} else {
				const char *t = markdown_text(part);
				if (t)
					sb_puts(&content, t);
			}
		}

		size_t n_tools = json_arr_len(tool_uses);
		if (content.len || thinking.len || n_tools) {
			Json *m = json_new_obj(a);
			json_obj_set(a, m, "role", json_new_str(a, "assistant"));
			if (content.len)
				json_obj_set(a, m, "content", json_new_strn(a, content.ptr, content.len));
			if (thinking.len)
				json_obj_set(a, m, "thinking", json_new_strn(a, thinking.ptr, thinking.len));
			if (n_tools)
				json_obj_set(a, m, "tool_uses", tool_uses);
			json_obj_set(a, m, "timestamp", timestamp ? json_new_str(a, timestamp) : json_new_null(a));
			json_arr_push(a, b.messages, m);
			b.assistant_messages++;
			b.tool_uses += (long long)n_tools;
			sb_session_note_time(&b, timestamp);
		}
		sb_free(&content);
		sb_free(&thinking);
	}

	/* Requests carry no timestamp of their own in every version; the document
	 * always brackets the conversation. */
	const char *created = normalize_timestamp(a, json_get(doc, "creationDate"));
	const char *last = normalize_timestamp(a, json_get(doc, "lastMessageDate"));
	if (created && !b.start_time)
		b.start_time = created;
	if (last)
		b.end_time = last;

	return sb_session_finish(&b, project, SOURCE);
}

static void vscode_parse_project(const Agent *self, const Project *p, const ParseOpts *opts,
                                 SessionSink sink, void *ctx)
{
	(void)self;
	build_index();

	FolderBucket *bucket = NULL;
	for (size_t i = 0; i < g_nbuckets; i++)
		if (strcmp(g_buckets[i].folder, p->dir_name) == 0)
			bucket = &g_buckets[i];
	if (!bucket)
		return;

	for (size_t i = 0; i < bucket->files.len; i++) {
		Arena a;
		arena_init(&a);
		Json *session =
		    parse_session_file(&a, bucket->files.items[i], p->display_name, opts->include_thinking);
		if (session)
			sink(ctx, session, &a);
		arena_free(&a);
	}
}

const Agent agent_vscode = {
    .name = SOURCE,
    .label = "VS Code",
    .source_path = vscode_source_path,
    .discover = vscode_discover,
    .parse_project = vscode_parse_project,
    .non_anon_keys = VSCODE_NON_ANON_KEYS,
};
