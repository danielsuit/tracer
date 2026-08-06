#include "export.h"

#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "agent.h"
#include "json.h"

#define TRACER_VERSION "1.0.0"

void runconfig_init(RunConfig *cfg)
{
	memset(cfg, 0, sizeof *cfg);
	cfg->out_dir = strdup("traces");
	cfg->level = CLEAN_STANDARD;
	cfg->format = OUTPUT_TRACER;
	cfg->include_thinking = 1;
	cfg->per_project = 1;
	sl_init(&cfg->only_agents);
	sl_init(&cfg->exclude_projects);
	sl_init(&cfg->redact_strings);
	sl_init(&cfg->redact_usernames);
}

void runconfig_free(RunConfig *cfg)
{
	free(cfg->out_dir);
	sl_free(&cfg->only_agents);
	sl_free(&cfg->exclude_projects);
	sl_free(&cfg->redact_strings);
	sl_free(&cfg->redact_usernames);
}

/* ---------------- per-run accounting ---------------- */

typedef struct {
	long long sessions;
	long long messages;
	long long tool_uses;
	long long input_tokens;
	long long cached_input_tokens;
	long long cache_write_tokens;
	long long output_tokens;
	long long bytes;
} Totals;

static void totals_add(Totals *dst, const Totals *src)
{
	dst->sessions += src->sessions;
	dst->messages += src->messages;
	dst->tool_uses += src->tool_uses;
	dst->input_tokens += src->input_tokens;
	dst->cached_input_tokens += src->cached_input_tokens;
	dst->cache_write_tokens += src->cache_write_tokens;
	dst->output_tokens += src->output_tokens;
	dst->bytes += src->bytes;
}

typedef struct {
	char *display_name;
	Totals totals;
} ProjectReport;

typedef struct {
	ProjectReport *items;
	size_t len, cap;
} ProjectReports;

typedef struct {
	const RunConfig *cfg;
	Cleaner *cleaner;
	const Agent *agent;
	FILE *agent_fp;
	FILE *project_fp;
	Sb line;
	Totals agent_totals;
	Totals project_totals;
} Sink;

/* ---------------- sink ---------------- */

static void collect_session_stats(Json *session, Totals *t)
{
	t->sessions++;
	t->messages += (long long)json_arr_len(json_get(session, "messages"));
	Json *stats = json_get(session, "stats");
	t->tool_uses += json_get_int(stats, "tool_uses", 0);
	t->input_tokens += json_get_int(stats, "input_tokens", 0);
	t->cached_input_tokens += json_get_int(stats, "cached_input_tokens", 0);
	t->cache_write_tokens += json_get_int(stats, "cache_write_tokens", 0);
	t->output_tokens += json_get_int(stats, "output_tokens", 0);
}

static Json *json_as_qwen_string(Arena *a, Json *v)
{
	if (!v || v->type == JS_NULL)
		return json_new_str(a, "");
	if (v->type == JS_STR)
		return json_new_strn(a, v->u.str.ptr, v->u.str.len);

	Sb out;
	sb_init(&out);
	json_dump(v, &out);
	Json *s = json_new_strn(a, out.ptr, out.len);
	sb_free(&out);
	return s;
}

static Json *tool_output_as_qwen_string(Arena *a, Json *output)
{
	if (output && output->type == JS_OBJ && output->u.obj.len == 1) {
		Json *text = json_get(output, "text");
		if (text && text->type == JS_STR)
			return json_as_qwen_string(a, text);
	}
	return json_as_qwen_string(a, output);
}

static int call_id_char(int c)
{
	return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
	       c == '_' || c == '-';
}

