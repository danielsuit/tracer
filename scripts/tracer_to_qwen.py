#!/usr/bin/env python3
"""Convert tracer exports to Qwen/OpenAI-style chat training JSONL.

The tracer schema is analysis-oriented: assistant reasoning lives in `thinking`
and tool activity lives in `tool_uses` on the assistant message. Most chat
training templates, including qwen3-coder-raw.jinja, expect `reasoning_content`,
assistant `tool_calls`, and separate `tool` response messages.
"""

from __future__ import annotations

import argparse
import glob
import json
import os
import sys
from typing import Any, Iterable


def as_text(value: Any) -> str:
    """Render a tracer field as string content for chat templates."""
    if value is None:
        return ""
    if isinstance(value, str):
        return value
    return json.dumps(value, ensure_ascii=False, separators=(",", ":"))


def tool_output_text(output: Any) -> str:
    if isinstance(output, dict) and set(output) == {"text"}:
        return as_text(output.get("text"))
    return as_text(output)


def tool_call_id(session_id: str, message_index: int, tool_index: int, tool: dict[str, Any]) -> str:
    raw = (
        tool.get("id")
        or tool.get("tool_call_id")
        or tool.get("call_id")
        or tool.get("_call_id")
        or f"{session_id}_{message_index}_{tool_index}"
    )
    safe = "".join(c if c.isalnum() or c in "_-" else "_" for c in str(raw))
    return safe if safe.startswith("call_") else f"call_{safe}"


def convert_message(session_id: str, message_index: int, msg: dict[str, Any]) -> list[dict[str, Any]]:
    role = msg.get("role", "assistant")
    content = as_text(msg.get("content"))
    thinking = msg.get("thinking")
    tool_uses = msg.get("tool_uses") or []

    if not tool_uses:
        out: dict[str, Any] = {"role": role, "content": content}
        if role == "assistant" and thinking is not None:
            out["reasoning_content"] = as_text(thinking)
        return [out]

    assistant: dict[str, Any] = {
        "role": "assistant",
        "content": content,
        "tool_calls": [],
    }
    if thinking is not None:
        assistant["reasoning_content"] = as_text(thinking)

    tool_messages: list[dict[str, Any]] = []
    for tool_index, tool in enumerate(tool_uses):
        if not isinstance(tool, dict):
            continue

        call_id = tool_call_id(session_id, message_index, tool_index, tool)
        assistant["tool_calls"].append(
            {
                "id": call_id,
                "type": "function",
                "function": {
                    "name": str(tool.get("tool") or tool.get("name") or "unknown_tool"),
                    "arguments": as_text(tool.get("input", {})),
                },
            }
        )
        tool_messages.append(
            {
                "role": "tool",
                "tool_call_id": call_id,
                "content": tool_output_text(tool.get("output")),
            }
        )

    return [assistant, *tool_messages]


def convert_session(session: dict[str, Any]) -> dict[str, Any]:
    session_id = str(session.get("session_id") or "session")
    messages: list[dict[str, Any]] = []
    for message_index, msg in enumerate(session.get("messages") or []):
        if isinstance(msg, dict):
            messages.extend(convert_message(session_id, message_index, msg))

    return {
        "session_id": session.get("session_id"),
        "source": session.get("source"),
        "project": session.get("project"),
        "model": session.get("model"),
        "messages": messages,
    }


def iter_session_files(paths: Iterable[str]) -> list[str]:
    files: list[str] = []
    for path in paths:
        if os.path.isdir(path):
            direct = os.path.join(path, "sessions.jsonl")
            if os.path.exists(direct):
                files.append(direct)
            files.extend(glob.glob(os.path.join(path, "*", "sessions.jsonl")))
        else:
            files.append(path)
    return sorted(dict.fromkeys(files))


def convert_files(paths: Iterable[str], out_path: str) -> tuple[int, int]:
    sessions = 0
    messages = 0

    with open(out_path, "w", encoding="utf-8") as out:
        for path in iter_session_files(paths):
            with open(path, encoding="utf-8") as f:
                for line_no, line in enumerate(f, 1):
                    line = line.strip()
                    if not line:
                        continue
                    try:
                        converted = convert_session(json.loads(line))
                    except json.JSONDecodeError as exc:
                        raise SystemExit(f"{path}:{line_no}: invalid JSON: {exc}") from exc

                    sessions += 1
                    messages += len(converted["messages"])
                    out.write(json.dumps(converted, ensure_ascii=False, separators=(",", ":")))
                    out.write("\n")

    return sessions, messages


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(
        description="Convert tracer sessions.jsonl exports to Qwen/OpenAI-style training JSONL."
    )
    parser.add_argument(
        "inputs",
        nargs="+",
        help="A traces/ directory or one or more sessions.jsonl files.",
    )
    parser.add_argument(
        "-o",
        "--out",
        default="qwen-training.jsonl",
        help="Output JSONL path (default: qwen-training.jsonl).",
    )
    args = parser.parse_args(argv)

    sessions, messages = convert_files(args.inputs, args.out)
    print(f"wrote {sessions} sessions, {messages} messages to {args.out}", file=sys.stderr)
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
