/* cursor.c - Cursor history: <Cursor>/User/globalStorage/state.vscdb
 *
 * Cursor stores chats in the same SQLite key-value table VS Code uses for
 * extension state. A conversation ("composer") is one `composerData:<id>` row
 * holding the ordered list of its messages, and each message ("bubble") is a
 * separate `bubbleId:<composer>:<bubble>` row. On a working install that table
 * runs to hundreds of thousands of rows and several gigabytes, the vast
 * majority of which is unrelated extension state.
 *
 * So discovery makes exactly one pass, reading only the key of each row - the
 * reader materializes a value lazily, so the rows that are skipped cost nothing
 * but their key - and records where each interesting row lives. Parsing then
 * seeks straight to those rows by rowid instead of scanning again per project.
 *
 * Projects come from workspaceStorage: `composerHeaders` maps a composer to a
 * workspace hash, and that directory's workspace.json names the folder that was
 * open. Composers that no workspace claims are grouped separately rather than
 * dropped.
 */

#include <stdlib.h>
#include <string.h>

#include "../agent.h"
#include "../fsutil.h"
#include "../sqlite.h"
#include "common.h"
#include "idmap.h"

#define SOURCE "cursor"
#define UNKNOWN_WS "<unknown-workspace>"
#define KEY_COMPOSER "composerData:"
#define KEY_BUBBLE "bubbleId:"

static const char *const CURSOR_NON_ANON_KEYS[] = {"toolCallId", "bubbleId", "composerId", NULL};

/* ---------- locating the application ---------- */

static char *cursor_source_path(void)
{
	/* macOS keeps it under Application Support, Linux under ~/.config. */
	char *mac = path_join(home_dir(), "Library/Application Support/Cursor");
	if (path_is_dir(mac))
		return mac;
	free(mac);
	return path_join(home_dir(), ".config/Cursor");
}

static char *cursor_user_path(const char *leaf)
{
	char *base = cursor_source_path();
	char *user = path_join(base, "User");
	char *out = path_join(user, leaf);
	free(user);
	free(base);
	return out;
}

/* ---------- workspace folders ---------- */

