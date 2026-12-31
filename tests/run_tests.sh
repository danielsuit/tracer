#!/bin/sh
# Test suite for tracer. Run from the repo root, or via `make test`.
#
# Every case runs against a synthetic HOME built by tests/fixtures.py, so the
# suite never reads your real history and the expected numbers are fixed.

set -u

root=$(cd "$(dirname "$0")/.." && pwd)
bin="$root/tracer"
[ -x "$bin" ] || { echo "tracer not built; run make first" >&2; exit 1; }

work=$(mktemp -d "${TMPDIR:-/tmp}/tracer-tests.XXXXXX")
# HOME's basename is the username tracer anonymizes, so it must match the
# fixtures' USER.
home="$work/testuser"
mkdir -p "$home"
trap 'rm -rf "$work"' EXIT INT TERM

python3 "$root/tests/fixtures.py" "$home" || { echo "fixture build failed" >&2; exit 1; }

pass=0
fail=0

ok() { pass=$((pass + 1)); printf '  ok   %s\n' "$1"; }
no() { fail=$((fail + 1)); printf '  FAIL %s\n' "$1"; [ $# -gt 1 ] && printf '       %s\n' "$2"; }

# check NAME EXPECTED ACTUAL
check() {
	if [ "$2" = "$3" ]; then ok "$1"; else no "$1" "expected [$2], got [$3]"; fi
}

# contains NAME FILE NEEDLE  -- fails when the needle is present
absent() {
	if grep -qF -- "$3" "$2"; then no "$1" "found forbidden text: $3"; else ok "$1"; fi
}

present() {
	if grep -qF -- "$3" "$2"; then ok "$1"; else no "$1" "missing expected text: $3"; fi
}

run() { HOME="$home" "$bin" "$@"; }

echo "== cli =="

run --help >/dev/null 2>&1
check "--help exits 0" 0 $?

run agents >/dev/null 2>&1
check "agents exits 0" 0 $?

run export --agent nope >/dev/null 2>&1
check "unknown agent exits 2" 2 $?

run --bogus >/dev/null 2>&1
check "unknown option exits 2" 2 $?

run --out >/dev/null 2>&1
check "missing option value exits 2" 2 $?

run frobnicate >/dev/null 2>&1
check "unknown command exits 2" 2 $?

echo "== redact =="

secret='AKIAIOSFODNN7EXAMPLE'
out=$(printf 'key %s\n' "$secret" | run redact 2>/dev/null)
check "aws key redacted" "key [REDACTED]" "$out"

out=$(printf 'path /Users/testuser/x\n' | run redact 2>/dev/null)
case "$out" in
	"path /Users/user_"*) ok "username hashed by redact" ;;
	*) no "username hashed by redact" "got [$out]" ;;
esac

out=$(printf 'nothing to see here\n' | run redact 2>/dev/null)
check "clean text passes through" "nothing to see here" "$out"

out=$(printf 'zap me\n' | run redact --redact zap 2>/dev/null)
check "custom redact string honoured" "[REDACTED] me" "$out"

echo "== export =="

outdir="$work/out"
run export -o "$outdir" -q >/dev/null 2>&1
check "export exits 0" 0 $?

sessions="$outdir/claude/sessions.jsonl"
[ -f "$sessions" ] && ok "claude sessions.jsonl written" || no "claude sessions.jsonl written"
[ -f "$outdir/codex/sessions.jsonl" ] && ok "codex sessions.jsonl written" || no "codex sessions.jsonl written"
[ -f "$outdir/opencode/sessions.jsonl" ] && ok "opencode sessions.jsonl written" || no "opencode sessions.jsonl written"
[ -f "$outdir/cursor/sessions.jsonl" ] && ok "cursor sessions.jsonl written" || no "cursor sessions.jsonl written"
[ -f "$outdir/vscode/sessions.jsonl" ] && ok "vscode sessions.jsonl written" || no "vscode sessions.jsonl written"
[ -f "$outdir/summary.json" ] && ok "summary.json written" || no "summary.json written"
[ -f "$outdir/claude/manifest.json" ] && ok "manifest.json written" || no "manifest.json written"

python3 - "$outdir" <<'PY' && ok "all output parses as JSON" || no "all output parses as JSON"
import glob, json, sys
d = sys.argv[1]
for f in glob.glob(d + "/**/*.jsonl", recursive=True):
    for i, line in enumerate(open(f)):
        json.loads(line)
