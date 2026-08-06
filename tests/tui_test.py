#!/usr/bin/env python3
"""Drives the interactive screen through a pty and checks what it renders.

Called by run_tests.sh as: tui_test.py <fixture-home> <scratch-dir>
Prints "  ok  NAME" / "  FAIL NAME" lines plus a final "COUNT <pass> <fail>".
"""
import fcntl
import json
import os
import pty
import re
import select
import struct
import subprocess
import sys
import termios
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BIN = os.path.join(ROOT, "tracer")

UP, DOWN, LEFT, RIGHT = "\x1b[A", "\x1b[B", "\x1b[D", "\x1b[C"
ENTER, ESC, BS = "\r", "\x1b", "\x7f"

passed = 0
failed = 0


def check(name, cond, detail=""):
    global passed, failed
    if cond:
        passed += 1
        print("  ok   %s" % name)
    else:
        failed += 1
        print("  FAIL %s" % name)
        if detail:
            print("       %s" % str(detail)[:400].replace("\n", "\n       "))


def drive(keys, home, cwd, cols=100, rows=44, quiet_ms=250, cap=6.0):
    """Runs tracer with no arguments and feeds it keys. Returns raw output.

    After each key it drains until the child has been quiet for quiet_ms, so
    the pace follows the program rather than a fixed sleep.
    """
    pid, fd = pty.fork()
    if pid == 0:
        env = dict(os.environ)
        env["HOME"] = home
        env["TERM"] = "xterm-256color"
        os.chdir(cwd)
        os.execve(BIN, [BIN], env)
    fcntl.ioctl(fd, termios.TIOCSWINSZ, struct.pack("HHHH", rows, cols, 0, 0))

    out = bytearray()
    alive = True

    def drain(limit):
        nonlocal alive
        deadline = time.time() + limit
        last = time.time()
        while time.time() < deadline:
            r, _, _ = select.select([fd], [], [], 0.05)
            if r:
                try:
                    chunk = os.read(fd, 65536)
                except OSError:
                    alive = False
                    return
                if not chunk:
                    alive = False
                    return
                out.extend(chunk)
                last = time.time()
            elif (time.time() - last) * 1000 > quiet_ms:
                return

    drain(cap)
    for k in keys:
        if not alive:
            break
        if isinstance(k, (int, float)):
            drain(float(k))
            continue
        os.write(fd, k.encode())
        drain(cap)

    try:
        os.close(fd)
    except OSError:
        pass
    try:
        os.waitpid(pid, 0)
    except (ChildProcessError, OSError):
        pass
    return out.decode("utf-8", "replace")


def strip_ansi(s):
    return re.sub(r"\x1b\[[0-9;?]*[A-Za-z]", "", s)


def screen(raw):
    """The last fully redrawn screen, with escapes removed."""
    return strip_ansi(raw.split("\x1b[H\x1b[2J")[-1])


def line_with(s, needle):
    return next((l for l in s.splitlines() if needle in l), "")


