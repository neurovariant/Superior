# splm_grepd and Zoekt on Redis 7.2.5 and 7.2.6

Measured 2026-12-20T06:04:52Z on macOS-27.2.1-arm64-arm-64bit-Mach-O with 10 logical CPUs.

Each server starts fresh from the completed disk index. RSS is sampled after readiness and after both concurrency runs. Indexing peaks use 50 ms process samples and can miss short spikes. Disk sizes sum file lengths. Timings include HTTP transfer over loopback with keep-alive.

SPLM uses its built-in 100,000 match cap. Zoekt equal-work requests set both `ShardMaxMatchCount` and `TotalMaxMatchCount` to 100,000. Both request 50 displayed documents. Equal limits do not guarantee identical results, particularly for symbols. Counts, skipped files and body bytes describe the c=1 warmup response. A dash means the server omitted the field. In particular Zoekt can skip files without emitting `Truncated`.

## Binaries

- `splm_grepd` (e520249+local-edits), SHA-256 `19f4753ba03bad7dbcae03e2256635c2e0d79742573399a61bcc8515457cf11a`
- `before-simd` (e520249+local-edits), SHA-256 `17a6ab8d75dbc251ba746ea98b43e8175395b385d1e5b35c14e1205cf6302772`
- `zoekt-git-index` (v0.0.0-20261211025200-273b279f1963), SHA-256 `4ea3c83f6894716b18da0ea2391bd0d1be3d515db8e0e52dc2cf87eaae741523`
- `zoekt-webserver` (v0.0.0-20261211025200-273b279f1963), SHA-256 `b7afe3be1fc4be44a71febe64033a2f14c006df296787cc2e53f72424ce2b87a`

## Reading the Redis results

- The base has 1,583 paths. Each of the 20 synthetic hotfixes changes 100–250 C files relative to 7.2.5. Hotfix queries rotate branches and sample counts on hotfix-01.
- `zoekt_default` leaves match limits unset. Compare Q09 and Q10 with `zoekt` to see how many files default limits skip. Q09 is a two-term AND.
- Q02 uses `case:yes dictRehashMilliseconds` because `case:yes PoolCache` has no hits in the base. Q03 depends on symbol extraction and the available ctags implementation.
- Single-query-worker mode uses `--threads 1 --max-concurrent-queries 4` and `GOMAXPROCS=1` with Zoekt indexing parallelism 1. macOS has no Linux CFS CPU quota. Up to four simultaneous SPLM searches may run across cores.
- The before_simd daemon uses the previous first-byte filter on the same index with the cache and merge changes retained. These sequential samples are sensitive to host activity and execution order.

## default-workers, base and one delta

- splm base build 150.19 ms, delta build 8.50 ms, disk 6.03 MiB, peak indexing RSS 77.27 MiB
- zoekt base build 1569.41 ms, delta build 1636.71 ms, disk 42.27 MiB, peak indexing RSS 192.59 MiB

| Engine | Idle / warm MiB | c=1 p50 / p95 / p99 ms | c=8 p50 / p95 / p99 ms | QPS c=1 / c=8 |
|---|---:|---:|---:|---:|
| before_simd | 17.30 / 77.84 | 0.795 / 14.787 / 15.111 | 1.132 / 31.608 / 33.611 | 367.5 / 1359.5 |
| splm | 17.28 / 88.80 | 0.724 / 13.626 / 13.847 | 1.029 / 22.558 / 25.628 | 464.6 / 2096.2 |
| zoekt | 52.70 / 169.23 | 0.613 / 22.117 / 23.000 | 1.711 / 32.787 / 36.332 | 305.3 / 1379.6 |
| zoekt_default | 52.89 / 134.97 | 0.589 / 11.241 / 12.098 | 1.965 / 16.834 / 18.658 | 414.3 / 1798.1 |

### Per-query results

