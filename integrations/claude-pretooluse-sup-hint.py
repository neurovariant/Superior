#!/usr/bin/env python3
"""Optional, non-blocking Claude Code PreToolUse guidance hook for Superior (`sup-mcp`).

This script is a guidance hook, not a native replacement of Claude Code's built-in Grep/Glob:
- Never blocks, denies, or modifies any tool call (always exits 0).
- Stays silent for non-Grep tools and for Grep calls using features that Superior v0.4.0 does
  not support (multiline patterns, -o/-v/-L, atomic groups, unsupported inline flags or Unicode
  scripts, lookarounds/backreferences, unrecognized type filters, or dotfile globs/paths).
- Emits a concise `additionalContext` hint to batch remaining independent lookups with
  `sup_search_batch` only when >= 2 sup-eligible Grep calls occur within 15 seconds in the same
  session.
"""

from __future__ import annotations

import json
import os
import re
import sys
import tempfile
import time
from pathlib import Path

# Language types supported by Superior v0.4.0 (packages/sup/src/fast/path_filter.cpp).
SUPPORTED_TYPES = frozenset({
    "ts",
    "js",
    "py",
    "python",
    "cpp",
    "c",
    "rust",
    "rs",
    "go",
    "java",
    "kt",
    "kotlin",
    "swift",
    "rb",
    "ruby",
    "php",
    "sh",
    "md",
    "markdown",
    "json",
    "yaml",
    "toml",
    "html",
    "css",
    "sql",
    "xml",
    "zig",
    "cmake",
    "proto",
})

# Unicode general-category names supported by Superior v0.4.0 (packages/sup/src/fast/fast_regex.cpp).
SUPPORTED_UNICODE_PROPS = frozenset({
    "L",
    "Letter",
    "Lu",
    "Uppercase_Letter",
    "Ll",
    "Lowercase_Letter",
    "N",
    "Nd",
    "Number",
    "Decimal_Number",
    "P",
    "Punctuation",
    "S",
    "Symbol",
    "Z",
    "Separator",
    "ASCII",
})

# Regex constructs that Superior v0.4.0 default regex mode does not accept (or that require pcre=true):
# - Any `(?...` group other than `(?:...)`, `(?P<name>...)`, `(?<name>...)`, or `(?[ims-]+[:)])`.
# - Backreferences `\1`..`\9` (require `pcre=true`).
UNSUPPORTED_REGEX_RE = re.compile(
    r"(?<!\\)\(\?(?!:|P<[A-Za-z_]|<[A-Za-z_]|-*[ims][ims-]*[:)])"
    r"|(?<!\\)\\[1-9]"
)
UNICODE_PROP_RE = re.compile(r"(?<!\\)\\[pP](?:\{([^}]*)\}|([A-Za-z]))?")
DOTFILE_SEGMENT_RE = re.compile(r"(^|/)\.(?!(/|$|\.(/|$)))")

WINDOW_SECONDS = 15.0
MIN_SEQUENTIAL_CALLS = 2


def has_unsupported_unicode_property(pattern: str) -> bool:
    for match in UNICODE_PROP_RE.finditer(pattern):
        prop = match.group(1) if match.group(1) is not None else match.group(2)
        if prop is None or prop not in SUPPORTED_UNICODE_PROPS:
            return True
    return False


def is_sup_eligible_grep(tool_input: dict) -> bool:
    pattern = str(tool_input.get("pattern") or "")
    if not pattern or "\n" in pattern:
        return False
    if (
        tool_input.get("multiline")
        or tool_input.get("-o")
        or tool_input.get("-v")
        or tool_input.get("-L")
    ):
        return False

    file_type = tool_input.get("type")
    if file_type is not None and str(file_type).strip():
        if str(file_type).strip().lower() not in SUPPORTED_TYPES:
            return False

    normalized_pattern = pattern.replace("\\\\", "")
    if UNSUPPORTED_REGEX_RE.search(normalized_pattern) or has_unsupported_unicode_property(normalized_pattern):
        return False

    # Stay conservative on hidden dotfile globs/paths because sup_search defaults to
    # include_hidden=false unless explicitly requested.
    glob = str(tool_input.get("glob") or "")
    if glob and DOTFILE_SEGMENT_RE.search(glob):
        return False
    search_path = str(tool_input.get("path") or "")
    if search_path and DOTFILE_SEGMENT_RE.search(search_path):
        return False

    return True


def _default_state_dir() -> Path:
    base = Path(tempfile.gettempdir())
    uid = os.getuid() if hasattr(os, "getuid") else 0
    user_dir = base / f"superior-claude-hint-{uid}"
    try:
        user_dir.mkdir(mode=0o700, parents=True, exist_ok=True)
        return user_dir
    except Exception:
        return base


def record_and_count(session_id: str, now: float, state_dir: Path) -> int:
    safe_id = re.sub(r"[^A-Za-z0-9_.-]", "_", session_id or "default")[:80]
    state_file = state_dir / f"claude_sup_hint_{safe_id}.json"
    timestamps: list[float] = []
    try:
        if state_file.exists():
            data = json.loads(state_file.read_text(encoding="utf-8"))
            if isinstance(data, list):
                timestamps = [
                    float(t)
                    for t in data
                    if 0.0 <= (now - float(t)) <= WINDOW_SECONDS
                ]
    except Exception:
        timestamps = []
    timestamps.append(now)
    try:
        state_file.write_text(json.dumps(timestamps[-10:]), encoding="utf-8")
    except Exception:
        pass
    return len(timestamps)


def process_hook_event(
    payload: dict,
    state_dir: Path | None = None,
    now: float | None = None,
) -> dict | None:
    if not isinstance(payload, dict):
        return None
    if payload.get("tool_name") != "Grep":
        return None
    tool_input = payload.get("tool_input") or {}
    if not isinstance(tool_input, dict) or not is_sup_eligible_grep(tool_input):
        return None

    now_ts = time.time() if now is None else now
    sdir = state_dir if state_dir is not None else _default_state_dir()
    count = record_and_count(str(payload.get("session_id") or "default"), now_ts, sdir)
    if count < MIN_SEQUENTIAL_CALLS:
        return None

    return {
        "hookSpecificOutput": {
            "hookEventName": "PreToolUse",
            "additionalContext": (
                "Hint: You have issued multiple sequential Grep calls. If you have 2 to 25 more "
                "independent symbol or string searches, batch them in one `sup_search_batch` MCP "
                "call (supports `type`, `output_mode`, and `include_hidden`) to avoid extra "
                "round-trips. Keep using built-in `Grep` for multiline regex, `-o`, `-v`, atomic "
                "groups, unsupported Unicode scripts, or unrecognized `type` filters."
            ),
        }
    }


def main() -> int:
    try:
        raw = sys.stdin.read().strip()
        if not raw:
            return 0
        payload = json.loads(raw)
        out = process_hook_event(payload)
        if out is not None:
            sys.stdout.write(json.dumps(out) + "\n")
    except Exception:
        # Never block or fail a tool call.
        return 0
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
