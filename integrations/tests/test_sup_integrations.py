#!/usr/bin/env python3
"""Standalone verification tests for Superior's integrations directory:
- Optional non-blocking Claude Code PreToolUse guidance hook
- Harness configuration templates
- Integration and MCP search guidance documentation
"""

from __future__ import annotations

import importlib.util
import json
import os
import re
import stat
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

INTEGRATIONS_DIR = Path(__file__).resolve().parent.parent
REPO_ROOT = INTEGRATIONS_DIR.parent
HOOK_PATH = INTEGRATIONS_DIR / "claude-pretooluse-sup-hint.py"
CONFIGS_PATH = INTEGRATIONS_DIR / "configs" / "harness_configs.json"
GUIDANCE_PATH = INTEGRATIONS_DIR / "guidance" / "AGENT_SEARCH_GUIDANCE.md"
README_PATH = INTEGRATIONS_DIR / "README.md"

spec = importlib.util.spec_from_file_location("superior_claude_sup_hint", HOOK_PATH)
assert spec and spec.loader
hook_mod = importlib.util.module_from_spec(spec)
spec.loader.exec_module(hook_mod)


class TestClaudePreToolUseHint(unittest.TestCase):
    def test_single_grep_is_silent_and_second_emits_nonblocking_hint(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            sdir = Path(td)
            first = hook_mod.process_hook_event(
                {"session_id": "s1", "tool_name": "Grep", "tool_input": {"pattern": "WorkspaceManager"}},
                state_dir=sdir,
                now=1000.0,
            )
            self.assertIsNone(first)

            second = hook_mod.process_hook_event(
                {"session_id": "s1", "tool_name": "Grep", "tool_input": {"pattern": "FreshnessState"}},
                state_dir=sdir,
                now=1003.0,
            )
            self.assertIsNotNone(second)
            assert second is not None
            hso = second["hookSpecificOutput"]
            self.assertEqual(hso["hookEventName"], "PreToolUse")
            self.assertIn("sup_search_batch", hso["additionalContext"])
            # Must never emit blocking, denial, or input-mutation fields.
            self.assertNotIn("permissionDecision", hso)
            self.assertNotIn("decision", hso)
            self.assertNotIn("updatedInput", hso)

    def test_window_expiry_session_isolation_and_non_grep_tools(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            sdir = Path(td)
            # Non-Grep tools stay silent and do not affect the counter.
            for tool in ("Read", "Edit", "Write", "Glob", "Bash", "mcp__superior__sup_search"):
                res = hook_mod.process_hook_event(
                    {"session_id": "iso", "tool_name": tool, "tool_input": {"pattern": "foo"}},
                    state_dir=sdir,
                    now=1000.0,
                )
                self.assertIsNone(res)

            # First Grep in session A is silent.
            self.assertIsNone(
                hook_mod.process_hook_event(
                    {"session_id": "sess-a", "tool_name": "Grep", "tool_input": {"pattern": "Alpha"}},
                    state_dir=sdir,
                    now=1000.0,
                )
            )
            # First Grep in session B is also silent (sessions are isolated).
            self.assertIsNone(
                hook_mod.process_hook_event(
                    {"session_id": "sess-b", "tool_name": "Grep", "tool_input": {"pattern": "Beta"}},
                    state_dir=sdir,
                    now=1001.0,
                )
            )
            # Second Grep in session A after window expiry (>15s) is silent again.
            self.assertIsNone(
                hook_mod.process_hook_event(
                    {"session_id": "sess-a", "tool_name": "Grep", "tool_input": {"pattern": "Gamma"}},
                    state_dir=sdir,
                    now=1020.0,
                )
            )
            # Third Grep in session A within 15s of the second emits hint.
            out = hook_mod.process_hook_event(
                {"session_id": "sess-a", "tool_name": "Grep", "tool_input": {"pattern": "Delta"}},
                state_dir=sdir,
                now=1025.0,
            )
            self.assertIsNotNone(out)

    def test_v040_eligible_grep_inputs_are_accepted(self) -> None:
        eligible_inputs = [
            {"pattern": "WorkspaceManager"},
            {"pattern": "foo", "type": "py"},
            {"pattern": "foo", "type": "TS"},
            {"pattern": "foo", "type": "cpp", "output_mode": "files_with_matches"},
            {"pattern": "(?i)alphaneedle"},
            {"pattern": "(?-i)CaseSensitive"},
            {"pattern": "(?im:foo|bar)"},
            {"pattern": "(?s)start.*end"},
            {"pattern": "(?P<name>foo)"},
            {"pattern": "(?<name>foo)"},
            {"pattern": r"\p{L}+"},
            {"pattern": r"\p{Letter}+"},
            {"pattern": r"\p{Nd}+"},
            {"pattern": r"\p{Punctuation}"},
            {"pattern": r"\P{ASCII}"},
            {"pattern": r"\pL+"},
            {"pattern": r"\x41\u{00e9}"},
            {"pattern": r"\Aheader\z"},
            {"pattern": "café", "-i": True},
            {"pattern": r"\\p{Han}"},  # escaped literal backslash, not a Unicode property escape
            {"pattern": r"\(?>not_atomic\)"},  # escaped literal paren
            {"pattern": "foo", "path": "./src"},
            {"pattern": "foo", "path": "../sibling/src"},
            {"pattern": "foo", "glob": "*.ts"},
        ]
        for inp in eligible_inputs:
            self.assertTrue(
                hook_mod.is_sup_eligible_grep(inp),
                f"Expected v0.4.0-eligible Grep input to be accepted: {inp}",
            )

    def test_sup_incompatible_grep_calls_stay_silent_and_do_not_count(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            sdir = Path(td)
            incompatible_inputs = [
                {"pattern": ""},
                {"pattern": "line1\nline2"},
                {"pattern": "foo", "multiline": True},
                {"pattern": "foo", "-o": True},
                {"pattern": "foo", "-v": True},
                {"pattern": "foo", "-L": True},
                {"pattern": "foo", "type": "haskell"},
                {"pattern": "foo", "type": "dockerfile"},
                {"pattern": "(?>atomic)"},
                {"pattern": "(?x)free spacing"},
                {"pattern": "(?u)unicode"},
                {"pattern": "(?U)ungreedy"},
                {"pattern": "(?ix:mixed)"},
                {"pattern": "(?-)empty_flag"},
                {"pattern": "(?#comment)foo"},
                {"pattern": "(?=lookahead)foo"},
                {"pattern": "(?!neg_lookahead)foo"},
                {"pattern": "(?<=lookbehind)foo"},
                {"pattern": "(?<!neg_lookbehind)foo"},
                {"pattern": r"(foo)\1"},
                {"pattern": r"\p{Han}+"},
                {"pattern": r"\p{Greek}+"},
                {"pattern": r"\p{Punct}+"},  # Superior v0.4.0 uses Punctuation, not Punct
                {"pattern": r"\pC"},
                {"pattern": r"\p{unclosed"},
                {"pattern": r"\\\p{Han}+"},  # escaped backslash followed by real \p{Han}
                {"pattern": "SECRET", "glob": ".env*"},
                {"pattern": "workflow", "glob": ".github/**"},
                {"pattern": "secret", "glob": "config/.hidden*"},
                {"pattern": "workflow", "path": ".github/workflows"},
                {"pattern": "secret", "path": "src/.hidden"},
            ]
            for idx, inp in enumerate(incompatible_inputs):
                res = hook_mod.process_hook_event(
                    {"session_id": "s_incompat", "tool_name": "Grep", "tool_input": inp},
                    state_dir=sdir,
                    now=2000.0 + idx * 0.1,
                )
                self.assertIsNone(res, f"Expected silence for incompatible Grep input {inp}")

            # Incompatible calls must not have populated the counter, so the first eligible
            # call afterward must still be silent.
            first_eligible = hook_mod.process_hook_event(
                {"session_id": "s_incompat", "tool_name": "Grep", "tool_input": {"pattern": "Alpha"}},
                state_dir=sdir,
                now=2005.0,
            )
            self.assertIsNone(first_eligible)

    def test_cli_stdin_invocation_and_error_resilience(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            env = {**os.environ, "TMPDIR": td}

            # Empty stdin -> exit 0, silent
            p_empty = subprocess.run(
                [sys.executable, str(HOOK_PATH)],
                input="",
                capture_output=True,
                text=True,
                env=env,
                check=False,
            )
            self.assertEqual(p_empty.returncode, 0)
            self.assertEqual(p_empty.stdout.strip(), "")

            # Malformed JSON -> exit 0, silent
            p_bad = subprocess.run(
                [sys.executable, str(HOOK_PATH)],
                input="{not valid json",
                capture_output=True,
                text=True,
                env=env,
                check=False,
            )
            self.assertEqual(p_bad.returncode, 0)
            self.assertEqual(p_bad.stdout.strip(), "")

            # Non-Grep tool -> exit 0, silent
            p_read = subprocess.run(
                [sys.executable, str(HOOK_PATH)],
                input=json.dumps({"session_id": "cli1", "tool_name": "Read", "tool_input": {"file_path": "a.py"}}),
                capture_output=True,
                text=True,
                env=env,
                check=False,
            )
            self.assertEqual(p_read.returncode, 0)
            self.assertEqual(p_read.stdout.strip(), "")

            # 1st eligible Grep -> exit 0, silent
            p_g1 = subprocess.run(
                [sys.executable, str(HOOK_PATH)],
                input=json.dumps({"session_id": "cli2", "tool_name": "Grep", "tool_input": {"pattern": "Foo", "type": "cpp"}}),
                capture_output=True,
                text=True,
                env=env,
                check=False,
            )
            self.assertEqual(p_g1.returncode, 0)
            self.assertEqual(p_g1.stdout.strip(), "")

            # 2nd eligible Grep in same session -> exit 0, non-blocking hint JSON
            p_g2 = subprocess.run(
                [sys.executable, str(HOOK_PATH)],
                input=json.dumps({"session_id": "cli2", "tool_name": "Grep", "tool_input": {"pattern": "Bar", "type": "ts"}}),
                capture_output=True,
                text=True,
                env=env,
                check=False,
            )
            self.assertEqual(p_g2.returncode, 0)
            parsed = json.loads(p_g2.stdout)
            hso = parsed["hookSpecificOutput"]
            self.assertEqual(hso["hookEventName"], "PreToolUse")
            self.assertIn("sup_search_batch", hso["additionalContext"])
            self.assertNotIn("permissionDecision", hso)

            # Direct executable invocation (verifies shebang + chmod +x)
            p_direct = subprocess.run(
                [str(HOOK_PATH)],
                input=json.dumps({"session_id": "cli2", "tool_name": "Grep", "tool_input": {"pattern": "Baz"}}),
                capture_output=True,
                text=True,
                env=env,
                check=False,
            )
            self.assertEqual(p_direct.returncode, 0)
            parsed_direct = json.loads(p_direct.stdout)
            self.assertEqual(parsed_direct["hookSpecificOutput"]["hookEventName"], "PreToolUse")

    def test_hook_tables_match_cpp_sources_when_present(self) -> None:
        path_filter_cpp = REPO_ROOT / "packages" / "sup" / "src" / "fast" / "path_filter.cpp"
        fast_regex_cpp = REPO_ROOT / "packages" / "sup" / "src" / "fast" / "fast_regex.cpp"
        if path_filter_cpp.exists():
            src = path_filter_cpp.read_text(encoding="utf-8")
            m = re.search(r"static const TypeDef kTypes\[\]\s*=\s*\{(.*?)\};", src, re.S)
            if m:
                cpp_types = set(re.findall(r'\{"([a-z0-9_]+)"\s*,\s*\{', m.group(1)))
                self.assertEqual(
                    set(hook_mod.SUPPORTED_TYPES),
                    cpp_types,
                    "SUPPORTED_TYPES in hook drifted from path_filter.cpp kTypes[]",
                )

        if fast_regex_cpp.exists():
            src = fast_regex_cpp.read_text(encoding="utf-8")
            m = re.search(r"void add_unicode_property\(.*?\n  \}", src, re.S)
            if m:
                cpp_props = set(re.findall(r'prop == "([^"]+)"', m.group(0)))
                self.assertEqual(
                    set(hook_mod.SUPPORTED_UNICODE_PROPS),
                    cpp_props,
                    "SUPPORTED_UNICODE_PROPS in hook drifted from fast_regex.cpp add_unicode_property()",
                )


class TestIntegrationsConfigsAndDocs(unittest.TestCase):
    def test_hook_file_is_executable_python3_script(self) -> None:
        first_line = HOOK_PATH.read_text(encoding="utf-8").splitlines()[0]
        self.assertEqual(first_line, "#!/usr/bin/env python3")
        mode = HOOK_PATH.stat().st_mode
        self.assertTrue(bool(mode & stat.S_IXUSR), "Hook script must have user execute permission")

    def test_harness_configs_json_valid_and_free_of_splm_leaks(self) -> None:
        raw = CONFIGS_PATH.read_text(encoding="utf-8")
        data = json.loads(raw)
        self.assertEqual(data["target_sup_version"], "0.4.0")
        self.assertIn("--allow-any", data["sandbox_default_note"])

        harnesses = data["harnesses"]
        for expected in (
            "claude_code",
            "codex",
            "gemini_cli",
            "opencode",
            "antigravity",
            "grok",
            "hermes_agent",
            "cursor",
            "windsurf",
            "github_copilot",
            "kiro",
            "fx",
        ):
            self.assertIn(expected, harnesses)

        for unverified in ("cursor", "windsurf", "github_copilot", "kiro", "fx"):
            self.assertFalse(harnesses[unverified]["verified_on_host"])

        # Validate Claude Code hook config shape.
        hook_cfg = harnesses["claude_code"]["optional_pretooluse_hook"]
        pre = hook_cfg["hooks"]["PreToolUse"]
        self.assertEqual(pre[0]["matcher"], "Grep")
        cmd = pre[0]["hooks"][0]["command"]
        self.assertIn("claude-pretooluse-sup-hint.py", cmd)
        self.assertGreater(pre[0]["hooks"][0]["timeout"], 0)

        # Ensure no SPLM-only or host-specific personal paths leaked into Superior.
        for forbidden in ("/splm/", "/Users/", "pi-sup-extension.mjs", "opencode-sup-plugin.mjs", "t3_gap"):
            self.assertNotIn(forbidden, raw)

    def test_docs_exist_have_valid_links_and_accurate_v040_guidance(self) -> None:
        for doc in (README_PATH, GUIDANCE_PATH):
            self.assertTrue(doc.exists(), f"Missing doc: {doc}")
            text = doc.read_text(encoding="utf-8")
            self.assertGreater(len(text.strip()), 100)
            for forbidden in ("/splm/", "/Users/", "pi-sup-extension.mjs", "opencode-sup-plugin.mjs"):
                self.assertNotIn(forbidden, text, f"Forbidden stale reference {forbidden!r} in {doc}")

            # Verify every relative Markdown link resolves to an existing file.
            for label, target in re.findall(r"\[([^\]]+)\]\(([^)]+)\)", text):
                if target.startswith(("http://", "https://", "#")):
                    continue
                target_path = (doc.parent / target.split("#", 1)[0]).resolve()
                self.assertTrue(
                    target_path.exists(),
                    f"Broken link [{label}]({target}) in {doc} (resolved to {target_path})",
                )

        guidance = GUIDANCE_PATH.read_text(encoding="utf-8")
        for tool_name in ("sup_search_batch", "sup_search", "sup_files", "sup_index_status"):
            self.assertIn(tool_name, guidance)
        for v034_feature in ("output_mode", "include_hidden", "type"):
            self.assertIn(v034_feature, guidance)
        for fallback in ("Multiline", "-v", "-o", "Remote SSH"):
            self.assertIn(fallback, guidance)

        # Verify all JSON code blocks in README.md parse cleanly.
        readme = README_PATH.read_text(encoding="utf-8")
        json_blocks = re.findall(r"```json\n(.*?)\n```", readme, re.S)
        self.assertGreaterEqual(len(json_blocks), 1, "Expected Claude hook JSON snippet in integrations/README.md")
        for block in json_blocks:
            parsed = json.loads(block)
            self.assertIsInstance(parsed, dict)


if __name__ == "__main__":
    unittest.main()
