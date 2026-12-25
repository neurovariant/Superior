#!/usr/bin/env python3
"""Benchmark fresh splm_grepd and Zoekt servers on Redis or Linux v5.4."""

from __future__ import annotations

import argparse
import hashlib
from contextlib import contextmanager
import concurrent.futures
import http.client
import json
import math
import os
import pathlib
import platform
import shutil
import socket
import statistics
import subprocess
import tempfile
import threading
import time
from typing import Any


SECTION0_QUERIES: list[dict[str, str]] = [
    {"id": "Q01", "label": "Sentinel (zero-hit)", "query": "RARE_SENTINEL_99999"},
    {"id": "Q02", "label": "Case-sensitive rare", "query": "case:yes dictRehashMilliseconds"},
    {"id": "Q03", "label": "Symbol definition", "query": "sym:dictCreate"},
    {"id": "Q04", "label": "Branch-scoped literal", "query": "branch:7.2.5 dictCreate"},
    {"id": "Q05", "label": "Unscoped literal", "query": "dictCreate"},
    {"id": "Q06", "label": "File-filtered literal", "query": r"file:\.c$ dictFind"},
    {"id": "Q07", "label": "Multi-term AND", "query": "dictFind serverLog"},
    {"id": "Q08", "label": "Negated term", "query": "dictCreate -test"},
    {"id": "Q09", "label": "High-frequency AND", "query": "return NULL"},
    {"id": "Q10", "label": "Very high-freq token", "query": "error"},
    {"id": "Q11", "label": "Python file + phrase", "query": r"file:\.py$ def main"},
    {"id": "Q12", "label": "Regex alternation", "query": r"regex:sds(new|free|dup)"},
    {"id": "Q13", "label": "Regex char-class", "query": r"regex:dict[A-Za-z]+Create\("},
]

HOTFIX_QUERIES: list[dict[str, Any]] = [
    {"id": "H01", "label": "Hotfix ticket hit", "query": "RARE_SENTINEL_99999", "git_grep": ["-F", "RARE_SENTINEL_99999"]},
    {"id": "H02", "label": "Literal in modified C files", "query": "dictCreate", "git_grep": ["-i", "-F", "dictCreate"]},
    {"id": "H03", "label": "File-filtered literal", "query": r"file:\.c$ dictFind", "git_grep": ["-i", "-F", "dictFind"], "path_ext": ".c"},
    {"id": "H04", "label": "Regex alternation", "query": r"regex:sds(new|free|dup)", "git_grep": ["-i", "-E", r"sds(new|free|dup)"]},
    {"id": "H05", "label": "Regex char-class", "query": r"regex:dict[A-Za-z]+Create\(", "git_grep": ["-i", "-E", r"dict[A-Za-z]+Create\("]},
    {"id": "H06", "label": "Hotfix-only marker", "query": "SPLM_HOTFIX_MARKER", "git_grep": ["-i", "-F", "SPLM_HOTFIX_MARKER"]},
]


def free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return int(s.getsockname()[1])


def dir_size_bytes(path: pathlib.Path) -> int:
    total = 0
    for root, _, files in os.walk(path):
        for fn in files:
            fp = os.path.join(root, fn)
            if not os.path.islink(fp):
                total += os.path.getsize(fp)
    return total


def process_rss_bytes(pid: int) -> int:
    out = subprocess.check_output(["ps", "-o", "rss=", "-p", str(pid)], text=True).strip()
    if not out:
        return 0
    return int(out) * 1024  # ps rss is in KiB


def percentile(sorted_vals: list[float], p: float) -> float:
    if not sorted_vals:
        return 0.0
    if len(sorted_vals) == 1:
        return sorted_vals[0]
    k = (len(sorted_vals) - 1) * (p / 100.0)
    f = math.floor(k)
    c = math.ceil(k)
    if f == c:
        return sorted_vals[int(k)]
    return sorted_vals[f] * (c - k) + sorted_vals[c] * (k - f)


def summarize_latencies(lat_ms: list[float], wall_s: float) -> dict[str, float]:
    s = sorted(lat_ms)
    return {
        "count": len(s),
        "mean_ms": round(statistics.fmean(s), 3) if s else 0.0,
        "p50_ms": round(percentile(s, 50.0), 3),
        "p95_ms": round(percentile(s, 95.0), 3),
        "p99_ms": round(percentile(s, 99.0), 3),
        "min_ms": round(s[0], 3) if s else 0.0,
        "max_ms": round(s[-1], 3) if s else 0.0,
        "qps": round(len(s) / wall_s, 1) if wall_s > 0 else 0.0,
    }


def http_json(
    host: str,
    port: int,
    method: str,
    path: str,
    payload: dict[str, Any] | None = None,
    timeout: float = 120.0,
) -> tuple[int, dict[str, Any]]:
    conn = http.client.HTTPConnection(host, port, timeout=timeout)
    try:
        body = json.dumps(payload).encode("utf-8") if payload is not None else b""
        headers = {"Content-Type": "application/json"} if payload is not None else {}
        conn.request(method, path, body=body, headers=headers)
        resp = conn.getresponse()
        raw = resp.read()
        data = json.loads(raw.decode("utf-8")) if raw else {}
        return resp.status, data
    finally:
        conn.close()


