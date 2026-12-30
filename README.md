<p align="center">
  <img src="assets/superior_brain_icon_512.png" width="128" alt="Superior" />
</p>

<h1 align="center">Superior</h1>

<p align="center">
  Fast local code search and MCP server in C++23 for developers and AI coding agents.
</p>

Superior ships `packages/sup`. It contains three binaries that run on Linux (`x86_64`, `arm64`) and Apple Silicon macOS (`arm64`). Windows is not supported.

| Binary | What it does | Dependencies |
|---|---|---|
| `sup` | Searches files with NEON or AVX2, builds local trigram snapshots (`sup index`), and searches snapshots (`sup -I`). | Zero third-party libraries |
| `sup-mcp` | Runs a stdio MCP server (`sup mcp`) for AI coding agents with warm snapshots, live edit tracking, and batched queries. | Zero third-party libraries |
| `supd` | Runs a multi-version Git HTTP search daemon (`sup serve`) with content-addressed storage and delta layers. | `libgit2`, `zstd`, `re2` |

If an AI agent is setting up or using this repository, read [AGENTS.md](AGENTS.md).

## Install

### Install with npm or bun (zero compiler, zero install scripts)

```sh
npm install -g @neurovariant/sup
# or run directly without a global install:
npx -y @neurovariant/sup "BlobStore" .
```

### Install with the shell script