/* Decodes a file:// URI into a plain path. */
static char *uri_to_path(const char *uri)
{
	if (!uri)
		return NULL;
	if (strncmp(uri, "file://", 7) == 0)
		uri += 7;
	else if (strstr(uri, "://"))
		return NULL; /* remote or virtual workspace; no local path */

	Sb out;
	sb_init(&out);
	for (const char *p = uri; *p; p++) {
		if (*p == '%' && p[1] && p[2]) {
			int hi = -1, lo = -1;
			for (int i = 0; i < 16; i++) {
				if ("0123456789abcdef"[i] == ascii_lower(p[1]))
					hi = i;
				if ("0123456789abcdef"[i] == ascii_lower(p[2]))
					lo = i;
			}
			if (hi >= 0 && lo >= 0) {
				sb_putc(&out, (char)(hi * 16 + lo));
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

typedef struct {
	char *hash;
	char *folder;
} Workspace;

static Workspace *g_workspaces;
static size_t g_nworkspaces;

static void load_workspaces(void)
{
	char *root = cursor_user_path("workspaceStorage");
	StrList dirs;
	sl_init(&dirs);
	list_dir(root, &dirs, 1, 0);

	g_workspaces = xmalloc((dirs.len ? dirs.len : 1) * sizeof *g_workspaces);
	for (size_t i = 0; i < dirs.len; i++) {
		char *wdir = path_join(root, dirs.items[i]);
		char *meta = path_join(wdir, "workspace.json");
		size_t len = 0;
		char *text = read_file(meta, &len);
		free(meta);
		free(wdir);
		if (!text)
			continue;

		Arena a;
		arena_init(&a);
		Json *j = json_parse(&a, text, len, NULL);
		const char *folder = json_get_str(j, "folder");
		if (!folder)
			folder = json_get_str(j, "workspace"); /* multi-root .code-workspace */
		char *path = uri_to_path(folder);
		arena_free(&a);
		free(text);
		if (!path)
			continue;

		g_workspaces[g_nworkspaces].hash = strdup(dirs.items[i]);
		g_workspaces[g_nworkspaces].folder = path;
		g_nworkspaces++;
	}
	sl_free(&dirs);
	free(root);
}

static const char *folder_of_workspace(const char *hash)
{
	if (!hash)
		return NULL;
	for (size_t i = 0; i < g_nworkspaces; i++)
		if (strcmp(g_workspaces[i].hash, hash) == 0)
			return g_workspaces[i].folder;
	return NULL;
}

/* ---------- composer index ---------- */

typedef struct {
	char *bubble_id;
	long long rowid;
} BubbleRef;

typedef struct {
	char *id;
	long long data_rowid; /* the composerData row, or -1 */
	char *workspace;
	long long created, updated;
	BubbleRef *bubbles;
	size_t nbubbles, cap_bubbles;
	long long bytes;
	size_t bucket;
} Composer;

typedef struct {
	char *folder;
	size_t *composers;
	size_t len, cap;
	long long bytes;
} FolderBucket;

static Composer *g_composers;
static size_t g_ncomposers, g_cap_composers;
static FolderBucket *g_buckets;
static size_t g_nbuckets, g_cap_buckets;
static IdMap g_by_id;
static int g_index_built;

static size_t composer_slot(const char *id, size_t len)
{
	char stack[128];
	char *key = len < sizeof stack ? stack : xmalloc(len + 1);
	memcpy(key, id, len);
	key[len] = '\0';

	void *found = idmap_get(&g_by_id, key);
	if (found) {
		if (key != stack)
			free(key);
		return (size_t)((intptr_t)found - 1);
	}
	if (g_ncomposers == g_cap_composers) {
		g_cap_composers = g_cap_composers ? g_cap_composers * 2 : 64;
		g_composers = xrealloc(g_composers, g_cap_composers * sizeof *g_composers);
	}
	Composer *c = &g_composers[g_ncomposers];
	memset(c, 0, sizeof *c);
	c->id = xmalloc(len + 1);
	memcpy(c->id, id, len);
	c->id[len] = '\0';
	c->data_rowid = -1;
	/* The map borrows the composer's own id, which outlives it. */
	idmap_put(&g_by_id, c->id, (void *)(intptr_t)(g_ncomposers + 1));
	if (key != stack)
		free(key);
	return g_ncomposers++;
}

static void composer_add_bubble(Composer *c, const char *bubble_id, size_t len, long long rowid)
{
	if (c->nbubbles == c->cap_bubbles) {
		c->cap_bubbles = c->cap_bubbles ? c->cap_bubbles * 2 : 16;
		c->bubbles = xrealloc(c->bubbles, c->cap_bubbles * sizeof *c->bubbles);
	}
	BubbleRef *b = &c->bubbles[c->nbubbles++];
	b->bubble_id = xmalloc(len + 1);
	memcpy(b->bubble_id, bubble_id, len);
	b->bubble_id[len] = '\0';
	b->rowid = rowid;
}

static size_t bucket_for(const char *folder)
{
	for (size_t i = 0; i < g_nbuckets; i++)
		if (strcmp(g_buckets[i].folder, folder) == 0)
			return i;
	if (g_nbuckets == g_cap_buckets) {
		g_cap_buckets = g_cap_buckets ? g_cap_buckets * 2 : 16;
		g_buckets = xrealloc(g_buckets, g_cap_buckets * sizeof *g_buckets);
	}
	FolderBucket *b = &g_buckets[g_nbuckets];
	memset(b, 0, sizeof *b);
	b->folder = strdup(folder);
	return g_nbuckets++;
}

static char *cursor_db_path(void)
{
	return cursor_user_path("globalStorage/state.vscdb");
}

static void build_index(void)
{
	if (g_index_built)
		return;
	g_index_built = 1;
	idmap_init(&g_by_id);
	load_workspaces();

	char *path = cursor_db_path();
	SqDb *db = sq_open(path);
	free(path);
	if (!db)
		return;

	/* Which workspace each conversation belonged to. */
	SqScan *hdr = sq_scan(db, "composerHeaders");
	if (hdr) {
		int c_id = sq_col(hdr, "composerId"), c_ws = sq_col(hdr, "workspaceId");
		int c_created = sq_col(hdr, "createdAt"), c_updated = sq_col(hdr, "lastUpdatedAt");
		while (sq_next(hdr)) {
			size_t n = 0;
			const char *id = sq_text(hdr, c_id, &n);
			if (!id || n == 0)
				continue;
			/* Take the slot first: composer_slot() may grow g_composers, and
			 * the subscript would otherwise be free to read the old pointer. */
			size_t slot = composer_slot(id, n);
			Composer *c = &g_composers[slot];
			size_t wn = 0;
			const char *ws = sq_text(hdr, c_ws, &wn);
			if (ws && wn && !c->workspace) {
				c->workspace = xmalloc(wn + 1);
				memcpy(c->workspace, ws, wn);
				c->workspace[wn] = '\0';
			}
			c->created = sq_int(hdr, c_created, 0);
			c->updated = sq_int(hdr, c_updated, 0);
		}
		sq_scan_free(hdr);
	}

	/* The one pass over the big table. Only keys are read. */
	SqScan *kv = sq_scan(db, "cursorDiskKV");
	if (kv) {
		int c_key = sq_col(kv, "key"), c_val = sq_col(kv, "value");
		while (sq_next(kv)) {
			size_t n = 0;
			const char *key = sq_text(kv, c_key, &n);
			if (!key)
				continue;
			long long bytes = (long long)sq_size(kv, c_val);

			if (n > sizeof KEY_COMPOSER - 1 && memcmp(key, KEY_COMPOSER, sizeof KEY_COMPOSER - 1) == 0) {
				const char *id = key + sizeof KEY_COMPOSER - 1;
				size_t idlen = n - (sizeof KEY_COMPOSER - 1);
				size_t slot = composer_slot(id, idlen);
				Composer *c = &g_composers[slot];
				c->data_rowid = sq_rowid(kv);
				c->bytes += bytes;
			} else if (n > sizeof KEY_BUBBLE - 1 &&
			           memcmp(key, KEY_BUBBLE, sizeof KEY_BUBBLE - 1) == 0) {
				const char *rest = key + sizeof KEY_BUBBLE - 1;
				size_t restlen = n - (sizeof KEY_BUBBLE - 1);
				const char *sep = memchr(rest, ':', restlen);
				if (!sep)
					continue;
				size_t idlen = (size_t)(sep - rest);
				size_t slot = composer_slot(rest, idlen);
				Composer *c = &g_composers[slot];
				composer_add_bubble(c, sep + 1, restlen - idlen - 1, sq_rowid(kv));
				c->bytes += bytes;
			}
		}
		sq_scan_free(kv);
	}
	sq_close(db);

	for (size_t i = 0; i < g_ncomposers; i++) {
		Composer *c = &g_composers[i];
		if (c->nbubbles == 0 && c->data_rowid < 0)
			continue;
		const char *folder = folder_of_workspace(c->workspace);
		c->bucket = bucket_for(folder ? folder : UNKNOWN_WS);
		FolderBucket *b = &g_buckets[c->bucket];
		if (b->len == b->cap) {
			b->cap = b->cap ? b->cap * 2 : 16;
			b->composers = xrealloc(b->composers, b->cap * sizeof *b->composers);
		}
		b->composers[b->len++] = i;
		b->bytes += c->bytes;
	}
}

static void cursor_discover(const Agent *self, ProjectList *out)
{
	build_index();
	StrList used;
	sl_init(&used);
	for (size_t i = 0; i < g_nbuckets; i++) {
		FolderBucket *b = &g_buckets[i];
		if (b->len == 0)
			continue;
		char *display = strcmp(b->folder, UNKNOWN_WS) == 0
		                    ? strdup(SOURCE ":unknown")
		                    : unique_project_name(SOURCE, b->folder, &used);
		pl_push(out, self, b->folder, display, (long long)b->len, b->bytes);
		free(display);
	}
	sl_free(&used);
}

/* ---------- bubble -> message ---------- */

/* Cursor stores tool arguments and results as embedded JSON strings. */
static Json *parse_embedded(Arena *a, Json *v)
{
	if (!v)
		return NULL;
	if (v->type != JS_STR)
		return v;
	if (v->u.str.len == 0)
		return NULL;
	Json *parsed = json_parse(a, v->u.str.ptr, v->u.str.len, NULL);
	if (parsed && (parsed->type == JS_OBJ || parsed->type == JS_ARR))
		return parsed;
	return v;
}

static Json *build_tool_use(Arena *a, Json *tfd)
{
	Json *tu = json_new_obj(a);
	Json *name = json_get(tfd, "name");
	json_obj_set(a, tu, "tool", name ? name : json_new_null(a));

	Json *input = parse_embedded(a, json_get(tfd, "rawArgs"));
	if (!input)
		input = parse_embedded(a, json_get(tfd, "params"));
	json_obj_set(a, tu, "input", input ? input : json_new_obj(a));

	Json *err = json_get(tfd, "error");
	const char *status = json_get_str(tfd, "status");
	int errored = (err && err->type != JS_NULL) || (status && strcmp(status, "error") == 0);

	Json *output = json_new_obj(a);
	Json *result = parse_embedded(a, json_get(tfd, "result"));
	if (result)
		json_obj_set(a, output, "output", result);
	if (err && err->type != JS_NULL)
		json_obj_set(a, output, "error", err);
	Json *pruned = prune_empty(a, output);
	if (pruned)
		json_obj_set(a, tu, "output", pruned);

	json_obj_set(a, tu, "status", json_new_str(a, errored ? "error" : "success"));
	return tu;
}

/* Appends one bubble to the session under construction. Bubble type 1 is the
 * user's turn and type 2 the assistant's. */
static void add_bubble(SessionBuilder *b, Json *bubble, int include_thinking)
{
	Arena *a = b->a;
	long long type = json_get_int(bubble, "type", 0);
	if (type != 1 && type != 2)
		return;

	const char *text = json_get_str(bubble, "text");
	Json *tool_uses = json_new_arr(a);
	const char *thinking = NULL;

	if (type == 2) {
		if (include_thinking) {
			const char *t = json_get_str(json_get(bubble, "thinking"), "text");
			if (t && *t)
				thinking = t;
		}
		Json *tfd = json_get(bubble, "toolFormerData");
		if (tfd && tfd->type == JS_OBJ)
			json_arr_push(a, tool_uses, build_tool_use(a, tfd));
	}

	size_t n_tools = json_arr_len(tool_uses);
	if ((!text || !*text) && !thinking && n_tools == 0)
		return;

	/* Only the client-side timing block carries a wall clock, and only on some
	 * assistant turns; the rest inherit the conversation's own span. */
	const char *timestamp =
	    normalize_timestamp(a, json_get(json_get(bubble, "timingInfo"), "clientStartTime"));

	Json *m = json_new_obj(a);
	json_obj_set(a, m, "role", json_new_str(a, type == 1 ? "user" : "assistant"));
	if (text && *text)
		json_obj_set(a, m, "content", json_new_str(a, text));
	if (thinking)
		json_obj_set(a, m, "thinking", json_new_str(a, thinking));
	if (n_tools)
		json_obj_set(a, m, "tool_uses", tool_uses);
	json_obj_set(a, m, "timestamp", timestamp ? json_new_str(a, timestamp) : json_new_null(a));
	json_arr_push(a, b->messages, m);

	if (type == 1)
		b->user_messages++;
	else
		b->assistant_messages++;
	b->tool_uses += (long long)n_tools;
	sb_session_note_time(b, timestamp);
}

static Json *build_composer(Arena *a, Composer *c, SqScan *kv, int c_val, const char *project,
                            int include_thinking)
{
	SessionBuilder b;
	sb_session_init(&b, a, c->id);

	Json *data = NULL;
	if (c->data_rowid >= 0 && sq_seek(kv, c->data_rowid)) {
		size_t n = 0;
		const char *text = sq_text(kv, c_val, &n);
		if (text && n)
			data = json_parse(a, text, n, NULL);
	}

	/* A composer written by a recent Cursor keeps only the running order of its
	 * bubbles and stores each one separately; older ones inline the whole
	 * conversation. Both shapes still turn up in one database. */
	Json *headers = json_get(data, "fullConversationHeadersOnly");
	Json *inline_conv = json_get(data, "conversation");

	if (headers && headers->type == JS_ARR && json_arr_len(headers)) {
		IdMap by_bubble;
		idmap_init(&by_bubble);
		for (size_t i = 0; i < c->nbubbles; i++)
			idmap_put(&by_bubble, c->bubbles[i].bubble_id, &c->bubbles[i]);

		for (size_t i = 0; i < json_arr_len(headers); i++) {
			const char *bid = json_get_str(json_arr_at(headers, i), "bubbleId");
			if (!bid)
				continue;
			BubbleRef *ref = idmap_get(&by_bubble, bid);
			if (!ref || !sq_seek(kv, ref->rowid))
				continue;
			size_t n = 0;
			const char *text = sq_text(kv, c_val, &n);
			if (!text || !n)
				continue;
			Json *bubble = json_parse(a, text, n, NULL);
			if (bubble && bubble->type == JS_OBJ)
				add_bubble(&b, bubble, include_thinking);
		}
		idmap_free(&by_bubble);
	} else if (inline_conv && inline_conv->type == JS_ARR) {
		for (size_t i = 0; i < json_arr_len(inline_conv); i++) {
			Json *bubble = json_arr_at(inline_conv, i);
			if (bubble && bubble->type == JS_OBJ)
				add_bubble(&b, bubble, include_thinking);
		}
	} else {
		/* No order recorded: fall back to the order the rows were written in. */
		for (size_t i = 0; i < c->nbubbles; i++) {
			if (!sq_seek(kv, c->bubbles[i].rowid))
				continue;
			size_t n = 0;
			const char *text = sq_text(kv, c_val, &n);
			if (!text || !n)
				continue;
			Json *bubble = json_parse(a, text, n, NULL);
			if (bubble && bubble->type == JS_OBJ)
				add_bubble(&b, bubble, include_thinking);
		}
	}

	/* Bubbles rarely carry a timestamp, but the header always brackets the
	 * conversation, so prefer that for the session's span. */
	const char *created = normalize_timestamp(a, json_new_int(a, c->created));
	const char *updated = normalize_timestamp(a, json_new_int(a, c->updated));
	if (c->created > 0)
		b.start_time = created;
	if (c->updated > 0)
		b.end_time = updated;
	else if (!b.end_time)
		b.end_time = b.start_time;

	return sb_session_finish(&b, project, SOURCE);
}

static void cursor_parse_project(const Agent *self, const Project *p, const ParseOpts *opts,
                                 SessionSink sink, void *ctx)
{
	(void)self;
	build_index();

	FolderBucket *bucket = NULL;
	for (size_t i = 0; i < g_nbuckets; i++)
		if (strcmp(g_buckets[i].folder, p->dir_name) == 0)
			bucket = &g_buckets[i];
	if (!bucket || bucket->len == 0)
		return;

	char *path = cursor_db_path();
	SqDb *db = sq_open(path);
	free(path);
	if (!db)
		return;
	SqScan *kv = sq_scan(db, "cursorDiskKV");
	if (!kv) {
		sq_close(db);
		return;
	}
	int c_val = sq_col(kv, "value");

	for (size_t i = 0; i < bucket->len; i++) {
		Arena a;
		arena_init(&a);
		Json *session = build_composer(&a, &g_composers[bucket->composers[i]], kv, c_val,
		                               p->display_name, opts->include_thinking);
		if (session)
			sink(ctx, session, &a);
		arena_free(&a);
	}

	sq_scan_free(kv);
	sq_close(db);
}

const Agent agent_cursor = {
    .name = SOURCE,
    .label = "Cursor",
    .source_path = cursor_source_path,
    .discover = cursor_discover,
    .parse_project = cursor_parse_project,
    .non_anon_keys = CURSOR_NON_ANON_KEYS,
};
