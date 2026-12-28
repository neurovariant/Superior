# Agent guide for Superior (`sup` and `sup-mcp`)

Read this file when you install, configure, or use `sup` in an AI coding harness.

## 1. Install `sup`

Prebuilt zero-dependency binaries (`sup` and `sup-mcp`) ship for Linux (`x86_64`, `arm64`) and Apple Silicon macOS (`arm64`). Windows is not supported.

- Quick install (macOS or Linux):
  ```sh
  curl -fsSL https://github.com/neurovariant/Superior/releases/latest/download/install.sh | sh
  ```
- Homebrew (installs `sup`, `sup-mcp`, and `supd`):
  ```sh
  brew tap neurovariant/sup && brew install sup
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

### Cursor, Antigravity, Windsurf, or generic `mcpServers` JSON config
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

## 3. Pick the right tool every time

| Situation | Tool to call | Why |
|---|---|---|
| Search for 2 to 25 symbols, callers, or strings | `sup_search_batch` | Runs all queries in one round-trip against warm snapshots. Pass `workspace` (or `cwd`) to target another worktree or repo. |
| Search for 1 pattern in a repository | `sup_search` | Returns grouped-by-file JSON (`files: [{path, count, matches}]`) and `top_files`. Pass `workspace` (or `cwd`) to switch repos. |
| List or find files by directory or glob | `sup_files` | Faster than shell `find` or `ls` and applies all ignore files automatically. |
| Inspect index state, `allowed_roots`, or force rebuild | `sup_index_status` | Read-only unless `rebuild: true`. Never call this before normal searches. |
| Shell search when MCP is not connected | `sup --json ...` or `sup -n "a\|b" ...` | Regex-by-default (use `-F` for literal), ignore-aware, with `--max-matches` and `--max-line-chars` caps. |

## 4. Rules that avoid wasted turns

1. **Batch related lookups.** If you need a definition, its callers, and its tests, send all 3 in one `sup_search_batch` call instead of 3 `sup_search` calls.
2. **Do not warm up manually.** `sup_search` and `sup_search_batch` build snapshots on first query and patch edits, creations, and deletions incrementally.
3. **Use `word: true` for short identifiers.** Searching `id` or `get` without `word: true` creates noise.
4. **Narrow large results before paginating.** Read `top_files` first, then pass `path` or `glob` (for example `"*.cpp"` or `"!tests/**"`) instead of paging through hundreds of hits.
5. **Use `context_lines` sparingly.** Keep `context_lines: 0` during discovery and set `context_lines: 2` or `3` once you know the target files.
6. **Keep `mode: "auto"`.** Only set `include_ignored: true` when you explicitly need hidden or gitignored files.
