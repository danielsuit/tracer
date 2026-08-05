/* tui.h - the interactive settings screen.
 *
 * `tracer` with no command word opens this when both stdin and stdout are a
 * terminal. It edits the same RunConfig the flags produce, then hands off to
 * run_export() for a scan or a real export, so there is exactly one pipeline.
 */
#ifndef TRACER_TUI_H
#define TRACER_TUI_H

#include "export.h"

/* 1 when an interactive session is possible (both ends are a terminal). */
int tui_available(void);

/* Runs the settings screen until the user exports or quits. `cfg` is used as
 * the starting state, so flags given on the command line seed the screen.
 * Returns the process exit code. */
int run_tui(RunConfig *cfg);

#endif
