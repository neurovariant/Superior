<p align="center">
  <img src="assets/superior_brain_icon_512.png" width="140" alt="Superior" />
</p>

<h1 align="center">Superior</h1>

<p align="center">
  High-performance code search in C++23 and SIMD (ARM64 NEON / x86-64 AVX2), built for developers and AI coding agents.
</p>

This monorepo ships **`packages/sup`** (`sup`, `sup-mcp`, and `supd`), a unified code search suite featuring a **one-line multi-workspace MCP server (`sup mcp`) with an incremental dirty-file overlay and token-compact grouped-by-file JSON**, full ignore-stack NEON/AVX2 CLI search + built-in AOT neural-planned `SPLMIDX2` trigram snapshots (`sup index` / `sup -I`), and a multi-version layered Git HTTP search daemon (`supd`).

## What ships in `packages/sup`

All sibling binaries ship together in the same directory so `sup mcp` and `sup serve` dispatch seamlessly (including through symlinks).

| Binary | Mode | Role |
|---|---|---|
| `sup` | Unified CLI | Fast ignore-aware NEON/AVX2 scanner (`sup <pat> [path...]`), built-in AOT neural-planned `SPLMIDX2` snapshot builder & searcher (`sup index` / `sup -I`; v0.1 `sup-aot` baseline: `13.0 us` warm on 908 KiB, `104.2 us` warm on 22.85 MiB BIND 9), structured `--json` / `--per-file` output, plus `sup mcp` and `sup serve` dispatch |
| `sup-mcp` | MCP Server (stdio) | Zero-dependency C++23 JSON-RPC 2.0 multi-workspace MCP server for AI coding agents (`sup_search`, `sup_search_batch`, `sup_files`, `sup_index_status`) backed by an LRU cache of warm in-memory snapshots, an incremental dirty-file overlay (sub-millisecond search + overlay patching on small/medium repos; throttled metadata sync on huge trees), and grouped-by-file JSON |
| `supd` | Multi-Version HTTP Daemon | Content-addressed `BlobStore` + immutable base/delta Git layers (`libgit2`), `Explain` query telemetry, Prometheus `/metrics`, Helm chart, and Docker image |

**Platform support:** Linux (`x86_64`, `arm64`) and Apple Silicon macOS (`arm64`). **Windows is not supported.**

## Install

### Option 1: Portable CLI install script (GitHub Releases)

