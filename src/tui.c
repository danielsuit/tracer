/* tui.c - the interactive settings screen. See tui.h.
 *
 * Everything is drawn into one buffer and written in a single call, so the
 * screen never tears. The terminal is put in raw mode only while a key is being
 * waited for; scans and exports run with the terminal restored so their normal
 * stdout goes to the scrollback like any other invocation.
 */

#include "tui.h"

#include <errno.h>
#include <signal.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

#include "agent.h"

#define MIN_WIDTH 62
#define MAX_WIDTH 100

/* ---------------- terminal ---------------- */

static struct termios saved_mode;
static int raw_active;
static int screen_active;

static void term_restore(void)
{
	if (screen_active) {
		/* show cursor, leave the alternate screen */
		fputs("\x1b[?25h\x1b[?1049l", stdout);
		fflush(stdout);
		screen_active = 0;
	}
	if (raw_active) {
		tcsetattr(STDIN_FILENO, TCSAFLUSH, &saved_mode);
		raw_active = 0;
	}
}

static void on_signal(int sig)
{
	term_restore();
	signal(sig, SIG_DFL);
	raise(sig);
}

static void term_raw(void)
{
	if (raw_active)
		return;
	if (tcgetattr(STDIN_FILENO, &saved_mode) != 0)
		return;
	struct termios t = saved_mode;
	t.c_lflag &= (tcflag_t)~(ICANON | ECHO);
	t.c_iflag &= (tcflag_t)~(IXON | ICRNL);
	t.c_cc[VMIN] = 1;
	t.c_cc[VTIME] = 0;
	if (tcsetattr(STDIN_FILENO, TCSAFLUSH, &t) == 0)
		raw_active = 1;
}

static void screen_enter(void)
{
	if (screen_active)
		return;
	fputs("\x1b[?1049h\x1b[?25l", stdout);
	fflush(stdout);
	screen_active = 1;
}

static void screen_leave(void)
{
	if (!screen_active)
		return;
	fputs("\x1b[?25h\x1b[?1049l", stdout);
	fflush(stdout);
	screen_active = 0;
}

int tui_available(void)
{
	return isatty(STDIN_FILENO) && isatty(STDOUT_FILENO);
}

static int term_width(void)
{
	struct winsize ws;
	if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0) {
		int w = ws.ws_col - 2;
		if (w < MIN_WIDTH)
			return MIN_WIDTH;
		if (w > MAX_WIDTH)
			return MAX_WIDTH;
		return w;
	}
	return 78;
}

static int term_height(void)
{
	struct winsize ws;
	if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_row > 4)
		return ws.ws_row;
	return 24;
}

/* ---------------- keys ---------------- */

enum {
	K_UP = 256,
	K_DOWN,
	K_LEFT,
	K_RIGHT,
	K_HOME,
	K_END,
	K_PGUP,
	K_PGDN,
	K_ENTER,
	K_ESC,
	K_BACKSPACE,
	K_NONE
};

/* Reads one byte, or -1 on EOF. `wait_tenths` of 0 means block. */
static int read_byte(int wait_tenths)
{
	unsigned char c;
	if (wait_tenths > 0) {
		struct termios t;
		if (tcgetattr(STDIN_FILENO, &t) != 0)
			return -1;
		struct termios saved = t;
		t.c_cc[VMIN] = 0;
		t.c_cc[VTIME] = (cc_t)wait_tenths;
		tcsetattr(STDIN_FILENO, TCSANOW, &t);
		ssize_t n = read(STDIN_FILENO, &c, 1);
		tcsetattr(STDIN_FILENO, TCSANOW, &saved);
		return n == 1 ? c : -1;
	}
	for (;;) {
		ssize_t n = read(STDIN_FILENO, &c, 1);
		if (n == 1)
			return c;
		if (n < 0 && errno == EINTR)
			continue;
		return -1;
	}
}

