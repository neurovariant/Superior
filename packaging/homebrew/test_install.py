"""Run with the sup binary built with -DSUP_AUTO_INDEX=ON. No real profiles are modified."""
import fcntl
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

scripts = Path(__file__).resolve().parent
binary = Path(sys.argv[1]).resolve(strict=True)


def run(*args, code=0, stdin=None):
    p = subprocess.run(args, env=env, cwd=repo, capture_output=True, input=stdin,
                       text=True, timeout=20)
    assert p.returncode == code, (p, p.stderr)
    return p


def count(pattern, expected, state, *opts):
    result = run(binary, "--explain", "-c", *opts, pattern, ".", code=0 if expected else 1)
    assert result.stdout == f"{expected}\n", result
    assert f"auto-index={state}" in result.stderr, result


with tempfile.TemporaryDirectory() as tmp:
    base = Path(tmp)
    repo = base / "tree"
    cache = base / "cache"
    (repo / ".git").mkdir(parents=True)
    env = dict(os.environ, HOME=tmp, XDG_CACHE_HOME=str(cache), ZDOTDIR=tmp, SUP_TELEMETRY="0")
    for name in ("RIPGREP_CONFIG_PATH", "SUP_RG_BYPASS", "CODEX_THREAD_ID", "T3CODE_THREAD_ID"):
        env.pop(name, None)
    src = repo / "one.cpp"
    src.write_text("alpha\n")
    (repo / ".hidden").write_text("alpha\n")
    count("alpha", 1, "built")
    count("alpha", 1, "hit", "-g", "*.cpp")
    idx, = (cache / "superior-cli-v1").glob("*.idx")
    assert idx.parent.stat().st_mode & 0o077 == 0
    prev = src.stat()
    src.write_text("bravo\n")
    os.utime(src, ns=(prev.st_atime_ns, prev.st_mtime_ns))
    count("bravo", 1, "built")
    count("alpha", 0, "hit")
    count("alpha", 1, "built", "--hidden")
    added = repo / "other.txt"
    added.write_text("bravo\n")
    count("bravo", 2, "built")
    ignore = repo / ".gitignore"
    ignore.write_text("other.txt\n")
    count("bravo", 1, "built")
    ignore.unlink()
    assert run(binary, "--batch-count", ".", "alpha", "bravo").stdout == "0\n2\n"
    added.unlink()
    count("bravo", 1, "built")
    idx.write_bytes(b"broken")
    count("bravo", 1, "built")
    with idx.with_suffix(".lock").open() as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        count("bravo", 1, "live")
    assert "auto-index=" not in run(binary, "--live", "--explain", "bravo").stderr
    assert "auto-index=live" in run(binary, "--explain", "bravo", src).stderr
    assert "bravo" in run(binary, "--no-ignore", "bravo", ".").stdout
    other = base / "different"
    other.mkdir()
    (other / "two").write_text("delta\n")
    count("delta", 0, "hit")
    assert "auto-index=live" in run(binary, "--explain", "delta", other).stderr
    assert "auto-index=built" in run(binary, "--auto-index", "--explain", "delta", other).stderr

    prefix = base / "brew prefix"
    bindir = prefix / "bin"
    shims = prefix / "libexec/sup-shims"
    bindir.mkdir(parents=True)
    shims.mkdir(parents=True)
    (bindir / "sup").symlink_to(binary)
    shutil.copy2(scripts / "rg", shims)
    shutil.copy2(scripts / "sup-setup", bindir)
    (bindir / "brew").write_text('#!/bin/sh\nprintf "%s\\n" "$MOCK_PREFIX"\n')
    (bindir / "rg").write_text('#!/bin/sh\nprintf "fallback %s\\n" "$*"\n')
    for name in ("brew", "rg"):
        (bindir / name).chmod(0o755)
    env.update(MOCK_PREFIX=str(prefix), PATH=str(bindir) + ":" + os.environ["PATH"])
    setup = bindir / "sup-setup"
    assert "bravo" in run(setup, "--", "rg", "-n", "bravo", ".").stdout
    assert run(setup, "--", "rg", "--json", "bravo").stdout == "fallback --json bravo\n"
    assert run(setup, "--", "rg", "bravo", stdin="abc").stdout == "fallback bravo\n"
    assert not (base / ".zshrc").exists()
    run(setup, "--zsh")
    run(setup, "--zsh")
    profile = (base / ".zshrc").read_text()
    assert profile.count("# Superior rg shim") == 1
    if shutil.which("zsh"):
        assert "one.cpp:1:bravo" in run("zsh", "-ic", "rg -n bravo .").stdout
    print("Automatic index, refresh, live fallback and Homebrew shim tests passed.")