| Query | Engine | c=1 p50 / p95 / p99 ms | c=8 p50 / p95 / p99 ms | Files | Matches | Truncated | Skipped | Bytes |
|---|---|---:|---:|---:|---:|---:|---:|---:|
| Q01 `RARE_SENTINEL_99999` | before_simd | 0.212 / 0.265 / 0.460 | 0.272 / 0.970 / 1.556 | 0 | 0 | – | – | 52 |
| Q01 `RARE_SENTINEL_99999` | splm | 0.188 / 0.267 / 0.425 | 0.339 / 1.853 / 1.915 | 0 | 0 | – | – | 52 |
| Q01 `RARE_SENTINEL_99999` | zoekt | 0.233 / 0.341 / 0.521 | 0.560 / 2.221 / 2.974 | 0 | 0 | – | 0 | 468 |
| Q01 `RARE_SENTINEL_99999` | zoekt_default | 0.230 / 0.330 / 0.526 | 1.036 / 3.527 / 3.658 | 0 | 0 | – | 0 | 468 |
| Q02 `case:yes dictRehashMilliseconds` | before_simd | 0.326 / 0.398 / 0.416 | 0.455 / 1.725 / 1.773 | 3 | 5 | – | – | 1146 |
| Q02 `case:yes dictRehashMilliseconds` | splm | 0.297 / 0.390 / 0.409 | 0.439 / 1.823 / 1.909 | 3 | 5 | – | – | 1146 |
| Q02 `case:yes dictRehashMilliseconds` | zoekt | 0.265 / 0.346 / 0.401 | 0.615 / 2.755 / 3.891 | 3 | 5 | – | 0 | 2574 |
| Q02 `case:yes dictRehashMilliseconds` | zoekt_default | 0.270 / 0.322 / 0.340 | 1.233 / 2.808 / 3.104 | 3 | 5 | – | 0 | 2574 |
| Q03 `sym:dictCreate` | before_simd | 0.382 / 0.453 / 0.535 | 0.568 / 1.621 / 2.025 | 2 | 2 | – | – | 643 |
| Q03 `sym:dictCreate` | splm | 0.359 / 0.418 / 0.480 | 0.579 / 1.432 / 1.746 | 2 | 2 | – | – | 643 |
| Q03 `sym:dictCreate` | zoekt | 0.265 / 0.353 / 0.370 | 0.703 / 2.658 / 2.978 | 0 | 0 | – | 0 | 477 |
| Q03 `sym:dictCreate` | zoekt_default | 0.265 / 0.314 / 0.328 | 0.841 / 2.481 / 2.979 | 0 | 0 | – | 0 | 477 |
| Q04 `branch:7.2.5 dictCreate` | before_simd | 0.806 / 0.971 / 0.991 | 1.031 / 1.884 / 2.103 | 25 | 87 | – | – | 14857 |
| Q04 `branch:7.2.5 dictCreate` | splm | 0.791 / 0.917 / 0.917 | 1.001 / 1.615 / 1.933 | 25 | 87 | – | – | 14857 |
| Q04 `branch:7.2.5 dictCreate` | zoekt | 0.520 / 0.663 / 0.942 | 1.378 / 3.497 / 4.307 | 25 | 87 | – | 0 | 32064 |
| Q04 `branch:7.2.5 dictCreate` | zoekt_default | 0.514 / 0.608 / 0.783 | 1.137 / 2.805 / 3.085 | 25 | 87 | – | 0 | 32064 |
| Q05 `dictCreate` | before_simd | 0.804 / 0.940 / 1.000 | 1.069 / 1.431 / 1.930 | 26 | 89 | – | – | 15245 |
| Q05 `dictCreate` | splm | 0.785 / 0.928 / 0.941 | 1.024 / 1.674 / 2.257 | 26 | 89 | – | – | 15245 |
| Q05 `dictCreate` | zoekt | 0.529 / 0.654 / 0.924 | 1.165 / 2.725 / 4.863 | 26 | 89 | – | 0 | 33026 |
| Q05 `dictCreate` | zoekt_default | 0.500 / 0.565 / 0.857 | 1.074 / 2.305 / 2.360 | 26 | 89 | – | 0 | 33026 |
| Q06 `file:\.c$ dictFind` | before_simd | 0.754 / 0.909 / 0.921 | 1.045 / 1.755 / 2.222 | 26 | 122 | – | – | 20662 |
| Q06 `file:\.c$ dictFind` | splm | 0.721 / 0.795 / 0.855 | 0.979 / 1.591 / 2.629 | 26 | 122 | – | – | 20662 |
| Q06 `file:\.c$ dictFind` | zoekt | 0.597 / 0.779 / 0.990 | 1.376 / 2.777 / 3.447 | 26 | 122 | – | 0 | 44787 |
| Q06 `file:\.c$ dictFind` | zoekt_default | 0.567 / 0.634 / 0.647 | 1.237 / 2.421 / 2.882 | 26 | 122 | – | 0 | 44787 |
| Q07 `dictFind serverLog` | before_simd | 1.110 / 1.199 / 1.243 | 1.430 / 1.953 / 2.695 | 11 | 426 | – | – | 58235 |
| Q07 `dictFind serverLog` | splm | 1.078 / 1.215 / 1.273 | 1.506 / 2.847 / 3.074 | 11 | 426 | – | – | 58235 |
| Q07 `dictFind serverLog` | zoekt | 0.905 / 0.997 / 1.047 | 1.697 / 3.142 / 4.099 | 11 | 426 | – | 0 | 141460 |
| Q07 `dictFind serverLog` | zoekt_default | 0.864 / 0.973 / 0.988 | 2.234 / 3.549 / 4.268 | 11 | 426 | – | 0 | 141460 |
| Q08 `dictCreate -test` | before_simd | 1.041 / 1.183 / 1.213 | 1.255 / 1.710 / 1.860 | 5 | 12 | – | – | 2302 |
| Q08 `dictCreate -test` | splm | 0.637 / 0.738 / 0.836 | 0.807 / 1.786 / 2.063 | 5 | 12 | – | – | 2302 |
| Q08 `dictCreate -test` | zoekt | 0.605 / 0.748 / 0.832 | 1.205 / 3.141 / 5.201 | 5 | 12 | – | 0 | 5036 |
| Q08 `dictCreate -test` | zoekt_default | 0.594 / 1.142 / 1.402 | 1.380 / 2.470 / 3.252 | 5 | 12 | – | 0 | 5036 |
| Q09 `return NULL` | before_simd | 14.817 / 15.320 / 15.522 | 32.428 / 34.747 / 35.616 | 405 | 26126 | – | – | 1862692 |
| Q09 `return NULL` | splm | 13.704 / 14.216 / 14.969 | 23.204 / 27.945 / 29.626 | 405 | 26126 | – | – | 1862692 |
| Q09 `return NULL` | zoekt | 22.248 / 23.275 / 23.632 | 33.786 / 38.802 / 40.519 | 405 | 26126 | – | 0 | 2518053 |
| Q09 `return NULL` | zoekt_default | 11.401 / 12.390 / 13.563 | 17.263 / 20.598 / 21.659 | 48 | 8107 | – | 1500 | 2508693 |
| Q10 `error` | before_simd | 5.455 / 5.826 / 5.950 | 21.471 / 23.973 / 26.076 | 458 | 6712 | – | – | 427631 |
| Q10 `error` | splm | 4.078 / 4.264 / 4.308 | 8.225 / 9.691 / 10.174 | 458 | 6712 | – | – | 427631 |
| Q10 `error` | zoekt | 5.952 / 6.921 / 7.013 | 10.085 / 11.749 / 12.161 | 458 | 6712 | – | 0 | 497769 |
| Q10 `error` | zoekt_default | 5.530 / 6.565 / 6.799 | 10.051 / 12.241 / 12.684 | 425 | 6596 | – | 167 | 497771 |
| Q11 `file:\.py$ def main` | before_simd | 0.460 / 0.570 / 0.583 | 0.491 / 0.993 / 1.096 | 4 | 97 | – | – | 10014 |
| Q11 `file:\.py$ def main` | splm | 0.370 / 0.460 / 0.465 | 0.573 / 1.988 / 2.170 | 4 | 97 | – | – | 10014 |
| Q11 `file:\.py$ def main` | zoekt | 0.602 / 0.710 / 0.730 | 1.175 / 3.425 / 3.649 | 4 | 97 | – | 0 | 29074 |
| Q11 `file:\.py$ def main` | zoekt_default | 0.597 / 1.137 / 1.355 | 1.531 / 3.292 / 3.801 | 4 | 97 | – | 0 | 29074 |
| Q12 `regex:sds(new\|free\|dup)` | before_simd | 6.653 / 6.802 / 6.809 | 7.421 / 8.422 / 8.720 | 61 | 1457 | – | – | 149188 |
| Q12 `regex:sds(new\|free\|dup)` | splm | 2.562 / 2.784 / 2.787 | 3.593 / 4.565 / 4.752 | 61 | 1457 | – | – | 149188 |
| Q12 `regex:sds(new\|free\|dup)` | zoekt | 2.637 / 2.985 / 3.009 | 5.485 / 7.899 / 9.410 | 61 | 1457 | – | 0 | 423184 |
| Q12 `regex:sds(new\|free\|dup)` | zoekt_default | 2.635 / 3.399 / 3.868 | 4.792 / 6.833 / 9.531 | 61 | 1457 | – | 0 | 423184 |
| Q13 `regex:dict[A-Za-z]+Create\(` | before_simd | 0.630 / 0.739 / 0.769 | 0.911 / 2.108 / 2.436 | 0 | 0 | – | – | 52 |
| Q13 `regex:dict[A-Za-z]+Create\(` | splm | 0.586 / 0.706 / 0.720 | 0.946 / 2.223 / 2.647 | 0 | 0 | – | – | 52 |
| Q13 `regex:dict[A-Za-z]+Create\(` | zoekt | 4.246 / 4.452 / 4.493 | 7.313 / 9.118 / 9.284 | 0 | 0 | – | 0 | 492 |
| Q13 `regex:dict[A-Za-z]+Create\(` | zoekt_default | 4.117 / 4.485 / 4.839 | 6.911 / 8.804 / 8.847 | 0 | 0 | – | 0 | 492 |

