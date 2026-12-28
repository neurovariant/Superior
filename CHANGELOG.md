# Changelog

All notable changes to `Superior` are documented in this file.

## [0.3.3] - 2026-12-28

### Added
- **Zero-friction lazy MCP schema aliases:** Accepted `query` as a first-class alias for `pattern` in `sup_search` and `sup_search_batch.queries[]`, plain string arrays in `sup_search_batch.queries` (e.g. `["foo", "bar"]`), and `patterns` as an alias for `queries`. Removed `required: ["pattern"]` / `required: ["queries"]` from MCP `inputSchema` (validated server-side) so strict client validators allow aliases on the first call.
- **Unmistakable `sup_index_status` ready signals:** Added `ready_to_search: true`, `auto_indexes_on_first_search: true`, `status: "ready_will_auto_index" | "ready_indexed"`, and an explicit `hint` when unindexed so agents never bail out after seeing `indexed: false`.
- **Richer eager MCP `initialize.instructions`:** Added exact one-line call shapes for `sup_search_batch`, `sup_search`, and `sup_files` (with aliases and the do-not-precheck rule) so lazy-loading MCP harnesses succeed on the first turn without reading schema files.

## [0.3.2] - 2026-12-28

### Added
- **MCP `cwd` alias & strict parameter validation:** `sup_search`, `sup_search_batch` (top-level and per-query), `sup_files`, and `sup_index_status` now accept `cwd` as a first-class alias for `workspace` (supporting multi-worktree agent flows). Unknown parameters now fail loudly with the valid parameter list instead of silently falling back to the default root.
- **Regex-by-default CLI with `-F` / `--fixed-strings`:** `sup` CLI now matches `rg` ergonomics (`sup -n "foo|bar"` works without `-E`), while automatically keeping pure-literal patterns on the zero-overhead NEON/AVX2 SIMD path. Added `-F` / `--fixed-strings` for forced literal search and helpful `-F` hints on invalid auto-regex patterns.
- **Zero-hit MCP regex hint:** Literal MCP searches returning 0 matches for regex-like patterns now return a `hint` suggesting `regex=true`.

### Fixed
- **Actionable `--files ""` & empty-pattern errors + clean `EPIPE` handling:** `sup --files ""` and `sup ""` now exit immediately with code 2 and clear usage hints. Fixed `FdSink` and `list_tree` so broken pipes (`| head` under `SIGPIPE`-ignored agent shells) stop all workers cleanly and exit `0` with no stderr noise.
- **Help documentation:** Documented `-n, --line-number` and `-F, --fixed-strings` in `sup --help`.

## [0.3.1] - 2026-12-28

### Added
- **Opt-in privacy-first telemetry (`sup telemetry`):** Zero-dependency `sup telemetry [status|on|off|reset]` (strictly off by default, respects `DO_NOT_TRACK=1`, `SUP_TELEMETRY=0`, and `CI=true`, detached 1x/24h ping, daily integer `sup-mcp` tool call totals, never collects queries, paths, repo names, or code) plus an open-source Cloudflare Worker + D1 collector in `telemetry/`.
- **All-format download tracking & stats CLI:** Releases now publish `superior-<tag>-src.tar.gz` so Homebrew installs are counted alongside `curl | sh` and tarball downloads; added `scripts/stats.py` to summarize all install formats, GitHub 14-day traffic, and optional telemetry metrics (with `--log` daily JSONL archiving).
- **Agent guide (`AGENTS.md`) & MCP `initialize` instructions:** Added `AGENTS.md` with copy-paste setup commands for Claude Code, Codex, Cursor, Antigravity, and OpenCode, explicit tool-selection guidance, `enum` schema constraints on `mode`, and MCP `initialize.instructions`.

### Changed
- **Minimal Simplified Technical English `README.md`:** Rewrote `README.md` for faster human scanning and clearer AI agent onboarding.

## [0.3.0] - 2026-12-28

### Breaking Changes
- **Unified CLI (`sup`):** Removed standalone `sup aot` / `sup-aot` binary — `sup index` now builds `SPLMIDX2 --snapshot` indexes by default and `sup -I <index>` runs the zero-dependency AOT neural-planned engine directly.
- **Optional Metal GPU benchmark relocated:** Removed `sup gpu` dispatch and moved `sup-metal` to `benchmarks/metal/sup_metal.mm` behind `-DSUP_BUILD_BENCHMARKS=ON`.
- **Safe default MCP sandbox:** Bare `sup mcp` (`sup-mcp`) now defaults to `single_root` sandbox mode restricted to the current working directory (`.`). Pass explicit root directories (`sup mcp /path/to/repoA /path/to/repoB`) for multi-root sandbox mode, or pass `--allow-any` explicitly for global developer mode.
- **Compact MCP search schema:** `sup_search` and `sup_search_batch` now return matches grouped by file under `files: [{path, count, matches: [{line, text, before?, after?}]}]` instead of a flat `matches` array, eliminating repeated file paths.

