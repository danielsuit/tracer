/* opencode.c - OpenCode history: ~/.local/share/opencode/opencode.db
 *
 * OpenCode keeps everything in one SQLite database rather than a log per
 * session: a `session` row per conversation, a `message` row per turn, and a
 * `part` row per block within a turn, each carrying its payload as a JSON
 * document in a text column. Projects are not directories here - every session
 * records the directory it ran in, so discovery indexes the sessions by that
 * the way the Codex parser indexes by cwd.
 *
 * Rows arrive in insertion order rather than grouped by session, so a project's
 * message and part rows are collected in one pass each and then assembled into
 * sessions. Only the raw JSON text is held during that pass; the parsed
 * document exists for one session at a time and is released with its arena.
 */

#include <stdlib.h>
#include <string.h>

#include "../agent.h"
#include "../fsutil.h"
#include "../sqlite.h"
#include "common.h"
#include "idmap.h"

#define SOURCE "opencode"
#define UNKNOWN_DIR "<unknown-directory>"

static const char *const OPENCODE_NON_ANON_KEYS[] = {"callID", "snapshot", "hash", NULL};

static char *opencode_source_path(void)
{
	const char *xdg = getenv("XDG_DATA_HOME");
	if (xdg && *xdg)
		return path_join(xdg, "opencode");
	char *share = path_join3(home_dir(), ".local", "share");
	char *dir = path_join(share, "opencode");
	free(share);
	return dir;
}

static char *opencode_db_path(void)
{
	char *dir = opencode_source_path();
	char *db = path_join(dir, "opencode.db");
	free(dir);
	return db;
}

/* ---------- session index ---------- */

typedef struct {
	char *id;
	char *directory;
	char *model;    /* the session's model, as recorded (a JSON object) */
	char *version;
	long long tokens_input, tokens_output, tokens_cache_read, tokens_cache_write;
	long long bytes;
	size_t bucket;
} OcSession;

typedef struct {
	char *directory;
	size_t *sessions; /* indices into g_sessions */
	size_t len, cap;
	long long bytes;
} DirBucket;

static OcSession *g_sessions;
static size_t g_nsessions, g_cap_sessions;
static DirBucket *g_buckets;
static size_t g_nbuckets, g_cap_buckets;
static IdMap g_by_id; /* session id -> index + 1 */
static int g_index_built;

static size_t bucket_for(const char *directory)
{
	for (size_t i = 0; i < g_nbuckets; i++)
		if (strcmp(g_buckets[i].directory, directory) == 0)
			return i;
	if (g_nbuckets == g_cap_buckets) {
		g_cap_buckets = g_cap_buckets ? g_cap_buckets * 2 : 8;
		g_buckets = xrealloc(g_buckets, g_cap_buckets * sizeof *g_buckets);
	}
	DirBucket *b = &g_buckets[g_nbuckets];
	memset(b, 0, sizeof *b);
	b->directory = strdup(directory);
	return g_nbuckets++;
}

static void bucket_add(DirBucket *b, size_t session_idx)
{
	if (b->len == b->cap) {
		b->cap = b->cap ? b->cap * 2 : 8;
		b->sessions = xrealloc(b->sessions, b->cap * sizeof *b->sessions);
	}
	b->sessions[b->len++] = session_idx;
}

/* Copies a text column into a heap string, or NULL when absent/empty. */
static char *dup_col(SqScan *sc, int col)
{
	size_t n = 0;
	const char *s = sq_text(sc, col, &n);
	if (!s || n == 0)
		return NULL;
	char *out = xmalloc(n + 1);
	memcpy(out, s, n);
	out[n] = '\0';
	return out;
}

/* Returns the index of the session a row belongs to, or -1. */
static long session_of(SqScan *sc, int col)
{
	size_t n = 0;
	const char *sid = sq_text(sc, col, &n);
	if (!sid || n == 0)
		return -1;
	/* idmap keys are NUL-terminated; the column is not. */
	char stack[128];
	char *key = n < sizeof stack ? stack : xmalloc(n + 1);
	memcpy(key, sid, n);
	key[n] = '\0';
	void *v = idmap_get(&g_by_id, key);
	if (key != stack)
		free(key);
	return v ? (long)((intptr_t)v - 1) : -1;
}