static const char *qwen_tool_call_id(Arena *a, const char *session_id, size_t msg_index, size_t tool_index,
                                    Json *tool)
{
	const char *raw = json_get_str(tool, "id");
	if (!raw || !*raw)
		raw = json_get_str(tool, "tool_call_id");
	if (!raw || !*raw)
		raw = json_get_str(tool, "call_id");
	if (!raw || !*raw)
		raw = json_get_str(tool, "_call_id");

	Sb out;
	sb_init(&out);
	if (raw && strncmp(raw, "call_", 5) != 0)
		sb_puts(&out, "call_");

	if (raw && *raw) {
		for (const char *p = raw; *p; p++)
			sb_putc(&out, call_id_char((unsigned char)*p) ? *p : '_');
	} else {
		sb_printf(&out, "call_%s_%zu_%zu", session_id && *session_id ? session_id : "session", msg_index,
		          tool_index);
		for (size_t i = 5; i < out.len; i++)
			if (!call_id_char((unsigned char)out.ptr[i]))
				out.ptr[i] = '_';
	}

	char *id = arena_alloc(a, out.len + 1);
	memcpy(id, out.ptr, out.len + 1);
	sb_free(&out);
	return id;
}

static void qwen_copy_top_field(Arena *a, Json *dst, Json *src, const char *key)
{
	Json *v = json_get(src, key);
	if (v)
		json_obj_set(a, dst, key, v);
}

static void qwen_push_message(Arena *a, Json *out_messages, const char *session_id, size_t msg_index, Json *msg)
{
	if (!msg || msg->type != JS_OBJ)
		return;

	const char *role = json_get_str(msg, "role");
	if (!role || !*role)
		role = "assistant";
	Json *content = json_as_qwen_string(a, json_get(msg, "content"));
	Json *thinking = json_get(msg, "thinking");
	Json *tool_uses = json_get(msg, "tool_uses");

	if (!tool_uses || tool_uses->type != JS_ARR || tool_uses->u.arr.len == 0) {
		Json *out = json_new_obj(a);
		json_obj_set(a, out, "role", json_new_str(a, role));
		json_obj_set(a, out, "content", content);
		if (strcmp(role, "assistant") == 0 && thinking)
			json_obj_set(a, out, "reasoning_content", json_as_qwen_string(a, thinking));
		json_arr_push(a, out_messages, out);
		return;
	}

	Json *assistant = json_new_obj(a);
	Json *tool_calls = json_new_arr(a);
	json_obj_set(a, assistant, "role", json_new_str(a, "assistant"));
	json_obj_set(a, assistant, "content", content);
	if (thinking)
		json_obj_set(a, assistant, "reasoning_content", json_as_qwen_string(a, thinking));
	json_obj_set(a, assistant, "tool_calls", tool_calls);

	Json *tool_messages = json_new_arr(a);
	for (size_t i = 0; i < tool_uses->u.arr.len; i++) {
		Json *tool = tool_uses->u.arr.items[i];
		if (!tool || tool->type != JS_OBJ)
			continue;

		const char *call_id = qwen_tool_call_id(a, session_id, msg_index, i, tool);
		const char *name = json_get_str(tool, "tool");
		if (!name || !*name)
			name = json_get_str(tool, "name");
		if (!name || !*name)
			name = "unknown_tool";

		Json *fn = json_new_obj(a);
		json_obj_set(a, fn, "name", json_new_str(a, name));
		json_obj_set(a, fn, "arguments", json_as_qwen_string(a, json_get(tool, "input")));

		Json *call = json_new_obj(a);
		json_obj_set(a, call, "id", json_new_str(a, call_id));
		json_obj_set(a, call, "type", json_new_str(a, "function"));
		json_obj_set(a, call, "function", fn);
		json_arr_push(a, tool_calls, call);

		Json *tm = json_new_obj(a);
		json_obj_set(a, tm, "role", json_new_str(a, "tool"));
		json_obj_set(a, tm, "tool_call_id", json_new_str(a, call_id));
		json_obj_set(a, tm, "content", tool_output_as_qwen_string(a, json_get(tool, "output")));
		json_arr_push(a, tool_messages, tm);
	}

	json_arr_push(a, out_messages, assistant);
	for (size_t i = 0; i < tool_messages->u.arr.len; i++)
		json_arr_push(a, out_messages, tool_messages->u.arr.items[i]);
}

