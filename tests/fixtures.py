#!/usr/bin/env python3
"""Builds a synthetic HOME with history for every agent tracer supports.

Claude Code, Codex and Antigravity are JSONL logs, OpenCode and Cursor are real SQLite
databases (OpenCode's deliberately left with an uncheckpointed write-ahead
log), and VS Code is one JSON document per conversation.

Everything the suite asserts on lives here, so the expected counts in
run_tests.sh are derived from one place. Usage: fixtures.py <home-dir>
"""
import base64
import json
import os
import sqlite3
import subprocess
import sys

USER = "testuser"

# A >4 KB build log carrying a bare ESC. Before the classifier fix this tripped
# is_large_binary_string() and skipped the whole cleaning pass, so the secret
# and the username below survived into the export.
NOISY_LOG = (
    "=== cargo test ===\n"
    + "warning: unused variable `x`\n" * 200
    + "\x1b(B"  # bare ESC, not a CSI sequence
    + "\nleaked AWS key AKIAIOSFODNN7EXAMPLE\n"
    + f"see /Users/{USER}/Documents/GitHub/demo/src/main.rs\n"
    + "note: run with `RUST_BACKTRACE=1`\n" * 40
)
assert len(NOISY_LOG) > 4096, len(NOISY_LOG)

# A genuine base64 payload: one unbroken run of whole quads, padding only at the
# end. Must stay exempt from the text scanners, and be summarized at strict.
BLOB = base64.b64encode(bytes(range(256)) * 24).decode()
assert len(BLOB) > 4096 and "=" not in BLOB[:-2], len(BLOB)


def claude_rows(session_id):
    return [
        {
            "type": "user",
            "uuid": "u1",
            "timestamp": "2026-01-01T00:00:00Z",
            "sessionId": session_id,
            "cwd": f"/Users/{USER}/Documents/GitHub/demo",
            "gitBranch": "main",
            "message": {
                "role": "user",
                "content": (
                    f"hi, my home is /Users/{USER} and the dir key is "
                    f"-Users-{USER}-Documents-GitHub-demo"
                ),
            },
        },
        {
            "type": "assistant",
            "uuid": "a1",
            "parentUuid": "u1",
            "timestamp": "2026-01-01T00:00:01Z",
            "sessionId": session_id,
            "message": {
                "role": "assistant",
                "model": "claude-opus-5",
                "content": [
                    {"type": "text", "text": "running the tests"},
                    {
                        "type": "tool_use",
                        "id": "t1",
                        "name": "Bash",
                        "input": {"command": "cargo test"},
                    },
                ],
                "usage": {
                    "input_tokens": 100,
                    "cache_read_input_tokens": 50000,
                    "cache_creation_input_tokens": 700,
                    "output_tokens": 20,
                },
            },
        },
        {
            "type": "user",
            "uuid": "u2",
            "parentUuid": "a1",
            "timestamp": "2026-01-01T00:00:02Z",
            "sessionId": session_id,
            "message": {
                "role": "user",
                "content": [
                    {
                        "type": "tool_result",
                        "tool_use_id": "t1",
                        "content": [{"type": "text", "text": NOISY_LOG}],
                    }
                ],
            },
        },
        {
            "type": "assistant",
            "uuid": "a2",
            "parentUuid": "u2",
            "timestamp": "2026-01-01T00:00:03Z",
            "sessionId": session_id,
            "message": {
                "role": "assistant",
                "model": "claude-opus-5",
                "content": [{"type": "text", "text": BLOB}],
                "usage": {
                    "input_tokens": 200,
                    "cache_read_input_tokens": 60000,
                    "cache_creation_input_tokens": 300,
                    "output_tokens": 30,
                },
            },
        },
        # One API response written twice as it streamed: same message id, the
        # input side repeated verbatim and output_tokens grown. Only the final
        # values should reach the totals.
        {
            "type": "assistant",
            "uuid": "a3",
            "parentUuid": "a2",
            "timestamp": "2026-01-01T00:00:04Z",
            "sessionId": session_id,
            "message": {
                "id": "msg_stream",
                "role": "assistant",
                "model": "claude-opus-5",
                "content": [{"type": "text", "text": "partial"}],
                "usage": {"input_tokens": 7, "output_tokens": 5},
            },
        },
        {
            "type": "assistant",
            "uuid": "a4",
            "parentUuid": "a2",
            "timestamp": "2026-01-01T00:00:05Z",
            "sessionId": session_id,
            "message": {
                "id": "msg_stream",
                "role": "assistant",
                "model": "claude-opus-5",
                "content": [{"type": "text", "text": "partial then complete"}],
                "usage": {"input_tokens": 7, "output_tokens": 40},
            },
        },
        # A response whose only block is a signature-carrying but empty
        # thinking block. It produces no visible content, yet it was billed.
        {
            "type": "assistant",
            "uuid": "a5",
            "parentUuid": "a4",
            "timestamp": "2026-01-01T00:00:06Z",
            "sessionId": session_id,
            "message": {
                "id": "msg_think",
                "role": "assistant",
                "model": "claude-opus-5",
                "content": [{"type": "thinking", "thinking": "", "signature": "c2ln"}],
                "usage": {"input_tokens": 11, "output_tokens": 3},
            },
        },
    ]