static void build_index(void)
{
	if (g_index_built)
		return;
	g_index_built = 1;
	idmap_init(&g_by_id);

	char *path = opencode_db_path();
	SqDb *db = sq_open(path);
	free(path);
	if (!db)
		return;

	SqScan *sc = sq_scan(db, "session");
	if (sc) {
		int c_id = sq_col(sc, "id"), c_dir = sq_col(sc, "directory");
		int c_model = sq_col(sc, "model"), c_ver = sq_col(sc, "version");
		int c_in = sq_col(sc, "tokens_input"), c_out = sq_col(sc, "tokens_output");
		int c_cr = sq_col(sc, "tokens_cache_read"), c_cw = sq_col(sc, "tokens_cache_write");
		while (sq_next(sc)) {
			char *id = dup_col(sc, c_id);
			if (!id)
				continue;
			char *dir = dup_col(sc, c_dir);
			if (g_nsessions == g_cap_sessions) {
				g_cap_sessions = g_cap_sessions ? g_cap_sessions * 2 : 32;
				g_sessions = xrealloc(g_sessions, g_cap_sessions * sizeof *g_sessions);
			}
			OcSession *s = &g_sessions[g_nsessions];
			memset(s, 0, sizeof *s);
			s->id = id;
			s->directory = dir ? dir : strdup(UNKNOWN_DIR);
			s->model = dup_col(sc, c_model);
			s->version = dup_col(sc, c_ver);
			s->tokens_input = sq_int(sc, c_in, 0);
			s->tokens_output = sq_int(sc, c_out, 0);
			s->tokens_cache_read = sq_int(sc, c_cr, 0);
			s->tokens_cache_write = sq_int(sc, c_cw, 0);
			s->bucket = bucket_for(s->directory);
			bucket_add(&g_buckets[s->bucket], g_nsessions);
			/* The key borrows the session's own id, which outlives the map. */
			idmap_put(&g_by_id, s->id, (void *)(intptr_t)(g_nsessions + 1));
			g_nsessions++;
		}
		sq_scan_free(sc);
	}

	/* Size each project from the payloads it owns. sq_size() reads the length
	 * out of the record header, so no row content is loaded to do this. */
	static const char *const SIZED[] = {"message", "part", NULL};
	for (int t = 0; SIZED[t]; t++) {
		SqScan *rows = sq_scan(db, SIZED[t]);
		if (!rows)
			continue;
		int c_sid = sq_col(rows, "session_id"), c_data = sq_col(rows, "data");
		while (sq_next(rows)) {
			long idx = session_of(rows, c_sid);
			if (idx < 0)
				continue;
			long long n = (long long)sq_size(rows, c_data);
			g_sessions[idx].bytes += n;
			g_buckets[g_sessions[idx].bucket].bytes += n;
		}
		sq_scan_free(rows);
	}
	sq_close(db);
}

static void opencode_discover(const Agent *self, ProjectList *out)
{
	build_index();
	StrList used;
	sl_init(&used);
	for (size_t i = 0; i < g_nbuckets; i++) {
		DirBucket *b = &g_buckets[i];
		if (b->len == 0)
			continue;
		char *display = strcmp(b->directory, UNKNOWN_DIR) == 0
		                    ? strdup(SOURCE ":unknown")
		                    : unique_project_name(SOURCE, b->directory, &used);
		pl_push(out, self, b->directory, display, (long long)b->len, b->bytes);
		free(display);
	}
	sl_free(&used);
}

/* ---------- collected rows ---------- */

typedef struct {
	char *json;
	size_t len;
	long long time_created;
	long long rowid;
} Row;

typedef struct {
	Row *items;
	size_t len, cap;
} RowList;

static void rl_push(RowList *l, char *json, size_t len, long long time_created, long long rowid)
{
	if (l->len == l->cap) {
		l->cap = l->cap ? l->cap * 2 : 16;
		l->items = xrealloc(l->items, l->cap * sizeof *l->items);
	}
	l->items[l->len++] = (Row){json, len, time_created, rowid};
}

static void rl_free(RowList *l)
{
	for (size_t i = 0; i < l->len; i++)
		free(l->items[i].json);
	free(l->items);
	l->items = NULL;
	l->len = l->cap = 0;
}

static int cmp_row(const void *a, const void *b)
{
	const Row *ra = a, *rb = b;
	if (ra->time_created != rb->time_created)
		return ra->time_created < rb->time_created ? -1 : 1;
	return ra->rowid < rb->rowid ? -1 : (ra->rowid > rb->rowid);
}