static Json *qwen_session(Arena *a, Json *session)
{
	Json *out = json_new_obj(a);
	qwen_copy_top_field(a, out, session, "session_id");
	qwen_copy_top_field(a, out, session, "source");
	qwen_copy_top_field(a, out, session, "project");
	qwen_copy_top_field(a, out, session, "model");

	const char *session_id = json_get_str(session, "session_id");
	Json *messages = json_new_arr(a);
	Json *in_messages = json_get(session, "messages");
	for (size_t i = 0; i < json_arr_len(in_messages); i++)
		qwen_push_message(a, messages, session_id, i, json_arr_at(in_messages, i));
	json_obj_set(a, out, "messages", messages);
	return out;
}

static void sink_session(void *ctx, Json *session, Arena *arena)
{
	Sink *s = ctx;

	clean_session(s->cleaner, arena, session, s->agent->non_anon_keys);

	collect_session_stats(session, &s->project_totals);

	if (s->cfg->scan_only)
		return;

	sb_clear(&s->line);
	Json *out = s->cfg->format == OUTPUT_QWEN ? qwen_session(arena, session) : session;
	json_dump(out, &s->line);
	sb_putc(&s->line, '\n');

	if (s->agent_fp && fwrite(s->line.ptr, 1, s->line.len, s->agent_fp) != s->line.len)
		die("write failed: %s", s->agent->name);
	if (s->project_fp && fwrite(s->line.ptr, 1, s->line.len, s->project_fp) != s->line.len)
		die("write failed: %s", s->agent->name);
	s->project_totals.bytes += (long long)s->line.len;
}

/* ---------------- reporting helpers ---------------- */

static void pr_push(ProjectReports *r, const char *display_name, const Totals *t)
{
	if (r->len == r->cap) {
		r->cap = r->cap ? r->cap * 2 : 16;
		r->items = xrealloc(r->items, r->cap * sizeof *r->items);
	}
	r->items[r->len].display_name = strdup(display_name);
	r->items[r->len].totals = *t;
	r->len++;
}

static void pr_free(ProjectReports *r)
{
	for (size_t i = 0; i < r->len; i++)
		free(r->items[i].display_name);
	free(r->items);
	r->items = NULL;
	r->len = r->cap = 0;
}

static const char *now_iso8601(char *buf, size_t n)
{
	time_t t = time(NULL);
	struct tm tmv;
	if (!gmtime_r(&t, &tmv) || !strftime(buf, n, "%Y-%m-%dT%H:%M:%SZ", &tmv))
		snprintf(buf, n, "1970-01-01T00:00:00Z");
	return buf;
}

static const char *level_name(CleanLevel l)
{
	switch (l) {
	case CLEAN_OFF:
		return "off";
	case CLEAN_STRICT:
		return "strict";
	default:
		return "standard";
	}
}

static const char *format_name(OutputFormat f)
{
	return f == OUTPUT_QWEN ? "qwen" : "tracer";
}

static int write_per_project(const RunConfig *cfg)
{
	return cfg->per_project && cfg->format == OUTPUT_TRACER;
}

static Json *totals_json(Arena *a, const Totals *t, int with_bytes)
{
	Json *o = json_new_obj(a);
	json_obj_set(a, o, "sessions", json_new_int(a, t->sessions));
	json_obj_set(a, o, "messages", json_new_int(a, t->messages));
	json_obj_set(a, o, "tool_uses", json_new_int(a, t->tool_uses));
	json_obj_set(a, o, "input_tokens", json_new_int(a, t->input_tokens));
	json_obj_set(a, o, "cached_input_tokens", json_new_int(a, t->cached_input_tokens));
	json_obj_set(a, o, "cache_write_tokens", json_new_int(a, t->cache_write_tokens));
	json_obj_set(a, o, "output_tokens", json_new_int(a, t->output_tokens));
	if (with_bytes)
		json_obj_set(a, o, "bytes", json_new_int(a, t->bytes));
	return o;
}

/* Redaction counts that changed between two snapshots, plus the cleaning
 * counters. `before` may be NULL for an absolute report. */