static int read_key(void)
{
	int c = read_byte(0);
	if (c < 0)
		return K_ESC; /* treat a closed stdin as "quit" */
	if (c == '\r' || c == '\n')
		return K_ENTER;
	if (c == 127 || c == 8)
		return K_BACKSPACE;
	if (c != 0x1b)
		return c;

	/* ESC: either a lone key or the start of a sequence. */
	int b = read_byte(1);
	if (b < 0)
		return K_ESC;
	if (b != '[' && b != 'O')
		return K_ESC;
	int d = read_byte(1);
	if (d < 0)
		return K_ESC;
	switch (d) {
	case 'A': return K_UP;
	case 'B': return K_DOWN;
	case 'C': return K_RIGHT;
	case 'D': return K_LEFT;
	case 'H': return K_HOME;
	case 'F': return K_END;
	default: break;
	}
	if (d >= '0' && d <= '9') {
		int e = read_byte(1);
		if (e == '~') {
			switch (d) {
			case '1': case '7': return K_HOME;
			case '4': case '8': return K_END;
			case '5': return K_PGUP;
			case '6': return K_PGDN;
			default: break;
			}
		}
	}
	return K_NONE;
}

static void wait_for_key(const char *prompt)
{
	fputs(prompt, stdout);
	fflush(stdout);
	term_raw();
	read_key();
	term_restore();
	fputc('\n', stdout);
}

/* ---------------- model ---------------- */

typedef struct {
	const Agent *ag;
	char *src;
	int present;
	int selected;
	ProjectList projects;
	int *excluded; /* parallel to projects.items */
	long long sessions;
	long long bytes;
} AgentInfo;

typedef enum {
	R_SECTION,
	R_BLANK,
	R_AGENT,
	R_LEVEL,
	R_THINKING,
	R_MAXSTR,
	R_REDACT,
	R_USERNAMES,
	R_FORMAT,
	R_OUTDIR,
	R_PERPROJECT,
	R_EXCLUDE
} RowKind;

typedef struct {
	RowKind kind;
	const char *label;
	int agent; /* R_AGENT only */
} Row;

typedef struct {
	RunConfig *cfg;
	AgentInfo *agents;
	int agent_count;
	Row *rows;
	int row_count;
	int focus; /* index into rows */
	char status[160];
} Tui;

static int row_focusable(const Row *r)
{
	return r->kind != R_SECTION && r->kind != R_BLANK;
}

/* ---------------- discovery ---------------- */

static void agents_load(Tui *t)
{
	const Agent *const *list = all_agents();
	int n = 0;
	while (list[n])
		n++;

	t->agents = xmalloc((size_t)n * sizeof *t->agents);
	t->agent_count = n;

	for (int i = 0; i < n; i++) {
		AgentInfo *a = &t->agents[i];
		memset(a, 0, sizeof *a);
		a->ag = list[i];
		a->src = list[i]->source_path();
		a->present = path_exists(a->src);
		pl_init(&a->projects);
		if (a->present) {
			agent_discover_verbose(list[i], &a->projects);
			pl_sort(&a->projects);
		}
		a->excluded = a->projects.len ? xmalloc(a->projects.len * sizeof *a->excluded) : NULL;
		for (size_t k = 0; k < a->projects.len; k++) {
			Project *p = &a->projects.items[k];
			a->excluded[k] = sl_contains(&t->cfg->exclude_projects, p->display_name) ||
			                 sl_contains(&t->cfg->exclude_projects, p->dir_name);
			a->sessions += p->session_count;
			a->bytes += p->total_size_bytes;
		}
		/* A --agent flag on the command line seeds the selection. */
		a->selected = a->present && (!t->cfg->only_agents.len ||
		                             sl_contains(&t->cfg->only_agents, a->ag->name));
	}
}

static void agents_free(Tui *t)
{
	for (int i = 0; i < t->agent_count; i++) {
		free(t->agents[i].src);
		free(t->agents[i].excluded);
		pl_free(&t->agents[i].projects);
	}
	free(t->agents);
	t->agents = NULL;
	t->agent_count = 0;
}