def main():
    home, scratch = sys.argv[1], sys.argv[2]
    os.makedirs(scratch, exist_ok=True)

    if not os.path.exists(BIN):
        print("  FAIL tracer binary missing")
        print("COUNT 0 1")
        return 1

    def go(keys, **kw):
        return drive(keys, home, scratch, **kw)

    # The settings rows sit below one row per supported agent, so navigation is
    # counted from however many there are rather than from a fixed layout.
    env = dict(os.environ, HOME=home)
    nagents = len([l for l in subprocess.run([BIN, "agents"], env=env, capture_output=True,
                                             text=True).stdout.splitlines() if l.strip()])
    CLEAN, THINKING, MAXSTR = nagents, nagents + 1, nagents + 2
    REDACT, FORMAT = nagents + 3, nagents + 5
    OUTDIR, PERPROJECT, EXCLUDE = nagents + 6, nagents + 7, nagents + 8

    def nav(row):
        return [DOWN] * row

    # Totals shown on screen come from the fixtures, so read them back rather
    # than restating them here.
    listing = subprocess.run([BIN, "list"], env=env, capture_output=True, text=True).stdout
    per_agent, current = [], None
    for line in listing.splitlines():
        head = re.match(r"^\S.*\((\w+)\): (\d+) project", line)
        if head:
            current = [0, 0]
            per_agent.append(current)
            continue
        row = re.match(r"^\s+\S.*?(\d+) session", line)
        if row and current is not None:
            current[0] += int(row.group(1))
            current[1] += 1
    sessions = sum(a[0] for a in per_agent)
    projects = sum(a[1] for a in per_agent)

    def count(n, word):
        return "%d %s%s" % (n, word, "" if n == 1 else "s")

    def totals(nses, nproj):
        return "%s in %s" % (count(nses, "session"), count(nproj, "project"))

    # --- it opens and lists both fixture agents
    raw = go(["q"])
    s = screen(raw)
    check("opens on a terminal", "SOURCES" in s and "CLEANING" in s, s[:200])
    check("lists claude", "Claude Code" in s, s)
    check("lists codex", "Codex CLI" in s, s)
    check("shows the fixture session count", totals(sessions, projects) in s,
          line_with(s, "to read"))

    # --- terminal is handed back
    check("enters the alternate screen", "\x1b[?1049h" in raw)
    check("restores the terminal on quit", "\x1b[?1049l" in raw[-40:], repr(raw[-40:]))
    raw_int = go(["\x03", 0.5])
    check("restores the terminal on ctrl-C", "\x1b[?1049l" in raw_int[-40:], repr(raw_int[-40:]))

    # --- toggles
    s = screen(go([" ", "q"]))
    check("space deselects an agent", "Claude Code   [ ]" in s, line_with(s, "Claude Code"))
    without_first = totals(sessions - per_agent[0][0], projects - per_agent[0][1])
    check("totals follow the selection", without_first in s, line_with(s, "to read"))

    s = screen(go(nav(CLEAN) + [RIGHT, "q"]))
    check("right moves the clean level to strict", "(o) strict" in s, line_with(s, "Clean level"))
    s = screen(go(nav(CLEAN) + [LEFT, "q"]))
    check("left moves the clean level to off", "(o) off" in s, line_with(s, "Clean level"))

    s = screen(go(nav(THINKING) + [" ", "q"]))
    check("thinking toggles", "Thinking      [ ]" in s, line_with(s, "Thinking"))
    s = screen(go(nav(FORMAT) + [" ", "q"]))
    check("format toggles to qwen", "Format        ( ) tracer   (o) qwen" in s, line_with(s, "Format"))
    s = screen(go(nav(PERPROJECT) + [" ", "q"]))
    check("per-project toggles", "Per-project   [ ]" in s, line_with(s, "Per-project"))

    # --- focus never lands on a heading
    s = screen(go([UP] * 6 + ["q"]))
    check("up stops on the first agent", "> Claude Code" in s, line_with(s, ">"))
    s = screen(go([DOWN] * 30 + ["q"]))
    check("down stops on the last row", "> Exclude" in s, line_with(s, ">"))

    # --- editors
    s = screen(go(nav(OUTDIR) + [ENTER, 0.3, BS * 24 + "edited", ENTER, "q"]))
    check("output directory is editable", "Directory     edited" in s, line_with(s, "Directory"))
    s = screen(go(nav(OUTDIR) + [ENTER, 0.3, "zzz", ESC, 0.4, "q"]))
    check("esc cancels an edit", "Directory     traces" in s, line_with(s, "Directory"))
    s = screen(go(nav(MAXSTR) + [ENTER, 0.3, "4096", ENTER, "q"]))
    check("max-string is editable", "truncate over 4096 bytes" in s, line_with(s, "Max string"))
    s = screen(go(nav(REDACT) + [ENTER, 0.3, "acme,internal", ENTER, "q"]))
    check("redact list is parsed", "acme, internal" in s, line_with(s, "Redact"))

    # --- project picker
    raw = go(nav(EXCLUDE) + [ENTER, 0.4])
    s = screen(raw)
    check("picker opens", "projects" in s and "space toggle" in s, s[:200])
    check("picker lists a fixture project", "GitHub-demo" in s, s)
    s = screen(go(nav(EXCLUDE) + [ENTER, 0.4, " ", "q", 0.3, "q"]))
    check("excluding one project is counted", "1 project skipped" in s, line_with(s, "Exclude"))
    s = screen(go(nav(EXCLUDE) + [ENTER, 0.4, "n", "q", 0.3, "q"]))
    check("'n' excludes every project", "%s skipped" % count(projects, "project") in s,
          line_with(s, "Exclude"))

    # --- help
    s = screen(go(["?", 0.3, " ", "q"]))
    check("help closes back to the settings", "s scan (preview)" in s, s[:120])

    # --- refusals
    s = screen(go(nav(EXCLUDE) + [ENTER, 0.4, "n", "q", 0.3, "x", 0.6, "q"]))
    check("export refuses when all projects are excluded",
          "every project is excluded" in s, line_with(s, "excluded"))
    s = screen(go([" ", DOWN] * nagents + [0.2, "x", 0.6, "q"]))
    check("export refuses with no agent selected",
          "select at least one agent" in s, line_with(s, "select at least"))

    # --- a real export driven from the screen
    outdir = os.path.join(scratch, "from_tui")
    raw = go(nav(OUTDIR) + [ENTER, 0.3, BS * 24 + "from_tui", ENTER, 0.3, "x", 6.0, " ", 0.5, "q"],
             cap=20.0)
    plain = strip_ansi(raw)
    check("export runs and reports", "sessions from" in plain,
          line_with(plain, "sessions from") or plain[-300:])
    check("export wrote sessions.jsonl", os.path.isfile(os.path.join(outdir, "claude/sessions.jsonl")),
          subprocess.run(["find", scratch, "-maxdepth", "3"], capture_output=True, text=True).stdout)
    check("export wrote summary.json", os.path.isfile(os.path.join(outdir, "summary.json")))
    check("status line confirms the export", "exported to from_tui" in screen(raw),
          line_with(screen(raw), "exported"))

    # exported content is still cleaned
    p = os.path.join(outdir, "claude/sessions.jsonl")
    if os.path.isfile(p):
        body = open(p).read()
        check("tui export is anonymized", "testuser" not in body)
        check("tui export is redacted", "AKIAIOSFODNN7EXAMPLE" not in body)
    else:
        check("tui export is anonymized", False, "no output file")
        check("tui export is redacted", False, "no output file")

    qwen_outdir = os.path.join(scratch, "from_tui_qwen")
    raw = go(nav(FORMAT) + [" ", DOWN, ENTER, 0.3, BS * 24 + "from_tui_qwen", ENTER, 0.3,
                            "x", 6.0, " ", 0.5, "q"],
             cap=20.0)
    qwen_summary = os.path.join(qwen_outdir, "summary.json")
    qwen_sessions = os.path.join(qwen_outdir, "claude/sessions.jsonl")
    if os.path.isfile(qwen_summary) and os.path.isfile(qwen_sessions):
        summary = json.load(open(qwen_summary))
        body = open(qwen_sessions).read()
        check("tui qwen export records format", summary["config"]["output_format"] == "qwen",
              summary.get("config"))
        check("tui qwen export skips project split", summary["config"]["per_project_files"] is False,
              summary.get("config"))
        check("tui qwen export writes training schema",
              '"tool_calls"' in body and '"tool_uses"' not in body,
              body[:300])
    else:
        check("tui qwen export records format", False, "missing qwen export files")
        check("tui qwen export skips project split", False, "missing qwen export files")
        check("tui qwen export writes training schema", False, "missing qwen export files")

    # --- scan from the screen writes nothing
    scandir = os.path.join(scratch, "scan_check")
    os.makedirs(scandir, exist_ok=True)
    raw = go(nav(OUTDIR) + [ENTER, 0.3, BS * 24 + "scan_check", ENTER, 0.3, "s", 6.0, " ", 0.5, "q"],
             cap=20.0)
    check("scan prints the report", '"mode": "scan"' in strip_ansi(raw),
          strip_ansi(raw)[-300:])
    check("scan writes nothing", os.listdir(scandir) == [], os.listdir(scandir))
    check("status line confirms the scan", "nothing was written" in screen(raw),
          line_with(screen(raw), "scan"))

    print("COUNT %d %d" % (passed, failed))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