def claude_workflow_subagent_rows(session_id):
    """A subagent transcript nested under subagents/workflows/wf_<id>/, the
    layout workflow runs use. A flat listing of subagents/ never reaches it."""
    return [
        {
            "type": "user",
            "uuid": "w1",
            "timestamp": "2026-01-01T00:01:00Z",
            "sessionId": session_id,
            "cwd": f"/Users/{USER}/Documents/GitHub/demo",
            "message": {"role": "user", "content": "nested workflow subagent prompt"},
        },
        {
            "type": "assistant",
            "uuid": "w2",
            "parentUuid": "w1",
            "timestamp": "2026-01-01T00:01:01Z",
            "sessionId": session_id,
            "message": {
                "id": "msg_wf",
                "role": "assistant",
                "model": "claude-opus-5",
                "content": [{"type": "text", "text": "nested workflow subagent reply"}],
                "usage": {"input_tokens": 13, "output_tokens": 17},
            },
        },
    ]


def codex_rows(session_id):
    return [
        {
            "timestamp": "2026-02-02T10:00:00.000Z",
            "type": "session_meta",
            "payload": {
                "id": session_id,
                "timestamp": "2026-02-02T10:00:00.000Z",
                "cwd": f"/Users/{USER}/Documents/GitHub/other",
                "cli_version": "0.122.0",
                "model_provider": "openai",
            },
        },
        {
            "timestamp": "2026-02-02T10:00:01.000Z",
            "type": "event_msg",
            "payload": {"type": "user_message", "message": "deploy with password=hunter2please"},
        },
        {
            "timestamp": "2026-02-02T10:00:02.000Z",
            "type": "event_msg",
            "payload": {"type": "agent_message", "message": "done"},
        },
        {
            "timestamp": "2026-02-02T10:00:03.000Z",
            "type": "event_msg",
            "payload": {
                "type": "token_count",
                "info": {
                    "total_token_usage": {
                        "input_tokens": 9000,
                        "cached_input_tokens": 8000,
                        "output_tokens": 400,
                        "total_tokens": 9400,
                    }
                },
            },
        },
    ]


OPENCODE_SESSION = "ses_0aaaaaaaaffeTESTfixture01"
CURSOR_COMPOSER = "11111111-2222-3333-4444-555555555555"
CURSOR_WORKSPACE = "0123456789abcdef0123456789abcdef"
VSCODE_WORKSPACE = "fedcba9876543210fedcba9876543210"