static void rows_build(Tui *t)
{
	free(t->rows);
	int cap = t->agent_count + 16;
	t->rows = xmalloc((size_t)cap * sizeof *t->rows);
	int n = 0;

#define ADD(k, l, a) do { t->rows[n].kind = (k); t->rows[n].label = (l); t->rows[n].agent = (a); n++; } while (0)
	ADD(R_SECTION, "SOURCES", -1);
	for (int i = 0; i < t->agent_count; i++)
		ADD(R_AGENT, t->agents[i].ag->label, i);
	ADD(R_BLANK, NULL, -1);
	ADD(R_SECTION, "CLEANING", -1);
	ADD(R_LEVEL, "Clean level", -1);
	ADD(R_THINKING, "Thinking", -1);
	ADD(R_MAXSTR, "Max string", -1);
	ADD(R_REDACT, "Redact", -1);
	ADD(R_USERNAMES, "Usernames", -1);
	ADD(R_BLANK, NULL, -1);
	ADD(R_SECTION, "OUTPUT", -1);
	ADD(R_FORMAT, "Format", -1);
	ADD(R_OUTDIR, "Directory", -1);
	ADD(R_PERPROJECT, "Per-project", -1);
	ADD(R_EXCLUDE, "Exclude", -1);
#undef ADD

	t->row_count = n;
	if (!row_focusable(&t->rows[t->focus < n ? t->focus : 0]))
		t->focus = 1; /* first agent row */
	if (t->focus >= n)
		t->focus = 1;
}

/* ---------------- totals ---------------- */

static void selected_totals(const Tui *t, long long *sessions, long long *bytes, int *agents,
                            int *projects, int *excluded)
{
	*sessions = *bytes = 0;
	*agents = *projects = *excluded = 0;
	for (int i = 0; i < t->agent_count; i++) {
		const AgentInfo *a = &t->agents[i];
		if (!a->selected)
			continue;
		(*agents)++;
		for (size_t k = 0; k < a->projects.len; k++) {
			if (a->excluded[k]) {
				(*excluded)++;
				continue;
			}
			(*projects)++;
			*sessions += a->projects.items[k].session_count;
			*bytes += a->projects.items[k].total_size_bytes;
		}
	}
}

/* ---------------- drawing ---------------- */

/* Appends one boxed line, padded or truncated to `w` columns. The content is
 * always ASCII here, so bytes and columns are the same thing. */
static void box_row(Sb *out, int w, const char *fmt, ...)
{
	char buf[512];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(buf, sizeof buf, fmt, ap);
	va_end(ap);

	int len = (int)strlen(buf);
	if (len > w) {
		len = w;
		buf[len] = 0;
	}
	sb_puts(out, "\xe2\x94\x82");
	sb_write(out, buf, (size_t)len);
	for (int i = len; i < w; i++)
		sb_putc(out, ' ');
	sb_puts(out, "\xe2\x94\x82\n");
}

static void box_rule(Sb *out, int w, const char *title, int top)
{
	sb_puts(out, top ? "\xe2\x94\x8c" : "\xe2\x94\x94");
	int used = 0;
	if (title) {
		sb_puts(out, "\xe2\x94\x80 ");
		sb_puts(out, title);
		sb_putc(out, ' ');
		used = 3 + (int)strlen(title);
	}
	for (int i = used; i < w; i++)
		sb_puts(out, "\xe2\x94\x80");
	sb_puts(out, top ? "\xe2\x94\x90\n" : "\xe2\x94\x98\n");
}

/* Copies `s` into `buf`, ellipsizing when it will not fit, so table columns
 * stay aligned no matter how long a project name is. */
static const char *fit(char *buf, size_t cap, const char *s)
{
	size_t n = strlen(s);
	if (n < cap) {
		memcpy(buf, s, n + 1);
		return buf;
	}
	memcpy(buf, s, cap - 4);
	memcpy(buf + cap - 4, "...", 4);
	return buf;
}

