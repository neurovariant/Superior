# Changelog

All notable changes to `Superior` are documented in this file.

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