def build_benchmark_bare_repo(repo_dir: pathlib.Path, source_bare: pathlib.Path) -> dict[str, Any]:
    """Construct Redis branches only inside a new, benchmark-owned directory."""
    if repo_dir.exists():
        raise FileExistsError(repo_dir)

    if (source_bare / "HEAD").is_file():
        subprocess.run(
            ["git", "clone", "--bare", str(source_bare), str(repo_dir)],
            check=True,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
    else:
        subprocess.run(
            ["git", "init", "--bare", str(repo_dir)],
            check=True,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        subprocess.run(
            [
                "git", "-C", str(repo_dir), "fetch", "--depth=1",
                "https://github.com/redis/redis.git",
                "refs/tags/7.2.5:refs/tags/7.2.5",
                "refs/tags/7.2.6:refs/tags/7.2.6",
            ],
            check=True,
        )

    # Promote tags 7.2.5 and 7.2.6 to real branches under refs/heads/
    commits: dict[str, str] = {}
    for tag in ("7.2.5", "7.2.6"):
        sha = subprocess.check_output(
            ["git", "-C", str(repo_dir), "rev-parse", f"refs/tags/{tag}^{{commit}}"],
            text=True,
        ).strip()
        subprocess.run(
            ["git", "-C", str(repo_dir), "update-ref", f"refs/heads/{tag}", sha],
            check=True,
        )
        commits[tag] = sha

    # Set HEAD to refs/heads/7.2.5
    subprocess.run(
        ["git", "-C", str(repo_dir), "symbolic-ref", "HEAD", "refs/heads/7.2.5"],
        check=True,
    )

    # List all files & all .c files in 7.2.5
    all_files = subprocess.check_output(
        ["git", "-C", str(repo_dir), "ls-tree", "-r", "--name-only", "refs/heads/7.2.5"],
        text=True,
    ).splitlines()
    c_files = sorted(f for f in all_files if f.endswith(".c"))
    assert len(c_files) >= 250, f"Expected >=250 .c files in redis 7.2.5, got {len(c_files)}"

    # Pre-read .c file blobs once via git cat-file --batch for fast deterministic fast-import
    proc = subprocess.Popen(
        ["git", "-C", str(repo_dir), "cat-file", "--batch"],
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
    )
    assert proc.stdin and proc.stdout
    c_blobs: dict[str, bytes] = {}
    for p in c_files:
        # One outstanding request: stdout can never back up while feeding stdin.
        proc.stdin.write(f"refs/heads/7.2.5:{p}\n".encode())
        proc.stdin.flush()
        hdr = proc.stdout.readline().decode("utf-8").strip()
        parts = hdr.split()
        size = int(parts[2])
        content = proc.stdout.read(size)
        if len(content) != size or proc.stdout.read(1) != b"\n":
            raise RuntimeError(f"Short cat-file response for {p}")
        c_blobs[p] = content
    proc.stdin.close()
    proc.wait()
    assert proc.returncode == 0

    # Generate 20 synthetic delta hotfix branches via git fast-import (100-250 .c files each)
    hotfix_meta: list[dict[str, Any]] = []
    fi = subprocess.Popen(
        ["git", "-C", str(repo_dir), "fast-import", "--quiet"],
        stdin=subprocess.PIPE,
    )
    assert fi.stdin
    base_sha = commits["7.2.5"]
    for idx in range(1, 21):
        branch = f"hotfix-{idx:02d}"
        n_mod = 100 + ((idx * 17) % 151)  # deterministic spread in [100, 250]
        start = (idx * 23) % len(c_files)
        selected = [c_files[(start + j) % len(c_files)] for j in range(n_mod)]
        hotfix_meta.append({"branch": branch, "modified_files": len(selected), "files": selected})

        msg = f"Synthetic delta {branch}: modify {n_mod} C files\n"
        fi.stdin.write(f"commit refs/heads/{branch}\n".encode("utf-8"))
        fi.stdin.write(b"committer SPLM Bench <bench@splm.local> 1700000000 +0000\n")
        fi.stdin.write(f"data {len(msg)}\n{msg}".encode("utf-8"))
        fi.stdin.write(f"from {base_sha}\n".encode("utf-8"))

        for j, path in enumerate(selected):
            orig = c_blobs[path]
            extra_lines = [
                f"\n/* SPLM_HOTFIX_MARKER {branch} patch={j:03d} */",
                f"static int splm_hotfix_{idx:02d}_patch_{j:03d}(void *ctx) {{",
                "    if (ctx == NULL) return 0;",
                "    /* touches dictCreate dictFind serverLog sdsnew */",
                "    return 1;",
                "}",
            ]
            if j == 0:
                extra_lines.append(
                    f"/* RARE_SENTINEL_99999 {branch} root fix */"
                )
                extra_lines.append(
                    f"void *dictHotfixPatchCreate(void) {{ return NULL; }}"
                )
            patch_bytes = ("\n".join(extra_lines) + "\n").encode("utf-8")
            new_blob = orig + patch_bytes
            fi.stdin.write(f"M 100644 inline {path}\n".encode("utf-8"))
            fi.stdin.write(f"data {len(new_blob)}\n".encode("utf-8"))
            fi.stdin.write(new_blob)
            fi.stdin.write(b"\n")

    fi.stdin.write(b"done\n")
    fi.stdin.close()
    fi.wait()
    assert fi.returncode == 0, "git fast-import failed"

    for hm in hotfix_meta:
        b = hm["branch"]
        commits[b] = subprocess.check_output(
            ["git", "-C", str(repo_dir), "rev-parse", f"refs/heads/{b}"],
            text=True,
        ).strip()

    # Pack objects cleanly so both libgit2 and git/zoekt read packed bare repo
    subprocess.run(
        ["git", "-C", str(repo_dir), "gc", "--quiet"],
        check=True,
    )

    return {
        "repo_dir": repo_dir.name,
        "total_files_7_2_5": len(all_files),
        "c_files_7_2_5": len(c_files),
        "commits": commits,
        "hotfixes": hotfix_meta,
    }


class ManagedServer:
    def __init__(self, name: str, cmd: list[str], env: dict[str, str], port: int, ready_fn):
        self.name = name
        self.cmd = cmd
        self.env = env
        self.port = port
        self.ready_fn = ready_fn
        self.proc: subprocess.Popen[bytes] | None = None

    def __enter__(self) -> "ManagedServer":
        self.proc = subprocess.Popen(
            self.cmd,
            env=self.env,
            stdout=subprocess.DEVNULL,
        )
        deadline = time.monotonic() + 30.0
        while time.monotonic() < deadline:
            if self.proc.poll() is not None:
                raise RuntimeError(f"{self.name} exited early ({self.proc.returncode})")
            try:
                if self.ready_fn(self.port):
                    return self
            except Exception:
                pass
            time.sleep(0.05)
        self.__exit__(None, None, None)
        raise TimeoutError(f"{self.name} did not become ready on port {self.port}")

    def rss_bytes(self) -> int:
        assert self.proc is not None
        return process_rss_bytes(self.proc.pid)

    def __exit__(self, exc_type, exc, tb) -> None:
        if self.proc is not None and self.proc.poll() is None:
            self.proc.terminate()
            try:
                self.proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.wait(timeout=5)


def splm_ready(port: int) -> bool:
    code, data = http_json("127.0.0.1", port, "GET", "/healthz", timeout=2.0)
    return code == 200 and data.get("status") == "ready"


def zoekt_ready(port: int) -> bool:
    code, data = http_json("127.0.0.1", port, "POST", "/api/list", {"Q": ""}, timeout=2.0)
    return code == 200 and "List" in data


def run_http_benchmark(
    port: int,
    payloads: list[dict[str, Any]],
    concurrency: int,
    iters_per_payload: int,
    rotations: list[list[dict[str, Any]]] | None = None,
) -> dict[str, Any]:
    """Run keep-alive HTTP POST /api/search benchmark at given concurrency."""
    # Warmup (single-threaded)
    warm_conn = http.client.HTTPConnection("127.0.0.1", port, timeout=30.0)
    result_counts: list[dict[str, Any]] = []
    try:
        for p in payloads:
            body = json.dumps(p).encode("utf-8")
            warm_conn.request("POST", "/api/search", body=body, headers={"Content-Type": "application/json"})
            resp = warm_conn.getresponse()
            raw = resp.read()
            if resp.status != 200:
                raise RuntimeError(f"Warmup HTTP {resp.status} for payload {p}: {raw[:200]!r}")
            res = json.loads(raw)["Result"]
            if res.get("TimedOut") or res.get("Partial"):
                raise RuntimeError(f"Partial response for {p}")
            result_counts.append({
                "MatchCount": res["MatchCount"],
                "FileCount": res["FileCount"],
                "Truncated": res.get("Truncated"),
                "FilesSkipped": res.get("FilesSkipped"),
                "response_bytes": len(raw),
                "returned_files": len(res.get("Files") or []),
            })
    finally:
        warm_conn.close()

    per_query_lat: list[list[float]] = [[] for _ in payloads]
    all_lat = []
    variants = rotations or [payloads]
    encoded = [[json.dumps(p).encode() for p in variant] for variant in variants]
    tasks = iter((i, body) for n in range(iters_per_payload)
                 for i, body in enumerate(encoded[n % len(encoded)]))
    lock = threading.Lock()

    def worker():
        rows = []
        conn = http.client.HTTPConnection("127.0.0.1", port, timeout=120)
        try:
            while True:
                with lock:
                    task = next(tasks, None)
                if task is None:
                    return rows
                idx, body = task
                start = time.perf_counter()
                conn.request("POST", "/api/search", body, {"Content-Type": "application/json"})
                resp = conn.getresponse()
                raw = resp.read()
                elapsed = (time.perf_counter() - start) * 1000
                if resp.status != 200 or b'"TimedOut":true' in raw or b'"Partial":true' in raw:
                    raise RuntimeError(f"Search failed: {resp.status} {body!r}")
                rows.append((idx, elapsed))
        finally:
            conn.close()

    start = time.perf_counter()
    with concurrent.futures.ThreadPoolExecutor(max_workers=concurrency) as pool:
        futures = [pool.submit(worker) for _ in range(concurrency)]
        for future in futures:
            for idx, elapsed in future.result():
                per_query_lat[idx].append(elapsed)
                all_lat.append(elapsed)
    wall_s = time.perf_counter() - start

    per_query_stats = []
    for idx, q_lats in enumerate(per_query_lat):
        st = summarize_latencies(q_lats, wall_s)
        st.update(result_counts[idx])
        per_query_stats.append(st)

    return {
        "concurrency": concurrency,
        "errors": 0,
        "wall_s": round(wall_s, 3),
        "overall": summarize_latencies(all_lat, wall_s),
        "per_query": per_query_stats,
    }


def run_zoekt_git_grep_fallback(
    zoekt_port: int,
    repo_dir: str,
    hotfix_branches: list[str],
    hotfix_files_map: dict[str, list[str]],
    concurrency: int,
    iters_per_query: int,
    include_git_diff: bool = True,
) -> dict[str, Any]:
    """
    Simulate Zoekt production hotfix fallback:
      1. HTTP POST /api/search on Zoekt for `branch:7.2.5 <query>`
      2. (if include_git_diff) `git diff --name-only 7.2.5 hotfix-NN`
      3. `git grep <pattern> hotfix-NN -- <changed_files>`
      4. Filter changed files from Zoekt base result and merge git grep hits.
    """
    tasks: list[tuple[int, str]] = []
    for it in range(iters_per_query):
        b = hotfix_branches[it % len(hotfix_branches)]
        for q_idx in range(len(HOTFIX_QUERIES)):
            tasks.append((q_idx, b))

    # Warmup 1 pass
    for q_idx, hq in enumerate(HOTFIX_QUERIES):
        b = hotfix_branches[0]
        _exec_fallback_once(zoekt_port, repo_dir, b, hq, hotfix_files_map[b], include_git_diff)

    per_query_lat: list[list[float]] = [[] for _ in HOTFIX_QUERIES]
    all_lat: list[float] = []
    sample_counts: list[dict[str, int]] = [{"file_count": 0} for _ in HOTFIX_QUERIES]
    errors = 0

    if concurrency == 1:
        conn = http.client.HTTPConnection("127.0.0.1", zoekt_port, timeout=30.0)
        t_wall_0 = time.perf_counter()
        try:
            for q_idx, b in tasks:
                hq = HOTFIX_QUERIES[q_idx]
                t0 = time.perf_counter()
                fc, ok = _exec_fallback_once(
                    zoekt_port, repo_dir, b, hq, hotfix_files_map[b], include_git_diff, conn=conn
                )
                dt_ms = (time.perf_counter() - t0) * 1000.0
                if not ok:
                    errors += 1
                if sample_counts[q_idx]["file_count"] == 0 and fc > 0:
                    sample_counts[q_idx]["file_count"] = fc
                per_query_lat[q_idx].append(dt_ms)
                all_lat.append(dt_ms)
        finally:
            conn.close()
        wall_s = time.perf_counter() - t_wall_0
    else:
        lock = threading.Lock()
        cursor = [0]

        def worker() -> tuple[list[tuple[int, float, int]], int]:
            conn = http.client.HTTPConnection("127.0.0.1", zoekt_port, timeout=30.0)
            local_res: list[tuple[int, float, int]] = []
            local_err = 0
            try:
                while True:
                    with lock:
                        pos = cursor[0]
                        if pos >= len(tasks):
                            break
                        cursor[0] = pos + 1
                    q_idx, b = tasks[pos]
                    hq = HOTFIX_QUERIES[q_idx]
                    t0 = time.perf_counter()
                    fc, ok = _exec_fallback_once(
                        zoekt_port, repo_dir, b, hq, hotfix_files_map[b], include_git_diff, conn=conn
                    )
                    dt_ms = (time.perf_counter() - t0) * 1000.0
                    if not ok:
                        local_err += 1
                    local_res.append((q_idx, dt_ms, fc))
            finally:
                conn.close()
            return local_res, local_err

        t_wall_0 = time.perf_counter()
        with concurrent.futures.ThreadPoolExecutor(max_workers=concurrency) as ex:
            futs = [ex.submit(worker) for _ in range(concurrency)]
            for f in futs:
                rows, e = f.result()
                errors += e
                for q_idx, dt_ms, fc in rows:
                    per_query_lat[q_idx].append(dt_ms)
                    all_lat.append(dt_ms)
                    if sample_counts[q_idx]["file_count"] == 0 and fc > 0:
                        sample_counts[q_idx]["file_count"] = fc
        wall_s = time.perf_counter() - t_wall_0

    per_query_stats = []
    for idx, q_lats in enumerate(per_query_lat):
        st = summarize_latencies(q_lats, wall_s)
        st["file_count"] = sample_counts[idx]["file_count"]
        per_query_stats.append(st)

    return {
        "concurrency": concurrency,
        "include_git_diff": include_git_diff,
        "errors": errors,
        "wall_s": round(wall_s, 3),
        "overall": summarize_latencies(all_lat, wall_s),
        "per_query": per_query_stats,
    }


def _exec_fallback_once(
    zoekt_port: int,
    repo_dir: str,
    branch: str,
    hq: dict[str, Any],
    precomputed_changed: list[str],
    include_git_diff: bool,
    conn: http.client.HTTPConnection | None = None,
) -> tuple[int, bool]:
    # Step 1: Zoekt query on base release 7.2.5
    q = f"branch:7.2.5 {hq['query']}"
    body = json.dumps({"Q": q, "Opts": {"MaxDocDisplayCount": 50}}).encode("utf-8")
    close_after = False
    if conn is None:
        conn = http.client.HTTPConnection("127.0.0.1", zoekt_port, timeout=30.0)
        close_after = True
    try:
        conn.request("POST", "/api/search", body=body, headers={"Content-Type": "application/json"})
        resp = conn.getresponse()
        raw = resp.read()
        if resp.status != 200:
            return 0, False
        zdata = json.loads(raw).get("Result", {})
    finally:
        if close_after:
            conn.close()

    # Step 2: Changed files list (real git diff or pre-cached)
    if include_git_diff:
        diff_out = subprocess.check_output(
            ["git", "-C", repo_dir, "diff", "--name-only", "refs/heads/7.2.5", f"refs/heads/{branch}"],
            text=True,
        )
        changed = [ln for ln in diff_out.splitlines() if ln]
    else:
        changed = precomputed_changed

    changed_set = set(changed)
    path_ext = hq.get("path_ext")
    grep_paths = [p for p in changed if (not path_ext or p.endswith(path_ext))]

    # Step 3: git grep over changed files in hotfix branch
    delta_files: set[str] = set()
    if grep_paths:
        cmd = ["git", "-C", repo_dir, "grep", "-l", *hq["git_grep"], f"refs/heads/{branch}", "--", *grep_paths]
        r = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)
        # git grep exits 0 on matches, 1 on no matches
        if r.returncode not in (0, 1):
            return 0, False
        for ln in r.stdout.splitlines():
            # format: refs/heads/hotfix-01:path/to/file.c
            colon = ln.find(":")
            if colon != -1:
                delta_files.add(ln[colon + 1:])

    # Step 4: Merge base files minus changed + delta matched files
    base_files = {
        f.get("FileName", "")
        for f in (zdata.get("Files") or [])
        if f.get("FileName", "") not in changed_set
    }
    merged_count = len(base_files | delta_files)
    return merged_count, True


KERNEL_QUERIES = [
    {"id": f"K{i:02}", "query": q} for i, q in enumerate([
        "RARE_SENTINEL_99999", "kmalloc", "mutex_lock", "sym:kfree",
        r"file:\.c$ schedule", "return NULL", r"regex:alloc_[a-z]+_pages\(",
    ], 1)
]
EQUAL_LIMITS = {"ShardMaxMatchCount": 100000, "TotalMaxMatchCount": 100000}


def binary_info(binary):
    path = pathlib.Path(binary)
    info = {"binary": path.name, "sha256": hashlib.sha256(path.read_bytes()).hexdigest()}
    if "zoekt" in path.name and shutil.which("go"):
        lines = subprocess.check_output(["go", "version", "-m", binary], text=True).splitlines()
        info["version"] = next(line.split()[2] for line in lines if line.startswith("\tmod\t"))
    return info


@contextmanager
def monitor_indexer(proc, stats):
    """Sample only the indexer process. Stop well before a 32 GiB host fills."""
    done = threading.Event()
    exceeded = threading.Event()

    def sample():
        while not done.is_set():
            try:
                rss = process_rss_bytes(proc.pid)
            except subprocess.CalledProcessError:
                return
            stats["peak_index_rss_bytes"] = max(stats.get("peak_index_rss_bytes", 0), rss)
            if rss >= 16 * 1024**3:
                exceeded.set()
                proc.kill()
                return
            done.wait(0.05)

    thread = threading.Thread(target=sample)
    thread.start()
    try:
        yield
    finally:
        done.set()
        thread.join()
        if exceeded.is_set():
            raise MemoryError("Indexer reached 16 GiB RSS, benchmark stopped")


def prepare_kernel(work, source):
    repo = work / "linux.git"
    if source:
        subprocess.run(["git", "clone", "--bare", "--no-hardlinks", source, repo], check=True)
    else:
        subprocess.run(["git", "clone", "--bare", "--depth", "1", "--branch", "v5.4",
                        "https://github.com/torvalds/linux.git", repo], check=True, timeout=300)
    git = ["git", "-C", repo]
    commit = subprocess.check_output(git + ["rev-parse", "refs/tags/v5.4^{commit}"], text=True).strip()
    tree = subprocess.check_output(git + ["ls-tree", "-rz", commit])
    blobs = sum(entry.startswith(b"blob ", 7) for entry in tree.split(b"\0"))
    if blobs != 65701:
        raise ValueError(f"Expected 65701 kernel blobs, found {blobs}")
    subprocess.run(git + ["update-ref", "refs/heads/v5.4", commit], check=True)
    return repo, {"commit": commit, "blobs": blobs}


def daemon(binary, data, single, zoekt=False):
    port = free_port()
    address = f"127.0.0.1:{port}"
    env = os.environ.copy()
    if zoekt:
        cmd = [binary, "-index", str(data), "-listen", address, "-rpc"]
        if single:
            env["GOMAXPROCS"] = "1"
    else:
        cmd = [binary, "--listen", address, "--data-dir", str(data),
               "--max-concurrent-queries", "4" if single else "16",
               "--query-timeout-ms", "120000"]
        if single:
            cmd.extend(["--threads", "1"])
    return ManagedServer(pathlib.Path(binary).name, cmd, env, port,
                         zoekt_ready if zoekt else splm_ready)


def index_splm(args, data, repo, branches, single):
    stats = {}
    times = []
    with daemon(args.splm_grepd, data, single) as server, monitor_indexer(server.proc, stats):
        for branch in branches:
            payload = {"git_dir": str(repo), "label": branch, "commit": f"refs/heads/{branch}",
                       "layer_id": branch}
            if branch in ("7.2.5", "v5.4"):
                payload.update(type="base", repo=repo.stem)
            else:
                payload.update(type="delta", parent_layer_id="7.2.5")
            start = time.perf_counter()
            status, response = http_json("127.0.0.1", server.port, "POST", "/api/layers/build",
                                         payload, timeout=600)
            times.append(round((time.perf_counter() - start) * 1000, 2))
            if status != 200:
                raise RuntimeError(f"{branch}: {response}")
    if len(times) == 20:
        stats.update(hotfix_20_total_ms=round(sum(times), 2), hotfix_20_last_ms=times[-1])
    else:
        stats.update(base_build_ms=times[0])
        if len(times) == 2:
            stats.update(delta_build_ms=times[1])
    return dict(stats, disk_bytes=dir_size_bytes(data))


def index_zoekt(args, data, repo, branches, single):
    env = os.environ.copy()
    cmd = [args.zoekt_index, "-index", str(data)]
    if single:
        env["GOMAXPROCS"] = "1"
        cmd += ["-parallelism", "1"]
    stats = {}
    for n in range(max(1, len(branches) - 1), len(branches) + 1):
        start = time.perf_counter()
        with subprocess.Popen(cmd + ["-branches", ",".join(branches[:n]), str(repo)], env=env) as proc:
            try:
                with monitor_indexer(proc, stats):
                    rc = proc.wait(timeout=600)
                    ms = round((time.perf_counter() - start) * 1000, 2)
            except BaseException:
                proc.kill()
                raise
        if rc:
            raise RuntimeError(f"zoekt-git-index exited with {rc}")
        key = {1: "base_build_ms", 2: "delta_build_ms"}.get(n, f"reindex_{n}_branches_ms")
        stats[key] = ms
    return dict(stats, disk_bytes=dir_size_bytes(data))


def measure(args, server, queries, equal, hotfixes, zoekt):
    def payload(query, branch):
        opts = {"MaxDocDisplayCount": 50}
        if equal and zoekt:
            opts.update(EQUAL_LIMITS)
        req = {"Q": query, "Opts": opts}
        if branch and zoekt:
            req["Q"] = f"branch:{branch} {query}"
        elif branch:
            req["Scope"] = {"Repo": "redis", "Layers": ["7.2.5", branch]}
        return req

    payloads = [[payload(q["query"], b) for q in queries] for b in hotfixes or [None]]
    timings = {}
    for c in (1, 8):
        iters = getattr(args, ("hotfix_" if hotfixes else "") + f"iters_c{c}")
        timings[f"c{c}"] = run_http_benchmark(server.port, payloads[0], c, iters, payloads)
    return timings


def git_grep_file_set(
    repo_dir: pathlib.Path,
    branch: str,
    hq: dict[str, Any],
) -> list[str]:
    cmd = ["git", "-C", str(repo_dir), "grep", "-l", "-I", *hq["git_grep"], f"refs/heads/{branch}"]
    proc = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)
    if proc.returncode not in (0, 1):
        raise RuntimeError(f"git grep failed ({proc.returncode}): {' '.join(cmd)}")
    path_ext = hq.get("path_ext")
    prefix = f"refs/heads/{branch}:"
    files: set[str] = set()
    for line in proc.stdout.splitlines():
        if line.startswith(prefix):
            p = line[len(prefix):]
            if not path_ext or p.endswith(path_ext):
                files.add(p)
    return sorted(files)