### Added
- **Multi-workspace LRU `WorkspaceManager` (`sup-mcp`):** Caches up to `--max-workspaces N` (`1..32`, default `8`) warm in-memory `SPLMIDX2` snapshots with single-root, multi-root (`--allow-root`), and explicit global (`--allow-any`) modes plus per-call `workspace` switching.
- **Incremental dirty-file overlay (`sup-mcp`):** File edits, creations (including new subdirectories), and deletions patch an in-memory overlay on top of the mmap snapshot without triggering a full reindex; reports `rebuild_count`, `overlay_dirty_files`, `overlay_created_files`, and `overlay_deleted_files` in `sup_index_status`.
- **Search latency & fallback telemetry:** `sup_search` reports `freshness_us`, `elapsed_us`, and `total_us` (and `sup_search_batch` reports `freshness_us` and `elapsed_us`). In `mode="auto"`, snapshot build failures (e.g., >64 MiB non-binary text files) gracefully fall back to live streaming search with `mode_used="live"` and `fallback_reason`.
- **Indexed CLI `--strip-root` & auto-stripping:** Added `--strip-root <dir>` and automatic root prefix stripping for `sup -I <index> -g <glob>` directory globs.

### Fixed
- Skip binary files (NUL byte in initial prefix) before enforcing the 64 MiB snapshot file size cap so large non-ignored binaries never abort workspace indexing.
- Transactional freshness sync and `base_files_` tracking eliminate snapshot-vs-freshness double-counting and corrupted tracking state on failed rebuilds.
- Bounded retained match/context memory (`offset + max_results`) while preserving deterministic `(path, line)` order and exact `total_matches` / `top_files`.
- Track absent candidate ignore/config files and directories (`~/.gitconfig`, `$XDG_CONFIG_HOME/git/{config,ignore}`, `<gitdir>/info/exclude`) so creating them triggers immediate rebuild.
- Fixed ancestor deduplication (`src`, `src-old`, `src/sub`), `--batch-count -m` per-file capping, single-file `-g` parity between default and `--explain`, rejecting extra positional paths with `-I`, and `install.sh` legacy-binary upgrade notice.

## [0.2.0] - 2026-12-27

### Added
- **Native Zero-Dependency MCP Server (`sup-mcp` / `sup mcp`):** Stdio JSON-RPC 2.0 server exposing `sup_search`, `sup_search_batch`, `sup_files`, and `sup_index_status` with strict path-traversal sandboxing and zero third-party runtime dependencies.
- **Unified Ignore Stack:** Zero-subprocess ignore engine shared by `sup`, `sup-mcp`, and index builds: global gitignore (`core.excludesFile` / XDG `git/ignore` inside `.git`), Git `info/exclude` (including worktree/submodule `gitdir:` + `commondir`), and per-directory `.gitignore` -> `.ignore` -> `.rgignore` -> `.supignore`.
- **Developer & Agent CLI Flags:** Added `-g`/`--glob`, `-w`/`--word-regexp`, `-C`/`-A`/`-B` context lines, `-m`/`--max-count`, `--max-per-file`, `--max-matches`, `--max-line-chars`, `--per-file`, `--json`, and multi-path search.
- **Distribution & Packaging:** Added portable zero-dep GitHub Release archives (`scripts/install.sh` with SHA-256 verification) and Homebrew formula (`packaging/homebrew/sup.rb`).

## [0.1.0] - 2026-12-25

### Added
- **Superior Monorepo (`packages/sup`):**
  - `sup`: unified C++23 NEON/AVX2 unindexed code searcher + SPLMIDX2 index builder + subcommand dispatcher (`sup aot`, `sup gpu`, `sup serve`).
  - `sup-aot`: zero-dependency AOT neural-planned trigram snapshot search engine (`13.0 us` warm p50, `3.99 ms` cold CLI p50).
  - `sup-metal`: Apple Silicon Metal GPU coalesced SWAR unified-memory scanner (`150.5 us/q` batched; `60.6 GB/s` at 93 MiB).
  - `supd`: multi-version layered Git HTTP search daemon with content-addressed `BlobStore`, immutable base/delta layers, RE2 prefiltering, opt-in `Explain` query telemetry (`Opts.Explain` or `?explain=1`), Bearer auth, `/healthz`, and Prometheus `/metrics`.
- **Verification, Packaging & Benchmarks:**
  - Randomized multi-branch Git DAG parity oracle (`test_server_p7_parity.cpp`) asserting exact `(file, line)` equality against `git grep`.
  - Pure-CPU multi-stage Linux `Dockerfile` (`debian:bookworm-slim`, GCC C++23, non-root runtime) and Kubernetes Helm chart (`packages/sup/deploy/helm/sup/`).
  - GitHub Actions CI matrix across Linux x86_64, Linux arm64, macOS Apple Silicon, GCC ASan/UBSan, and Docker smoke tests.
  - Reproducible multi-version Redis benchmark (`benchmarks/bench_matrix.py` with `--parity-only` SHA-256 verification) and 18-engine Apple M1 Max live benchmark results.
