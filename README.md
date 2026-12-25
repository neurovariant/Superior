<p align="center">
  <img src="assets/superior_brain_icon_512.png" width="140" alt="Superior" />
</p>

<h1 align="center">Superior</h1>

<p align="center">
  High-performance systems engines in C++23, SIMD (ARM64 NEON / x86-64 SSE2), and Apple Silicon Metal GPU.
</p>

This monorepo launches with **`packages/sup`** (`sup`, `sup-aot`, `supd`, and `sup-metal`), a unified code search suite covering unindexed streaming CLI search, microsecond AOT trigram-indexed snapshots, Metal GPU scanning, and a multi-version layered Git HTTP search daemon.

## What ships in `packages/sup`

| Binary | Mode | Role |
|---|---|---|
| `sup` | Unified CLI | Fast NEON/AVX2 unindexed scanner (`sup <pat> [path]`), index builder (`sup index`), plus wrapper subcommands (`sup aot`, `sup gpu`, `sup serve`) |
| `sup-aot` | Indexed Snapshot | Zero-daemon AOT neural-planned trigram snapshot engine (`13.0 us` warm, `3.99 ms` cold CLI) |
| `supd` | Multi-Version HTTP Daemon | Content-addressed `BlobStore` + immutable base/delta Git layers (`libgit2`), `Explain` query telemetry, Prometheus `/metrics`, Helm chart, and Docker image |
| `sup-metal` | Apple Silicon GPU (macOS) | Coalesced SWAR 32-core Metal GPU scanner over unified memory (`150.5 us/q` batched on 908 KiB; `60.5 GB/s` at 93 MiB) |

## Quick start

### Build native (macOS or Linux)

Install CMake 3.22+, a C++23 compiler, pkg-config, Git, libgit2, zstd, RE2, cpp-httplib, nlohmann/json, and doctest (Homebrew on macOS; see `Dockerfile` for Debian/Ubuntu packages).

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j 4
ctest --test-dir build --output-on-failure
```

### Use the unified `sup` CLI

```sh
# 1. Fast non-indexed NEON/AVX2 scan
./build/sup -c "BlobStore" packages/sup

# 2. Build a trigram snapshot index and query in microseconds
./build/sup-aot index --snapshot --no-ignore packages/sup repo.idx
./build/sup aot -c -I repo.idx "BlobStore"

# 3. Apple Silicon Metal GPU scan (macOS only)
./build/sup gpu packages/sup 25 1 0:BlobStore 0:LayerCatalog 1:trigram

# 4. Run the multi-version layered Git HTTP search daemon
./build/sup serve --listen 127.0.0.1:6070 --data-dir ./index-data --auth-token-file ./token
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

### 1. All 18 Grep Engines Ranked by Time (Apple M1 Max)

Measured live on Apple M1 Max (10C CPU: 8P+2E, 32-core Metal GPU, 32 GiB RAM) across 39 tracked files (`908.4 KiB`, `25,789` lines), 8 queries (`0` to `908` hits, including case-insensitive), 7 interleaved rounds, 0 errors, and 100% parity against `git grep`. Full JSON: [m1_max_18_engines.json](benchmarks/reports/m1_max_18_engines.json).

| # | Type | Engine | 1-CPU / GPU Wall (p50) | 10-CPU / GPU Kernel (p50) | vs `bgrep` (`5.09 ms`) |
|---:|---|---|---:|---:|---:|
| 1 | IDX | **`sup-aot` (Warm Snapshot)** | **13.0 us** | **34.4 us** | **391x** |
| 2 | GPU | **`sup-metal` (Batched 8Q)** | **150.5 us/q** | **117.8 us/q** | **34x** |
| 3 | IDX | **`supd` (HTTP Daemon)** | **318.8 us** | **320.7 us** | **16x** |
| 4 | IDX | `zoekt-webserver` (100k cap) | 342.1 us | 335.4 us | 15x |
| 5 | GPU | **`sup-metal` (Sync 1Q)** | **477.5 us** | **246.9 us** | **11x** |
| 6 | IDX | **`sup-aot` (Cold CLI `-I`)** | **4.03 ms** | **3.99 ms** | **1.28x** |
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

- **Metal GPU hardware scaling:** On `908.4 KiB`, Metal is bound by the `~230 us` macOS command-buffer commit floor. Scaled `100x` (`93 MiB`), `sup-metal` scans in **1.91 ms** (**60.6 GB/s**).
- **Index build times:** `sup-aot` **11.9 ms** (`31.4x`), `supd` **42.0 ms** (`8.9x`), `zoekt-git-index` **210.7 ms** (`1.8x`), `cindex` **373.2 ms** (`1.0x`).

### 2. Multi-Version Git Indexing (`supd` on Redis 7.2.5 + 7.2.6 + 20 Hotfix Branches)

- **Disk footprint (22 versions):** `29.78 MiB` vs `213.81 MiB` (**7.18x smaller**).
- **Incremental hotfix build:** `35.7 ms` per delta (`1.45 s` for 20 deltas) vs `11.09 s` full rebuild (**310x faster**).
- **Peak indexing RSS:** `81.5 MiB` vs `488.7 MiB` (**6.0x lower**).
- **8-client equal-work QPS (100k cap):** `p50 1.029 ms / p99 25.628 ms` vs `p50 1.711 ms / p99 36.332 ms`.
- Full methodology and reports: [bench_matrix.md](benchmarks/reports/bench_matrix.md) and [linux_v5_4_bench.md](benchmarks/reports/linux_v5_4_bench.md).

## Architecture, Safety, and Verification

- **Content-addressed storage + immutable delta layers:** Unchanged blobs are stored once (zstd-compressed, XXH64-checksummed, zero-copy `mmap` read path) with O(changed files) delta layers and tombstones.
- **Explicit operational budgets:** Configurable `--query-timeout-ms`, `--max-concurrent-queries`, `--max-rss-mb` (HTTP 507 guard), 100,000 match cap, and 2 MiB per-file ceiling.
- **Oracle-verified parity:** `test_server_p7_parity.cpp` builds randomized multi-branch Git DAGs (stacked deltas, renames, tombstones, resurrected files, binary files) and verifies exact `(file, line)` equality against `git grep`. Run `python3 benchmarks/bench_matrix.py --parity-only` for standalone SHA-256 parity checks.
- **Kubernetes Helm chart:** `packages/sup/deploy/helm/sup/` with 1-CPU / 2 GiB defaults, bearer-token Secret support, and Prometheus scrape annotations.

## Maintenance and contributions

This project is maintained as the maintainer pleases, with no guaranteed SLA or fixed release schedule. New contributions, bug reports, benchmarks, and pull requests are welcome.

## License

Licensed under the [MIT License](LICENSE).