def file_set_sha256(paths: list[str]) -> str:
    payload = "\n".join(sorted(set(paths))).encode("utf-8")
    return hashlib.sha256(payload).hexdigest()[:16]


def verify_splm_git_parity(
    port: int,
    repo_dir: pathlib.Path,
    branch: str,
    layers: list[str],
    queries: list[dict[str, Any]],
) -> list[dict[str, Any]]:
    """Verify exact file-set SHA-256 parity between splm_grepd and git grep (exit 2 on mismatch)."""
    rows: list[dict[str, Any]] = []
    for hq in queries:
        req = {
            "Q": hq["query"],
            "Opts": {"MaxDocDisplayCount": 0, "Explain": True},
            "Scope": {"Repo": "redis", "Layers": layers},
        }
        status, data = http_json("127.0.0.1", port, "POST", "/api/search", req, timeout=60.0)
        if status != 200:
            raise RuntimeError(f"Parity query failed ({status}) for {hq['id']} on {branch}: {data}")
        res = data["Result"]
        splm_files = sorted({f["FileName"] for f in (res.get("Files") or [])})
        git_files = git_grep_file_set(repo_dir, branch, hq)
        splm_sha = file_set_sha256(splm_files)
        git_sha = file_set_sha256(git_files)
        if splm_sha != git_sha:
            only_splm = sorted(set(splm_files) - set(git_files))[:10]
            only_git = sorted(set(git_files) - set(splm_files))[:10]
            print(
                f"PARITY MISMATCH {branch} {hq['id']} ({hq['query']}): "
                f"splm={len(splm_files)} ({splm_sha}) vs git={len(git_files)} ({git_sha})\n"
                f"  only_in_splm={only_splm}\n  only_in_git={only_git}",
                flush=True,
            )
            raise SystemExit(2)
        ex = res.get("Explain") or {}
        rows.append({
            "branch": branch,
            "id": hq["id"],
            "query": hq["query"],
            "file_count": len(splm_files),
            "sha256": splm_sha,
            "pruning_ratio": round(float(ex.get("PruningRatio", 0.0)), 4),
            "duration_us": int(ex.get("DurationUs", 0)),
        })
    return rows