/* Returns a heap string the caller frees; empty list gives "". */
static char *sl_join(const StrList *l, const char *sep)
{
	Sb s;
	sb_init(&s);
	for (size_t i = 0; i < l->len; i++) {
		if (i)
			sb_puts(&s, sep);
		sb_puts(&s, l->items[i]);
	}
	return s.ptr;
}

static void render_value(const Tui *t, const Row *r, char *buf, size_t cap)
{
	const RunConfig *cfg = t->cfg;
	switch (r->kind) {
	case R_AGENT: {
		const AgentInfo *a = &t->agents[r->agent];
		if (!a->present) {
			snprintf(buf, cap, "[ ] no history at %s", a->src);
			return;
		}
		char b[32];
		human_bytes(a->bytes, b, sizeof b);
		snprintf(buf, cap, "[%c] %3zu project%s  %4lld session%s  %10s", a->selected ? 'x' : ' ',
		         a->projects.len, a->projects.len == 1 ? " " : "s", a->sessions,
		         a->sessions == 1 ? " " : "s", b);
		return;
	}
	case R_LEVEL:
		snprintf(buf, cap, "(%c) off   (%c) standard   (%c) strict",
		         cfg->level == CLEAN_OFF ? 'o' : ' ', cfg->level == CLEAN_STANDARD ? 'o' : ' ',
		         cfg->level == CLEAN_STRICT ? 'o' : ' ');
		return;
	case R_THINKING:
		snprintf(buf, cap, "[%c] include assistant reasoning", cfg->include_thinking ? 'x' : ' ');
		return;
	case R_MAXSTR:
		if (cfg->max_string_bytes)
			snprintf(buf, cap, "truncate over %zu bytes", cfg->max_string_bytes);
		else
			snprintf(buf, cap, "level default%s",
			         cfg->level == CLEAN_STRICT ? " (256 KB at strict)" : " (no limit)");
		return;
	case R_REDACT: {
		char *j = sl_join(&cfg->redact_strings, ", ");
		snprintf(buf, cap, "%s", cfg->redact_strings.len ? j : "(none)");
		free(j);
		return;
	}
	case R_USERNAMES: {
		char *j = sl_join(&cfg->redact_usernames, ", ");
		snprintf(buf, cap, "%s", cfg->redact_usernames.len ? j : "(none)");
		free(j);
		return;
	}
	case R_FORMAT:
		snprintf(buf, cap, "(%c) tracer   (%c) qwen",
		         cfg->format == OUTPUT_TRACER ? 'o' : ' ', cfg->format == OUTPUT_QWEN ? 'o' : ' ');
		return;
	case R_OUTDIR:
		snprintf(buf, cap, "%s", cfg->out_dir);
		return;
	case R_PERPROJECT:
		if (cfg->format == OUTPUT_QWEN)
			snprintf(buf, cap, "[ ] skipped for qwen training format");
		else
			snprintf(buf, cap, "[%c] also write projects/<name>.jsonl", cfg->per_project ? 'x' : ' ');
		return;
	case R_EXCLUDE: {
		long long sess, bytes;
		int agents, projects, excluded;
		selected_totals(t, &sess, &bytes, &agents, &projects, &excluded);
		if (excluded)
			snprintf(buf, cap, "%d project%s skipped", excluded, excluded == 1 ? "" : "s");
		else
			snprintf(buf, cap, "(none)");
		return;
	}
	default:
		buf[0] = 0;
	}
}