/* One message plus the parts that belong to it. */
typedef struct {
	char *id;
	Row msg;
	RowList parts;
} OcMessage;

typedef struct {
	OcMessage *items;
	size_t len, cap;
} MsgList;

/* ---------- session assembly ---------- */

/* OpenCode records the model as {"id":...,"providerID":...}; the export wants
 * the plain model name. */
static const char *model_name(Arena *a, const char *raw)
{
	if (!raw || !*raw)
		return NULL;
	Json *m = json_parse(a, raw, strlen(raw), NULL);
	if (m && m->type == JS_OBJ) {
		const char *id = json_get_str(m, "id");
		if (!id)
			id = json_get_str(m, "modelID");
		return id && *id ? id : NULL;
	}
	return raw;
}

/* Turns an OpenCode file part into the normalized image block, or NULL when it
 * is not an image. */
static Json *build_file_part(Arena *a, Json *part)
{
	const char *mime = json_get_str(part, "mime");
	if (!mime || strncmp(mime, "image/", 6) != 0)
		return NULL;
	const char *url = json_get_str(part, "url");
	if (!url || !*url)
		return NULL;

	Json *source = json_new_obj(a);
	const char *comma = strstr(url, ";base64,");
	if (strncmp(url, "data:", 5) == 0 && comma) {
		json_obj_set(a, source, "type", json_new_str(a, "base64"));
		json_obj_set(a, source, "media_type", json_new_str(a, mime));
		json_obj_set(a, source, "data", json_new_str(a, comma + 8));
	} else {
		json_obj_set(a, source, "type", json_new_str(a, "url"));
		json_obj_set(a, source, "url", json_new_str(a, url));
	}
	Json *out = json_new_obj(a);
	json_obj_set(a, out, "type", json_new_str(a, "image"));
	json_obj_set(a, out, "source", source);
	return out;
}

/* Builds a tool_use record from a `tool` part's state. */
static Json *build_tool_use(Arena *a, Json *part)
{
	Json *state = json_get(part, "state");
	Json *tu = json_new_obj(a);
	Json *name = json_get(part, "tool");
	json_obj_set(a, tu, "tool", name ? name : json_new_null(a));

	Json *input = json_get(state, "input");
	json_obj_set(a, tu, "input", input ? input : json_new_obj(a));

	const char *status = json_get_str(state, "status");
	int errored = status && strcmp(status, "error") == 0;

	Json *output = json_new_obj(a);
	Json *out_text = json_get(state, "output");
	if (out_text && out_text->type == JS_STR && out_text->u.str.len)
		json_obj_set(a, output, "output", out_text);
	if (errored) {
		Json *err = json_get(state, "error");
		if (err)
			json_obj_set(a, output, "error", err);
	}
	/* The rest of metadata is real content - diagnostics, diffs, exit codes -
	 * but `display` and `preview` are how the TUI drew the result and restate
	 * the output. On a working install `display` alone is over a quarter of
	 * every tool payload. */
	Json *meta = json_get(state, "metadata");
	if (meta) {
		json_obj_remove(meta, "display");
		json_obj_remove(meta, "preview");
		const char *text = out_text && out_text->type == JS_STR ? out_text->u.str.ptr : NULL;
		meta = prune_empty(a, drop_duplicate_text(a, meta, text, NULL));
		if (meta)
			json_obj_set(a, output, "metadata", meta);
	}
	if (output->u.obj.len)
		json_obj_set(a, tu, "output", output);

	if (status)
		json_obj_set(a, tu, "status", json_new_str(a, errored ? "error" : "success"));
	return tu;
}