def build_opencode(home):
    """OpenCode keeps history in SQLite, so the fixture is a real database.

    The last turn is committed but deliberately left in the write-ahead log,
    uncheckpointed: reading the main file alone would miss it, which is the
    regression this fixture exists to catch.
    """
    d = f"{home}/.local/share/opencode"
    os.makedirs(d, exist_ok=True)
    path = f"{d}/opencode.db"

    db = sqlite3.connect(path)
    db.execute("pragma journal_mode=wal")
    db.execute("pragma wal_autocheckpoint=0")
    db.execute("create table project (id text primary key, worktree text not null)")
    db.execute(
        "create table session (id text primary key, project_id text not null, directory text"
        " not null, title text not null, version text not null, agent text, model text,"
        " cost real default 0 not null, tokens_input integer default 0 not null,"
        " tokens_output integer default 0 not null, tokens_cache_read integer default 0 not null,"
        " tokens_cache_write integer default 0 not null, time_created integer not null,"
        " time_updated integer not null)"
    )
    db.execute(
        "create table message (id text primary key, session_id text not null,"
        " time_created integer not null, time_updated integer not null, data text not null)"
    )
    db.execute(
        "create table part (id text primary key, message_id text not null, session_id text"
        " not null, time_created integer not null, time_updated integer not null, data text not null)"
    )
    db.execute("insert into project values ('p1', ?)", (f"/Users/{USER}/Documents/GitHub/oc-demo",))
    db.execute(
        "insert into session values (?,?,?,?,?,?,?,?,?,?,?,?,?,?)",
        (OPENCODE_SESSION, "p1", f"/Users/{USER}/Documents/GitHub/oc-demo", "fixture session",
         "0.5.0", "build", json.dumps({"id": "gpt-5-codex", "providerID": "openai"}),
         0.0, 1500, 250, 40000, 700, 1770000000000, 1770000100000),
    )

    def msg(mid, role, created, data=None):
        body = {"role": role, "time": {"created": created}}
        body.update(data or {})
        db.execute("insert into message values (?,?,?,?,?)",
                   (mid, OPENCODE_SESSION, created, created, json.dumps(body)))

    def part(pid, mid, created, data):
        db.execute("insert into part values (?,?,?,?,?,?)",
                   (pid, mid, OPENCODE_SESSION, created, created, json.dumps(data)))

    msg("m1", "user", 1770000000000)
    part("p1a", "m1", 1770000000000,
         {"type": "text", "text": f"look at /Users/{USER}/Documents/GitHub/oc-demo please"})

    msg("m2", "assistant", 1770000001000, {"modelID": "gpt-5-codex", "providerID": "openai"})
    part("p2a", "m2", 1770000001000, {"type": "reasoning", "text": "opencode private reasoning"})
    part("p2b", "m2", 1770000001100, {"type": "text", "text": "reading the tree"})
    part("p2c", "m2", 1770000001200, {
        "type": "tool", "tool": "bash", "callID": "call_fixture_1",
        "state": {"status": "completed", "input": {"command": "ls"},
                  "output": "README.md\nsrc/",
                  # metadata restates the output; the parser should drop the copy
                  "metadata": {"preview": "README.md\nsrc/", "truncated": False}},
    })
    part("p2d", "m2", 1770000001300, {
        "type": "tool", "tool": "edit", "callID": "call_fixture_2",
        "state": {"status": "error", "input": {"filePath": "missing.rs"},
                  "error": "Could not find oldString in the file."},
    })
    # bookkeeping parts that must not become messages
    part("p2e", "m2", 1770000001400, {"type": "step-finish", "reason": "stop"})
    db.commit()

    # A second connection appends the final turn; exiting without a clean close
    # leaves it in the -wal for the reader to replay.
    code = (
        "import sqlite3, json, os\n"
        f"db = sqlite3.connect({path!r})\n"
        "db.execute('pragma wal_autocheckpoint=0')\n"
        "db.execute('insert into message values (?,?,?,?,?)',"
        f" ('m3', {OPENCODE_SESSION!r}, 1770000100000, 1770000100000,"
        " json.dumps({'role': 'assistant', 'time': {'created': 1770000100000}})))\n"
        "db.execute('insert into part values (?,?,?,?,?,?)',"
        f" ('p3a', 'm3', {OPENCODE_SESSION!r}, 1770000100000, 1770000100000,"
        " json.dumps({'type': 'text', 'text': 'committed only to the wal'})))\n"
        "db.commit()\n"
        "os._exit(0)\n"
    )
    db.close()
    subprocess.run([sys.executable, "-c", code], check=True)
    assert os.path.exists(path + "-wal"), "fixture should leave an uncheckpointed wal"