## single-query-worker, base and one delta

- splm base build 328.84 ms, delta build 10.87 ms, disk 6.03 MiB, peak indexing RSS 86.67 MiB
- zoekt base build 1627.53 ms, delta build 1657.37 ms, disk 42.27 MiB, peak indexing RSS 184.00 MiB

| Engine | Idle / warm MiB | c=1 p50 / p95 / p99 ms | c=8 p50 / p95 / p99 ms | QPS c=1 / c=8 |
|---|---:|---:|---:|---:|
| before_simd | 17.31 / 67.25 | 0.800 / 26.839 / 27.635 | 6.369 / 30.511 / 31.543 | 214.6 / 878.3 |
| splm | 17.31 / 72.72 | 0.763 / 18.040 / 18.535 | 3.095 / 22.940 / 24.524 | 373.7 / 1512.8 |
| zoekt | 51.19 / 122.52 | 0.583 / 28.573 / 35.695 | 38.264 / 54.337 / 68.613 | 243.8 / 260.2 |
| zoekt_default | 51.12 / 108.92 | 0.726 / 16.445 / 18.662 | 21.165 / 38.504 / 49.111 | 320.8 / 372.0 |

### Per-query results

| Query | Engine | c=1 p50 / p95 / p99 ms | c=8 p50 / p95 / p99 ms | Files | Matches | Truncated | Skipped | Bytes |
|---|---|---:|---:|---:|---:|---:|---:|---:|
| Q01 `RARE_SENTINEL_99999` | before_simd | 0.208 / 0.275 / 0.568 | 9.086 / 13.041 / 17.871 | 0 | 0 | – | – | 52 |
| Q01 `RARE_SENTINEL_99999` | splm | 0.208 / 0.292 / 0.472 | 4.403 / 6.682 / 6.876 | 0 | 0 | – | – | 52 |
| Q01 `RARE_SENTINEL_99999` | zoekt | 0.222 / 0.500 / 0.564 | 35.956 / 48.664 / 50.844 | 0 | 0 | – | 0 | 468 |
| Q01 `RARE_SENTINEL_99999` | zoekt_default | 0.310 / 0.405 / 0.541 | 14.242 / 29.566 / 31.616 | 0 | 0 | – | 0 | 468 |
| Q02 `case:yes dictRehashMilliseconds` | before_simd | 0.318 / 0.374 / 0.383 | 6.772 / 7.432 / 10.765 | 3 | 5 | – | – | 1146 |
| Q02 `case:yes dictRehashMilliseconds` | splm | 0.318 / 0.389 / 0.421 | 3.757 / 4.687 / 4.919 | 3 | 5 | – | – | 1146 |
| Q02 `case:yes dictRehashMilliseconds` | zoekt | 0.249 / 0.419 / 0.500 | 39.815 / 50.964 / 51.797 | 3 | 5 | – | 0 | 2574 |
| Q02 `case:yes dictRehashMilliseconds` | zoekt_default | 0.313 / 0.392 / 0.394 | 18.811 / 36.756 / 37.794 | 3 | 5 | – | 0 | 2574 |
| Q03 `sym:dictCreate` | before_simd | 0.376 / 0.423 / 0.424 | 6.180 / 6.856 / 6.887 | 2 | 2 | – | – | 643 |
| Q03 `sym:dictCreate` | splm | 0.373 / 0.422 / 0.445 | 1.703 / 3.622 / 4.067 | 2 | 2 | – | – | 643 |
| Q03 `sym:dictCreate` | zoekt | 0.246 / 0.341 / 0.570 | 41.083 / 51.537 / 65.886 | 0 | 0 | – | 0 | 476 |
| Q03 `sym:dictCreate` | zoekt_default | 0.294 / 0.358 / 0.359 | 20.581 / 37.618 / 40.534 | 0 | 0 | – | 0 | 477 |
| Q04 `branch:7.2.5 dictCreate` | before_simd | 0.793 / 0.867 / 0.914 | 1.171 / 2.218 / 5.253 | 25 | 87 | – | – | 14857 |
| Q04 `branch:7.2.5 dictCreate` | splm | 0.794 / 0.862 / 0.972 | 1.788 / 3.244 / 3.703 | 25 | 87 | – | – | 14857 |
| Q04 `branch:7.2.5 dictCreate` | zoekt | 0.517 / 0.592 / 0.640 | 38.495 / 54.447 / 67.859 | 25 | 87 | – | 0 | 32064 |
| Q04 `branch:7.2.5 dictCreate` | zoekt_default | 0.627 / 0.737 / 0.800 | 21.182 / 39.216 / 46.734 | 25 | 87 | – | 0 | 32064 |
| Q05 `dictCreate` | before_simd | 0.807 / 0.950 / 1.014 | 1.152 / 2.153 / 3.174 | 26 | 89 | – | – | 15245 |
| Q05 `dictCreate` | splm | 0.794 / 0.949 / 0.975 | 1.900 / 3.378 / 3.623 | 26 | 89 | – | – | 15245 |
| Q05 `dictCreate` | zoekt | 0.478 / 0.563 / 0.573 | 37.365 / 53.311 / 67.417 | 26 | 89 | – | 0 | 33026 |
| Q05 `dictCreate` | zoekt_default | 0.594 / 1.005 / 1.173 | 25.431 / 36.418 / 45.871 | 26 | 89 | – | 0 | 33026 |
| Q06 `file:\.c$ dictFind` | before_simd | 0.746 / 0.878 / 0.909 | 1.581 / 2.052 / 2.101 | 26 | 122 | – | – | 20662 |
| Q06 `file:\.c$ dictFind` | splm | 0.717 / 0.811 / 0.837 | 2.164 / 3.482 / 4.034 | 26 | 122 | – | – | 20662 |
| Q06 `file:\.c$ dictFind` | zoekt | 0.556 / 0.651 / 0.679 | 42.960 / 55.466 / 65.773 | 26 | 122 | – | 0 | 44787 |
| Q06 `file:\.c$ dictFind` | zoekt_default | 0.701 / 1.280 / 1.321 | 26.334 / 37.155 / 45.394 | 26 | 122 | – | 0 | 44787 |
| Q07 `dictFind serverLog` | before_simd | 1.100 / 1.248 / 1.250 | 2.272 / 3.806 / 4.427 | 11 | 426 | – | – | 58235 |
| Q07 `dictFind serverLog` | splm | 1.087 / 1.184 / 1.198 | 2.513 / 3.684 / 3.907 | 11 | 426 | – | – | 58235 |
| Q07 `dictFind serverLog` | zoekt | 0.852 / 0.970 / 0.997 | 43.494 / 57.058 / 66.125 | 11 | 426 | – | 0 | 141460 |
| Q07 `dictFind serverLog` | zoekt_default | 1.003 / 2.017 / 2.050 | 24.169 / 43.824 / 48.496 | 11 | 426 | – | 0 | 141460 |
| Q08 `dictCreate -test` | before_simd | 1.038 / 1.160 / 1.168 | 2.664 / 3.912 / 3.956 | 5 | 12 | – | – | 2302 |
| Q08 `dictCreate -test` | splm | 0.656 / 0.787 / 0.849 | 1.726 / 3.113 / 3.823 | 5 | 12 | – | – | 2302 |
| Q08 `dictCreate -test` | zoekt | 0.597 / 0.758 / 0.787 | 43.858 / 56.482 / 64.355 | 5 | 12 | – | 0 | 5036 |
| Q08 `dictCreate -test` | zoekt_default | 0.718 / 1.492 / 1.507 | 25.396 / 41.844 / 44.043 | 5 | 12 | – | 0 | 5036 |
| Q09 `return NULL` | before_simd | 27.060 / 27.857 / 28.177 | 30.640 / 33.434 / 34.992 | 405 | 26126 | – | – | 1862692 |
| Q09 `return NULL` | splm | 18.142 / 18.803 / 18.858 | 23.412 / 25.396 / 26.768 | 405 | 26126 | – | – | 1862692 |
| Q09 `return NULL` | zoekt | 29.851 / 36.282 / 36.436 | 46.863 / 61.090 / 71.051 | 405 | 26126 | – | 0 | 2518053 |
| Q09 `return NULL` | zoekt_default | 16.786 / 18.800 / 18.904 | 31.428 / 45.687 / 63.198 | 48 | 8107 | – | 1500 | 2508693 |
| Q10 `error` | before_simd | 18.802 / 19.092 / 19.106 | 21.436 / 22.257 / 23.723 | 458 | 6712 | – | – | 427631 |
| Q10 `error` | splm | 6.140 / 6.599 / 6.649 | 8.489 / 10.576 / 11.391 | 458 | 6712 | – | – | 427631 |
| Q10 `error` | zoekt | 7.717 / 12.259 / 12.381 | 13.909 / 45.904 / 48.848 | 458 | 6712 | – | 0 | 497769 |
| Q10 `error` | zoekt_default | 5.732 / 12.214 / 12.309 | 21.578 / 38.536 / 39.670 | 425 | 6596 | – | 167 | 497771 |
| Q11 `file:\.py$ def main` | before_simd | 0.434 / 0.530 / 0.579 | 4.737 / 9.851 / 13.572 | 4 | 97 | – | – | 10014 |
| Q11 `file:\.py$ def main` | splm | 0.371 / 0.444 / 0.468 | 1.970 / 6.061 / 7.440 | 4 | 97 | – | – | 10014 |
| Q11 `file:\.py$ def main` | zoekt | 0.568 / 1.040 / 1.373 | 8.837 / 46.884 / 48.637 | 4 | 97 | – | 0 | 29074 |
| Q11 `file:\.py$ def main` | zoekt_default | 0.681 / 0.761 / 0.762 | 13.140 / 32.900 / 37.707 | 4 | 97 | – | 0 | 29074 |
| Q12 `regex:sds(new\|free\|dup)` | before_simd | 6.529 / 6.729 / 6.809 | 11.228 / 16.090 / 20.111 | 61 | 1457 | – | – | 149188 |
| Q12 `regex:sds(new\|free\|dup)` | splm | 2.464 / 2.694 / 2.769 | 4.832 / 7.556 / 9.152 | 61 | 1457 | – | – | 149188 |
| Q12 `regex:sds(new\|free\|dup)` | zoekt | 2.560 / 4.969 / 5.864 | 11.076 / 50.044 / 51.758 | 61 | 1457 | – | 0 | 423184 |
| Q12 `regex:sds(new\|free\|dup)` | zoekt_default | 2.754 / 2.974 / 3.020 | 20.659 / 34.239 / 35.205 | 61 | 1457 | – | 0 | 423184 |
| Q13 `regex:dict[A-Za-z]+Create\(` | before_simd | 0.746 / 0.894 / 0.903 | 10.660 / 14.317 / 18.541 | 0 | 0 | – | – | 52 |
| Q13 `regex:dict[A-Za-z]+Create\(` | splm | 0.739 / 0.830 / 0.859 | 4.632 / 7.020 / 7.477 | 0 | 0 | – | – | 52 |
| Q13 `regex:dict[A-Za-z]+Create\(` | zoekt | 4.210 / 4.451 / 7.559 | 18.240 / 49.741 / 51.227 | 0 | 0 | – | 0 | 492 |
| Q13 `regex:dict[A-Za-z]+Create\(` | zoekt_default | 4.374 / 4.515 / 4.564 | 19.460 / 31.518 / 42.950 | 0 | 0 | – | 0 | 493 |