for f in glob.glob(d + "/**/*.json", recursive=True):
    json.load(open(f))
PY

echo "== cleaning =="

absent "username absent from claude export" "$sessions" "testuser"
absent "username absent from codex export" "$outdir/codex/sessions.jsonl" "testuser"
absent "username absent from opencode export" "$outdir/opencode/sessions.jsonl" "testuser"
absent "username absent from vscode export" "$outdir/vscode/sessions.jsonl" "testuser"
absent "aws key in cursor bubble redacted" "$outdir/cursor/sessions.jsonl" "AKIAIOSFODNN7EXAMPLE"
present "identity token present" "$sessions" "user_"

# The regression this suite exists for: a >4 KB log with a bare ESC used to skip
# the cleaning pass wholesale.
absent "secret inside noisy log redacted" "$sessions" "AKIAIOSFODNN7EXAMPLE"
present "noisy log still exported as text" "$sessions" "unused variable"
present "password in codex message redacted" "$outdir/codex/sessions.jsonl" "[REDACTED]"
absent "codex password value gone" "$outdir/codex/sessions.jsonl" "hunter2please"

# A real base64 blob stays untouched at standard and is summarized at strict.
present "base64 blob kept at standard" "$sessions" "AAECAwQFBgcICQoLDA0ODxAREhMUFRYXGBka"

strictdir="$work/strict"
run export -o "$strictdir" --clean strict -q >/dev/null 2>&1
absent "base64 blob summarized at strict" "$strictdir/claude/sessions.jsonl" "AAECAwQFBgcICQoLDA0ODxAREhMUFRYXGBka"
present "blob replaced by a summary" "$strictdir/claude/sessions.jsonl" "large_blob"

offdir="$work/off"
run export -o "$offdir" --clean off -q >/dev/null 2>&1
present "clean off leaves the username" "$offdir/claude/sessions.jsonl" "testuser"

echo "== stats =="

python3 - "$outdir" <<'PY' && ok "token buckets kept separate" || no "token buckets kept separate"
import json, sys
s = json.loads(open(sys.argv[1] + "/claude/sessions.jsonl").read().splitlines()[0])["stats"]
# Fixture usage: input 100+200, cache_read 50000+60000, cache_write 700+300,
# plus the streamed response (7) and the empty-thinking response (11).
assert s["input_tokens"] == 318, s
assert s["cached_input_tokens"] == 110000, s
assert s["cache_write_tokens"] == 1000, s
# 20+30, the streamed response counted once at its final 40, and 3 for the
# response that produced only an empty thinking block.
assert s["output_tokens"] == 93, s

c = json.loads(open(sys.argv[1] + "/codex/sessions.jsonl").read().splitlines()[0])["stats"]
# Codex reports 9000 input inclusive of 8000 cached.
assert c["input_tokens"] == 1000, c
assert c["cached_input_tokens"] == 8000, c
assert c["output_tokens"] == 400, c
PY

python3 - "$outdir" <<'PY' && ok "request_id groups rows from one response" || no "request_id groups rows from one response"
import json, sys
r = json.loads(open(sys.argv[1] + "/claude/sessions.jsonl").read().splitlines()[0])
msgs = r["messages"]
# Both streamed rows carry the same request_id, so a consumer can fold them
# back into the single API request they came from.
streamed = [m for m in msgs if m.get("request_id") == "msg_stream"]
assert len(streamed) == 2, streamed
# The empty-thinking response contributed usage but no message.
assert not [m for m in msgs if m.get("request_id") == "msg_think"], msgs
PY

python3 - "$outdir" <<'PY' && ok "nested workflow subagents are exported" || no "nested workflow subagents are exported"
import json, sys
rows = [json.loads(l) for l in open(sys.argv[1] + "/claude/sessions.jsonl")]
merged = [r for r in rows if r["session_id"].endswith(":subagents")]
assert merged, [r["session_id"] for r in rows]
body = json.dumps(merged)
assert "nested workflow subagent reply" in body, body[:400]
# Its tokens reach the totals rather than being dropped with the file.
assert sum(r["stats"]["output_tokens"] for r in merged) == 17, merged
PY

