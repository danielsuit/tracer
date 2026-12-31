/* agent.h - the coding-agent source interface.
 *
 * Each supported agent (Claude Code, Codex, ...) provides discovery of its
 * projects and a streaming parser that emits normalized session records. One
 * arena is used per session and released as soon as the record is written, so
 * memory stays flat no matter how much history is on disk. */
#ifndef TRACER_AGENT_H
#define TRACER_AGENT_H

#include "json.h"
#include "util.h"

typedef struct Agent Agent;

typedef struct {
	char *dir_name;      /* the agent's own key for the project */
	char *display_name;  /* human-readable label */
	long long session_count;
	long long total_size_bytes;
	const Agent *agent;
} Project;

typedef struct {
	Project *items;
	size_t len, cap;
} ProjectList;

void pl_init(ProjectList *l);
void pl_push(ProjectList *l, const Agent *agent, const char *dir_name, const char *display_name,
             long long session_count, long long total_size_bytes);
void pl_free(ProjectList *l);
void pl_sort(ProjectList *l);

typedef struct {
	int include_thinking;
} ParseOpts;

/* Called once per parsed session. `session` and everything it points at live in
 * `arena` and are invalid after the callback returns. */
typedef void (*SessionSink)(void *ctx, Json *session, Arena *arena);

struct Agent {
	const char *name;   /* short key, also the output folder name */
	const char *label;  /* human-readable name */
	/* Where this agent keeps its history; heap string owned by the caller. */
	char *(*source_path)(void);
	void (*discover)(const Agent *self, ProjectList *out);
	void (*parse_project)(const Agent *self, const Project *p, const ParseOpts *opts, SessionSink sink,
	                      void *ctx);
	/* NULL-terminated extra keys whose strings must not be anonymized. */
	const char *const *non_anon_keys;
};

/* Runs an agent's discovery, showing a transient "scanning" line on a terminal.
 * Indexing a large history takes long enough that silence looks like a hang. */
void agent_discover_verbose(const Agent *ag, ProjectList *out);

/* All agents, NULL-terminated. */
const Agent *const *all_agents(void);
const Agent *agent_by_name(const char *name);

extern const Agent agent_claude;
extern const Agent agent_codex;
extern const Agent agent_opencode;
extern const Agent agent_cursor;
extern const Agent agent_vscode;
extern const Agent agent_agy;

#endif