/* Assembles one session's messages into the normalized record. */
static Json *build_session(Arena *a, const OcSession *meta, MsgList *msgs, const char *project,
                           int include_thinking)
{
	SessionBuilder b;
	sb_session_init(&b, a, meta->id);
	b.model = model_name(a, meta->model);
	b.agent_version = meta->version;

	for (size_t i = 0; i < msgs->len; i++) {
		OcMessage *m = &msgs->items[i];
		Json *data = json_parse(a, m->msg.json, m->msg.len, NULL);
		if (!data || data->type != JS_OBJ)
			continue;
		const char *role = json_get_str(data, "role");
		if (!role)
			continue;

		/* Per-message model beats the session default, which only records
		 * whatever was selected last. */
		const char *model_id = json_get_str(data, "modelID");
		if (model_id && *model_id)
			b.model = model_id;

		const char *timestamp = normalize_timestamp(a, json_get(json_get(data, "time"), "created"));

		Sb text, thinking;
		sb_init(&text);
		sb_init(&thinking);
		Json *tool_uses = json_new_arr(a);
		Json *content_parts = json_new_arr(a);

		for (size_t p = 0; p < m->parts.len; p++) {
			Json *part = json_parse(a, m->parts.items[p].json, m->parts.items[p].len, NULL);
			if (!part || part->type != JS_OBJ)
				continue;
			const char *type = json_get_str(part, "type");
			if (!type)
				continue;
			if (strcmp(type, "text") == 0) {
				Json *tv = json_get(part, "text");
				if (tv && tv->type == JS_STR && tv->u.str.len) {
					if (text.len)
						sb_puts(&text, "\n\n");
					sb_write(&text, tv->u.str.ptr, tv->u.str.len);
				}
			} else if (strcmp(type, "reasoning") == 0) {
				if (!include_thinking)
					continue;
				Json *tv = json_get(part, "text");
				if (tv && tv->type == JS_STR && tv->u.str.len) {
					if (thinking.len)
						sb_puts(&thinking, "\n\n");
					sb_write(&thinking, tv->u.str.ptr, tv->u.str.len);
				}
			} else if (strcmp(type, "tool") == 0) {
				json_arr_push(a, tool_uses, build_tool_use(a, part));
			} else if (strcmp(type, "file") == 0) {
				Json *img = build_file_part(a, part);
				if (img)
					json_arr_push(a, content_parts, img);
			}
			/* step-start, step-finish, patch and compaction are bookkeeping
			 * for the UI and the context window, not conversation. */
		}

		size_t n_tools = json_arr_len(tool_uses);
		if (text.len || thinking.len || n_tools || json_arr_len(content_parts)) {
			int is_user = strcmp(role, "user") == 0;
			Json *out = json_new_obj(a);
			json_obj_set(a, out, "role", json_new_str(a, role));
			if (text.len)
				json_obj_set(a, out, "content", json_new_strn(a, text.ptr, text.len));
			if (thinking.len)
				json_obj_set(a, out, "thinking", json_new_strn(a, thinking.ptr, thinking.len));
			if (n_tools)
				json_obj_set(a, out, "tool_uses", tool_uses);
			if (json_arr_len(content_parts))
				json_obj_set(a, out, "content_parts", content_parts);
			json_obj_set(a, out, "timestamp", timestamp ? json_new_str(a, timestamp) : json_new_null(a));
			json_arr_push(a, b.messages, out);
			if (is_user)
				b.user_messages++;
			else
				b.assistant_messages++;
			b.tool_uses += (long long)n_tools;
			sb_session_note_time(&b, timestamp);
		}
		sb_free(&text);
		sb_free(&thinking);
	}

	/* OpenCode's own totals are already split the way the export wants them:
	 * tokens_input excludes the cached prefix. */
	b.input_tokens = meta->tokens_input;
	b.cached_input_tokens = meta->tokens_cache_read;
	b.cache_write_tokens = meta->tokens_cache_write;
	b.output_tokens = meta->tokens_output;

	return sb_session_finish(&b, project, SOURCE);
}