python3 - "$outdir" <<'PY' && ok "session record shape" || no "session record shape"
import json, sys
r = json.loads(open(sys.argv[1] + "/claude/sessions.jsonl").read().splitlines()[0])
for k in ("session_id", "model", "start_time", "end_time", "messages", "stats", "project", "source"):
    assert k in r, k
assert r["source"] == "claude", r["source"]
assert r["project"] == "GitHub-demo", r["project"]
assert len(r["messages"]) >= 2, r["messages"]
PY

python3 - "$outdir" <<'PY' && ok "agy uses the full transcript once" || no "agy uses the full transcript once"
import json, sys
r, = map(json.loads, open(sys.argv[1] + "/agy/sessions.jsonl"))
assert r["project"] == "agy:agy-demo" and r["source"] == "agy"
prompt, call, reply = r["messages"]
assert prompt["content"] == "run tests" and reply["content"] == "Done."
assert call["thinking"] == "agy private reasoning"
tool, = call["tool_uses"]
assert tool["input"]["CommandLine"] == "make test" and tool["output"]["text"] == "ok [REDACTED]"
assert r["stats"]["input_tokens"] == 10 and r["stats"]["cached_input_tokens"] == 100
PY

echo "== sqlite-backed agents =="

# The whole reason the reader replays the write-ahead log: the fixture commits
# its last turn to the -wal and never checkpoints it.
present "opencode reads the uncheckpointed wal" "$outdir/opencode/sessions.jsonl" "committed only to the wal"

python3 - "$outdir" <<'PYEOF' && ok "opencode session assembled from sqlite" || no "opencode session assembled from sqlite"
import json, sys
r = json.loads(open(sys.argv[1] + "/opencode/sessions.jsonl").read().splitlines()[0])
assert r["source"] == "opencode", r["source"]
assert r["project"] == "opencode:oc-demo", r["project"]
assert r["model"] == "gpt-5-codex", r["model"]
assert r["agent_version"] == "0.5.0", r["agent_version"]
s = r["stats"]
assert (s["input_tokens"], s["cached_input_tokens"], s["cache_write_tokens"], s["output_tokens"]) == \
       (1500, 40000, 700, 250), s
assert s["user_messages"] == 1 and s["assistant_messages"] == 2, s
tools = [t for m in r["messages"] for t in m.get("tool_uses", [])]
assert [t["status"] for t in tools] == ["success", "error"], tools
assert tools[1]["output"]["error"].startswith("Could not find"), tools[1]
# step-finish is bookkeeping and must not surface as content
assert "step-finish" not in json.dumps(r), "bookkeeping part leaked"
# the TUI's rendering of a result is dropped, the result itself is kept
assert "preview" not in json.dumps(tools[0]), tools[0]
assert tools[0]["output"]["output"] == "README.md\nsrc/", tools[0]
PYEOF

python3 - "$outdir" <<'PYEOF' && ok "cursor composer follows its recorded order" || no "cursor composer follows its recorded order"
import json, sys
r = json.loads(open(sys.argv[1] + "/cursor/sessions.jsonl").read().splitlines()[0])
assert r["source"] == "cursor", r["source"]
# the workspace folder is percent-encoded in workspace.json
assert r["project"] == "cursor:cur demo", r["project"]
roles = [m["role"] for m in r["messages"]]
assert roles == ["user", "assistant", "assistant"], roles
# a bubble the composer does not list is not part of the conversation
assert "orphaned bubble" not in json.dumps(r), "unlisted bubble exported"
tools = [t for m in r["messages"] for t in m.get("tool_uses", [])]
assert tools[0]["tool"] == "run_terminal_command_v2", tools
assert tools[0]["input"]["command"] == "pytest -q", tools[0]
assert tools[0]["output"]["output"]["exitCode"] == 0, tools[0]
PYEOF

