# tracer

Export your coding-agent conversation history to clean, analyzable JSONL.

`tracer` reads the local history that Claude Code, Codex CLI, OpenCode, Cursor, and VS Code leave
on disk, normalizes five different on-disk formats into one schema, strips secrets and PII, and
writes the result to a directory you can actually work with.

It's a single C binary with no dependencies beyond libc and libm.

```
$ tracer
$ ls traces/
claude/  codex/  summary.json
```

---

## Why

Every coding agent stores its history somewhere different, in a different shape, with your
credentials and file paths baked in. That makes it painful to answer basic questions about your own
work — how much did I actually use this tool, which projects consumed the most tokens, what does a
good session look like — and unsafe to share any of it.

`tracer` gives you one format, one command, and a redaction pass you can inspect before you trust
it.

---

## Install

Requires a C11 compiler and `make`. Python 3 is needed only for the test suite.

```sh
git clone https://github.com/danielsuit/tracer.git
cd tracer
make
```

This produces `./tracer` in the repo root. Move it onto your `PATH` if you want it available
everywhere:

```sh
sudo install -m 755 tracer /usr/local/bin/tracer
```

Run the tests (they use a synthetic `HOME`, never your real history):

```sh
make test
```

---

## Quick start

```sh
# Interactive: pick agents, projects, and cleaning options in a TUI
tracer

# Non-interactive: export everything to ./traces
tracer export

# Export Qwen/OpenAI-style chat training JSONL directly
tracer export --format qwen

# Preview what would be redacted, without writing anything
tracer scan

# See which agents are installed and where they store history
tracer agents

# See which projects each agent has history for
tracer list
```

Running `tracer` with no arguments opens an interactive screen. When stdout is not a terminal it
runs `export` instead, so `tracer > out.log` and CI usage behave sensibly.

---

## Commands

| Command | What it does |
|---|---|
| `export` | Parse every agent's history and write to the output directory |
| `scan` | Run the same pipeline but write nothing — prints the cleaning report so you can review what would be redacted before trusting an export |
| `list` | List the projects each agent has history for |
| `agents` | List supported agents and where they store history |
| `redact` | Read text on stdin, write it to stdout with your username hashed and secrets/PII replaced. Useful for checking the scanners against a sample |

### Options

| Flag | Description |
|---|---|
| `-o, --out DIR` | Output directory (default: `traces`) |
| `--format FORMAT` | Output format: `tracer` or `qwen` (default: `tracer`) |
| `--qwen` | Shortcut for `--format qwen` |
| `-a, --agent NAME[,NAME]` | Only these agents (default: all) |
| `-x, --exclude NAME[,...]` | Skip these projects, by display or directory name |
| `--clean LEVEL` | `off` \| `standard` \| `strict` (default: `standard`) |
| `--redact STR[,...]` | Always redact these literal strings |
| `--redact-usernames N[,...]` | Extra handles to replace with a stable hash |
| `--max-string BYTES` | Truncate strings longer than this (`0` = never) |
| `--no-thinking` | Drop assistant reasoning from the export |
| `--no-per-project` | Only write `sessions.jsonl`, skip the `projects/` split |
| `-q, --quiet` | Only print the final summary |
| `-h, --help` | Show help |

---

## Supported agents

| Name | Label | Default history location |
|---|---|---|
| `claude` | Claude Code | `~/.claude` |
| `codex` | Codex CLI | `~/.codex` |
| `opencode` | OpenCode | `~/.local/share/opencode` |
| `cursor` | Cursor | `~/Library/Application Support/Cursor` |
| `vscode` | VS Code | `~/Library/Application Support/Code` |

Run `tracer agents` to see which are present on your machine. Agents with no history on disk are
skipped silently.

---

## Cleaning levels

| Level | Behavior |
|---|---|
| `off` | Normalize only; content is written exactly as recorded |
| `standard` | Replace your username with a stable hash, redact secrets and PII, strip ANSI escapes, trim trailing whitespace |
| `strict` | Everything in `standard`, plus summarize large base64/binary blobs and truncate strings over 256 KB |

`standard` is the default and is what you want for almost everything.

### What gets redacted

The scanners look for AWS keys and secrets, Anthropic and OpenAI API keys, Slack tokens, Discord
webhooks, Telegram tokens, bearer tokens, JWTs, private keys, database URLs, password assignments,
generic high-entropy strings, email addresses, and IP addresses. Your username is replaced
everywhere with a stable per-machine hash (e.g. `user_1a2b3c4d`), so paths remain joinable across
sessions without identifying you.

**Verify before you trust it.** Run `tracer scan` to see a full redaction report without writing
files, or pipe a sample through `tracer redact`:

```sh
echo 'export AWS_SECRET_ACCESS_KEY=abc123...' | tracer redact
```