### Zoekt plus git grep fallback

The default-limits base query is combined with a search of changed files. This simulation measures file-list assembly only.

- git_diff, c1 p50 / p95 / p99 in ms 43.824 / 57.468 / 64.034, 0 errors
- git_diff, c8 p50 / p95 / p99 in ms 78.634 / 128.984 / 139.557, 0 errors
- cached_diff, c1 p50 / p95 / p99 in ms 30.808 / 49.189 / 59.703, 0 errors
- cached_diff, c8 p50 / p95 / p99 in ms 62.670 / 145.531 / 184.977, 0 errors

## single-query-worker, 22 versions

- splm hotfix 20 total 1454.47 ms, hotfix 20 last 35.70 ms, disk 29.78 MiB, peak indexing RSS 81.45 MiB
- zoekt reindex 21 branches 10876.76 ms, reindex 22 branches 11086.34 ms, disk 213.81 MiB, peak indexing RSS 488.69 MiB

| Engine | Idle / warm MiB | c=1 p50 / p95 / p99 ms | c=8 p50 / p95 / p99 ms | QPS c=1 / c=8 |
|---|---:|---:|---:|---:|
| splm | 46.67 / 109.08 | 1.561 / 6.338 / 7.895 | 5.433 / 12.245 / 13.807 | 444.7 / 1306.9 |
| zoekt | 56.89 / 138.38 | 1.528 / 10.016 / 11.170 | 19.871 / 33.374 / 38.680 | 338.3 / 400.6 |
| zoekt_default | 56.39 / 137.70 | 1.491 / 10.278 / 11.855 | 18.031 / 30.547 / 33.391 | 338.9 / 422.0 |

