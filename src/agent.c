#include "agent.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

void pl_init(ProjectList *l)
{
	l->items = NULL;
	l->len = l->cap = 0;
}

void pl_push(ProjectList *l, const Agent *agent, const char *dir_name, const char *display_name,
             long long session_count, long long total_size_bytes)
{
	if (l->len == l->cap) {
		l->cap = l->cap ? l->cap * 2 : 16;
		l->items = xrealloc(l->items, l->cap * sizeof *l->items);
	}
	Project *p = &l->items[l->len++];
	p->dir_name = strdup(dir_name);
	p->display_name = strdup(display_name);
	p->session_count = session_count;
	p->total_size_bytes = total_size_bytes;
	p->agent = agent;
}

void pl_free(ProjectList *l)
{
	for (size_t i = 0; i < l->len; i++) {
		free(l->items[i].dir_name);
		free(l->items[i].display_name);
	}
	free(l->items);
	pl_init(l);
}

static int cmp_project(const void *a, const void *b)
{
	const Project *pa = a, *pb = b;
	int c = strcmp(pa->display_name, pb->display_name);
	if (c)
		return c;
	return strcmp(pa->agent->name, pb->agent->name);
}

void pl_sort(ProjectList *l)
{
	if (l->len > 1)
		qsort(l->items, l->len, sizeof *l->items, cmp_project);
}

void agent_discover_verbose(const Agent *ag, ProjectList *out)
{
	int tty = isatty(STDERR_FILENO);
	if (tty) {
		fprintf(stderr, "\rscanning %s...\033[K", ag->label);
		fflush(stderr);
	}
	ag->discover(ag, out);
	if (tty) {
		fputs("\r\033[K", stderr);
		fflush(stderr);
	}
}

static const Agent *const AGENTS[] = {
    &agent_claude, &agent_codex, &agent_opencode, &agent_cursor, &agent_vscode, &agent_agy, NULL};

const Agent *const *all_agents(void)
{
	return AGENTS;
}

const Agent *agent_by_name(const char *name)
{
	for (int i = 0; AGENTS[i]; i++)
		if (strcmp(AGENTS[i]->name, name) == 0)
			return AGENTS[i];
	return NULL;
}