static void draw(const Tui *t)
{
	int w = term_width();
	Sb out;
	sb_init(&out);
	sb_puts(&out, "\x1b[H\x1b[2J");
	box_rule(&out, w, "tracer", 1);
	box_row(&out, w, "");

	for (int i = 0; i < t->row_count; i++) {
		const Row *r = &t->rows[i];
		if (r->kind == R_BLANK) {
			box_row(&out, w, "");
			continue;
		}
		if (r->kind == R_SECTION) {
			box_row(&out, w, "  %s", r->label);
			continue;
		}
		char val[400];
		render_value(t, r, val, sizeof val);
		box_row(&out, w, "%s %-13s %s", i == t->focus ? ">" : " ", r->label, val);
	}

	box_row(&out, w, "");
	{
		long long sess, bytes;
		int agents, projects, excluded;
		selected_totals(t, &sess, &bytes, &agents, &projects, &excluded);
		char b[32];
		human_bytes(bytes, b, sizeof b);
		if (agents == 0)
			box_row(&out, w, "  nothing selected");
		else
			box_row(&out, w, "  %lld session%s in %d project%s, %s to read", sess,
			        sess == 1 ? "" : "s", projects, projects == 1 ? "" : "s", b);
	}
	if (t->status[0])
		box_row(&out, w, "  %s", t->status);
	box_row(&out, w, "");
	box_row(&out, w, "  up/down move   space toggle   left/right change   enter edit");
	box_row(&out, w, "  s scan (preview)   x export   r rescan   ? help   q quit");
	box_rule(&out, w, NULL, 0);

	fwrite(out.ptr, 1, out.len, stdout);
	fflush(stdout);
	sb_free(&out);
}

static void draw_help(void)
{
	int w = term_width();
	Sb out;
	sb_init(&out);
	sb_puts(&out, "\x1b[H\x1b[2J");
	box_rule(&out, w, "tracer - help", 1);
	box_row(&out, w, "");
	box_row(&out, w, "  WHAT THIS DOES");
	box_row(&out, w, "    Reads the on-disk history of each coding agent, normalizes");
	box_row(&out, w, "    every session to one schema, cleans it, and writes JSONL.");
	box_row(&out, w, "");
	box_row(&out, w, "  KEYS");
	box_row(&out, w, "    up / down / k / j   move between settings");
	box_row(&out, w, "    space               toggle the setting under the cursor");
	box_row(&out, w, "    left / right        cycle a multi-choice setting");
	box_row(&out, w, "    enter               edit a text value, or open a picker");
	box_row(&out, w, "    s                   scan: run everything, write nothing");
	box_row(&out, w, "    x                   export to the output directory");
	box_row(&out, w, "    r                   re-read what is on disk");
	box_row(&out, w, "    q                   quit without exporting");
	box_row(&out, w, "");
	box_row(&out, w, "  CLEANING LEVELS");
	box_row(&out, w, "    off       normalize only; content written exactly as recorded");
	box_row(&out, w, "    standard  hash your username, redact secrets and PII, strip");
	box_row(&out, w, "              ANSI escapes, trim trailing whitespace");
	box_row(&out, w, "    strict    also summarize base64/binary blobs and truncate");
	box_row(&out, w, "              strings over 256 KB");
	box_row(&out, w, "");
	box_row(&out, w, "  Scan first if you are about to share the output. It prints the");
	box_row(&out, w, "  same cleaning report an export would, without writing files.");
	box_row(&out, w, "");
	box_row(&out, w, "  press any key to go back");
	box_rule(&out, w, NULL, 0);
	fwrite(out.ptr, 1, out.len, stdout);
	fflush(stdout);
	sb_free(&out);
	read_key();
}

/* ---------------- inline text editor ---------------- */

/* Draws the settings screen with a prompt line, and edits `initial` in place.
 * Returns a heap string on confirm, or NULL when cancelled. */
