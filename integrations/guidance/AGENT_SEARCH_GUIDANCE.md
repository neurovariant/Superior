# Agent search guidance for Superior (`sup` / `sup-mcp`)

Paste this snippet into `AGENTS.md`, `CLAUDE.md`, or a harness system-prompt appendix when the `superior` MCP server is configured. It guides tool selection and does not replace built-in tools.

## When to use Superior MCP (`superior`)

1. **Batch 2 to 25 independent lookups in one call with `sup_search_batch`.**
   Send definitions, callers, tests, and error strings together in one round-trip (as objects or plain pattern strings, with optional batch-level `path`, `glob`, `type`, and `output_mode` defaults). Pass `workspace` (or `cwd`) when searching a worktree or sibling repository.
2. **Use `sup_search` for single literal, regex, glob, or language-type searches.**
   Pick `output_mode: "files_with_matches"` or `"count"` during discovery to save context tokens, and `"content"` (default) when you need matched lines. Filter by `path`, `glob`, or `type` (`ts`, `js`, `py`, `cpp`, `rust`, `go`, `json`, `md`, and 21 other aliases). Pass `include_hidden: true` to include dotfiles while respecting `.gitignore`.
3. **Use `sup_files` for file discovery** by `path`, `glob`, or `type` (with optional `include_hidden: true`).
4. **Do not call `sup_index_status` before searching.**
   Workspaces auto-index on the first search and verify file freshness (`mtime`, `ctime`, size, inode) on every query with zero staleness.

## When to use native `Grep` / `Glob` / `rg` / `fd` instead

Use built-in search or shell `rg` / `fd` whenever you need:
- Multiline regex (`-U` / `--multiline` or a pattern containing `\n`).
- Unsupported regex syntax: atomic groups `(?>...)`, inline flags `(?x)`, `(?u)`, or `(?U)`, Unicode script properties beyond general categories (such as `\p{Han}` or `\p{Greek}`), multi-character Unicode case folds (such as `ß` matching `SS`), or lookarounds and backreferences without `pcre: true`.
- Ripgrep-specific flags: `-v` (invert match), `-o` (only matching substring), `-L` (follow symlinks while walking directories), `--files-without-match`, `-z` (compressed archives), `stdin` piping, or a `-t`/`type` name outside Superior's 29 built-in language types.
- Remote SSH or container workspaces where `sup` is not installed on the remote host.

## Compatibility note for `sup-mcp` 0.3.3 or earlier

If a host still runs `sup-mcp` 0.3.3, also fall back to native `Grep` / `Glob` / `rg` for `type`, `include_hidden`, inline regex flags (`(?i)`), named capture groups, `\p{...}`, non-ASCII `-i`, explicit single-file symlinks, high-frequency alternation regexes on large monorepos, and searches within 250 ms of editing a file in a repository with more than 5,000 files. On Codex CLI with `sup-mcp` 0.3.3, configure `approval_mode = "approve"` per tool until upgrading to 0.4.0 (which advertises MCP `readOnlyHint: true`).