### Per-query results

| Query | Engine | c=1 p50 / p95 / p99 ms | c=8 p50 / p95 / p99 ms | Files | Matches | Truncated | Skipped | Bytes |
|---|---|---:|---:|---:|---:|---:|---:|---:|
| H01 `RARE_SENTINEL_99999` | splm | 0.336 / 0.528 / 0.656 | 3.334 / 7.027 / 7.523 | 1 | 1 | – | – | 345 |
| H01 `RARE_SENTINEL_99999` | zoekt | 0.351 / 0.587 / 0.637 | 17.664 / 33.356 / 38.261 | 1 | 1 | – | 0 | 997 |
| H01 `RARE_SENTINEL_99999` | zoekt_default | 0.360 / 0.638 / 0.685 | 14.364 / 29.882 / 31.118 | 1 | 1 | – | 0 | 996 |
| H02 `dictCreate` | splm | 4.787 / 8.028 / 8.294 | 7.760 / 12.416 / 13.569 | 142 | 204 | – | – | 26491 |
| H02 `dictCreate` | zoekt | 1.416 / 2.196 / 3.228 | 20.892 / 31.163 / 37.551 | 142 | 204 | – | 0 | 45077 |
| H02 `dictCreate` | zoekt_default | 1.392 / 2.951 / 3.077 | 16.063 / 29.655 / 32.572 | 142 | 204 | – | 0 | 45077 |
| H03 `file:\.c$ dictFind` | splm | 1.792 / 2.598 / 2.739 | 7.288 / 12.415 / 13.389 | 142 | 237 | – | – | 31636 |
| H03 `file:\.c$ dictFind` | zoekt | 1.592 / 3.350 / 3.393 | 21.007 / 29.162 / 35.720 | 142 | 237 | – | 0 | 56722 |
| H03 `file:\.c$ dictFind` | zoekt_default | 1.522 / 2.880 / 3.469 | 16.510 / 29.193 / 31.153 | 142 | 237 | – | 0 | 56722 |
| H04 `regex:sds(new\|free\|dup)` | splm | 3.395 / 3.891 / 3.935 | 5.716 / 12.126 / 13.884 | 172 | 1493 | – | – | 149272 |
| H04 `regex:sds(new\|free\|dup)` | zoekt | 4.948 / 10.033 / 10.306 | 25.685 / 34.891 / 37.097 | 172 | 1493 | – | 0 | 402310 |
| H04 `regex:sds(new\|free\|dup)` | zoekt_default | 4.819 / 10.278 / 10.342 | 22.968 / 32.805 / 35.222 | 172 | 1493 | – | 0 | 402310 |
| H05 `regex:dict[A-Za-z]+Create\(` | splm | 1.222 / 1.702 / 1.884 | 4.249 / 7.500 / 7.854 | 1 | 1 | – | – | 353 |
| H05 `regex:dict[A-Za-z]+Create\(` | zoekt | 5.079 / 11.298 / 12.817 | 19.095 / 28.011 / 29.691 | 1 | 1 | – | 0 | 1017 |
| H05 `regex:dict[A-Za-z]+Create\(` | zoekt_default | 5.141 / 11.958 / 11.976 | 20.737 / 30.303 / 30.734 | 1 | 1 | – | 0 | 1017 |
| H06 `SPLM_HOTFIX_MARKER` | splm | 1.215 / 1.658 / 1.727 | 4.458 / 6.945 / 8.027 | 117 | 117 | – | – | 15056 |
| H06 `SPLM_HOTFIX_MARKER` | zoekt | 1.096 / 1.400 / 2.031 | 13.551 / 26.299 / 33.816 | 117 | 117 | – | 0 | 25515 |
| H06 `SPLM_HOTFIX_MARKER` | zoekt_default | 1.059 / 2.058 / 2.617 | 16.755 / 25.290 / 26.622 | 117 | 117 | – | 0 | 25515 |