static Json *cleaning_json(Arena *a, const Cleaner *c, const long long *before_counts,
                           const Cleaner *before_totals)
{
	Json *o = json_new_obj(a);
	long long total = 0;
	Json *by_type = json_new_obj(a);
	for (int i = 0; i < RK_COUNT; i++) {
		long long n = c->counts[i] - (before_counts ? before_counts[i] : 0);
		if (n <= 0)
			continue;
		json_obj_set(a, by_type, redact_kind_name((RedactKind)i), json_new_int(a, n));
		total += n;
	}
	json_obj_set(a, o, "redactions", json_new_int(a, total));
	json_obj_set(a, o, "redactions_by_type", by_type);
	json_obj_set(a, o, "identity_replacements",
	             json_new_int(a, c->anonymizations - (before_totals ? before_totals->anonymizations : 0)));
	json_obj_set(a, o, "ansi_stripped_strings",
	             json_new_int(a, c->ansi_stripped - (before_totals ? before_totals->ansi_stripped : 0)));
	json_obj_set(a, o, "blobs_summarized",
	             json_new_int(a, c->blobs_summarized - (before_totals ? before_totals->blobs_summarized : 0)));
	json_obj_set(a, o, "strings_truncated",
	             json_new_int(a, c->strings_truncated - (before_totals ? before_totals->strings_truncated : 0)));
	json_obj_set(a, o, "strings_scanned",
	             json_new_int(a, c->strings_scanned - (before_totals ? before_totals->strings_scanned : 0)));
	json_obj_set(a, o, "bytes_scanned",
	             json_new_int(a, c->bytes_scanned - (before_totals ? before_totals->bytes_scanned : 0)));
	return o;
}

static void write_json_file(const char *path, Json *v)
{
	Sb out;
	sb_init(&out);
	json_dump_pretty(v, &out, 0);
	sb_putc(&out, '\n');
	FILE *f = fopen(path, "wb");
	if (!f) {
		warn("cannot write %s", path);
		sb_free(&out);
		return;
	}
	if (fwrite(out.ptr, 1, out.len, f) != out.len)
		warn("short write to %s", path);
	fclose(f);
	sb_free(&out);
}

/* Removes per-project files left behind by an earlier run so the folder always
 * reflects exactly what is on disk now. */
static void clear_stale_project_files(const char *dir)
{
	StrList files;
	sl_init(&files);
	list_dir_matching(dir, NULL, ".jsonl", &files);
	for (size_t i = 0; i < files.len; i++)
		unlink(files.items[i]);
	sl_free(&files);
}

/* ---------------- list ---------------- */

int run_list(RunConfig *cfg)
{
	const Agent *const *agents = all_agents();
	int found_any = 0;

	for (int i = 0; agents[i]; i++) {
		const Agent *ag = agents[i];
		if (cfg->only_agents.len && !sl_contains(&cfg->only_agents, ag->name))
			continue;

		char *src = ag->source_path();
		if (!path_exists(src)) {
			printf("%s (%s): no history found at %s\n", ag->label, ag->name, src);
			free(src);
			continue;
		}
		free(src);

		ProjectList projects;
		pl_init(&projects);
		agent_discover_verbose(ag, &projects);
		pl_sort(&projects);

		printf("%s (%s): %zu project%s\n", ag->label, ag->name, projects.len,
		       projects.len == 1 ? "" : "s");
		for (size_t k = 0; k < projects.len; k++) {
			Project *p = &projects.items[k];
			char bytes[32];
			human_bytes(p->total_size_bytes, bytes, sizeof bytes);
			int excluded = sl_contains(&cfg->exclude_projects, p->display_name);
			printf("  %-46s %5lld session%s  %10s%s\n", p->display_name, p->session_count,
			       p->session_count == 1 ? " " : "s", bytes, excluded ? "  [excluded]" : "");
			found_any = 1;
		}
		pl_free(&projects);
	}

	if (!found_any)
		printf("No coding-agent history found.\n");
	return 0;
}

/* ---------------- redact (stdin -> stdout) ---------------- */