static char *edit_value(Tui *t, const char *label, const char *hint, const char *initial)
{
	Sb buf;
	sb_init(&buf);
	if (initial)
		sb_puts(&buf, initial);

	for (;;) {
		int w = term_width();
		draw(t);
		/* Overlay the prompt at the bottom of the screen. */
		Sb p;
		sb_init(&p);
		sb_puts(&p, "\x1b[?25h");
		box_rule(&p, w, NULL, 1);
		box_row(&p, w, "  %s", label);
		if (hint)
			box_row(&p, w, "  %s", hint);
		box_row(&p, w, "  > %s", buf.ptr ? buf.ptr : "");
		box_row(&p, w, "  enter accept   esc cancel");
		box_rule(&p, w, NULL, 0);
		fwrite(p.ptr, 1, p.len, stdout);
		fflush(stdout);
		sb_free(&p);

		int k = read_key();
		fputs("\x1b[?25l", stdout);
		if (k == K_ENTER) {
			char *r = buf.ptr ? strdup(buf.ptr) : strdup("");
			sb_free(&buf);
			return r;
		}
		if (k == K_ESC) {
			sb_free(&buf);
			return NULL;
		}
		if (k == K_BACKSPACE) {
			if (buf.len) {
				buf.len--;
				buf.ptr[buf.len] = 0;
			}
			continue;
		}
		if (k >= 32 && k < 127)
			sb_putc(&buf, (char)k);
	}
}

/* ---------------- project picker ---------------- */

static void pick_projects(Tui *t)
{
	/* Flatten the selected agents' projects into one addressable list. */
	int total = 0;
	for (int i = 0; i < t->agent_count; i++)
		if (t->agents[i].selected)
			total += (int)t->agents[i].projects.len;
	if (total == 0) {
		snprintf(t->status, sizeof t->status, "no projects to exclude");
		return;
	}

	int cur = 0, top = 0;
	for (;;) {
		int w = term_width();
		int view = term_height() - 10;
		if (view < 3)
			view = 3;
		if (cur < top)
			top = cur;
		if (cur >= top + view)
			top = cur - view + 1;

		Sb out;
		sb_init(&out);
		sb_puts(&out, "\x1b[H\x1b[2J");
		box_rule(&out, w, "projects", 1);
		box_row(&out, w, "  [x] exported   [ ] skipped");
		box_row(&out, w, "");

		int idx = 0, shown = 0;
		for (int i = 0; i < t->agent_count && shown < view; i++) {
			AgentInfo *a = &t->agents[i];
			if (!a->selected)
				continue;
			for (size_t k = 0; k < a->projects.len && shown < view; k++, idx++) {
				if (idx < top)
					continue;
				Project *p = &a->projects.items[k];
				char b[32], name[40];
				human_bytes(p->total_size_bytes, b, sizeof b);
				box_row(&out, w, "%s [%c] %-39s %5lld sess  %10s  %s",
				        idx == cur ? ">" : " ", a->excluded[k] ? ' ' : 'x',
				        fit(name, sizeof name, p->display_name), p->session_count, b,
				        a->ag->name);
				shown++;
			}
		}

		int ex = 0;
		for (int i = 0; i < t->agent_count; i++)
			if (t->agents[i].selected)
				for (size_t k = 0; k < t->agents[i].projects.len; k++)
					ex += t->agents[i].excluded[k];

		box_row(&out, w, "");
		box_row(&out, w, "  %d of %d projects included", total - ex, total);
		box_row(&out, w, "  space toggle   a all   n none   q back");
		box_rule(&out, w, NULL, 0);
		fwrite(out.ptr, 1, out.len, stdout);
		fflush(stdout);
		sb_free(&out);

		int key = read_key();
		if (key == 'q' || key == K_ESC || key == K_ENTER)
			return;
		if (key == K_UP || key == 'k')
			cur = cur > 0 ? cur - 1 : 0;
		else if (key == K_DOWN || key == 'j')
			cur = cur < total - 1 ? cur + 1 : total - 1;
		else if (key == K_PGUP)
			cur = cur - view > 0 ? cur - view : 0;
		else if (key == K_PGDN)
			cur = cur + view < total ? cur + view : total - 1;
		else if (key == K_HOME)
			cur = 0;
		else if (key == K_END)
			cur = total - 1;
		else if (key == ' ' || key == 'a' || key == 'n') {
			int i2 = 0;
			for (int i = 0; i < t->agent_count; i++) {
				AgentInfo *a = &t->agents[i];
				if (!a->selected)
					continue;
				for (size_t k = 0; k < a->projects.len; k++, i2++) {
					if (key == 'a')
						a->excluded[k] = 0;
					else if (key == 'n')
						a->excluded[k] = 1;
					else if (i2 == cur)
						a->excluded[k] = !a->excluded[k];
				}
			}
		}
	}
}

