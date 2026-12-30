# Agent guide for Superior (`sup` and `sup-mcp`)

Read this file when you install, configure, or use `sup` in an AI coding harness.

## 1. Install `sup`

Prebuilt zero-dependency binaries (`sup` and `sup-mcp`) ship for Linux (`x86_64`, `arm64`) and Apple Silicon macOS (`arm64`). Windows is not supported.

- npm / bun (zero compiler, zero install scripts):
  ```sh
  npm install -g @neurovariant/sup
  # or run via npx without installing:
  npx -y @neurovariant/sup mcp --allow-any
  ```
- Quick install (macOS or Linux):
  ```sh
  curl -fsSL https://github.com/neurovariant/Superior/releases/latest/download/install.sh | sh
  ```
- Homebrew (installs `sup`, `sup-mcp`, and `supd`):
  ```sh
  brew install neurovariant/sup/sup
  ```
- Build CLI and MCP server from source with zero third-party dependencies:
  ```sh
  cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DSUP_BUILD_DAEMON=OFF
  cmake --build build --target sup sup-mcp -j4
  ```

Verify the install:

```sh
sup --version
sup mcp --version
```

Homebrew builds with `sup-setup` automatically index single-directory Git searches. Use `sup --explain Pattern .` to inspect cache use. To start an agent with compatible `rg` commands routed through Superior, run `sup-setup -- codex` (or replace `codex` with the desired agent). The user can opt in to persistent zsh routing with `sup-setup --zsh`. Avoid adding a blanket `alias rg=sup`, which breaks stdin and ripgrep-specific output formats.

## 2. Register `sup mcp` in your harness

Always choose the narrowest sandbox that fits the user's request:
- One repository (safest default): `["mcp", "/abs/path/to/repo"]` or `["mcp"]` (locks to current working directory).
- Multiple repositories: `["mcp", "/abs/path/repoA", "/abs/path/repoB"]`.
- Any readable local repository (only when the user asks for one global config): `["mcp", "--allow-any"]`.
- For user-level global configs, pass `--allow-any` or explicit paths because some harnesses start MCP servers outside your repository directory.

### Claude Code
```sh
claude mcp add superior -- sup mcp --allow-any
```

### Codex CLI
```sh
codex mcp add superior -- sup mcp --allow-any
```

### Gemini CLI
```sh
gemini mcp add -s user superior sup mcp --allow-any
```

### OpenCode
```sh
opencode mcp add --global superior -- sup mcp --allow-any
```

### Cursor, Antigravity, Windsurf, Claude Desktop, VS Code, Cline, Zed, or generic `mcpServers` JSON config
```json
{
  "mcpServers": {
    "superior": {
      "command": "sup",
      "args": ["mcp", "--allow-any"]
    }
  }
}
```

Or zero-install via `npx` (when `sup` is not pre-installed):
```json
{
  "mcpServers": {
    "superior": {
      "command": "npx",
      "args": ["-y", "@neurovariant/sup", "mcp", "--allow-any"]
    }
  }
}
```

See [integrations/README.md](integrations/README.md) for copy-paste search guidance ([AGENT_SEARCH_GUIDANCE.md](integrations/guidance/AGENT_SEARCH_GUIDANCE.md)), per-harness templates ([harness_configs.json](integrations/configs/harness_configs.json)), and the optional non-blocking Claude Code `PreToolUse` hint hook.

## 3. Pick the right tool every time

| Situation | Tool to call | Why |
|---|---|---|
| Search for 2 to 25 symbols, callers, or strings | `sup_search_batch` | Runs all queries in one round-trip against warm snapshots. Accepts plain strings or objects, `workspace`/`cwd`, and shared batch defaults (`path`, `glob`, `type`, `output_mode`, `regex`, `word`, `include_hidden`). |
| Search for 1 pattern in a repository | `sup_search` | Supports `output_mode` (`"content"`, `"files_with_matches"`, `"count"`), 29 language `type` aliases, `include_hidden`, `top_files`, and pagination. |
| List or find files by directory, glob, or type | `sup_files` | Faster than shell `find` or `ls` and applies all ignore files automatically. |
| Inspect index state, `allowed_roots`, or force rebuild | `sup_index_status` | Read-only unless `rebuild: true`. Never call this before normal searches. |
| Shell search when MCP is not connected | `sup --json ...` or `sup -t ts -n "a\|b" ...` | Regex-by-default (`-F` for literal), `-S` smart-case, `-t` type filters, `-.` hidden files, ignore-aware, with `--max-matches` and `--max-line-chars` caps. |

## 4. Rules that avoid wasted turns

1. **Batch related lookups.** If you need a definition, its callers, and its tests, send all 3 in one `sup_search_batch` call instead of 3 `sup_search` calls.
2. **Use `output_mode: "files_with_matches"` or `"count"` during discovery.** Fetch full matched lines (`output_mode: "content"`) only after narrowing down target files.
3. **Do not warm up manually.** `sup_search` and `sup_search_batch` build snapshots on first query and verify file freshness (`mtime`, `ctime`, size, inode) on every query with zero staleness.
4. **Use `word: true` for short identifiers.** Searching `id` or `get` without `word: true` creates noise.
5. **Narrow large results before paginating.** Read `top_files` first, then pass `path`, `type`, or `glob` (for example `"*.cpp"` or `"!tests/**"`) instead of paging through hundreds of hits.
6. **Use `context_lines` sparingly.** Keep `context_lines: 0` during discovery and set `context_lines: 2` or `3` once you know the target files.
7. **Keep `mode: "auto"`.** Use `include_hidden: true` for dotfiles (while still respecting `.gitignore`), and `include_ignored: true` only when you explicitly need gitignored files.
