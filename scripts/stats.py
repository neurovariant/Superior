#!/usr/bin/env python3
"""All-format download, GitHub traffic, and optional opt-in telemetry dashboard for Superior.

Usage:
  python3 scripts/stats.py
  python3 scripts/stats.py --json
  python3 scripts/stats.py --log ~/superior-stats.jsonl
  python3 scripts/stats.py --telemetry-url https://sup-telemetry.<subd>.workers.dev/v1/stats
"""

from __future__ import annotations

import argparse
import datetime as dt
import json
import os
import shutil
import subprocess
import sys
import urllib.error
import urllib.request
from typing import Any


def gh_api_json(path: str) -> Any | None:
    if shutil.which("gh"):
        proc = subprocess.run(
            ["gh", "api", path],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        if proc.returncode == 0:
            return json.loads(proc.stdout)
        return None

    url = f"https://api.github.com/{path.lstrip('/')}"
    headers = {"Accept": "application/vnd.github+json", "User-Agent": "superior-stats"}
    token = os.environ.get("GITHUB_TOKEN") or os.environ.get("GH_TOKEN")
    if token:
        headers["Authorization"] = f"Bearer {token}"
    req = urllib.request.Request(url, headers=headers)
    try:
        with urllib.request.urlopen(req, timeout=10) as resp:
            return json.loads(resp.read().decode("utf-8"))
    except urllib.error.URLError:
        return None


def fetch_telemetry_stats(url: str, token: str) -> dict[str, Any] | None:
    headers = {"User-Agent": "superior-stats"}
    if token:
        headers["Authorization"] = f"Bearer {token}"
    req = urllib.request.Request(url, headers=headers)
    try:
        with urllib.request.urlopen(req, timeout=10) as resp:
            return json.loads(resp.read().decode("utf-8"))
    except Exception as exc:
        return {"error": str(exc)}


def classify_asset(name: str) -> str:
    if name.startswith("superior-") and name.endswith("-src.tar.gz"):
        return "homebrew_src"
    if name == "sup-macos-arm64.tar.gz":
        return "macos_arm64"
    if name == "sup-linux-x86_64.tar.gz":
        return "linux_x86_64"
    if name == "sup-linux-arm64.tar.gz":
        return "linux_arm64"
    if name == "install.sh":
        return "install_sh"
    if name == "SHA256SUMS":
        return "checksums"
    return "other"


def collect_snapshot(repo: str, telemetry_url: str, telemetry_token: str) -> dict[str, Any]:
    now_utc = dt.datetime.now(dt.timezone.utc)
    repo_info = gh_api_json(f"repos/{repo}") or {}
    releases = gh_api_json(f"repos/{repo}/releases?per_page=100") or []
    clones = gh_api_json(f"repos/{repo}/traffic/clones")
    views = gh_api_json(f"repos/{repo}/traffic/views")

    totals = {
        "macos_arm64": 0,
        "linux_x86_64": 0,
        "linux_arm64": 0,
        "homebrew_src": 0,
        "other": 0,
        "install_sh": 0,
        "checksums": 0,
    }
    per_release = []

    for rel in releases:
        tag = rel.get("tag_name", "")
        counts = {k: 0 for k in totals}
        for asset in rel.get("assets", []):
            bucket = classify_asset(asset.get("name", ""))
            dl = int(asset.get("download_count", 0))
            counts[bucket] += dl
            totals[bucket] += dl
        install_archives = (
            counts["macos_arm64"]
            + counts["linux_x86_64"]
            + counts["linux_arm64"]
            + counts["homebrew_src"]
            + counts["other"]
        )
        per_release.append(
            {
                "tag": tag,
                "published_at": rel.get("published_at", ""),
                "install_archives": install_archives,
                **counts,
            }
        )

    total_install_archives = (
        totals["macos_arm64"]
        + totals["linux_x86_64"]
        + totals["linux_arm64"]
        + totals["homebrew_src"]
        + totals["other"]
    )

    snapshot: dict[str, Any] = {
        "date_utc": now_utc.strftime("%Y-%m-%d"),
        "timestamp_utc": now_utc.strftime("%Y-%m-%dT%H:%M:%SZ"),
        "repo": repo,
        "github": {
            "stars": int(repo_info.get("stargazers_count", 0)),
            "forks": int(repo_info.get("forks_count", 0)),
            "watchers": int(repo_info.get("subscribers_count", 0)),
        },
        "downloads": {
            "total_install_archives": total_install_archives,
            "by_format": {
                "macos_arm64": totals["macos_arm64"],
                "linux_x86_64": totals["linux_x86_64"],
                "linux_arm64": totals["linux_arm64"],
                "homebrew_src": totals["homebrew_src"],
                "other": totals["other"],
            },
            "install_sh_fetches": totals["install_sh"],
            "per_release": per_release,
        },
        "traffic_14d": {
            "clones_count": clones.get("count") if isinstance(clones, dict) else None,
            "clones_uniques": clones.get("uniques") if isinstance(clones, dict) else None,
            "views_count": views.get("count") if isinstance(views, dict) else None,
            "views_uniques": views.get("uniques") if isinstance(views, dict) else None,
        },
    }

    if telemetry_url:
        snapshot["telemetry"] = fetch_telemetry_stats(telemetry_url, telemetry_token)

    return snapshot


def append_dedup_jsonl(path: str, snapshot: dict[str, Any]) -> None:
    existing: list[dict[str, Any]] = []
    if os.path.exists(path):
        with open(path, "r", encoding="utf-8") as f:
            for line in f:
                line = line.strip()
                if not line:
                    continue
                try:
                    existing.append(json.loads(line))
                except json.JSONDecodeError:
                    continue

    day = snapshot["date_utc"]
    existing = [row for row in existing if row.get("date_utc") != day]
    existing.append(snapshot)
    existing.sort(key=lambda r: r.get("date_utc", ""))

    parent = os.path.dirname(os.path.abspath(path))
    if parent:
        os.makedirs(parent, exist_ok=True)
    tmp = f"{path}.tmp.{os.getpid()}"
    with open(tmp, "w", encoding="utf-8") as f:
        for row in existing:
            f.write(json.dumps(row, separators=(",", ":")) + "\n")
    os.replace(tmp, path)


def print_table(snap: dict[str, Any]) -> None:
    gh = snap["github"]
    dl = snap["downloads"]
    bf = dl["by_format"]
    tr = snap["traffic_14d"]

    print(f"Superior Stats ({snap['repo']}) @ {snap['timestamp_utc']}")
    print(f"  GitHub:    {gh['stars']} stars | {gh['forks']} forks | {gh['watchers']} watchers")
    if tr["clones_count"] is not None or tr["views_count"] is not None:
        print(
            f"  14d Traffic: {tr['clones_count']} clones ({tr['clones_uniques']} unique) | "
            f"{tr['views_count']} views ({tr['views_uniques']} unique)"
        )
    else:
        print("  14d Traffic: unavailable (requires push-access GitHub auth)")

    print()
    print(f"  Total Install Archives (all releases): {dl['total_install_archives']}")
    print(f"    macOS arm64 (curl/tarball): {bf['macos_arm64']}")
    print(f"    Linux x86_64 (curl/tarball): {bf['linux_x86_64']}")
    print(f"    Linux arm64 (curl/tarball):  {bf['linux_arm64']}")
    print(f"    Homebrew (source asset):     {bf['homebrew_src']}")
    if bf["other"]:
        print(f"    Other archives:              {bf['other']}")
    print(f"    (install.sh fetches, excluded from total: {dl['install_sh_fetches']})")

    if dl["per_release"]:
        print()
        print("  Per Release:")
        print(f"    {'Tag':<10} {'Total':>6} {'macOS':>6} {'x86_64':>7} {'arm64':>6} {'Brew':>6} {'install.sh':>10}")
        for r in dl["per_release"]:
            print(
                f"    {r['tag']:<10} {r['install_archives']:>6} {r['macos_arm64']:>6} "
                f"{r['linux_x86_64']:>7} {r['linux_arm64']:>6} {r['homebrew_src']:>6} {r['install_sh']:>10}"
            )

    if "telemetry" in snap:
        t = snap["telemetry"]
        print()
        if isinstance(t, dict) and "error" not in t:
            mc = t.get("mcp_tool_calls_all_time", {})
            print("  Opt-In Telemetry:")
            print(
                f"    Distinct installs: {t.get('distinct_installs_all_time', 0)} all-time | "
                f"DAU {t.get('dau', 0)} | WAU {t.get('wau', 0)} | MAU {t.get('mau', 0)}"
            )
            print(
                f"    MCP calls: search={mc.get('sup_search', 0)} "
                f"batch={mc.get('sup_search_batch', 0)} "
                f"files={mc.get('sup_files', 0)} "
                f"status={mc.get('sup_index_status', 0)}"
            )
        else:
            print(f"  Opt-In Telemetry: {t}")


def main() -> int:
    parser = argparse.ArgumentParser(description="Superior all-format download & traffic stats")
    parser.add_argument("--repo", default="neurovariant/Superior", help="GitHub owner/repo")
    parser.add_argument("--json", action="store_true", help="Print JSON output")
    parser.add_argument("--log", default="", help="Append/update daily JSONL archive at this path")
    parser.add_argument(
        "--telemetry-url",
        default=os.environ.get("SUP_STATS_URL", ""),
        help="Optional opt-in telemetry /v1/stats URL",
    )
    parser.add_argument(
        "--telemetry-token",
        default=os.environ.get("SUP_STATS_TOKEN", ""),
        help="Bearer token for telemetry /v1/stats",
    )
    args = parser.parse_args()

    snap = collect_snapshot(args.repo, args.telemetry_url, args.telemetry_token)
    if args.log:
        append_dedup_jsonl(args.log, snap)

    if args.json:
        print(json.dumps(snap, indent=2))
    else:
        print_table(snap)
    return 0


if __name__ == "__main__":
    sys.exit(main())
