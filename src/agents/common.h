/* common.h - helpers shared by the agent parsers. */
#ifndef TRACER_AGENTS_COMMON_H
#define TRACER_AGENTS_COMMON_H

#include "../fsutil.h"
#include "../json.h"
#include "../util.h"

/* Accumulates one session while its log is streamed. */
typedef struct {
	Arena *a;
	Json *messages;
	/* metadata */
	const char *session_id;
	const char *model;
	const char *git_branch;
	const char *agent_version;
	const char *start_time;
	const char *end_time;
	/* stats */
	long long user_messages;
	long long assistant_messages;
	long long tool_uses;
	/* The three prompt buckets stay separate. A turn re-reads the whole cached
	 * prefix and may rewrite it at a moved breakpoint, so summing all three
	 * into one "input_tokens" inflates a long session by orders of magnitude.
	 * input_tokens here is the uncached remainder only. */
	long long input_tokens;
	long long cached_input_tokens;
	long long cache_write_tokens;
	long long output_tokens;
	int saw_entry;
} SessionBuilder;

void sb_session_init(SessionBuilder *b, Arena *a, const char *session_id);
void sb_session_note_time(SessionBuilder *b, const char *timestamp);
/* Builds the final record, or NULL when the session had no messages. */
Json *sb_session_finish(SessionBuilder *b, const char *project, const char *source);

/* Returns a timestamp string: passes ISO strings through, converts epoch
 * milliseconds to ISO-8601 UTC. Returns NULL when absent/unusable. */
const char *normalize_timestamp(Arena *a, const Json *v);

long long safe_int(const Json *v);

/* Joins the `text` of every {"type":"text"} block in an array with `sep`.
 * Returns NULL when nothing was found. */
const char *join_text_blocks(Arena *a, const Json *blocks, const char *type_name, const char *field,
                             const char *sep);

/* --- tool-result shaping (drops payloads that already appear elsewhere) --- */

/* Removes empty objects/arrays/strings/nulls recursively. Returns NULL when the
 * whole value collapses to nothing. */
Json *prune_empty(Arena *a, Json *v);
/* Nulls out string leaves that duplicate `text`. */
Json *drop_duplicate_text(Arena *a, Json *v, const char *text, const char *key);
/* Drops fields Claude repeats from the tool input (oldString, structuredPatch...). */
Json *drop_redundant_result_fields(Arena *a, Json *v);
int text_matches_tool_result(const char *value, size_t vlen, const char *text);

/* Copies output/status from a result envelope onto a tool_use record. */
void apply_tool_result(Arena *a, Json *tool_use, Json *result);

/* Finds the next line break at or after `from`, using the same boundary set as
 * Python's str.splitlines() (\n, \r, \r\n, \v, \f, \x1c-\x1e, U+0085, U+2028,
 * U+2029). Tool output is line-split with those rules and rejoined with \n, so
 * matching them keeps records identical to the reference exporter.
 * Sets *brk_len to the break's byte length; returns the offset of the break, or
 * `len` when there is none. */
size_t next_line_break(const char *s, size_t len, size_t from, size_t *brk_len);

/* Converts a hyphen-encoded Claude project directory name to a readable name. */
char *claude_project_display_name(const char *dir_name);

/* Names a project "<source>:<basename of dir>", for the agents that discover
 * projects as working directories. Two checkouts can share a basename, and the
 * per-project output file is named after this, so a name already in `used`
 * grows leftwards along the path until it is distinct. Pushes the result onto
 * `used` and returns a copy the caller owns. */
char *unique_project_name(const char *source, const char *dir, StrList *used);

#endif