int run_redact(RunConfig *cfg)
{
	Sb input;
	sb_init(&input);
	char buf[65536];
	size_t got;
	while ((got = fread(buf, 1, sizeof buf, stdin)) > 0)
		sb_write(&input, buf, got);

	Cleaner cleaner;
	cleaner_init(&cleaner, cfg->level == CLEAN_OFF ? CLEAN_STANDARD : cfg->level);
	for (size_t i = 0; i < cfg->redact_strings.len; i++)
		cleaner_add_custom_string(&cleaner, cfg->redact_strings.items[i]);

	Arena a;
	arena_init(&a);
	size_t out_len = 0;
	const char *out = clean_redact_only(&cleaner, &a, input.ptr, input.len, &out_len);
	fwrite(out, 1, out_len, stdout);
	arena_free(&a);

	if (!cfg->quiet) {
		long long total = cleaner_total_redactions(&cleaner);
		fprintf(stderr, "%lld redaction%s, %lld identity replacement%s\n", total,
		        total == 1 ? "" : "s", cleaner.anonymizations,
		        cleaner.anonymizations == 1 ? "" : "s");
	}
	cleaner_free(&cleaner);
	sb_free(&input);
	return 0;
}

/* ---------------- export ---------------- */

int run_export(RunConfig *cfg)
{
	Cleaner cleaner;
	cleaner_init(&cleaner, cfg->level);
	cleaner.scan_only = cfg->scan_only;
	if (cfg->max_string_bytes)
		cleaner.max_string_bytes = cfg->max_string_bytes;
	for (size_t i = 0; i < cfg->redact_usernames.len; i++)
		cleaner_add_username(&cleaner, cfg->redact_usernames.items[i]);
	for (size_t i = 0; i < cfg->redact_strings.len; i++)
		cleaner_add_custom_string(&cleaner, cfg->redact_strings.items[i]);

	if (!cfg->scan_only && mkdir_p(cfg->out_dir) != 0)
		die("cannot create output directory %s", cfg->out_dir);

	Arena report_arena;
	arena_init(&report_arena);
	Json *agents_report = json_new_arr(&report_arena);
	Totals grand = {0};
	int exported_agents = 0;

	const Agent *const *agents = all_agents();
	for (int i = 0; agents[i]; i++) {
		const Agent *ag = agents[i];
		if (cfg->only_agents.len && !sl_contains(&cfg->only_agents, ag->name))
			continue;

		char *src = ag->source_path();
		int have_source = path_exists(src);
		if (!have_source) {
			if (!cfg->quiet)
				printf("%-14s skipped (no history at %s)\n", ag->name, src);
			free(src);
			continue;
		}

		ProjectList projects;
		pl_init(&projects);
		agent_discover_verbose(ag, &projects);
		pl_sort(&projects);
		if (projects.len == 0) {
			if (!cfg->quiet)
				printf("%-14s skipped (no projects)\n", ag->name);
			pl_free(&projects);
			free(src);
			continue;
		}

		/* Snapshot the cleaner so the per-agent report shows only its own work. */
		long long counts_before[RK_COUNT];
		memcpy(counts_before, cleaner.counts, sizeof counts_before);
		Cleaner before_totals = cleaner;

		Sink sink;
		memset(&sink, 0, sizeof sink);
		sink.cfg = cfg;
		sink.cleaner = &cleaner;
		sink.agent = ag;
		sb_init(&sink.line);

		char *agent_dir = NULL, *projects_dir = NULL;
		if (!cfg->scan_only) {
			agent_dir = path_join(cfg->out_dir, ag->name);
			if (mkdir_p(agent_dir) != 0)
				die("cannot create %s", agent_dir);
			char *all_path = path_join(agent_dir, "sessions.jsonl");
			sink.agent_fp = fopen(all_path, "wb");
			if (!sink.agent_fp)
				die("cannot write %s", all_path);
			free(all_path);
			if (write_per_project(cfg)) {
				projects_dir = path_join(agent_dir, "projects");
				if (mkdir_p(projects_dir) != 0)
					die("cannot create %s", projects_dir);
				clear_stale_project_files(projects_dir);
			}
		}

		ParseOpts opts = {.include_thinking = cfg->include_thinking};
		ProjectReports reports = {0};
		long long skipped = 0;

		for (size_t k = 0; k < projects.len; k++) {
			Project *p = &projects.items[k];
			if (sl_contains(&cfg->exclude_projects, p->display_name) ||
			    sl_contains(&cfg->exclude_projects, p->dir_name)) {
				skipped++;
				continue;
			}

			memset(&sink.project_totals, 0, sizeof sink.project_totals);
			if (projects_dir) {
				char *safe = sanitize_filename(p->display_name);
				Sb name;
				sb_init(&name);
				sb_printf(&name, "%s.jsonl", safe);
				char *path = path_join(projects_dir, name.ptr);
				/* Two projects can share a display name across sources; append. */
				sink.project_fp = fopen(path, "ab");
				if (!sink.project_fp)
					warn("cannot write %s", path);
				free(path);
				sb_free(&name);
				free(safe);
			}

			ag->parse_project(ag, p, &opts, sink_session, &sink);

			if (sink.project_fp) {
				fclose(sink.project_fp);
				sink.project_fp = NULL;
			}
			if (sink.project_totals.sessions)
				pr_push(&reports, p->display_name, &sink.project_totals);
			totals_add(&sink.agent_totals, &sink.project_totals);

			if (!cfg->quiet)
				printf("  %-46s %5lld session%s\n", p->display_name, sink.project_totals.sessions,
				       sink.project_totals.sessions == 1 ? "" : "s");
		}

		if (sink.agent_fp)
			fclose(sink.agent_fp);
		sb_free(&sink.line);

		/* Per-agent manifest. */
		if (!cfg->scan_only && agent_dir) {
			Arena ma;
			arena_init(&ma);
			Json *m = json_new_obj(&ma);
			char tsbuf[32];
			json_obj_set(&ma, m, "agent", json_new_str(&ma, ag->name));
			json_obj_set(&ma, m, "label", json_new_str(&ma, ag->label));
			json_obj_set(&ma, m, "source_path", json_new_str(&ma, src));
			json_obj_set(&ma, m, "exported_at", json_new_str(&ma, now_iso8601(tsbuf, sizeof tsbuf)));
			json_obj_set(&ma, m, "totals", totals_json(&ma, &sink.agent_totals, 1));
			json_obj_set(&ma, m, "projects_excluded", json_new_int(&ma, skipped));
			Json *plist = json_new_arr(&ma);
			for (size_t r = 0; r < reports.len; r++) {
				Json *po = json_new_obj(&ma);
				json_obj_set(&ma, po, "project", json_new_str(&ma, reports.items[r].display_name));
				char *safe = sanitize_filename(reports.items[r].display_name);
				Sb fname;
				sb_init(&fname);
				sb_printf(&fname, "projects/%s.jsonl", safe);
				json_obj_set(&ma, po, "file", json_new_strn(&ma, fname.ptr, fname.len));
				sb_free(&fname);
				free(safe);
				Json *t = totals_json(&ma, &reports.items[r].totals, 1);
				for (size_t f = 0; f < t->u.obj.len; f++)
					json_obj_set(&ma, po, t->u.obj.items[f].key, t->u.obj.items[f].val);
				json_arr_push(&ma, plist, po);
			}
			json_obj_set(&ma, m, "projects", plist);
			json_obj_set(&ma, m, "cleaning", cleaning_json(&ma, &cleaner, counts_before, &before_totals));
			char *mpath = path_join(agent_dir, "manifest.json");
			write_json_file(mpath, m);
			free(mpath);
			arena_free(&ma);
		}

		/* Contribution to the run summary. */
		Json *entry = json_new_obj(&report_arena);
		json_obj_set(&report_arena, entry, "agent", json_new_str(&report_arena, ag->name));
		json_obj_set(&report_arena, entry, "label", json_new_str(&report_arena, ag->label));
		json_obj_set(&report_arena, entry, "source_path", json_new_str(&report_arena, src));
		json_obj_set(&report_arena, entry, "projects", json_new_int(&report_arena, (long long)reports.len));
		json_obj_set(&report_arena, entry, "totals", totals_json(&report_arena, &sink.agent_totals, !cfg->scan_only));
		json_obj_set(&report_arena, entry, "cleaning",
		             cleaning_json(&report_arena, &cleaner, counts_before, &before_totals));
		if (!cfg->scan_only)
			json_obj_set(&report_arena, entry, "folder", json_new_str(&report_arena, ag->name));
		json_arr_push(&report_arena, agents_report, entry);

		totals_add(&grand, &sink.agent_totals);
		exported_agents++;

		if (!cfg->quiet) {
			char bytes[32];
			human_bytes(sink.agent_totals.bytes, bytes, sizeof bytes);
			printf("%-14s %lld sessions, %lld messages%s%s\n", ag->name, sink.agent_totals.sessions,
			       sink.agent_totals.messages, cfg->scan_only ? "" : ", ",
			       cfg->scan_only ? "" : bytes);
		}

		pr_free(&reports);
		pl_free(&projects);
		free(agent_dir);
		free(projects_dir);
		free(src);
	}

	/* Run summary. */
	char tsbuf[32];
	Json *summary = json_new_obj(&report_arena);
	json_obj_set(&report_arena, summary, "tool", json_new_str(&report_arena, "tracer"));
	json_obj_set(&report_arena, summary, "version", json_new_str(&report_arena, TRACER_VERSION));
	json_obj_set(&report_arena, summary, "mode",
	             json_new_str(&report_arena, cfg->scan_only ? "scan" : "export"));
	json_obj_set(&report_arena, summary, "generated_at",
	             json_new_str(&report_arena, now_iso8601(tsbuf, sizeof tsbuf)));

	Json *conf = json_new_obj(&report_arena);
	json_obj_set(&report_arena, conf, "clean_level", json_new_str(&report_arena, level_name(cfg->level)));
	json_obj_set(&report_arena, conf, "output_format", json_new_str(&report_arena, format_name(cfg->format)));
	json_obj_set(&report_arena, conf, "include_thinking", json_new_bool(&report_arena, cfg->include_thinking));
	json_obj_set(&report_arena, conf, "per_project_files", json_new_bool(&report_arena, write_per_project(cfg)));
	json_obj_set(&report_arena, conf, "max_string_bytes",
	             json_new_int(&report_arena, (long long)cleaner.max_string_bytes));
	json_obj_set(&report_arena, conf, "identity_token",
	             json_new_str(&report_arena, cleaner.username_hash ? cleaner.username_hash : ""));
	json_obj_set(&report_arena, conf, "extra_usernames",
	             json_new_int(&report_arena, (long long)cleaner.extra_names.len));
	json_obj_set(&report_arena, conf, "custom_redact_strings",
	             json_new_int(&report_arena, (long long)cleaner.custom_strings.len));
	json_obj_set(&report_arena, summary, "config", conf);

	json_obj_set(&report_arena, summary, "totals", totals_json(&report_arena, &grand, !cfg->scan_only));
	json_obj_set(&report_arena, summary, "cleaning", cleaning_json(&report_arena, &cleaner, NULL, NULL));
	json_obj_set(&report_arena, summary, "agents", agents_report);

	if (cfg->scan_only) {
		Sb out;
		sb_init(&out);
		json_dump_pretty(summary, &out, 0);
		printf("%s\n", out.ptr);
		sb_free(&out);
	} else {
		char *spath = path_join(cfg->out_dir, "summary.json");
		write_json_file(spath, summary);
		if (!cfg->quiet) {
			char bytes[32];
			human_bytes(grand.bytes, bytes, sizeof bytes);
			printf("\n%lld sessions from %d agent%s -> %s (%s)\n", grand.sessions, exported_agents,
			       exported_agents == 1 ? "" : "s", cfg->out_dir, bytes);
			printf("%lld redactions, %lld identity replacements. Report: %s\n",
			       cleaner_total_redactions(&cleaner), cleaner.anonymizations, spath);
		}
		free(spath);
	}

	arena_free(&report_arena);
	cleaner_free(&cleaner);
	return 0;
}
