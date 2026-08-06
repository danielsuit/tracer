/* tracer - export coding-agent conversation history to local trace files.
 *
 * Reads the on-disk history of each supported coding agent, normalizes every
 * session to one schema, runs the cleaning pass over it, and writes the result
 * to ./traces/<agent>/. */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "agent.h"
#include "export.h"
#include "tui.h"

static void usage(FILE *out)
{
	fputs(
	    "tracer - export coding-agent conversation history\n"
	    "\n"
	    "usage: tracer [command] [options]\n"
	    "\n"
	    "With no command, tracer opens an interactive screen for picking agents,\n"
	    "projects and cleaning options; any flags given seed it. When stdout is\n"
	    "not a terminal it runs `export` instead, so scripts are unaffected.\n"
	    "\n"
	    "commands:\n"
	    "  export        parse every agent's history and write ./traces\n"
	    "  scan          run the same pipeline but write nothing; print the\n"
	    "                cleaning report to stdout, for reviewing what would be\n"
	    "                redacted before exporting\n"
	    "  list          list the projects each agent has history for\n"
	    "  agents        list supported agents and where they store history\n"
	    "  redact        read text on stdin, write it to stdout with your username\n"
	    "                hashed and secrets and PII replaced by [REDACTED]; useful\n"
	    "                for checking the scanners against a sample before\n"
	    "                trusting an export\n"
	    "\n"
	    "options:\n"
	    "  -o, --out DIR             output directory (default: traces)\n"
	    "      --format FORMAT        tracer | qwen (default: tracer)\n"
	    "      --qwen                 shortcut for --format qwen\n"
	    "  -a, --agent NAME[,NAME]   only these agents (default: all)\n"
	    "  -x, --exclude NAME[,...]  skip these projects (by display or dir name)\n"
	    "      --clean LEVEL         off | standard | strict (default: standard)\n"
	    "      --redact STR[,...]    always redact these literal strings\n"
	    "      --redact-usernames N[,...]  extra handles to replace with a hash\n"
	    "      --max-string BYTES    truncate strings longer than this (0 = never)\n"
	    "      --no-thinking         drop assistant reasoning from the export\n"
	    "      --no-per-project      only write sessions.jsonl, no projects/ split\n"
	    "  -q, --quiet               only print the final summary\n"
	    "  -h, --help                show this help\n"
	    "\n"
	    "cleaning levels:\n"
	    "  off       normalize only; content is written exactly as recorded\n"
	    "  standard  replace your username with a stable hash, redact secrets and\n"
	    "            PII, strip ANSI escapes, trim trailing whitespace\n"
	    "  strict    also summarize large base64/binary blobs and truncate strings\n"
	    "            over 256 KB\n",
	    out);
}

static int parse_clean_level(const char *s, CleanLevel *out)
{
	if (strcmp(s, "off") == 0 || strcmp(s, "none") == 0)
		*out = CLEAN_OFF;
	else if (strcmp(s, "standard") == 0 || strcmp(s, "default") == 0)
		*out = CLEAN_STANDARD;
	else if (strcmp(s, "strict") == 0)
		*out = CLEAN_STRICT;
	else
		return -1;
	return 0;
}

static int parse_output_format(const char *s, OutputFormat *out)
{
	if (strcmp(s, "tracer") == 0 || strcmp(s, "native") == 0)
		*out = OUTPUT_TRACER;
	else if (strcmp(s, "qwen") == 0 || strcmp(s, "openai") == 0)
		*out = OUTPUT_QWEN;
	else
		return -1;
	return 0;
}

static void print_agents(void)
{
	const Agent *const *agents = all_agents();
	for (int i = 0; agents[i]; i++) {
		char *src = agents[i]->source_path();
		printf("%-10s %-14s %s%s\n", agents[i]->name, agents[i]->label, src,
		       path_exists(src) ? "" : "  (not present)");
		free(src);
	}
}