def run_suite(args, work, repo, corpus, single, kernel):
    queries = KERNEL_QUERIES if kernel else SECTION0_QUERIES
    branches = ["v5.4"] if kernel else ["7.2.5", "7.2.6"]
    hotfixes = [h["branch"] for h in corpus.get("hotfixes", [])]
    output = {}
    for extended in ([False, True] if single and hotfixes else [False]):
        group = "hotfix" if extended else "base"
        results = output[group] = {"indexing": {}, "serving": {}}
        for zoekt in (False, True):
            engine = "zoekt" if zoekt else "splm"
            data = work / engine
            data.mkdir(exist_ok=True)
            print("Indexing", group, engine, flush=True)
            if zoekt:
                stats = index_zoekt(args, data, repo, branches + (hotfixes if extended else []), single)
            else:
                stats = index_splm(args, data, repo, hotfixes if extended else branches, single)
            results["indexing"][engine] = stats
            runs = [(engine, args.zoekt_web if zoekt else args.splm_grepd, True)]
            if zoekt and not kernel:
                runs.append(("zoekt_default", args.zoekt_web, False))
            if not zoekt and args.before_simd and not extended:
                runs.insert(0, ("before_simd", args.before_simd, True))
            for label, binary, equal in runs:
                with daemon(binary, data, single, zoekt) as server:
                    if not zoekt:
                        _, health = http_json("127.0.0.1", server.port, "GET", "/healthz")
                        if health["layers"] != (22 if extended else len(branches)):
                            raise RuntimeError(f"Unexpected layer count: {health}")
                    idle = server.rss_bytes()
                    if not zoekt and extended and args.verify_parity:
                        results["parity"] = verify_splm_git_parity(
                            server.port, repo, hotfixes[0], ["7.2.5", hotfixes[0]], HOTFIX_QUERIES
                        )
                    times = measure(args, server, HOTFIX_QUERIES if extended else queries,
                                    equal, hotfixes if extended else [], zoekt)
                    results["serving"][label] = dict(times, idle_rss_bytes=idle,
                                                     warm_rss_bytes=server.rss_bytes())
                    print(group, label, times["c1"]["overall"], flush=True)
                    if single and not extended and label == "zoekt_default":
                        changed = {h["branch"]: h["files"] for h in corpus["hotfixes"]}
                        output["fallback"] = {}
                        for diff in (True, False):
                            key = "git_diff" if diff else "cached_diff"
                            output["fallback"][key] = {
                                f"c{c}": run_zoekt_git_grep_fallback(
                                    server.port, str(repo), hotfixes, changed, c,
                                    getattr(args, f"hotfix_iters_c{c}"), diff) for c in (1, 8)
                            }
        for c in ("c1", "c8"):
            samples = {k: v[c]["per_query"] for k, v in results["serving"].items()}
            for i, row in enumerate(samples["splm"]):
                other = samples["zoekt"][i]
                if extended or (not kernel and i == 1):
                    if not row["FileCount"] or row["FileCount"] != other["FileCount"]:
                        raise ValueError(f"{group} query {i+1}: {row} vs {other}")
                if kernel and i != 3:
                    for result in (row, other):
                        if bool(result["FileCount"]) != (i != 0):
                            raise ValueError(f"Unexpected kernel query {i+1}: {result}")
                if "before_simd" in samples:
                    for key in ("FileCount", "MatchCount", "Truncated"):
                        if row[key] != samples["before_simd"][i][key]:
                            raise ValueError(f"SIMD mismatch at {i + 1}: {key}")
    return output


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--corpus", choices=["redis", "linux-v5.4"], default="redis")
    parser.add_argument("--splm-grepd", default="build/server-rel/splm_grepd")
    parser.add_argument("--splm-revision", default="local build", help="Source revision of the measured daemon")
    parser.add_argument("--before-simd", help="Optional daemon differing only in the CI literal filter")
    for name, binary in [("index", "zoekt-git-index"), ("web", "zoekt-webserver")]:
        parser.add_argument("--zoekt-" + name, default=shutil.which(binary) or str(pathlib.Path.home() / "go/bin" / binary))
    parser.add_argument("--source-bare", type=pathlib.Path)
    parser.add_argument("--repo-dir", type=pathlib.Path, help="Parent for a unique temporary workspace")
    parser.add_argument("--out-dir", type=pathlib.Path, default=pathlib.Path("reports/splm_grep_server"))
    parser.add_argument("--iters-c1", type=int)
    parser.add_argument("--iters-c8", type=int)
    parser.add_argument("--hotfix-iters-c1", type=int, default=20)
    parser.add_argument("--hotfix-iters-c8", type=int, default=24)
    parser.add_argument("--no-verify-parity", dest="verify_parity", action="store_false",
                        help="Skip SHA-256 file-set parity verification against git grep")
    parser.add_argument("--parity-only", action="store_true",
                        help="Verify splm_grepd == git grep SHA-256 parity across branches without Zoekt")
    args = parser.parse_args()
    kernel = args.corpus == "linux-v5.4"
    args.iters_c1 = args.iters_c1 or (10 if kernel else 25)
    args.iters_c8 = args.iters_c8 or (10 if kernel else 40)
    if any(v <= 0 for v in [args.iters_c1, args.iters_c8, args.hotfix_iters_c1, args.hotfix_iters_c8]):
        parser.error("Iterations must be positive")
    if args.source_bare and not args.source_bare.is_dir():
        parser.error("Missing --source-bare")
    if args.source_bare and args.repo_dir and args.repo_dir.resolve().is_relative_to(args.source_bare.resolve()):
        parser.error("Choose a workspace outside --source-bare")
    if args.repo_dir:
        args.repo_dir.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=args.repo_dir) as tmp:
        root = pathlib.Path(tmp).resolve()
        if kernel:
            repo, corpus = prepare_kernel(root, args.source_bare)
        else:
            repo = root / "redis.git"
            corpus = build_benchmark_bare_repo(repo, args.source_bare or pathlib.Path("/tmp/splm_p1_public_bare.git"))
        if args.parity_only:
            data = root / "parity_data"
            data.mkdir()
            hotfixes = [h["branch"] for h in corpus.get("hotfixes", [])][:5]
            index_splm(args, data, repo, ["7.2.5", "7.2.6"], single=False)
            index_splm(args, data, repo, hotfixes, single=False)
            all_rows: list[dict[str, Any]] = []
            with daemon(args.splm_grepd, data, single=False, zoekt=False) as server:
                all_rows.extend(verify_splm_git_parity(server.port, repo, "7.2.5", ["7.2.5"], HOTFIX_QUERIES))
                all_rows.extend(verify_splm_git_parity(server.port, repo, "7.2.6", ["7.2.5", "7.2.6"], HOTFIX_QUERIES))
                for hf in hotfixes:
                    all_rows.extend(verify_splm_git_parity(server.port, repo, hf, ["7.2.5", hf], HOTFIX_QUERIES))
            print(f"Verified {len(all_rows)}/{len(all_rows)} queries (SHA-256 exact match vs git grep):", flush=True)
            sample = all_rows[:6] + all_rows[12:18]
            for r in sample:
                print(
                    f"  {r['branch']:10s} {r['id']} files={r['file_count']:4d} "
                    f"sha256={r['sha256']} prune={r['pruning_ratio']*100:5.1f}% "
                    f"dur={r['duration_us']}us",
                    flush=True,
                )
            return
        report = {
            "timestamp_utc": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
            "splm_revision": args.splm_revision,
            "host": platform.platform(), "cpus": os.cpu_count(), "corpus": args.corpus,
            "binaries": {key: binary_info(value) for key, value in vars(args).items()
                         if key in ("splm_grepd", "before_simd", "zoekt_web", "zoekt_index") and value},
            "source": {k: v for k, v in corpus.items() if k != "hotfixes"},
            "queries": KERNEL_QUERIES if kernel else SECTION0_QUERIES,
            "hotfix_queries": [] if kernel else HOTFIX_QUERIES,
            "equal_limits": EQUAL_LIMITS, "runs": {},
        }
        for single in ([False] if kernel else [False, True]):
            mode = "single-query-worker" if single else "default-workers"
            work = root / mode
            work.mkdir()
            report["runs"][mode] = run_suite(args, work, repo, corpus, single, kernel)
    args.out_dir.mkdir(parents=True, exist_ok=True)
    base = args.out_dir / ("linux_v5_4_bench" if kernel else "bench_matrix")
    base.with_suffix(".json").write_text(json.dumps(report, indent=2) + "\n")
    base.with_suffix(".md").write_text(render_markdown(report))