/* ---------------- running ---------------- */

/* Copies the screen's state into the RunConfig the pipeline reads. */
static void apply_to_config(Tui *t)
{
	RunConfig *cfg = t->cfg;

	sl_free(&cfg->only_agents);
	sl_init(&cfg->only_agents);
	for (int i = 0; i < t->agent_count; i++)
		if (t->agents[i].selected)
			sl_push(&cfg->only_agents, t->agents[i].ag->name);

	sl_free(&cfg->exclude_projects);
	sl_init(&cfg->exclude_projects);
	for (int i = 0; i < t->agent_count; i++) {
		AgentInfo *a = &t->agents[i];
		for (size_t k = 0; k < a->projects.len; k++)
			if (a->excluded[k])
				sl_push(&cfg->exclude_projects, a->projects.items[k].display_name);
	}
}

static void run_pipeline(Tui *t, int scan_only)
{
	long long sess, bytes;
	int agents, projects, excluded;
	selected_totals(t, &sess, &bytes, &agents, &projects, &excluded);
	if (agents == 0) {
		snprintf(t->status, sizeof t->status, "select at least one agent first");
		return;
	}
	if (projects == 0) {
		snprintf(t->status, sizeof t->status, "every project is excluded");
		return;
	}

	apply_to_config(t);
	t->cfg->scan_only = scan_only;
	t->cfg->quiet = scan_only;

	screen_leave();
	term_restore();
	printf("\n");
	int rc = run_export(t->cfg);
	t->cfg->scan_only = 0;
	t->cfg->quiet = 0;

	if (rc != 0)
		printf("\n(exited with status %d)\n", rc);
	wait_for_key(scan_only ? "\npress any key to go back " : "\npress any key to go back ");

	screen_enter();
	term_raw();
	if (scan_only)
		snprintf(t->status, sizeof t->status, "scan finished - nothing was written");
	else
		snprintf(t->status, sizeof t->status, "exported to %s", t->cfg->out_dir);
}

/* ---------------- key handling ---------------- */

static void move_focus(Tui *t, int dir)
{
	int i = t->focus;
	for (;;) {
		i += dir;
		if (i < 0 || i >= t->row_count)
			return; /* stop at the ends rather than wrapping past a section */
		if (row_focusable(&t->rows[i])) {
			t->focus = i;
			return;
		}
	}
}

static void cycle_level(RunConfig *cfg, int dir)
{
	int l = (int)cfg->level + dir;
	if (l < CLEAN_OFF)
		l = CLEAN_STRICT;
	if (l > CLEAN_STRICT)
		l = CLEAN_OFF;
	cfg->level = (CleanLevel)l;
}