This installs `sup` and `sup-mcp` from [GitHub Releases](https://github.com/neurovariant/Superior/releases), verifies the SHA-256 checksum and binary compatibility before replacing any existing install, and updates atomically.

```sh
curl -fsSL https://github.com/neurovariant/Superior/releases/latest/download/install.sh | sh
```

To inspect the script first, download and read it before you run it:

```sh
curl -fsSLO https://github.com/neurovariant/Superior/releases/latest/download/install.sh
less install.sh
sh install.sh
```

To change the install directory or version, set `SUP_INSTALL_DIR` (default `~/.local/bin`) or `SUP_VERSION` (default `latest`).

### Install with Homebrew (includes `supd`)

```sh
brew tap neurovariant/sup
brew install sup
```

### Build from source

To build only `sup` and `sup-mcp` with zero third-party dependencies, install CMake 3.22+ and a C++23 compiler, then run:

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DSUP_BUILD_DAEMON=OFF
cmake --build build --target sup sup-mcp -j 4
ctest --test-dir build --output-on-failure
cmake --install build --prefix ~/.local
```

To include `supd`, omit `-DSUP_BUILD_DAEMON=OFF` and install `pkg-config`, `libgit2`, `zstd`, `re2`, `cpp-httplib`, `nlohmann-json`, and `doctest`. See [Dockerfile](Dockerfile) for the Debian package list.

## Connect `sup` to your AI agent (MCP)

`sup mcp` keeps warm in-memory trigram snapshots for up to 8 workspaces (configurable up to 32 with `--max-workspaces`). When files change on disk, `sup mcp` patches an in-memory overlay instead of rebuilding the index.

By default, bare `sup mcp` restricts access to the current working directory.

### Sandbox modes

- **Current directory only (default):** `sup mcp`
- **Specific repositories:** `sup mcp /path/to/repoA /path/to/repoB`
- **Any readable local repository:** `sup mcp --allow-any`

### Setup commands

For user-level global configs, pass `--allow-any` or explicit repository paths because some harnesses start MCP servers outside your project directory. All `sup-mcp` tools advertise `readOnlyHint: true` for automatic read-only approval in MCP clients like Codex CLI.

**Claude Code:**

```sh
claude mcp add superior -- sup mcp --allow-any
# Or zero-install via npx:
claude mcp add superior -- npx -y @neurovariant/sup mcp --allow-any
```

**Codex CLI:**

```sh
codex mcp add superior -- sup mcp --allow-any
```

**Gemini CLI:**

```sh
gemini mcp add -s user superior sup mcp --allow-any
```

**OpenCode:**

```sh
opencode mcp add --global superior -- sup mcp --allow-any
```

**Cursor, Antigravity, Windsurf, Claude Desktop, VS Code, Cline, Zed, or generic `mcpServers` JSON config:**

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

Or zero-install via `npx` (no pre-installed binary required):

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

For copy-paste `AGENTS.md` / `CLAUDE.md` prompt guidance, per-harness sandbox templates, and the optional non-blocking Claude Code `PreToolUse` hint hook, see [integrations/README.md](integrations/README.md).

### When to use each MCP tool

| Tool | Use it when | Notes |
|---|---|---|
| `sup_search_batch` | You need 2 to 25 searches at once. | Runs all queries in one round-trip, even across different workspaces. Accepts plain strings or objects, plus shared batch `type`, `glob`, `path`, and `output_mode` defaults. Prefer this over repeated `sup_search` calls. |
| `sup_search` | You need 1 code search. | Supports `output_mode` (`"content"`, `"files_with_matches"`, or `"count"`), 29 language `type` filters, `include_hidden`, Unicode `\p{...}` / case folding, `top_files`, and `next_offset` pagination. |
| `sup_files` | You need to list or filter workspace files. | Accepts `path`, `glob`, `type`, and `include_hidden` filters and applies ignore rules automatically. |
| `sup_index_status` | You want index metrics, `allowed_roots`, or a manual `rebuild: true`. | Do not call this before normal searches. Snapshots build automatically and verify file freshness with zero staleness on every query. |

## Use the `sup` CLI

`sup` treats patterns as regular expressions by default (like `rg`), while automatically running pure literal strings on the SIMD fast path. Pass `-F` (`--fixed-strings`) to disable regex parsing.

```sh
# Search a directory (applies gitignore rules automatically)
sup "BlobStore" packages/sup
sup -n "BlobStore|LayerStore" packages/sup

# Filter by language type (-t) or smart-case (-S), or include dotfiles (-.)
sup -t cpp -S "blobstore" packages/sup
sup -. "workflow" .github

# Search a literal string containing regex metacharacters
sup -F "foo(bar)" packages/sup

# Count matches per file across multiple paths
sup -c --per-file "BlobStore" packages/sup/src packages/sup/include

# Match whole words, filter by glob, and print 2 context lines
sup -w -g "*.hpp" -C 2 --max-matches 20 "BlobStore" packages/sup

# Print compact JSON output for scripts or agents
sup --json -g "*.cpp" "BlobStore" packages/sup

# Build a snapshot index and search it
sup index packages/sup repo.idx
sup -c -I repo.idx "BlobStore"

# List non-ignored files
sup --files -t cpp packages/sup
```

To include ignored and hidden files, pass `--no-ignore`.

## Ignore rules

`sup`, `sup index`, and `sup-mcp` apply ignore files in order from outermost to innermost (later rules win):

1. Global gitignore (`core.excludesFile`, or `~/.config/git/ignore`) inside Git repositories.
2. Git `info/exclude`, including Git worktrees and submodules.
3. Per-directory ignore files in this order: `.gitignore`, `.ignore`, `.rgignore`, `.supignore`.

## Benchmarks

Measured on Apple M1 Max (10 CPU cores, 32 GiB RAM) against ISC BIND 9 (5,243 tracked text files, 22.85 MiB, 8 queries, 100% parity with `git grep` except `csearch`).

| Engine | Type | 1-CPU p50 | 10-CPU p50 |
|---|---|---:|---:|
| **`sup` (warm snapshot, v0.1 `sup-aot` baseline)** | Indexed | **224.4 us** | **104.2 us** |
| `zoekt-webserver` | Indexed | 817.9 us | 799.3 us |
| **`supd` (HTTP daemon)** | Indexed | **1.13 ms** | **888.5 us** |
| **`sup` (cold CLI `-I`)** | Indexed | **8.66 ms** | **8.12 ms** |
| `csearch` | Indexed | 14.99 ms | 14.79 ms |
| **`sup` (unindexed NEON)** | CLI | **119.56 ms** | **77.62 ms** |
| `bgrep 0.1.9` | CLI | 141.45 ms | 76.53 ms |
| `rg 16.0` | CLI | 135.38 ms | 80.58 ms |
| `git grep` | CLI | 157.55 ms | 80.09 ms |

Full benchmark data and methodology:
- BIND 9 report: [benchmarks/reports/m1_max_bind9.json](benchmarks/reports/m1_max_bind9.json)
- 18-engine small-corpus shootout: [benchmarks/reports/m1_max_18_engines.json](benchmarks/reports/m1_max_18_engines.json)
- Multi-version Git daemon (`supd`) benchmark on Redis: [benchmarks/reports/bench_matrix.md](benchmarks/reports/bench_matrix.md)
- Optional Apple Silicon Metal GPU benchmark: build [benchmarks/metal/sup_metal.mm](benchmarks/metal/sup_metal.mm) with `-DSUP_BUILD_BENCHMARKS=ON`

## Run `supd` with Docker

Use `supd` when you need an HTTP server that indexes many Git branches and tags with shared storage.

```sh
docker build -t superior-supd:local .
git clone --bare --depth 1 --branch 7.2.5 https://github.com/redis/redis.git redis.git
(umask 077 && openssl rand -hex 32 > token)
mkdir -p index-data
docker run --rm --user "$(id -u):$(id -g)" -p 127.0.0.1:6070:6070 \
  -v "$PWD/index-data:/data" -v "$PWD/redis.git:/repos/redis.git:ro" \
  -v "$PWD/token:/run/token:ro" superior-supd:local --auth-token-file /run/token
```

Kubernetes Helm chart: `packages/sup/deploy/helm/sup/`.

## Privacy and opt-in telemetry

`sup` and `sup-mcp` never send network requests by default. Telemetry is strictly opt-in.

```sh
sup telemetry status   # View status and exact JSON payload preview
sup telemetry on       # Opt in to anonymous daily pings
sup telemetry off      # Disable telemetry immediately
sup telemetry reset    # Delete local telemetry config and install_id
```

- Respects `DO_NOT_TRACK=1`, `SUP_TELEMETRY=0`, and `CI=true`.
- When opted in, sends at most one detached background ping every 24 hours containing a random UUIDv4 `install_id`, `version`, `os`, `arch`, `source`, and daily integer `sup-mcp` tool call totals.
- Never collects search patterns, file paths, repository names, file contents, or IP addresses.
- Both the client ([telemetry.cpp](packages/sup/src/fast/telemetry.cpp)) and collector ([telemetry/worker.js](telemetry/worker.js)) are open source.

## Maintenance and contributions

This project is maintained as the maintainer pleases, with no guaranteed SLA or fixed release schedule. New contributions, bug reports, benchmarks, and pull requests are welcome.

## License

Licensed under the [MIT License](LICENSE).