def build_cursor(home):
    """Cursor stores chats in the key-value table VS Code uses for extension
    state, keyed by composer and bubble, with the workspace mapped separately."""
    gs = f"{home}/Library/Application Support/Cursor/User/globalStorage"
    ws = f"{home}/Library/Application Support/Cursor/User/workspaceStorage/{CURSOR_WORKSPACE}"
    os.makedirs(gs, exist_ok=True)
    os.makedirs(ws, exist_ok=True)
    with open(f"{ws}/workspace.json", "w") as f:
        # percent-encoded, as VS Code writes it
        json.dump({"folder": f"file:///Users/{USER}/Documents/GitHub/cur%20demo"}, f)

    db = sqlite3.connect(f"{gs}/state.vscdb")
    db.execute("create table cursorDiskKV (key text unique on conflict replace, value blob)")
    db.execute(
        "create table composerHeaders (composerId text primary key, workspaceId text,"
        " createdAt integer, lastUpdatedAt integer, isArchived integer, value text)"
    )
    db.execute("insert into composerHeaders values (?,?,?,?,?,?)",
               (CURSOR_COMPOSER, CURSOR_WORKSPACE, 1770100000000, 1770100200000, 0,
                json.dumps({"name": "fixture composer"})))

    bubbles = [
        ("b1", {"type": 1, "bubbleId": "b1", "text": f"my key is AKIAIOSFODNN7EXAMPLE"}),
        ("b2", {"type": 2, "bubbleId": "b2", "text": "checking that",
                "thinking": {"text": "cursor private reasoning"},
                "timingInfo": {"clientStartTime": 1770100010000}}),
        ("b3", {"type": 2, "bubbleId": "b3", "text": "",
                "toolFormerData": {
                    "tool": 15, "name": "run_terminal_command_v2", "status": "completed",
                    "toolCallId": "toolu_fixture",
                    "rawArgs": json.dumps({"command": "pytest -q"}),
                    "result": json.dumps({"output": "2 passed", "exitCode": 0})}}),
        # a bubble the composer never lists; it must not appear in the export
        ("b9", {"type": 2, "bubbleId": "b9", "text": "orphaned bubble"}),
    ]
    for bid, body in bubbles:
        db.execute("insert into cursorDiskKV values (?,?)",
                   (f"bubbleId:{CURSOR_COMPOSER}:{bid}", json.dumps(body).encode()))
    db.execute("insert into cursorDiskKV values (?,?)", (
        f"composerData:{CURSOR_COMPOSER}",
        json.dumps({
            "composerId": CURSOR_COMPOSER,
            "name": "fixture composer",
            # the running order, which is what the parser must follow
            "fullConversationHeadersOnly": [
                {"bubbleId": "b1", "type": 1},
                {"bubbleId": "b2", "type": 2},
                {"bubbleId": "b3", "type": 2},
            ],
        }).encode()))
    # unrelated extension state, which the scan must skip
    db.execute("insert into cursorDiskKV values ('agentKv:noise', ?)", (b"x" * 2048,))
    db.commit()
    db.close()


