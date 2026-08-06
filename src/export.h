/* export.h - drives discovery, parsing, cleaning and writing.
 *
 * Output layout, rooted at --out (default ./traces):
 *
 *   traces/summary.json              run-level totals and the cleaning report
 *   traces/<agent>/sessions.jsonl    every session for that agent, one per line
 *   traces/<agent>/projects/<p>.jsonl  the same records split by project
 *   traces/<agent>/manifest.json     per-project counts for that agent
 */
#ifndef TRACER_EXPORT_H
#define TRACER_EXPORT_H

#include "clean.h"
#include "fsutil.h"

typedef enum {
	OUTPUT_TRACER,
	OUTPUT_QWEN,
} OutputFormat;

typedef struct {
	char *out_dir;
	CleanLevel level;
	OutputFormat format;
	int include_thinking;
	int scan_only;      /* report findings, write nothing */
	int per_project;    /* also write projects/<name>.jsonl */
	int quiet;
	size_t max_string_bytes; /* 0 = level default */
	StrList only_agents;
	StrList exclude_projects;
	StrList redact_strings;
	StrList redact_usernames;
} RunConfig;

void runconfig_init(RunConfig *cfg);
void runconfig_free(RunConfig *cfg);

int run_export(RunConfig *cfg);
int run_list(RunConfig *cfg);
/* Reads stdin, writes it back with the secret/PII scanners applied. */
int run_redact(RunConfig *cfg);

#endif