python3 - "$outdir" <<'PYEOF' && ok "vscode request becomes a turn pair" || no "vscode request becomes a turn pair"
import json, sys
r = json.loads(open(sys.argv[1] + "/vscode/sessions.jsonl").read().splitlines()[0])
assert r["source"] == "vscode", r["source"]
assert r["model"] == "copilot/claude-sonnet-4.5", r["model"]
user, asst = r["messages"]
assert user["role"] == "user" and asst["role"] == "assistant"
# an inline file reference is part of the sentence it sits in
assert asst["content"] == "I'll edit src/app.py now.", asst["content"]
tools = {t["tool"]: t for t in asst["tool_uses"]}
# the user edited the proposed command; the edited form is what ran
assert tools["copilot_runInTerminal"]["input"]["command"] == "pytest", tools
assert tools["applyEdits"]["output"]["edits"][0][0]["text"].startswith("def health"), tools
# undo stops and pre-invocation placeholders are not conversation
assert "undoStop" not in json.dumps(r) and "prepareToolInvocation" not in json.dumps(r)
PYEOF

python3 - "$outdir" <<'PYEOF' && ok "thinking captured for every agent" || no "thinking captured for every agent"
import json, sys
for agent, needle in (("opencode", "opencode private reasoning"),
                      ("cursor", "cursor private reasoning"),
                      ("vscode", "vscode private reasoning")):
    body = open(sys.argv[1] + "/%s/sessions.jsonl" % agent).read()
    assert needle in body, agent
PYEOF

echo "== scan =="

run scan > "$work/scan.json" 2>/dev/null
check "scan exits 0" 0 $?

python3 - "$work/scan.json" <<'PY' && ok "scan omits bytes and reports findings" || no "scan omits bytes and reports findings"
import json, sys
d = json.load(open(sys.argv[1]))
assert d["mode"] == "scan", d["mode"]
assert "bytes" not in d["totals"], d["totals"]
# One per agent, plus claude's merged nested-workflow subagent record.
assert d["totals"]["sessions"] == 7, d["totals"]
assert d["cleaning"]["redactions"] > 0, d["cleaning"]
PY

scandir="$work/scanout"
mkdir -p "$scandir"
run scan -o "$scandir" >/dev/null 2>&1
[ -z "$(ls -A "$scandir")" ] && ok "scan writes nothing" || no "scan writes nothing"

echo "== filters =="

exdir="$work/excluded"
run export -o "$exdir" -x GitHub-demo -q >/dev/null 2>&1
[ -f "$exdir/claude/projects/GitHub-demo.jsonl" ] && no "excluded project skipped" || ok "excluded project skipped"

onedir="$work/oneagent"
run export -o "$onedir" -a codex -q >/dev/null 2>&1
[ -d "$onedir/claude" ] && no "agent filter honoured" || ok "agent filter honoured"
[ -f "$onedir/codex/sessions.jsonl" ] && ok "filtered agent still exported" || no "filtered agent still exported"

flatdir="$work/flat"
run export -o "$flatdir" --no-per-project -q >/dev/null 2>&1
[ -d "$flatdir/claude/projects" ] && no "--no-per-project skips projects/" || ok "--no-per-project skips projects/"

nothink="$work/nothink"
run export -o "$nothink" --no-thinking -q >/dev/null 2>&1
check "--no-thinking exits 0" 0 $?
absent "--no-thinking drops opencode reasoning" "$nothink/opencode/sessions.jsonl" "opencode private reasoning"
absent "--no-thinking drops cursor reasoning" "$nothink/cursor/sessions.jsonl" "cursor private reasoning"
absent "--no-thinking drops vscode reasoning" "$nothink/vscode/sessions.jsonl" "vscode private reasoning"
absent "--no-thinking drops agy reasoning" "$nothink/agy/sessions.jsonl" "agy private reasoning"

echo "== interactive =="

# The TUI needs a pty, so this part is driven from Python.
if python3 -c 'import pty' 2>/dev/null; then
	tui_out=$(python3 "$root/tests/tui_test.py" "$home" "$work/tui" 2>&1)
	echo "$tui_out" | grep -v '^COUNT '
	tui_pass=$(printf '%s\n' "$tui_out" | sed -n 's/^COUNT \([0-9]*\) [0-9]*$/\1/p')
	tui_fail=$(printf '%s\n' "$tui_out" | sed -n 's/^COUNT [0-9]* \([0-9]*\)$/\1/p')
	if [ -n "$tui_pass" ]; then
		pass=$((pass + tui_pass))
		fail=$((fail + tui_fail))
	else
		no "interactive suite ran to completion"
	fi
else
	echo "  skip python3 pty unavailable"
fi

echo
echo "$pass passed, $fail failed"
[ "$fail" -eq 0 ]
