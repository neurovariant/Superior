# Agent integrations for Superior (`sup` / `sup-mcp`)

This directory contains optional MCP guidance, sandbox-first harness config templates, and a non-blocking Claude Code `PreToolUse` hint hook for Superior v0.4.0.

## Files

| Path | Purpose |
|---|---|
| [guidance/AGENT_SEARCH_GUIDANCE.md](guidance/AGENT_SEARCH_GUIDANCE.md) | Copy-paste search guidance for `AGENTS.md`, `CLAUDE.md`, or harness system-prompt appendices. |
| [claude-pretooluse-sup-hint.py](claude-pretooluse-sup-hint.py) | Optional, strictly non-blocking Claude Code `PreToolUse` hook that hints to batch sequential `Grep` calls with `sup_search_batch`. |
| [configs/harness_configs.json](configs/harness_configs.json) | Sandbox-first MCP registration snippets for coding-agent harnesses (with `verified_on_host` markers). |
| [tests/test_sup_integrations.py](tests/test_sup_integrations.py) | Standalone Python `unittest` suite verifying the hook, config templates, and documentation. |

## Sandbox defaults

Prefer explicit repository roots (`sup mcp /abs/path/to/repo`) over `--allow-any`. Use `--allow-any` only in global user-level configs that must span arbitrary workspaces.

If a harness launches MCP servers without your interactive `PATH`, replace `sup` with its full binary path (for example `/opt/homebrew/bin/sup` or `~/.local/bin/sup`), or use `npx -y @neurovariant/sup mcp ...`.

## Optional Claude Code `PreToolUse` hint hook

[claude-pretooluse-sup-hint.py](claude-pretooluse-sup-hint.py) is an opt-in guidance hook. It does not replace Claude Code's built-in `Grep` or `Glob` tools:

- Always exits `0` and never emits `permissionDecision`, `decision`, or modified tool inputs.
- Ignores non-`Grep` tools and stays silent on `Grep` calls that use features Superior v0.4.0 does not handle in default mode (multiline regex, `-o`, `-v`, `-L`, atomic groups, `(?x)`/`(?u)`/`(?U)`, unsupported Unicode script escapes, lookarounds or backreferences, unrecognized `type` filters, or hidden dotfile globs and paths).
- Emits a single `additionalContext` hint suggesting `sup_search_batch` only after 2 or more eligible `Grep` calls occur within 15 seconds in the same session.

Add this entry to `~/.claude/settings.json` or `.claude/settings.json` (replace `/abs/path/to/Superior` with your clone path):

```json
{
  "hooks": {
    "PreToolUse": [
      {
        "matcher": "Grep",
        "hooks": [
          {
            "type": "command",
            "command": "python3 /abs/path/to/Superior/integrations/claude-pretooluse-sup-hint.py",
            "timeout": 2
          }
        ]
      }
    ]
  }
}
```

## Standalone verification

Run the zero-dependency test suite from the repository root:

```sh
python3 -m unittest integrations/tests/test_sup_integrations.py -v
```