int main(int argc, char **argv)
{
	RunConfig cfg;
	runconfig_init(&cfg);

	enum { CMD_EXPORT, CMD_SCAN, CMD_LIST, CMD_AGENTS, CMD_REDACT, CMD_TUI } cmd = CMD_TUI;

	int argi = 1;
	if (argi < argc && argv[argi][0] != '-') {
		const char *c = argv[argi];
		if (strcmp(c, "export") == 0)
			cmd = CMD_EXPORT;
		else if (strcmp(c, "scan") == 0)
			cmd = CMD_SCAN;
		else if (strcmp(c, "list") == 0)
			cmd = CMD_LIST;
		else if (strcmp(c, "agents") == 0)
			cmd = CMD_AGENTS;
		else if (strcmp(c, "redact") == 0)
			cmd = CMD_REDACT;
		else {
			fprintf(stderr, "tracer: unknown command '%s'\n\n", c);
			usage(stderr);
			runconfig_free(&cfg);
			return 2;
		}
		argi++;
	}

	for (; argi < argc; argi++) {
		const char *arg = argv[argi];
		const char *val = NULL;

#define NEEDS_VALUE()                                                    \
	do {                                                                 \
		if (argi + 1 >= argc) {                                          \
			fprintf(stderr, "tracer: %s requires a value\n", arg);       \
			runconfig_free(&cfg);                                        \
			return 2;                                                    \
		}                                                                \
		val = argv[++argi];                                              \
	} while (0)

		if (strcmp(arg, "-h") == 0 || strcmp(arg, "--help") == 0) {
			usage(stdout);
			runconfig_free(&cfg);
			return 0;
		} else if (strcmp(arg, "-o") == 0 || strcmp(arg, "--out") == 0) {
			NEEDS_VALUE();
			free(cfg.out_dir);
			cfg.out_dir = strdup(val);
		} else if (strcmp(arg, "--format") == 0) {
			NEEDS_VALUE();
			if (parse_output_format(val, &cfg.format) != 0) {
				fprintf(stderr, "tracer: unknown output format '%s' (tracer|qwen)\n", val);
				runconfig_free(&cfg);
				return 2;
			}
		} else if (strcmp(arg, "--qwen") == 0) {
			cfg.format = OUTPUT_QWEN;
		} else if (strcmp(arg, "-a") == 0 || strcmp(arg, "--agent") == 0) {
			NEEDS_VALUE();
			sl_split_commas(&cfg.only_agents, val);
		} else if (strcmp(arg, "-x") == 0 || strcmp(arg, "--exclude") == 0) {
			NEEDS_VALUE();
			sl_split_commas(&cfg.exclude_projects, val);
		} else if (strcmp(arg, "--clean") == 0) {
			NEEDS_VALUE();
			if (parse_clean_level(val, &cfg.level) != 0) {
				fprintf(stderr, "tracer: unknown clean level '%s' (off|standard|strict)\n", val);
				runconfig_free(&cfg);
				return 2;
			}
		} else if (strcmp(arg, "--redact") == 0) {
			NEEDS_VALUE();
			sl_split_commas(&cfg.redact_strings, val);
		} else if (strcmp(arg, "--redact-usernames") == 0) {
			NEEDS_VALUE();
			sl_split_commas(&cfg.redact_usernames, val);
		} else if (strcmp(arg, "--max-string") == 0) {
			NEEDS_VALUE();
			cfg.max_string_bytes = (size_t)strtoull(val, NULL, 10);
			if (cfg.max_string_bytes == 0)
				cfg.max_string_bytes = (size_t)-1; /* explicit "never truncate" */
		} else if (strcmp(arg, "--no-thinking") == 0) {
			cfg.include_thinking = 0;
		} else if (strcmp(arg, "--no-per-project") == 0) {
			cfg.per_project = 0;
		} else if (strcmp(arg, "-q") == 0 || strcmp(arg, "--quiet") == 0) {
			cfg.quiet = 1;
		} else {
			fprintf(stderr, "tracer: unknown option '%s'\n\n", arg);
			usage(stderr);
			runconfig_free(&cfg);
			return 2;
		}
#undef NEEDS_VALUE
	}

	/* --max-string 0 means "never"; represent that as no limit. */
	if (cfg.max_string_bytes == (size_t)-1)
		cfg.max_string_bytes = 0;

	for (size_t i = 0; i < cfg.only_agents.len; i++) {
		if (!agent_by_name(cfg.only_agents.items[i])) {
			fprintf(stderr, "tracer: unknown agent '%s'. Known agents:\n", cfg.only_agents.items[i]);
			print_agents();
			runconfig_free(&cfg);
			return 2;
		}
	}

	/* Without a command word the interactive screen is the default, but only
	 * when there is a terminal on both ends; otherwise keep exporting so a
	 * bare `tracer` in a pipeline behaves as it always has. */
	if (cmd == CMD_TUI && !tui_available())
		cmd = CMD_EXPORT;

	int rc = 0;
	switch (cmd) {
	case CMD_TUI:
		rc = run_tui(&cfg);
		break;
	case CMD_AGENTS:
		print_agents();
		break;
	case CMD_REDACT:
		rc = run_redact(&cfg);
		break;
	case CMD_LIST:
		rc = run_list(&cfg);
		break;
	case CMD_SCAN:
		cfg.scan_only = 1;
		cfg.quiet = 1;
		rc = run_export(&cfg);
		break;
	case CMD_EXPORT:
		rc = run_export(&cfg);
		break;
	}

	runconfig_free(&cfg);
	return rc;
}