static void opencode_parse_project(const Agent *self, const Project *p, const ParseOpts *opts,
                                   SessionSink sink, void *ctx)
{
	(void)self;
	build_index();

	DirBucket *bucket = NULL;
	for (size_t i = 0; i < g_nbuckets; i++)
		if (strcmp(g_buckets[i].directory, p->dir_name) == 0)
			bucket = &g_buckets[i];
	if (!bucket || bucket->len == 0)
		return;

	char *path = opencode_db_path();
	SqDb *db = sq_open(path);
	free(path);
	if (!db)
		return;

	/* Which of the index's sessions belong to this project. */
	MsgList *per_session = xmalloc(bucket->len * sizeof *per_session);
	memset(per_session, 0, bucket->len * sizeof *per_session);
	IdMap slot_of; /* session id -> position in per_session */
	idmap_init(&slot_of);
	for (size_t i = 0; i < bucket->len; i++)
		idmap_put(&slot_of, g_sessions[bucket->sessions[i]].id, (void *)(intptr_t)(i + 1));

	/* One pass for the turns... */
	IdMap msg_slot; /* message id -> OcMessage* */
	idmap_init(&msg_slot);
	SqScan *sc = sq_scan(db, "message");
	if (sc) {
		int c_id = sq_col(sc, "id"), c_sid = sq_col(sc, "session_id");
		int c_data = sq_col(sc, "data"), c_time = sq_col(sc, "time_created");
		while (sq_next(sc)) {
			long idx = session_of(sc, c_sid);
			if (idx < 0)
				continue;
			void *slot = idmap_get(&slot_of, g_sessions[idx].id);
			if (!slot)
				continue;
			MsgList *ml = &per_session[(intptr_t)slot - 1];
			char *id = dup_col(sc, c_id);
			if (!id)
				continue;
			size_t n = 0;
			const char *data = sq_text(sc, c_data, &n);
			char *json = xmalloc(n + 1);
			if (n)
				memcpy(json, data, n);
			json[n] = '\0';

			if (ml->len == ml->cap) {
				ml->cap = ml->cap ? ml->cap * 2 : 16;
				ml->items = xrealloc(ml->items, ml->cap * sizeof *ml->items);
			}
			OcMessage *om = &ml->items[ml->len++];
			memset(om, 0, sizeof *om);
			om->id = id;
			om->msg = (Row){json, n, sq_int(sc, c_time, 0), sq_rowid(sc)};
		}
		sq_scan_free(sc);
	}
	/* ...then one for the blocks inside them. The map is filled only after
	 * every message exists, so the pointers below cannot be invalidated by a
	 * later realloc of the message array. */
	for (size_t i = 0; i < bucket->len; i++)
		for (size_t j = 0; j < per_session[i].len; j++)
			idmap_put(&msg_slot, per_session[i].items[j].id, &per_session[i].items[j]);

	sc = sq_scan(db, "part");
	if (sc) {
		int c_mid = sq_col(sc, "message_id"), c_data = sq_col(sc, "data");
		int c_time = sq_col(sc, "time_created");
		while (sq_next(sc)) {
			size_t n = 0;
			const char *mid = sq_text(sc, c_mid, &n);
			if (!mid || n == 0)
				continue;
			char stack[128];
			char *key = n < sizeof stack ? stack : xmalloc(n + 1);
			memcpy(key, mid, n);
			key[n] = '\0';
			OcMessage *om = idmap_get(&msg_slot, key);
			if (key != stack)
				free(key);
			if (!om)
				continue;
			size_t dn = 0;
			const char *data = sq_text(sc, c_data, &dn);
			char *json = xmalloc(dn + 1);
			if (dn)
				memcpy(json, data, dn);
			json[dn] = '\0';
			rl_push(&om->parts, json, dn, sq_int(sc, c_time, 0), sq_rowid(sc));
		}
		sq_scan_free(sc);
	}
	sq_close(db);

	for (size_t i = 0; i < bucket->len; i++) {
		MsgList *ml = &per_session[i];
		/* Rows come back in rowid order, which is insertion order overall but
		 * not necessarily within a session once several run at once. */
		if (ml->len > 1) {
			/* Sorting OcMessage by its embedded row keeps id and parts with it. */
			for (size_t x = 1; x < ml->len; x++) {
				OcMessage tmp = ml->items[x];
				size_t y = x;
				while (y > 0 && cmp_row(&ml->items[y - 1].msg, &tmp.msg) > 0) {
					ml->items[y] = ml->items[y - 1];
					y--;
				}
				ml->items[y] = tmp;
			}
		}
		for (size_t j = 0; j < ml->len; j++)
			if (ml->items[j].parts.len > 1)
				qsort(ml->items[j].parts.items, ml->items[j].parts.len,
				      sizeof *ml->items[j].parts.items, cmp_row);

		Arena a;
		arena_init(&a);
		Json *session = build_session(&a, &g_sessions[bucket->sessions[i]], ml, p->display_name,
		                              opts->include_thinking);
		if (session)
			sink(ctx, session, &a);
		arena_free(&a);

		for (size_t j = 0; j < ml->len; j++) {
			free(ml->items[j].id);
			free(ml->items[j].msg.json);
			rl_free(&ml->items[j].parts);
		}
		free(ml->items);
	}

	idmap_free(&msg_slot);
	idmap_free(&slot_of);
	free(per_session);
}

const Agent agent_opencode = {
    .name = SOURCE,
    .label = "OpenCode",
    .source_path = opencode_source_path,
    .discover = opencode_discover,
    .parse_project = opencode_parse_project,
    .non_anon_keys = OPENCODE_NON_ANON_KEYS,
};