def render_markdown(report):
    def mib(size):
        return f"{size / 2**20:.2f}"

    def percentiles(stats):
        return " / ".join(f"{stats[p + '_ms']:.3f}" for p in ("p50", "p95", "p99"))

    kernel = report["corpus"] == "linux-v5.4"
    lines = [
        "# splm_grepd and Zoekt on " + ("Linux v5.4" if kernel else "Redis 7.2.5 and 7.2.6"),
        "", f"Measured {report['timestamp_utc']} on {report['host']} with {report['cpus']} logical CPUs.",
        "", "Each server starts fresh from the completed disk index. RSS is sampled after readiness "
        "and after both concurrency runs. Indexing peaks use 50 ms process samples and can miss short spikes. "
        "Disk sizes sum file lengths. Timings include HTTP transfer over loopback with keep-alive.",
        "", "SPLM uses its built-in 100,000 match cap. Zoekt equal-work requests set both "
        "`ShardMaxMatchCount` and `TotalMaxMatchCount` to 100,000. Both request 50 displayed documents. "
        "Equal limits do not guarantee identical results, particularly for symbols. "
        "Counts, skipped files and body bytes describe the c=1 warmup response. A dash means the "
        "server omitted the field. In particular Zoekt can skip files without emitting `Truncated`.",
        "", "## Binaries", "",
    ]
    for name, binary in report["binaries"].items():
        version = binary.get("version", report.get("splm_revision", "local build"))
        lines.append(f"- `{binary['binary']}` ({version}), SHA-256 `{binary['sha256']}`")
    if not kernel:
        lines += [
            "", "## Reading the Redis results", "",
            "- The base has 1,583 paths. Each of the 20 synthetic hotfixes changes 100–250 C files "
            "relative to 7.2.5. Hotfix queries rotate branches and sample counts on hotfix-01.",
            "- `zoekt_default` leaves match limits unset. Compare Q09 and Q10 with `zoekt` "
            "to see how many files default limits skip. Q09 is a two-term AND.",
            "- Q02 uses `case:yes dictRehashMilliseconds` because `case:yes PoolCache` has no "
            "hits in the base. Q03 depends on symbol extraction and the available ctags implementation.",
            "- Single-query-worker mode uses `--threads 1 --max-concurrent-queries 4` and "
            "`GOMAXPROCS=1` with Zoekt indexing parallelism 1. macOS has no Linux CFS CPU quota. "
            "Up to four simultaneous SPLM searches may run across cores.",
        ]
        if "before_simd" in report["binaries"]:
            lines.append("- The before_simd daemon uses the previous first-byte filter on the same "
                         "index with the cache and merge changes retained. These sequential samples "
                         "are sensitive to host activity and execution order.")
    else:
        lines += ["", f"One base at `{report['source']['commit']}` with {report['source']['blobs']:,} Git blobs."]
    for mode, groups in report["runs"].items():
        for group, result in groups.items():
            if group == "fallback":
                lines.extend(["", "### Zoekt plus git grep fallback", "",
                              "The default-limits base query is combined with a search of changed files. "
                              "This simulation measures file-list assembly only.", ""])
                for name, times in result.items():
                    for c, stats in times.items():
                        lines.append(f"- {name}, {c} p50 / p95 / p99 in ms {percentiles(stats['overall'])}, "
                                     f"{stats['errors']} errors")
                continue
            hotfix = group == "hotfix"
            queries = report["hotfix_queries" if hotfix else "queries"]
            title = "22 versions" if hotfix else ("base" if kernel else "base and one delta")
            lines += ["", f"## {mode}, {title}", ""]
            for engine, stats in result["indexing"].items():
                times = ", ".join(f"{k[:-3].replace('_', ' ')} {v:.2f} ms"
                                  for k, v in stats.items() if k.endswith("_ms"))
                lines.append(f"- {engine} {times}, disk {mib(stats['disk_bytes'])} MiB, "
                             f"peak indexing RSS {mib(stats['peak_index_rss_bytes'])} MiB")
            lines += ["", "| Engine | Idle / warm MiB | c=1 p50 / p95 / p99 ms | c=8 p50 / p95 / p99 ms | QPS c=1 / c=8 |",
                      "|---|---:|---:|---:|---:|"]
            for engine, run in result["serving"].items():
                a, b = run["c1"]["overall"], run["c8"]["overall"]
                lines.append(f"| {engine} | {mib(run['idle_rss_bytes'])} / {mib(run['warm_rss_bytes'])} "
                             f"| {percentiles(a)} | {percentiles(b)} | {a['qps']} / {b['qps']} |")
            lines += ["", "### Per-query results", "",
                      "| Query | Engine | c=1 p50 / p95 / p99 ms | c=8 p50 / p95 / p99 ms | Files | Matches | Truncated | Skipped | Bytes |",
                      "|---|---|---:|---:|---:|---:|---:|---:|---:|"]
            for i, q in enumerate(queries):
                query = q["query"].replace("|", r"\|")
                for engine, run in result["serving"].items():
                    first, eight = (run[c]["per_query"][i] for c in ("c1", "c8"))
                    counts = " | ".join(str(first[k]) if first[k] is not None else "–"
                                        for k in ("FileCount", "MatchCount", "Truncated", "FilesSkipped", "response_bytes"))
                    lines.append(f"| {q['id']} `{query}` | {engine} | {percentiles(first)} | "
                                 f"{percentiles(eight)} | {counts} |")
            if result.get("parity"):
                lines += ["", "### SHA-256 parity vs `git grep`", "",
                          "| Branch | Query | Files | File-set SHA-256 | Trigram pruning | Duration (us) |",
                          "|---|---|---:|---|---:|---:|"]
                for p in result["parity"]:
                    lines.append(
                        f"| `{p['branch']}` | {p['id']} `{p['query'].replace('|', r'\\|')}` "
                        f"| {p['file_count']} | `{p['sha256']}` | {p['pruning_ratio'] * 100:.1f}% | {p['duration_us']} |"
                    )
    return "\n".join(lines) + "\n"


if __name__ == "__main__":
    main()