> **Redaction is best-effort, not a guarantee.** It catches patterned secrets reliably and prose
> reliably never. Your conversation *content* — repo names, architecture, business context, code —
> is preserved verbatim by design, because that's the part you're exporting. See
> [Before you share an export](#before-you-share-an-export).

---

## Output format

```
traces/
├── summary.json            # totals, config, cleaning report across all agents
├── claude/
│   ├── manifest.json       # per-project stats for this agent
│   ├── sessions.jsonl      # every session, one JSON object per line
│   └── projects/
│       ├── my-app.jsonl
│       └── other-repo.jsonl
└── codex/
    └── ...
```

Each line of `sessions.jsonl` is one session:

```jsonc
{
  "session_id": "56115720-ac19-41f3-86e6-78913057ed38",
  "model": "claude-opus-5",
  "git_branch": "main",
  "agent_version": "2.1.220",
  "start_time": "2026-07-29T21:03:19.567Z",
  "end_time":   "2026-07-30T14:24:42.694Z",
  "project": "my-app",
  "source": "claude",
  "messages": [
    { "role": "user",      "content": "...",  "timestamp": "..." },
    { "role": "assistant", "thinking": "...", "timestamp": "..." },
    { "role": "assistant", "tool_uses": [
        { "tool": "Bash",
          "input":  { "command": "make test", "description": "Run tests" },
          "output": { "text": "All tests passed." } }
      ], "timestamp": "..." }
  ],
  "stats": {
    "user_messages": 13, "assistant_messages": 1522, "tool_uses": 717,
    "input_tokens": 258030266, "cached_input_tokens": 0,
    "cache_write_tokens": 0, "output_tokens": 2558915
  }
}
```

Notes on the message array:

- A message has exactly one of `content` (text), `thinking` (assistant reasoning), or `tool_uses`.
- `thinking` is omitted entirely when exported with `--no-thinking`.
- Consecutive same-role messages are normal and meaningful — interrupts and pasted follow-ups both
  produce them. Don't assume strict user/assistant alternation.
- `[Request interrupted by user]` appears as a `user` message.

`summary.json` carries the full cleaning report, including a per-type count of every redaction
made, so you can audit an export after the fact.

---

## Examples

```sh
# Just Claude Code, into a custom directory
tracer export -a claude -o ~/exports/claude-history

# Everything except two noisy repos
tracer export -x GitHub-scratch,test-g

# Maximum privacy: strict cleaning, no reasoning, extra handles redacted
tracer export --clean strict --no-thinking --redact-usernames jdoe,jane.doe

# Redact a specific string everywhere (internal codename, customer name)
tracer export --redact "Project Bluebird,acme-corp"

# Review before writing anything
tracer scan -a claude

# One flat file, no per-project split
tracer export --no-per-project
```

---

## Analyzing an export

The JSONL format is designed to be piped straight into `jq`, pandas, or DuckDB.

```sh
# Sessions per project
jq -r '.project' traces/claude/sessions.jsonl | sort | uniq -c | sort -rn

# Total output tokens
jq '[.stats.output_tokens] | add' traces/claude/sessions.jsonl | paste -sd+ | bc

# Which tools get used most
jq -r '.messages[]?.tool_uses[]?.tool' traces/claude/sessions.jsonl | sort | uniq -c | sort -rn

# Longest sessions by message count
jq -r '[.stats.user_messages, .project, .session_id] | @tsv' \
  traces/claude/sessions.jsonl | sort -rn | head
```

```python
import json, pandas as pd

rows = [json.loads(l) for l in open("traces/claude/sessions.jsonl")]
df = pd.json_normalize(rows, sep="_")
df.groupby("project")["stats_output_tokens"].sum().sort_values(ascending=False)
```

### Qwen training JSONL

The native tracer schema uses `thinking` and `tool_uses`, which some training templates ignore.
Write Qwen/OpenAI-style chat messages directly during export:

```sh
tracer export --format qwen -o qwen-traces
```

Or convert an existing tracer-native export:

```sh
python3 scripts/tracer_to_qwen.py traces -o qwen-training.jsonl
```

The converter maps assistant `thinking` to `reasoning_content`, turns each `tool_uses` entry into an
assistant `tool_calls` item, and emits the corresponding `tool` response messages.
Direct Qwen exports skip `projects/<name>.jsonl` splits even when per-project output is enabled, so
training rows are not duplicated.

---

## Before you share an export

`traces/` is gitignored in this repo, deliberately. Redaction removes *credentials*, not *context*.
An export still contains, verbatim:

- Every prompt you wrote and every response you got
- Source code, file paths, and directory structure
- Repository and organization names, including private ones
- Architecture discussions, business logic, and internal codenames

Before publishing or sharing an export:

1. Run `tracer scan` and read the redaction report.
2. Use `--redact` for internal names the scanners can't know about.
3. Use `-x` to exclude sensitive projects entirely.
4. Consider `--no-thinking`, since reasoning traces are long and often the least filtered content.
5. Spot-check the output by hand. Actually read some of it.

---

## Development

```sh
make            # build ./tracer
make test       # run the test suite against a synthetic HOME
make clean      # remove objects and the binary
make run        # build and run
```

The test suite (`tests/run_tests.sh`) builds a fake home directory with `tests/fixtures.py`, so
expected numbers are fixed and your real history is never read.

Layout:

```
src/
├── main.c        # CLI entry, argument parsing
├── tui.c         # interactive picker
├── agent.c       # agent registry and dispatch
├── agents/       # per-agent parsers (claude, codex, opencode, ...)
├── clean.c       # redaction and normalization
├── export.c      # JSONL and manifest writing
├── json.c        # JSON parsing and emission
├── sqlite.c      # minimal SQLite reader (Cursor/VS Code store history in SQLite)
├── sha256.c      # stable username hashing
├── fsutil.c      # path and directory helpers
└── util.c
```

Adding an agent means implementing the `Agent` interface in `src/agent.h` and registering it in the
`AGENTS[]` table in `src/agent.c`.

---

## License

TBD.
