# Linux v5.4 benchmark status

The shallow bare clone from torvalds/linux timed out after 300 seconds on 2026-12-20 UTC. The pack was incomplete. Neither engine was indexed or queried, so there are no Linux measurements.

With a complete bare repository containing the v5.4 tag, run the following command from the project root.

```sh
python3 scripts/bench_matrix.py --corpus linux-v5.4 --source-bare /path/to/linux.git
```

The benchmark uses one base, seven queries, 100,000 match limits and ten samples per query at each of c=1 and c=8. A successful run replaces both status files.