static void activate(Tui *t, int key)
{
	Row *r = &t->rows[t->focus];
	RunConfig *cfg = t->cfg;
	t->status[0] = 0;

	switch (r->kind) {
	case R_AGENT: {
		AgentInfo *a = &t->agents[r->agent];
		if (!a->present) {
			snprintf(t->status, sizeof t->status, "%s has no history at %s", a->ag->name, a->src);
			return;
		}
		a->selected = !a->selected;
		return;
	}
	case R_LEVEL:
		cycle_level(cfg, key == K_LEFT ? -1 : 1);
		return;
	case R_THINKING:
		cfg->include_thinking = !cfg->include_thinking;
		return;
	case R_FORMAT:
		cfg->format = cfg->format == OUTPUT_QWEN ? OUTPUT_TRACER : OUTPUT_QWEN;
		return;
	case R_PERPROJECT:
		if (cfg->format == OUTPUT_QWEN) {
			snprintf(t->status, sizeof t->status, "qwen format writes one training copy only");
			return;
		}
		cfg->per_project = !cfg->per_project;
		return;
	case R_EXCLUDE:
		pick_projects(t);
		return;
	case R_OUTDIR: {
		char *v = edit_value(t, "Output directory", "relative to the current directory", cfg->out_dir);
		if (v) {
			if (v[0]) {
				free(cfg->out_dir);
				cfg->out_dir = v;
			} else {
				snprintf(t->status, sizeof t->status, "output directory cannot be empty");
				free(v);
			}
		}
		return;
	}
	case R_MAXSTR: {
		char cur[32];
		if (cfg->max_string_bytes)
			snprintf(cur, sizeof cur, "%zu", cfg->max_string_bytes);
		else
			cur[0] = 0;
		char *v = edit_value(t, "Truncate strings longer than (bytes)",
		                     "blank or 0 = use the cleaning level's default", cur);
		if (v) {
			cfg->max_string_bytes = (size_t)strtoull(v, NULL, 10);
			free(v);
		}
		return;
	}
	case R_REDACT: {
		char *cur = sl_join(&cfg->redact_strings, ",");
		char *v = edit_value(t, "Always redact these literal strings",
		                     "comma-separated, e.g. acme,internal.example.com", cur);
		free(cur);
		if (v) {
			sl_free(&cfg->redact_strings);
			sl_init(&cfg->redact_strings);
			sl_split_commas(&cfg->redact_strings, v);
			free(v);
		}
		return;
	}
	case R_USERNAMES: {
		char *cur = sl_join(&cfg->redact_usernames, ",");
		char *v = edit_value(t, "Extra handles to replace with a hash",
		                     "comma-separated; your OS username is always included", cur);
		free(cur);
		if (v) {
			sl_free(&cfg->redact_usernames);
			sl_init(&cfg->redact_usernames);
			sl_split_commas(&cfg->redact_usernames, v);
			free(v);
		}
		return;
	}
	default:
		return;
	}
}

/* ---------------- entry point ---------------- */

int run_tui(RunConfig *cfg)
{
	Tui t;
	memset(&t, 0, sizeof t);
	t.cfg = cfg;
	t.focus = 1;

	agents_load(&t);
	rows_build(&t);

	int any = 0;
	for (int i = 0; i < t.agent_count; i++)
		any |= t.agents[i].present;
	if (!any) {
		printf("No coding-agent history found. Looked in:\n");
		for (int i = 0; i < t.agent_count; i++)
			printf("  %-10s %s\n", t.agents[i].ag->name, t.agents[i].src);
		agents_free(&t);
		free(t.rows);
		return 1;
	}

	atexit(term_restore);
	signal(SIGINT, on_signal);
	signal(SIGTERM, on_signal);
	signal(SIGHUP, on_signal);

	screen_enter();
	term_raw();

	int rc = 0;
	for (;;) {
		draw(&t);
		int key = read_key();
		switch (key) {
		case 'q':
		case K_ESC:
			goto done;
		case K_UP:
		case 'k':
			move_focus(&t, -1);
			t.status[0] = 0;
			break;
		case K_DOWN:
		case 'j':
			move_focus(&t, 1);
			t.status[0] = 0;
			break;
		case K_HOME:
			t.focus = 1;
			break;
		case K_END:
			t.focus = t.row_count - 1;
			break;
		case ' ':
		case K_ENTER:
		case K_LEFT:
		case K_RIGHT:
			activate(&t, key);
			break;
		case '?':
		case 'h':
			draw_help();
			break;
		case 'r':
			agents_free(&t);
			agents_load(&t);
			rows_build(&t);
			snprintf(t.status, sizeof t.status, "re-read history from disk");
			break;
		case 's':
			run_pipeline(&t, 1);
			break;
		case 'x':
			run_pipeline(&t, 0);
			break;
		default:
			break;
		}
	}

done:
	screen_leave();
	term_restore();
	agents_free(&t);
	free(t.rows);
	return rc;
}