def build_vscode(home):
    """VS Code writes one JSON document per conversation under its workspace."""
    ws = f"{home}/Library/Application Support/Code/User/workspaceStorage/{VSCODE_WORKSPACE}"
    os.makedirs(f"{ws}/chatSessions", exist_ok=True)
    with open(f"{ws}/workspace.json", "w") as f:
        json.dump({"folder": f"file:///Users/{USER}/Documents/GitHub/vs-demo"}, f)

    session = {
        "version": 3,
        "sessionId": "cccccccc-dddd-eeee-ffff-000000000000",
        "creationDate": 1770200000000,
        "lastMessageDate": 1770200300000,
        "requesterUsername": USER,
        "responderUsername": "GitHub Copilot",
        "requests": [{
            "requestId": "req-1",
            "modelId": "copilot/claude-sonnet-4.5",
            "timestamp": 1770200000000,
            "message": {"text": "add a health check endpoint"},
            "response": [
                {"value": "I'll edit "},
                # an inline reference belongs to the sentence around it
                {"kind": "inlineReference", "name": "src/app.py",
                 "inlineReference": {"uri": {"fsPath": f"/Users/{USER}/vs-demo/src/app.py"}}},
                {"value": " now."},
                {"kind": "thinking", "value": "vscode private reasoning"},
                {"kind": "undoStop", "id": "u1"},
                {"kind": "prepareToolInvocation", "toolName": "copilot_runInTerminal"},
                {"kind": "toolInvocationSerialized",
                 "toolId": "copilot_runInTerminal",
                 "toolCallId": "call-1",
                 "isComplete": True,
                 # the rendered strings are bare here, wrapped elsewhere
                 "invocationMessage": "Running command",
                 "pastTenseMessage": {"value": "Ran command"},
                 "toolSpecificData": {"kind": "terminal", "language": "sh",
                                      "commandLine": {"original": "cd /tmp && pytest",
                                                      "toolEdited": "pytest"}}},
                {"kind": "textEditGroup",
                 "uri": {"fsPath": f"/Users/{USER}/vs-demo/src/app.py"},
                 "edits": [[{"text": "def health(): return 'ok'"}]]},
            ],
        }],
    }
    p = f"{ws}/chatSessions/{session['sessionId']}.json"
    with open(p, "w") as f:
        json.dump(session, f)


def write_jsonl(path, rows):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "w") as f:
        for r in rows:
            f.write(json.dumps(r) + "\n")


def main():
    home = sys.argv[1]
    sid = "aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee"
    proj = f"{home}/.claude/projects/-Users-{USER}-Documents-GitHub-demo"
    write_jsonl(f"{proj}/{sid}.jsonl", claude_rows(sid))
    write_jsonl(
        f"{proj}/{sid}/subagents/workflows/wf_fixture/agent-a1.jsonl",
        claude_workflow_subagent_rows(sid),
    )
    csid = "019dc6b8-d938-7ad2-9cf2-71d889f85476"
    write_jsonl(
        f"{home}/.codex/sessions/2026/02/02/rollout-2026-02-02T10-00-00-{csid}.jsonl",
        codex_rows(csid),
    )
    build_opencode(home)
    build_cursor(home)
    build_vscode(home)
    agy = f"{home}/.gemini/antigravity-cli"
    write_jsonl(f"{agy}/history.jsonl", [{"conversationId": sid, "workspace": "/work/agy-demo"}])
    logs = f"{agy}/brain/{sid}/.system_generated/logs"
    write_jsonl(f"{logs}/transcript.jsonl", [{"type": "USER_INPUT", "content": "short copy"}])
    write_jsonl(f"{logs}/transcript_full.jsonl", [
        {"type": "USER_INPUT", "created_at": "2026-02-02T10:00:00Z",
         "content": "<USER_REQUEST>\nrun tests\n</USER_REQUEST>\n<ADDITIONAL_METADATA>extra</ADDITIONAL_METADATA>"},
        {"type": "PLANNER_RESPONSE", "model": "gemini", "thinking": "agy private reasoning",
         "input_tokens": 10, "cache_read_tokens": 100, "output_tokens": 5,
         "tool_calls": [{"name": "run_command", "args": {"CommandLine": "make test"}}]},
        {"type": "GENERIC", "status": "DONE", "exit_code": 0, "content": "ok AKIAIOSFODNN7EXAMPLE"},
        {"type": "PLANNER_RESPONSE", "content": "Done."},
    ])


if __name__ == "__main__":
    main()