Prebuilt zero-dependency CLI archives (`sup-linux-x86_64.tar.gz`, `sup-linux-arm64.tar.gz`, `sup-macos-arm64.tar.gz`) and `SHA256SUMS` ship on [GitHub Releases](https://github.com/neurovariant/Superior/releases):

- **Included in portable archives:** `sup` and `sup-mcp`. Zero third-party runtime dependencies beyond standard OS libraries.
- **For `supd` (`sup serve`):** Use Docker (below), Homebrew, or build from source so `libgit2`, `zstd`, and `re2` match your platform ABI cleanly.

One-liner:

```sh
curl -fsSL https://github.com/neurovariant/Superior/releases/latest/download/install.sh | sh
```

Or download and inspect before running:

```sh
curl -fsSLO https://github.com/neurovariant/Superior/releases/latest/download/install.sh
less install.sh
sh install.sh
```

Environment overrides: `SUP_VERSION` (default `latest`, e.g. `v0.3.0`) and `SUP_INSTALL_DIR` (default `~/.local/bin`).

### Option 2: GitHub Releases archive (manual)

Download the matching `sup-<target>.tar.gz` and `SHA256SUMS` from [GitHub Releases](https://github.com/neurovariant/Superior/releases), verify the checksum, and extract `sup` and `sup-mcp` into the same directory on your `PATH`.

### Option 3: Homebrew tap (macOS / Linux — includes `supd`)

Installs `sup`, `sup-mcp`, and `supd` together from [`neurovariant/homebrew-sup`](https://github.com/neurovariant/homebrew-sup):

```sh
brew tap neurovariant/sup
brew install sup
```

### Option 4: Build from source

Install CMake 3.22+, a C++23 compiler, pkg-config, Git, libgit2, zstd, RE2, cpp-httplib, nlohmann/json, and doctest (Homebrew on macOS; see [Dockerfile](Dockerfile) for Debian/Ubuntu packages). For CLI-only builds with zero third-party dependencies, pass `-DSUP_BUILD_DAEMON=OFF`.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j 4
ctest --test-dir build --output-on-failure
cmake --install build --prefix ~/.local
```

## MCP Server for AI Coding Agents (`sup mcp` + `sup_search_batch`)

`sup mcp` (`sup-mcp`) is a native zero-dependency C++23 MCP server over stdio JSON-RPC 2.0 built specifically for AI coding agents:
- **Safe-by-default sandboxing:** Bare `sup mcp` defaults to `single_root` mode restricted to the current working directory (`.`). Pass explicit roots for multi-root allowlisting, or opt into global developer mode explicitly with `--allow-any`.
- **LRU multi-workspace snapshot cache:** Keeps warm in-memory `SPLMIDX2` snapshots across repositories (default `--max-workspaces 8`, up to `32`) for fast repo switching.
- **Zero-dependency incremental dirty-file overlay:** File edits, creations (including new subdirectories), and deletions patch an in-memory delta overlay on top of the mmap snapshot (sub-millisecond indexed search + overlay patching on small/medium repos; 250 ms throttled metadata sync on huge trees > 5,000 entries) without triggering a full reindex. Only ignore-rule edits, overlay compaction (`>= 256` files or `> 10%` of repo), or explicit `rebuild: true` trigger an atomic snapshot rebuild.
- **Token-compact grouped-by-file JSON:** `sup_search` and `sup_search_batch` return matches grouped under `files: [{path, count, matches: [{line, text, before?, after?}]}]` with deterministic `(path, line)` ordering, `offset`/`next_offset` pagination, and `freshness_us`/`elapsed_us`/`total_us` timing telemetry.
- **Batched round-trips:** Fire up to **25 queries in a single JSON-RPC call via `sup_search_batch`** — even spanning multiple repositories at once.

### Sandboxed single-root & multi-root setup (recommended)

Restrict the server to the current working directory (`["mcp"]`), one explicit repository (`["mcp", "/path/to/repoA"]`), or an explicit multi-root allowlist:

```json
{
  "mcpServers": {
    "superior": {
      "command": "sup",
      "args": ["mcp", "/path/to/repoA", "/path/to/repoB"]
    }
  }
}
```

Equivalent flag form: `sup mcp --allow-root /path/to/repoA --allow-root /path/to/repoB --max-workspaces 8`. Any `workspace` outside the allowlist is rejected, and every per-call `path`/`paths` remains strictly sandboxed inside that call's resolved workspace.

### Explicit global developer mode (`--allow-any`)

If you want one global MCP config that lets agents pass any readable local repository via `workspace` without pre-listing roots, opt in explicitly with `--allow-any`:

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

Even with `--allow-any`, per-call `path`/`paths` arguments remain strictly sandboxed inside that call's resolved `workspace` root.

### Exposed MCP tools

All file paths are strictly sandboxed inside the resolved `workspace` and returned relative to it:
- **`sup_search_batch`** — Run 1–25 queries in a single JSON-RPC round-trip against warm in-memory snapshots + incremental overlays, with optional top-level `workspace` and per-query `workspace` overrides.
- **`sup_search`** — Warm indexed (+ overlay) or live search with optional `workspace`, `path`/`paths`, `glob`/`globs`, `regex`, `pcre`, `word`, `context_lines`, `max_results`, `max_per_file`, `max_line_chars`, pagination `offset`, `top_files` summary, and grouped `files: [{path, count, matches}]`.
- **`sup_files`** — Sorted ignore-aware workspace file listing (base snapshot + incremental overlay) with optional `workspace`, `path`, `glob`/`globs`, and `max_files`.
- **`sup_index_status`** — Inspect target workspace snapshot stats (`files_indexed`, `bytes_indexed`, `build_ms`, `stale`, `rebuild_count`, `overlay_dirty_files`, `overlay_created_files`, `overlay_deleted_files`), `sandbox_mode`, `allowed_roots`, and `cached_workspaces`, or force `rebuild: true`.

### Full ignore-stack support (`sup`, `sup-mcp`)

All search, file-listing, indexing, and MCP freshness checks share one unified ignore stack (outermost -> innermost, later rule wins, zero subprocess spawns; bypass with `--no-ignore` or `include_ignored: true`):
1. **Global gitignore** (inside `.git` repos only): `core.excludesFile` from `$XDG_CONFIG_HOME/git/config` / `$HOME/.gitconfig` (with `~/` expansion), falling back to `$XDG_CONFIG_HOME/git/ignore` or `$HOME/.config/git/ignore`.
2. **Git `info/exclude`**: supports standard `.git/` directories AND Git worktree / submodule `.git` regular files (`gitdir:` + `commondir`).
3. **Per-directory ignore files** in exact developer precedence order: `.gitignore` -> `.ignore` -> `.rgignore` -> `.supignore` (so `.ignore`, `.rgignore`, and `.supignore` can override or `!` un-ignore `.gitignore` rules).

## Quick start

### Use the unified `sup` CLI

```sh
# Check version across sibling binaries
sup --version
sup mcp --version
sup serve --version

# 1. Fast .gitignore-aware NEON/AVX2 scan (supports multi-path, globs, word-boundary, context, caps)
sup -c "BlobStore" packages/sup
sup -c --per-file "BlobStore" packages/sup/src packages/sup/include
sup -w -g "*.hpp" -C 2 --max-matches 20 "BlobStore" packages/sup
sup --json -g "*.cpp" "BlobStore" packages/sup

# 2. Build a .gitignore-aware SPLMIDX2 snapshot index (default --snapshot) and query via the AOT engine
sup index packages/sup repo.idx
sup -c -I repo.idx "BlobStore"

# 3. Run the multi-version layered Git HTTP search daemon
sup serve --listen 127.0.0.1:6070 --data-dir ./index-data --auth-token-file ./token
```

### Start `supd` with Docker

```sh
docker build -t superior-supd:local .
git clone --bare --depth 1 --branch 7.2.5 https://github.com/redis/redis.git redis.git
(umask 077 && openssl rand -hex 32 > token)
mkdir -p index-data
docker run --rm --user "$(id -u):$(id -g)" -p 127.0.0.1:6070:6070 \
  -v "$PWD/index-data:/data" -v "$PWD/redis.git:/repos/redis.git:ro" \
  -v "$PWD/token:/run/token:ro" superior-supd:local --auth-token-file /run/token
```

Build a base layer and query with opt-in `Explain` telemetry:

```sh
api=http://127.0.0.1:6070
curl -fsS "$api/healthz"
post() {
  curl -fsS -H "Authorization: Bearer $(cat token)" -H "Content-Type: application/json" \
    --data "$2" "$api/api/$1"
}
post layers/build '{"type":"base","git_dir":"/repos/redis.git","repo":"redis","label":"7.2.5","commit":"refs/tags/7.2.5","layer_id":"base"}'
post "search?explain=1" '{"Q":"dictCreate","Opts":{"MaxDocDisplayCount":5},"Scope":{"Repo":"redis","Layers":["base"]}}'
```

## Benchmarks

> **Optional Apple Silicon Metal GPU benchmark:** The standalone Metal coalesced SWAR GPU benchmark scanner lives at [`benchmarks/metal/sup_metal.mm`](benchmarks/metal/sup_metal.mm). Build it on macOS with `-DSUP_BUILD_BENCHMARKS=ON` (`cmake -S . -B build -DSUP_BUILD_BENCHMARKS=ON && cmake --build build --target sup-metal`).

### 1. Real-World C Codebase: ISC BIND 9 (5,243 Text Files / 22.85 MiB + 94 MiB Working Tree)

Measured live on Apple M1 Max (10C CPU: 8P+2E, 32-core Metal GPU, 32 GiB RAM) across 5,243 tracked text files (`22.85 MiB`, `809,676` lines), 8 queries (`0` to `8,615` hits, including case-insensitive `dnssec`), with 100% parity against `git grep` across every engine except `csearch`\*. Full JSON: [m1_max_bind9.json](benchmarks/reports/m1_max_bind9.json).

| # | Type | Engine | 1-CPU / GPU Wall (p50) | 10-CPU / GPU Kernel (p50) | p95 (10-CPU) |
|---:|---|---|---:|---:|---:|
| 1 | IDX | **`sup` (Warm AOT Snapshot — v0.1 `sup-aot` baseline; unified into `sup` in v0.3)** | **224.4 us** | **104.2 us** | **244.3 us** |
| 2 | GPU | **`sup-metal` (Batched 8Q)** | **487.0 us/q** | **456.5 us/q** | N/A |
| 3 | GPU | **`sup-metal` (Sync 1Q)** | **665.2 us** | **456.0 us** | N/A |
| 4 | IDX | `zoekt-webserver` | 817.9 us | 799.3 us | 7.60 ms |
| 5 | IDX | **`supd` (HTTP Daemon)** | **1.13 ms** | **888.5 us** | **4.38 ms** |
| 6 | IDX | **`sup` (Cold CLI `-I` — v0.1 `sup-aot` baseline; unified into `sup` in v0.3)** | **8.66 ms** | **8.12 ms** | **8.71 ms** |
| 7 | IDX | `csearch` (Google Codesearch)\* | 14.99 ms | 14.79 ms | 52.32 ms |
| 8 | CLI | `bgrep 0.1.9` (Blood) | 141.45 ms | 76.53 ms | 81.40 ms |
| 9 | CLI | **`sup` (Non-Indexed NEON)** | **119.56 ms** | **77.62 ms** | **81.61 ms** |
| 10 | CLI | `git grep` | 157.55 ms | 80.09 ms | 178.26 ms |
| 11 | CLI | `rg` (ripgrep 16.0) | 135.38 ms | 80.58 ms | 86.22 ms |
| 12 | CLI | `ggrep` (GNU 3.12) | 147.09 ms | N/A | N/A |
| 13 | CLI | `ugrep 7.8.5` | 157.28 ms | 160.87 ms | 170.09 ms |

- **\*Parity note:** `zoekt-git-index` was tuned with `-max_trigram_count 200000 -parallelism 10` (its default 20k cap skipped `lib/dns/resolver.c`) so Zoekt achieved 100% parity. `cindex` hardcodes `maxTrigrams = 20000` with no flag, causing `csearch` to silently skip 1–6 large files per query (including the 783 KiB `doc/changelog/changelog-history.rst`).

- **APFS VFS limiter on unindexed CLIs:** Across 5,243 small files on macOS APFS, multi-threaded CLI scanners (`sup`, `bgrep`, `rg`, `git grep`) converge around `~76–81 ms` at 10C because concurrent `open()`/`stat()`/`close()` VFS syscall overhead dominates over SIMD byte scanning. At 1C (`119.56 ms`), `sup` leads `rg` (`135.38 ms`) and `bgrep` (`141.45 ms`).
- **Full 94 MiB BIND 9 working tree (10-CPU CLI p50):** `sup` **63.95 ms**, `bgrep 0.1.9` `64.93 ms`, `rg 16.0` `69.02 ms`, `ugrep 7.8.5` `180.42 ms`.
- **BIND 9 index build & size:** `sup index` **125.6 ms** (`28.6 MiB`), `cindex` `430.2 ms` (`7.9 MiB`), `supd` **560.2 ms** (`12.1 MiB`), `zoekt-git-index` `2,264.7 ms` (`67.0 MiB`). `sup-metal` reaches **52.5 GB/s** effective GPU bandwidth on the 22.85 MiB text corpus.

### 2. Small-Corpus 18-Engine Shootout (39 Files / 908.4 KiB, Apple M1 Max)

Measured on a small 39-file / `908.4 KiB` (`25,789` lines) corpus across 8 queries (`0` to `908` hits, including case-insensitive), 7 interleaved rounds, 0 errors, and 100% parity against `git grep`. Full JSON: [m1_max_18_engines.json](benchmarks/reports/m1_max_18_engines.json).

| # | Type | Engine | 1-CPU / GPU Wall (p50) | 10-CPU / GPU Kernel (p50) | vs `bgrep` (`5.09 ms`) |
|---:|---|---|---:|---:|---:|
| 1 | IDX | **`sup` (Warm AOT Snapshot — v0.1 `sup-aot` baseline; unified into `sup` in v0.3)** | **13.0 us** | **34.4 us** | **391x** |
| 2 | GPU | **`sup-metal` (Batched 8Q)** | **150.5 us/q** | **117.8 us/q** | **34x** |
| 3 | IDX | **`supd` (HTTP Daemon)** | **318.8 us** | **320.7 us** | **16x** |
| 4 | IDX | `zoekt-webserver` (100k cap) | 342.1 us | 335.4 us | 15x |
| 5 | GPU | **`sup-metal` (Sync 1Q)** | **477.5 us** | **246.9 us** | **11x** |
| 6 | IDX | **`sup` (Cold CLI `-I` — v0.1 `sup-aot` baseline; unified into `sup` in v0.3)** | **4.03 ms** | **3.99 ms** | **1.28x** |
| 7 | CLI | **`sup` (Non-Indexed NEON)** | **4.52 ms** | **4.49 ms** | **1.13x** |
| 8 | CLI | `bgrep 0.1.9` (Blood) | 5.24 ms | 5.09 ms | 1.00x |
| 9 | IDX | `csearch` (Google Codesearch) | 5.42 ms | 5.58 ms | 0.94x |
| 10 | CLI | `ggrep` (GNU 3.12) | 5.44 ms | N/A | 0.94x |
| 11 | CLI | `rg` (ripgrep 16.0.0) | 6.22 ms | 8.00 ms | 0.82x |
| 12 | CLI | `sift 0.9.2` (Go) | 6.62 ms | 6.34 ms | 0.80x |
| 13 | CLI | `ug` (ugrep 7.8.5) | 7.00 ms | 7.34 ms | 0.73x |
| 14 | CLI | `pt` (Platinum Searcher) | 7.71 ms | 8.06 ms | 0.66x |
| 15 | CLI | `grep` (macOS BSD) | 9.45 ms | N/A | 0.54x |
| 16 | CLI | `git grep` | 13.41 ms | 12.97 ms | 0.39x |
| 17 | CLI | `ag` (Silver Searcher) | 20.01 ms | 19.68 ms | 0.26x |
| 18 | CLI | `ack 3.10` (Perl) | 41.48 ms | N/A | 0.12x |

- **Cold CLI vs warm snapshot:** `sup` cold CLI (`-I`) measures `4.03 ms` (1C) / `3.99 ms` (10C) including process spawn and `mmap` startup, compared to `13.0 us` warm in-process snapshot query latency.
- **Metal GPU hardware scaling:** On `908.4 KiB`, Metal is bound by the `~230 us` macOS command-buffer commit floor. Scaled `100x` (`93 MiB`), `sup-metal` scans in **1.91 ms** (**60.6 GB/s**).
- **Index build times (908.4 KiB):** `sup index` **11.9 ms** (`31.4x`), `supd` **42.0 ms** (`8.9x`), `zoekt-git-index` **210.7 ms** (`1.8x`), `cindex` **373.2 ms** (`1.0x`).

### 3. Multi-Version Git Indexing (`supd` on Redis 7.2.5 + 7.2.6 + 20 Hotfix Branches)

- **Disk footprint (22 versions):** `29.78 MiB` vs `213.81 MiB` (**7.18x smaller**).
- **Incremental hotfix build:** `35.7 ms` per delta (`1.45 s` for 20 deltas) vs `11.09 s` full rebuild (**310x faster**).
- **Peak indexing RSS:** `81.5 MiB` vs `488.7 MiB` (**6.0x lower**).
- **8-client equal-work QPS (100k cap):** `p50 1.029 ms / p99 25.628 ms` vs `p50 1.711 ms / p99 36.332 ms`.
- Full methodology and report: [bench_matrix.md](benchmarks/reports/bench_matrix.md).

## Architecture, Safety, and Verification

- **Content-addressed storage + immutable delta layers:** Unchanged blobs are stored once (zstd-compressed, XXH64-checksummed, zero-copy `mmap` read path) with O(changed files) delta layers and tombstones.
- **Explicit operational budgets:** Configurable `--query-timeout-ms`, `--max-concurrent-queries`, `--max-rss-mb` (HTTP 507 guard), 100,000 match cap, and 2 MiB per-file ceiling.
- **Oracle-verified parity:** `test_server_p7_parity.cpp` builds randomized multi-branch Git DAGs (stacked deltas, renames, tombstones, resurrected files, binary files) and verifies exact `(file, line)` equality against `git grep`. Run `python3 benchmarks/bench_matrix.py --parity-only` for standalone SHA-256 parity checks.
- **Kubernetes Helm chart:** `packages/sup/deploy/helm/sup/` with 1-CPU / 2 GiB defaults, bearer-token Secret support, and Prometheus scrape annotations.

## Maintenance and contributions

This project is maintained as the maintainer pleases, with no guaranteed SLA or fixed release schedule. New contributions, bug reports, benchmarks, and pull requests are welcome.

## License

Licensed under the [MIT License](LICENSE).
