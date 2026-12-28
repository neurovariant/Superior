// sup_agent_tests: Zero-dependency C++23 unit & end-to-end test suite for Superior v0.2.0.
// Tests: path_filter (.gitignore + GlobFilter), mini_json, CLI flags (sup & sup-aot), and sup-mcp stdio JSON-RPC.

#include "splm/fast/mini_json.hpp"
#include "splm/fast/path_filter.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <string>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

namespace fs = std::filesystem;

namespace {

int g_failures = 0;

void check_impl(bool cond, const char* expr, const char* file, int line, const std::string& detail = "") {
  if (!cond) {
    ++g_failures;
    std::fprintf(stderr, "FAIL %s:%d: %s%s%s\n",
                 file, line, expr, detail.empty() ? "" : " -- ", detail.c_str());
  }
}

#define CHECK(expr) check_impl(static_cast<bool>(expr), #expr, __FILE__, __LINE__)
#define CHECK_MSG(expr, msg) check_impl(static_cast<bool>(expr), #expr, __FILE__, __LINE__, (msg))

void write_text(const fs::path& p, const std::string& content) {
  fs::create_directories(p.parent_path());
  std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
  if (!ofs) throw std::runtime_error("Failed to write: " + p.string());
  ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
}

struct ProcResult {
  int exit_code = -1;
  std::string stdout_str;
  std::string stderr_str;
};

ProcResult run_proc(const std::string& exe,
                    const std::vector<std::string>& args,
                    const std::string& stdin_data = "",
                    const std::string& cwd = "") {
  int in_pipe[2]{-1, -1};
  int out_pipe[2]{-1, -1};
  int err_pipe[2]{-1, -1};
  if (::pipe(in_pipe) != 0 || ::pipe(out_pipe) != 0 || ::pipe(err_pipe) != 0) {
    throw std::runtime_error("pipe() failed");
  }

  pid_t pid = ::fork();
  if (pid < 0) throw std::runtime_error("fork() failed");
  if (pid == 0) {
    ::dup2(in_pipe[0], STDIN_FILENO);
    ::dup2(out_pipe[1], STDOUT_FILENO);
    ::dup2(err_pipe[1], STDERR_FILENO);
    ::close(in_pipe[0]); ::close(in_pipe[1]);
    ::close(out_pipe[0]); ::close(out_pipe[1]);
    ::close(err_pipe[0]); ::close(err_pipe[1]);
    if (!cwd.empty()) {
      if (::chdir(cwd.c_str()) != 0) _exit(126);
    }
    std::vector<char*> argv;
    argv.reserve(args.size() + 2);
    argv.push_back(const_cast<char*>(exe.c_str()));
    for (const auto& a : args) argv.push_back(const_cast<char*>(a.c_str()));
    argv.push_back(nullptr);
    ::execv(exe.c_str(), argv.data());
    _exit(127);
  }

  ::close(in_pipe[0]);
  ::close(out_pipe[1]);
  ::close(err_pipe[1]);

  if (!stdin_data.empty()) {
    const char* p = stdin_data.data();
    size_t rem = stdin_data.size();
    while (rem > 0) {
      ssize_t n = ::write(in_pipe[1], p, rem);
      if (n < 0 && errno == EINTR) continue;
      if (n <= 0) break;
      p += n;
      rem -= static_cast<size_t>(n);
    }
  }
  ::close(in_pipe[1]);

  auto drain_fd = [](int fd) {
    std::string s;
    char buf[4096];
    for (;;) {
      ssize_t n = ::read(fd, buf, sizeof(buf));
      if (n < 0 && errno == EINTR) continue;
      if (n <= 0) break;
      s.append(buf, static_cast<size_t>(n));
    }
    ::close(fd);
    return s;
  };

  ProcResult res;
  res.stdout_str = drain_fd(out_pipe[0]);
  res.stderr_str = drain_fd(err_pipe[0]);

  int status = 0;
  while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
  if (WIFEXITED(status)) res.exit_code = WEXITSTATUS(status);
  else res.exit_code = -1;
  return res;
}

// ============================================================================
// 1. Unit Tests: path_filter (.gitignore + GlobFilter)
// ============================================================================
void test_path_filter_unit(const fs::path& tmp_root) {
  using namespace splm::fast;

  // Glob matcher unit tests
  CHECK(glob_match("*.cpp", "foo.cpp"));
  CHECK(!glob_match("*.cpp", "dir/foo.cpp"));
  CHECK(glob_match("a?c", "abc"));
  CHECK(!glob_match("a?c", "a/c"));
  CHECK(glob_match("file[0-9].txt", "file7.txt"));
  CHECK(!glob_match("file[0-9].txt", "filea.txt"));
  CHECK(glob_match("file[!0-9].txt", "filea.txt"));
  CHECK(!glob_match("file[!0-9].txt", "file3.txt"));
  CHECK(glob_match("**/foo.txt", "foo.txt"));
  CHECK(glob_match("**/foo.txt", "a/b/foo.txt"));
  CHECK(glob_match("a/**/b", "a/b"));
  CHECK(glob_match("a/**/b", "a/x/b"));
  CHECK(glob_match("a/**/b", "a/x/y/b"));
  CHECK(glob_match("build/**", "build/out.o"));
  CHECK(glob_match("build/**", "build/sub/out.o"));
  CHECK(!glob_match("build/**", "build"));

  // Hierarchical .gitignore + .git/info/exclude + comments/negation/dir-only/anchored
  fs::path repo = tmp_root / "gi_repo";
  fs::create_directories(repo / ".git" / "info");
  write_text(repo / ".git" / "info" / "exclude", "*.excluded\n");
  write_text(repo / ".gitignore",
             "# comment line\n"
             "\\#hashfile.txt\n"
             "build/   \n"
             "*.log\n"
             "!important.log\n"
             "/root_only.txt\n"
             "data/shards/\n"
             "**/generated/*.cc\n");
  fs::create_directories(repo / "sub");
  write_text(repo / "sub" / ".gitignore",
             "*.tmp\n"
             "!keep.tmp\n");

  std::string root_canon;
  auto root_gi = load_root_gitignore(repo.string(), &root_canon);
  CHECK(root_gi != nullptr);

  // .git/info/exclude
  CHECK(root_gi->is_ignored(root_canon, "foo.excluded", false));
  // comment ignored, escaped hash matched
  CHECK(!root_gi->is_ignored(root_canon, "# comment line", false));
  CHECK(root_gi->is_ignored(root_canon, "#hashfile.txt", false));
  // dir-only rule
  CHECK(root_gi->is_ignored(root_canon, "build", true));
  CHECK(!root_gi->is_ignored(root_canon, "build", false));
  // negation
  CHECK(root_gi->is_ignored(root_canon, "debug.log", false));
  CHECK(!root_gi->is_ignored(root_canon, "important.log", false));
  // anchored to root
  CHECK(root_gi->is_ignored(root_canon, "root_only.txt", false));
  CHECK(!root_gi->is_ignored(root_canon + "/sub", "root_only.txt", false));
  // anchored dir with internal slash
  CHECK(root_gi->is_ignored(root_canon + "/data", "shards", true));
  CHECK(!root_gi->is_ignored(root_canon + "/other/data", "shards", true));
  // ** globstar
  CHECK(root_gi->is_ignored(root_canon + "/generated", "x.cc", false));
  CHECK(root_gi->is_ignored(root_canon + "/a/b/generated", "y.cc", false));

  // Starting inside sub/ walks UP to parent .gitignore and .git/info/exclude!
  std::string sub_canon;
  auto sub_gi = load_root_gitignore((repo / "sub").string(), &sub_canon);
  CHECK(sub_gi != nullptr);
  CHECK(sub_gi->is_ignored(sub_canon, "a.tmp", false));
  CHECK(!sub_gi->is_ignored(sub_canon, "keep.tmp", false));
  CHECK(sub_gi->is_ignored(sub_canon, "from_parent.log", false));
  CHECK(!sub_gi->is_ignored(sub_canon, "important.log", false));
  CHECK(sub_gi->is_ignored(sub_canon, "x.excluded", false));

  // load_child_gitignore via openat
  int sfd = ::open((repo / "sub").c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  CHECK(sfd >= 0);
  auto child_gi = load_child_gitignore(root_gi, sfd, root_canon + "/sub");
  ::close(sfd);
  CHECK(child_gi != root_gi);
  CHECK(child_gi->is_ignored(root_canon + "/sub", "x.tmp", false));
  CHECK(!child_gi->is_ignored(root_canon + "/sub", "keep.tmp", false));

  // GlobFilter tests
  GlobFilter gf({"*.cpp", "!*_test.cpp", "!vendor/"});
  CHECK(gf.has_positive());
  CHECK(gf.match_file("src/main.cpp", "main.cpp"));
  CHECK(!gf.match_file("src/main.hpp", "main.hpp"));
  CHECK(!gf.match_file("src/foo_test.cpp", "foo_test.cpp"));
  CHECK(!gf.match_file("vendor/lib.cpp", "lib.cpp"));
  CHECK(!gf.should_skip_dir("src", "src"));
  CHECK(gf.should_skip_dir("vendor", "vendor"));

  // P1-5: `-g '!*.d'` must NOT prune a `conf.d/` directory
  GlobFilter gf_d({"!*.d"});
  CHECK(!gf_d.should_skip_dir("conf.d", "conf.d"));
  CHECK(!gf_d.should_skip_dir("etc/conf.d", "conf.d"));
  CHECK(gf_d.match_file("conf.d/app.conf", "app.conf"));
  CHECK(!gf_d.match_file("foo.d", "foo.d"));

  // Explicit `/**` negated glob DOES prune dir
  GlobFilter gf_sub({"!generated/**"});
  CHECK(gf_sub.should_skip_dir("generated", "generated"));

  // P0-3: Exponential-pattern glob stress test (80-char `*a*a*...` vs 250-char path) < 5 ms
  {
    std::string evil_pat;
    evil_pat.reserve(82);
    for (int i = 0; i < 40; ++i) evil_pat += "*a";
    evil_pat += "b";
    std::string evil_text(250, 'a');
    const auto t0 = std::chrono::steady_clock::now();
    const bool m = glob_match(evil_pat, evil_text);
    const double ms = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - t0).count();
    CHECK(!m);
    CHECK_MSG(ms < 5.0, "glob_match stress took " + std::to_string(ms) + " ms");

    // Matching case with same complexity
    evil_text.back() = 'b';
    const auto t1 = std::chrono::steady_clock::now();
    const bool m2 = glob_match(evil_pat, evil_text);
    const double ms2 = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - t1).count();
    CHECK(m2);
    CHECK_MSG(ms2 < 5.0, "glob_match matching stress took " + std::to_string(ms2) + " ms");
  }

  // P1-9: Non-git directory ignores stray ancestor .gitignore above it
  {
    fs::path non_git_parent = tmp_root / "no_git_outer";
    fs::path non_git_child = non_git_parent / "inner_proj";
    fs::create_directories(non_git_child);
    write_text(non_git_parent / ".gitignore", "*.secret\n");
    write_text(non_git_child / ".gitignore", "*.localign\n");
    std::string child_canon;
    auto ng_gi = load_root_gitignore(non_git_child.string(), &child_canon);
    CHECK(ng_gi != nullptr);
    CHECK(!ng_gi->is_ignored(child_canon, "keep.secret", false));
    CHECK(ng_gi->is_ignored(child_canon, "drop.localign", false));
  }
}

// ============================================================================
// 2. Unit Tests: mini_json
// ============================================================================
void test_mini_json_unit() {
  using namespace splm::json;

  std::string err;
  auto v = parse(
      R"({"n":null,"t":true,"f":false,"i":-42,"d":3.25e2,"s":"hi\n\"\\\/\t\u0041\uD83D\uDE80","a":[1,{"k":"v"}]})",
      &err);
  CHECK_MSG(v.has_value(), err);
  if (v) {
    CHECK(v->is_object());
    CHECK(v->get("n")->is_null());
    CHECK(v->get("t")->as_bool() == true);
    CHECK(v->get("f")->as_bool() == false);
    CHECK(v->get("i")->is_int() && v->get("i")->as_int() == -42);
    CHECK(v->get("d")->is_double() && v->get("d")->as_double() == 325.0);
    // \uD83D\uDE80 -> UTF-8 F0 9F 9A 80 (rocket emoji)
    const std::string expected_s = std::string("hi\n\"\\/\tA") + "\xF0\x9F\x9A\x80";
    CHECK(v->get("s")->as_string() == expected_s);
    CHECK(v->get("a")->is_array() && v->get("a")->as_array().size() == 2);
    CHECK(v->get("a")->as_array()[1].get("k")->as_string() == "v");

    // Round-trip dump -> parse
    std::string dumped = dump(*v);
    auto v2 = parse(dumped, &err);
    CHECK_MSG(v2.has_value(), err);
    if (v2) {
      CHECK(v2->get("s")->as_string() == expected_s);
      CHECK(v2->get("i")->as_int() == -42);
    }
  }

  // Malformed JSON cases
  CHECK(!parse(""));
  CHECK(!parse("{"));
  CHECK(!parse("{\"a\":1,}"));
  CHECK(!parse("[1,2,]"));
  CHECK(!parse("{\"a\":1} trailing"));
  CHECK(!parse("\"unterminated"));
  CHECK(!parse("\"bad\x01ctrl\""));
  CHECK(!parse("\"\\z\""));
  CHECK(!parse("01"));
  // Deep nesting guard (> 64)
  std::string deep(100, '[');
  deep.append(100, ']');
  CHECK(!parse(deep));

  // P0-4: as_int() UB guard on out-of-range / non-finite doubles
  CHECK(Value(1e30).as_int(-99) == -99);
  CHECK(Value(-1e30).as_int(-99) == -99);
  CHECK(Value(std::numeric_limits<double>::infinity()).as_int(-77) == -77);
  CHECK(Value(std::numeric_limits<double>::quiet_NaN()).as_int(-77) == -77);
  CHECK(Value(42.0).as_int(-1) == 42);

  // P0-5: Strict UTF-8 validation in dump()/append_escaped_string() -> emits \uFFFD
  {
    // Valid multi-byte UTF-8 preserved: "é" (C3 A9), "中" (E4 B8 AD), "🚀" (F0 9F 9A 80)
    const std::string valid_utf8 = "ok:\xC3\xA9|\xE4\xB8\xAD|\xF0\x9F\x9A\x80";
    const std::string dumped_ok = dump(Value(valid_utf8));
    CHECK(dumped_ok.find("\\uFFFD") == std::string::npos);
    auto reparsed = parse(dumped_ok);
    CHECK(reparsed && reparsed->as_string() == valid_utf8);

    // Invalid sequences: lone continuation, overlong 2-byte, UTF-16 surrogate, > U+10FFFF, truncated
    const std::string bad_bytes = std::string("A") + "\x80" + "B" + "\xC0\xAF" + "C" +
                                  "\xED\xA0\x80" + "D" + "\xF4\x90\x80\x80" + "E" + "\xE2\x82";
    const std::string dumped_bad = dump(Value(bad_bytes));
    CHECK(dumped_bad.find("\\uFFFD") != std::string::npos);
    // Output must be strictly valid JSON and contain only ASCII / valid UTF-8
    auto pbad = parse(dumped_bad, &err);
    CHECK_MSG(pbad.has_value(), "dumped invalid UTF-8 failed to reparse: " + err);
    if (pbad) {
      // Every invalid byte replaced by U+FFFD (\xEF\xBF\xBD)
      CHECK(pbad->as_string().find("\xEF\xBF\xBD") != std::string::npos);
    }
  }

  // P1-11: Underflow (1e-400 -> 0.0) and duplicate key last-wins
  {
    auto uflow = parse(R"({"x": 1e-400, "k": 1, "k": 2})", &err);
    CHECK_MSG(uflow.has_value(), "1e-400 failed to parse: " + err);
    if (uflow) {
      CHECK(uflow->get("x")->is_double());
      CHECK(uflow->get("x")->as_double() == 0.0);
      CHECK(uflow->get("k")->as_int() == 2);
    }
    // Overflow (1e400) must still fail
    CHECK(!parse(R"({"x": 1e400})"));
  }
}

// Persistent bidirectional sup-mcp client for multi-turn live freshness testing (P0-1)
struct LiveMcpClient {
  int in_fd = -1;
  int out_fd = -1;
  pid_t pid = -1;
  std::string read_buf;

  LiveMcpClient(const std::string& exe, const std::string& ws_root) {
    int in_p[2]{-1, -1};
    int out_p[2]{-1, -1};
    if (::pipe(in_p) != 0 || ::pipe(out_p) != 0) throw std::runtime_error("pipe failed");
    pid = ::fork();
    if (pid < 0) throw std::runtime_error("fork failed");
    if (pid == 0) {
      ::dup2(in_p[0], STDIN_FILENO);
      ::dup2(out_p[1], STDOUT_FILENO);
      ::close(in_p[0]); ::close(in_p[1]);
      ::close(out_p[0]); ::close(out_p[1]);
      char* argv[] = {
          const_cast<char*>(exe.c_str()),
          const_cast<char*>(ws_root.c_str()),
          nullptr
      };
      ::execv(exe.c_str(), argv);
      _exit(127);
    }
    ::close(in_p[0]);
    ::close(out_p[1]);
    in_fd = in_p[1];
    out_fd = out_p[0];
  }

  ~LiveMcpClient() {
    if (in_fd >= 0) ::close(in_fd);
    if (out_fd >= 0) ::close(out_fd);
    if (pid > 0) {
      int st = 0;
      while (::waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    }
  }

  splm::json::Value send_recv(const std::string& req_line) {
    std::string payload = req_line + "\n";
    const char* p = payload.data();
    size_t rem = payload.size();
    while (rem > 0) {
      ssize_t n = ::write(in_fd, p, rem);
      if (n < 0 && errno == EINTR) continue;
      if (n <= 0) throw std::runtime_error("write to sup-mcp failed");
      p += n;
      rem -= static_cast<size_t>(n);
    }
    for (;;) {
      const size_t nl = read_buf.find('\n');
      if (nl != std::string::npos) {
        std::string line = read_buf.substr(0, nl);
        read_buf.erase(0, nl + 1);
        std::string err;
        auto parsed = splm::json::parse(line, &err);
        if (!parsed) throw std::runtime_error("Invalid JSON from sup-mcp: " + err + " raw=" + line);
        return std::move(*parsed);
      }
      char tmp[4096];
      ssize_t n = ::read(out_fd, tmp, sizeof(tmp));
      if (n < 0 && errno == EINTR) continue;
      if (n <= 0) throw std::runtime_error("EOF from sup-mcp");
      read_buf.append(tmp, static_cast<size_t>(n));
    }
  }
};

// ============================================================================
// 3. E2E Tests: sup CLI, sup-aot CLI, and sup-mcp stdio JSON-RPC 2.0
// ============================================================================
void test_cli_and_mcp_e2e(const fs::path& tmp_root,
                          const std::string& sup_bin,
                          const std::string& sup_aot_bin,
                          const std::string& sup_mcp_bin) {
  fs::path ws = tmp_root / "ws";
  fs::create_directories(ws / ".git");
  write_text(ws / ".gitignore",
             "build/\n"
             "*.log\n"
             "!keep.log\n");

  write_text(ws / "src" / "alpha.cpp",
             "line1\n"
             "int needle = 1;\n"
             "line3\n"
             "int needle_extra = 2;\n"
             "line5\n"
             "line6\n"
             "line7\n"
             "return needle;\n"
             "line9\n");

  write_text(ws / "src" / "beta.hpp",
             "void helper(int needle);\n"
             "void second(int needle);\n"
             "void third(int needle);\n");

  write_text(ws / "docs" / "readme.md",
             "mention needle here\n"
             "and another very long line containing needle " + std::string(120, 'X') + "\n");

  write_text(ws / "keep.log", "negated needle kept\n");
  write_text(ws / "ignored.log", "ignored needle log\n");
  write_text(ws / "build" / "gen.cpp", "ignored needle build\n");

  // 3a. .gitignore respected by default; --no-ignore includes ignored files
  // Tracked matches of "needle": alpha.cpp (3), beta.hpp (3), readme.md (2), keep.log (1) = 9
  // Ignored matches: ignored.log (1), build/gen.cpp (1) -> total with --no-ignore = 11
  {
    auto r = run_proc(sup_bin, {"-c", "needle", ws.string()});
    CHECK_MSG(r.exit_code == 0, r.stderr_str);
    CHECK_MSG(r.stdout_str == "9\n", "got: " + r.stdout_str);

    auto r_noign = run_proc(sup_bin, {"-c", "--no-ignore", "needle", ws.string()});
    CHECK(r_noign.exit_code == 0);
    CHECK_MSG(r_noign.stdout_str == "11\n", "got: " + r_noign.stdout_str);

    // sup-aot streaming also respects .gitignore
    auto ra = run_proc(sup_aot_bin, {"-c", "needle", ws.string()});
    CHECK(ra.exit_code == 0);
    CHECK_MSG(ra.stdout_str == "9\n", "sup-aot got: " + ra.stdout_str);
  }

  // 3b. Multi-path search & missing path -> exit 2
  {
    auto r = run_proc(sup_bin, {"-c", "needle", (ws / "src").string(), (ws / "docs").string()});
    CHECK(r.exit_code == 0);
    CHECK_MSG(r.stdout_str == "8\n", "multi-path got: " + r.stdout_str);

    auto r_miss = run_proc(sup_bin, {"needle", (ws / "src").string(), (ws / "does_not_exist").string()});
    CHECK(r_miss.exit_code == 2);
    CHECK(r_miss.stderr_str.find("No such file or directory") != std::string::npos);

    auto ra_multi = run_proc(sup_aot_bin, {"-c", "needle", (ws / "src").string(), (ws / "docs").string()});
    CHECK(ra_multi.exit_code == 0);
    CHECK_MSG(ra_multi.stdout_str == "8\n", "sup-aot multi-path got: " + ra_multi.stdout_str);
  }

  // 3c. -g / --glob filtering (CLI + --files + indexed)
  {
    auto r = run_proc(sup_bin, {"-c", "-g", "*.cpp", "needle", ws.string()});
    CHECK(r.exit_code == 0);
    CHECK_MSG(r.stdout_str == "3\n", "-g *.cpp got: " + r.stdout_str);

    auto r_neg = run_proc(sup_bin, {"-c", "-g", "!*.md", "-g", "!*.log", "needle", ws.string()});
    CHECK(r_neg.exit_code == 0);
    CHECK_MSG(r_neg.stdout_str == "6\n", "neg globs got: " + r_neg.stdout_str);

    auto r_files = run_proc(sup_bin, {"--files", "-g", "*.hpp", ws.string()});
    CHECK(r_files.exit_code == 0);
    CHECK(r_files.stdout_str.find("beta.hpp") != std::string::npos);
    CHECK(r_files.stdout_str.find("alpha.cpp") == std::string::npos);
  }

  // 3d. -w / --word-regexp (literal AND regex)
  // alpha.cpp has "needle_extra" which must NOT match -w! So alpha.cpp drops 3 -> 2; total 9 -> 8
  {
    auto r = run_proc(sup_bin, {"-c", "-w", "needle", ws.string()});
    CHECK(r.exit_code == 0);
    CHECK_MSG(r.stdout_str == "8\n", "-w literal got: " + r.stdout_str);

    auto r_rx = run_proc(sup_bin, {"-c", "-w", "-E", "need[a-z]{2}", ws.string()});
    CHECK(r_rx.exit_code == 0);
    CHECK_MSG(r_rx.stdout_str == "8\n", "-w -E got: " + r_rx.stdout_str);
  }

  // 3e. -C / -A / -B context lines + -- hunk separator
  {
    auto r = run_proc(sup_bin, {"-C", "1", "-w", "needle", (ws / "src" / "alpha.cpp").string()});
    CHECK(r.exit_code == 0);
    CHECK(r.stdout_str.find("-1-line1\n") != std::string::npos);
    CHECK(r.stdout_str.find(":2:int needle = 1;\n") != std::string::npos);
    CHECK(r.stdout_str.find("-3-line3\n") != std::string::npos);
    CHECK(r.stdout_str.find("\n--\n") != std::string::npos);
    CHECK(r.stdout_str.find("-7-line7\n") != std::string::npos);
    CHECK(r.stdout_str.find(":8:return needle;\n") != std::string::npos);
    CHECK(r.stdout_str.find("-9-line9\n") != std::string::npos);
  }

  // 3f. -m / --max-count, --max-matches, --max-line-chars, --per-file
  {
    auto r_m = run_proc(sup_bin, {"-c", "-m", "1", "needle", ws.string()});
    CHECK(r_m.exit_code == 0);
    // 4 matching files * 1 = 4
    CHECK_MSG(r_m.stdout_str == "4\n", "-m 1 got: " + r_m.stdout_str);

    auto r_mm = run_proc(sup_bin, {"--max-matches", "3", "needle", ws.string()});
    CHECK(r_mm.exit_code == 0);
    size_t lines = static_cast<size_t>(std::count(r_mm.stdout_str.begin(), r_mm.stdout_str.end(), '\n'));
    CHECK_MSG(lines == 3, "--max-matches 3 lines=" + std::to_string(lines));

    auto r_trunc = run_proc(sup_bin, {"--max-line-chars", "40", "needle", (ws / "docs" / "readme.md").string()});
    CHECK(r_trunc.exit_code == 0);
    CHECK(r_trunc.stdout_str.find("...") != std::string::npos);

    auto r_pf = run_proc(sup_bin, {"-c", "--per-file", "needle", (ws / "src").string(), (ws / "docs").string()});
    CHECK(r_pf.exit_code == 0);
    // alpha.cpp:3, beta.hpp:3, readme.md:2 (sorted desc count, then asc path)
    std::istringstream iss(r_pf.stdout_str);
    std::vector<std::string> pf_lines;
    for (std::string l; std::getline(iss, l); ) pf_lines.push_back(l);
    CHECK(pf_lines.size() == 3);
    if (pf_lines.size() == 3) {
      CHECK(pf_lines[0].ends_with("alpha.cpp:3"));
      CHECK(pf_lines[1].ends_with("beta.hpp:3"));
      CHECK(pf_lines[2].ends_with("readme.md:2"));
    }
  }

  // 3g. --json structured output + truncation + context
  {
    auto r_json = run_proc(sup_bin, {"--json", "--max-matches", "2", "-C", "1", "needle", ws.string()});
    CHECK(r_json.exit_code == 0);
    std::string perr;
    auto parsed = splm::json::parse(r_json.stdout_str, &perr);
    CHECK_MSG(parsed.has_value(), "json parse failed: " + perr + " raw=" + r_json.stdout_str);
    if (parsed) {
      CHECK(parsed->get("pattern")->as_string() == "needle");
      CHECK(parsed->get("total_matches")->as_int() == 9);
      CHECK(parsed->get("total_files")->as_int() == 4);
      CHECK(parsed->get("returned_matches")->as_int() == 2);
      CHECK(parsed->get("truncated")->as_bool() == true);
      CHECK(parsed->get("top_files")->as_array().size() == 4);
      CHECK(parsed->get("matches")->as_array().size() == 2);
      CHECK(parsed->get("matches")->as_array()[0].get("before") != nullptr);
      CHECK(parsed->get("matches")->as_array()[0].get("after") != nullptr);
    }
  }

  // 3h. Index respects .gitignore by default + -g on indexed search
  {
    fs::path idx = tmp_root / "ws.idx";
    auto ri = run_proc(sup_bin, {"index", "--snapshot", ws.string(), idx.string()});
    CHECK_MSG(ri.exit_code == 0, ri.stderr_str);
    auto rs = run_proc(sup_bin, {"-c", "-I", idx.string(), "needle"});
    CHECK(rs.exit_code == 0);
    CHECK_MSG(rs.stdout_str == "9\n", "indexed .gitignore got: " + rs.stdout_str);

    auto rsg = run_proc(sup_bin, {"-c", "-I", idx.string(), "-g", "*.hpp", "needle"});
    CHECK(rsg.exit_code == 0);
    CHECK_MSG(rsg.stdout_str == "3\n", "indexed -g *.hpp got: " + rsg.stdout_str);
  }

  // 3i. `sup mcp --version` dispatch
  {
    auto r = run_proc(sup_bin, {"mcp", "--version"});
    CHECK(r.exit_code == 0);
    CHECK(r.stdout_str.find("sup-mcp ") == 0);
  }

  // 3j. Full sup-mcp stdio JSON-RPC 2.0 E2E
  {
    std::string rpc_in;
    rpc_in += R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-03-26","capabilities":{},"clientInfo":{"name":"test","version":"1.0"}}})" "\n";
    rpc_in += R"({"jsonrpc":"2.0","method":"notifications/initialized","params":{}})" "\n";
    rpc_in += R"({"jsonrpc":"2.0","id":2,"method":"ping"})" "\n";
    rpc_in += R"({"jsonrpc":"2.0","id":3,"method":"tools/list"})" "\n";
    rpc_in += R"({"jsonrpc":"2.0","id":4,"method":"tools/call","params":{"name":"sup_index_status","arguments":{"rebuild":true}}})" "\n";
    rpc_in += R"({"jsonrpc":"2.0","id":5,"method":"tools/call","params":{"name":"sup_search","arguments":{"pattern":"needle","word":true,"context_lines":1,"max_results":10,"max_per_file":5}}})" "\n";
    rpc_in += R"({"jsonrpc":"2.0","id":6,"method":"tools/call","params":{"name":"sup_search","arguments":{"pattern":"needle","include_ignored":true,"max_results":50}}})" "\n";
    rpc_in += R"({"jsonrpc":"2.0","id":7,"method":"tools/call","params":{"name":"sup_search_batch","arguments":{"queries":[{"pattern":"needle","glob":"*.cpp"},{"pattern":"helper","path":"src"}]}}})" "\n";
    rpc_in += R"({"jsonrpc":"2.0","id":8,"method":"tools/call","params":{"name":"sup_files","arguments":{"glob":"*.hpp"}}})" "\n";
    rpc_in += R"({"jsonrpc":"2.0","id":9,"method":"tools/call","params":{"name":"sup_search","arguments":{"pattern":"needle","path":"../"}}})" "\n";
    rpc_in += R"({"jsonrpc":"2.0","id":10,"method":"tools/call","params":{"name":"sup_search","arguments":{"pattern":"needle","path":"/etc/passwd"}}})" "\n";
    rpc_in += "{broken json\n";

    auto rm = run_proc(sup_mcp_bin, {ws.string()}, rpc_in);
    CHECK_MSG(rm.exit_code == 0, "sup-mcp stderr: " + rm.stderr_str);

    std::istringstream iss(rm.stdout_str);
    std::vector<splm::json::Value> resps;
    for (std::string l; std::getline(iss, l); ) {
      if (l.empty()) continue;
      std::string err;
      auto v = splm::json::parse(l, &err);
      CHECK_MSG(v.has_value(), "sup-mcp output invalid JSON: " + err + " line=" + l);
      if (v) resps.push_back(std::move(*v));
    }

    // 11 responses expected (notification produces none; malformed JSON produces error response)
    CHECK_MSG(resps.size() == 11, "expected 11 RPC responses, got " + std::to_string(resps.size()));
    if (resps.size() == 11) {
      // id=1 initialize
      CHECK(resps[0].get("id")->as_int() == 1);
      CHECK(resps[0].get("result")->get("protocolVersion")->as_string() == "2025-03-26");
      CHECK(resps[0].get("result")->get("serverInfo")->get("name")->as_string() == "sup-mcp");

      // id=2 ping
      CHECK(resps[1].get("id")->as_int() == 2);
      CHECK(resps[1].get("result")->is_object());

      // id=3 tools/list
      CHECK(resps[2].get("id")->as_int() == 3);
      CHECK(resps[2].get("result")->get("tools")->as_array().size() == 4);

      auto parse_tool_payload = [&](const splm::json::Value& resp, bool expect_err = false) {
        const auto* r = resp.get("result");
        CHECK(r != nullptr);
        if (!r) return splm::json::Value();
        CHECK(r->get("isError")->as_bool() == expect_err);
        const std::string& txt = r->get("content")->as_array()[0].get("text")->as_string();
        if (expect_err) return splm::json::Value(txt);
        auto p = splm::json::parse(txt);
        CHECK(p.has_value());
        return p ? std::move(*p) : splm::json::Value();
      };

      // id=4 sup_index_status(rebuild: true)
      auto st = parse_tool_payload(resps[3]);
      CHECK(st.get("indexed")->as_bool() == true);
      CHECK(st.get("files_indexed")->as_int() == 4);
      CHECK(st.get("snapshot_path") == nullptr);  // P0-1: no internal path leak
      CHECK(st.get("stale") != nullptr && st.get("stale")->is_bool() && !st.get("stale")->as_bool());
      CHECK(st.get("index_age_ms") != nullptr && st.get("index_age_ms")->is_int());

      // id=5 sup_search (warm indexed, word=true, context_lines=1)
      auto s1 = parse_tool_payload(resps[4]);
      CHECK(s1.get("mode_used")->as_string() == "indexed");
      CHECK(s1.get("total_matches")->as_int() == 8);
      CHECK(s1.get("total_files")->as_int() == 4);
      CHECK(s1.get("matches")->as_array().size() == 8);
      CHECK(s1.get("hint") == nullptr);  // P1-4: hint ONLY when truncated
      // Verify paths are relative (no leading '/')
      const std::string& m0path = s1.get("matches")->as_array()[0].get("path")->as_string();
      CHECK(!m0path.empty() && m0path[0] != '/');
      CHECK(s1.get("matches")->as_array()[0].get("before") != nullptr);

      // id=6 sup_search (include_ignored=true -> live mode, 11 matches)
      auto s2 = parse_tool_payload(resps[5]);
      CHECK(s2.get("mode_used")->as_string() == "live");
      CHECK(s2.get("total_matches")->as_int() == 11);

      // id=7 sup_search_batch
      auto sb = parse_tool_payload(resps[6]);
      CHECK(sb.get("query_count")->as_int() == 2);
      CHECK(sb.get("results")->as_array().size() == 2);
      CHECK(sb.get("results")->as_array()[0].get("total_matches")->as_int() == 3);
      CHECK(sb.get("results")->as_array()[1].get("total_matches")->as_int() == 1);

      // id=8 sup_files
      auto sf = parse_tool_payload(resps[7]);
      CHECK(sf.get("total_files")->as_int() == 1);
      CHECK(sf.get("files")->as_array()[0].as_string() == "src/beta.hpp");

      // id=9 & id=10 path traversal rejected!
      auto err1 = parse_tool_payload(resps[8], /*expect_err=*/true);
      CHECK(err1.as_string().find("escapes") != std::string::npos);
      auto err2 = parse_tool_payload(resps[9], /*expect_err=*/true);
      CHECK(err2.as_string().find("escapes") != std::string::npos);

      // id=null parse error -32700
      CHECK(resps[10].get("error") != nullptr);
      CHECK(resps[10].get("error")->get("code")->as_int() == -32700);
    }
  }

  // ==========================================================================
  // 4. Regression Tests for All P0 & P1 Hardening Fixes
  // ==========================================================================

  // 4a. P1-8: CLI bundled flags (-iw, -n, -C2, -m1, --max-per-file), unknown flag & missing value -> exit 2
  {
    auto r_iw = run_proc(sup_bin, {"-iwc", "NEEDLE", ws.string()});
    CHECK(r_iw.exit_code == 0);
    CHECK_MSG(r_iw.stdout_str == "8\n", "-iwc got: " + r_iw.stdout_str);

    auto r_n = run_proc(sup_bin, {"-n", "-C2", "-m1", "needle", (ws / "src" / "alpha.cpp").string()});
    CHECK(r_n.exit_code == 0);
    CHECK(r_n.stdout_str.find(":2:int needle = 1;\n") != std::string::npos);
    CHECK(r_n.stdout_str.find("-4-int needle_extra = 2;\n") != std::string::npos);

    auto r_mpf = run_proc(sup_bin, {"--max-per-file", "1", "needle", (ws / "src" / "alpha.cpp").string()});
    CHECK(r_mpf.exit_code == 0);
    const size_t mpf_lines = static_cast<size_t>(std::count(r_mpf.stdout_str.begin(), r_mpf.stdout_str.end(), '\n'));
    CHECK_MSG(mpf_lines == 1, "--max-per-file 1 lines=" + std::to_string(mpf_lines));

    auto ra_iw = run_proc(sup_aot_bin, {"-iwc", "-n", "NEEDLE", ws.string()});
    CHECK(ra_iw.exit_code == 0);
    CHECK_MSG(ra_iw.stdout_str == "8\n", "sup-aot -iwc got: " + ra_iw.stdout_str);

    auto ra_mpf = run_proc(sup_aot_bin, {"--max-per-file=1", "needle", (ws / "src" / "alpha.cpp").string()});
    CHECK(ra_mpf.exit_code == 0);
    const size_t ampf_lines = static_cast<size_t>(std::count(ra_mpf.stdout_str.begin(), ra_mpf.stdout_str.end(), '\n'));
    CHECK_MSG(ampf_lines == 1, "sup-aot --max-per-file=1 lines=" + std::to_string(ampf_lines));

    // Unknown flags -> exit 2
    CHECK(run_proc(sup_bin, {"--no-such-flag", "needle", ws.string()}).exit_code == 2);
    CHECK(run_proc(sup_bin, {"-Z", "needle", ws.string()}).exit_code == 2);
    CHECK(run_proc(sup_aot_bin, {"--no-such-flag", "needle", ws.string()}).exit_code == 2);
    CHECK(run_proc(sup_aot_bin, {"-Z", "needle", ws.string()}).exit_code == 2);

    // Missing option value -> exit 2
    CHECK(run_proc(sup_bin, {"-g"}).exit_code == 2);
    CHECK(run_proc(sup_bin, {"-C"}).exit_code == 2);
    CHECK(run_proc(sup_bin, {"--max-matches"}).exit_code == 2);
    CHECK(run_proc(sup_aot_bin, {"-g"}).exit_code == 2);
    CHECK(run_proc(sup_aot_bin, {"--max-per-file"}).exit_code == 2);
  }

  // 4b. P1-6: -w with -P (PCRE lookbehind works without consuming non-word char)
  {
    fs::path pcre_file = tmp_root / "pcre_word.txt";
    write_text(pcre_file, "foo bar\nfoo barbaz\nqux bar\n");
    auto r = run_proc(sup_bin, {"-c", "-w", "-P", "(?<=foo )bar", pcre_file.string()});
    CHECK_MSG(r.exit_code == 0, r.stderr_str);
    CHECK_MSG(r.stdout_str == "1\n", "sup -w -P lookbehind got: " + r.stdout_str);

    auto ra = run_proc(sup_aot_bin, {"-c", "-w", "-P", "(?<=foo )bar", pcre_file.string()});
    CHECK_MSG(ra.exit_code == 0, ra.stderr_str);
    CHECK_MSG(ra.stdout_str == "1\n", "sup-aot -w -P lookbehind got: " + ra.stdout_str);
  }

  // 4c. P1-5 E2E: `-g '!*.d'` must NOT prune `conf.d/`
  {
    fs::path dws = tmp_root / "confd_ws";
    write_text(dws / "conf.d" / "app.conf", "findme here\n");
    write_text(dws / "dep.d", "findme dep\n");
    auto r = run_proc(sup_bin, {"-c", "-g", "!*.d", "findme", dws.string()});
    CHECK(r.exit_code == 0);
    CHECK_MSG(r.stdout_str == "1\n", "conf.d E2E got: " + r.stdout_str);
  }

  // 4d. P1-2: Overlapping paths (`src` and `src/sub`) do NOT double-count in CLI or MCP
  {
    fs::path ov = tmp_root / "overlap_ws";
    fs::create_directories(ov / ".git");
    write_text(ov / "src" / "a.cpp", "ovtok\n");
    write_text(ov / "src" / "sub" / "b.cpp", "ovtok\novtok\n");

    auto r = run_proc(sup_bin, {"-c", "ovtok", (ov / "src").string(), (ov / "src" / "sub").string()});
    CHECK(r.exit_code == 0);
    CHECK_MSG(r.stdout_str == "3\n", "sup overlap got: " + r.stdout_str);

    auto ra = run_proc(sup_aot_bin, {"-c", "ovtok", (ov / "src").string(), (ov / "src" / "sub").string()});
    CHECK(ra.exit_code == 0);
    CHECK_MSG(ra.stdout_str == "3\n", "sup-aot overlap got: " + ra.stdout_str);

    std::string rpc_ov;
    rpc_ov += R"({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"sup_search","arguments":{"pattern":"ovtok","paths":["src","src/sub"],"mode":"indexed"}}})" "\n";
    rpc_ov += R"({"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"sup_search","arguments":{"pattern":"ovtok","paths":["src","src/sub"],"mode":"live"}}})" "\n";
    // P1-1: path + glob parity between indexed & live modes
    rpc_ov += R"({"jsonrpc":"2.0","id":3,"method":"tools/call","params":{"name":"sup_search","arguments":{"pattern":"ovtok","path":"src","glob":"src/**/*.cpp","mode":"indexed"}}})" "\n";
    rpc_ov += R"({"jsonrpc":"2.0","id":4,"method":"tools/call","params":{"name":"sup_search","arguments":{"pattern":"ovtok","path":"src","glob":"src/**/*.cpp","mode":"live"}}})" "\n";
    auto rm = run_proc(sup_mcp_bin, {ov.string()}, rpc_ov);
    CHECK(rm.exit_code == 0);
    std::istringstream iss(rm.stdout_str);
    std::vector<splm::json::Value> resps;
    for (std::string l; std::getline(iss, l); ) {
      if (!l.empty()) resps.push_back(*splm::json::parse(l));
    }
    CHECK(resps.size() == 4);
    if (resps.size() == 4) {
      auto payload = [&](size_t i) {
        return *splm::json::parse(resps[i].get("result")->get("content")->as_array()[0].get("text")->as_string());
      };
      CHECK(payload(0).get("total_matches")->as_int() == 3);
      CHECK(payload(1).get("total_matches")->as_int() == 3);
      CHECK(payload(2).get("total_matches")->as_int() == 3);
      CHECK(payload(3).get("total_matches")->as_int() == 3);
    }
  }

  // 4e. P0-1: Multi-turn live freshness on nested edit, file creation, and .gitignore edit!
  {
    fs::path fws = tmp_root / "fresh_ws";
    fs::create_directories(fws / ".git");
    write_text(fws / ".gitignore", "*.ign\n");
    write_text(fws / "src" / "sub" / "one.cpp", "initial_token\n");
    write_text(fws / "dropped.ign", "ign_secret_token\n");

    LiveMcpClient client(sup_mcp_bin, fws.string());
    auto call_tool = [&](int id, const std::string& name, const std::string& args_json) {
      std::string req = R"({"jsonrpc":"2.0","id":)" + std::to_string(id) +
                        R"(,"method":"tools/call","params":{"name":")" + name +
                        R"(","arguments":)" + args_json + "}}";
      auto resp = client.send_recv(req);
      const auto* r = resp.get("result");
      CHECK(r != nullptr && !r->get("isError")->as_bool());
      return *splm::json::parse(r->get("content")->as_array()[0].get("text")->as_string());
    };

    // Turn 1: Build warm index & verify initial state
    auto s1 = call_tool(1, "sup_search", R"({"pattern":"initial_token"})");
    CHECK(s1.get("total_matches")->as_int() == 1);
    auto s1b = call_tool(2, "sup_search", R"({"pattern":"edited_token"})");
    CHECK(s1b.get("total_matches")->as_int() == 0);

    // Turn 2: Edit nested subdir file -> must auto-refresh immediately!
    write_text(fws / "src" / "sub" / "one.cpp", "initial_token\nedited_token\n");
    auto s2 = call_tool(3, "sup_search", R"({"pattern":"edited_token"})");
    CHECK_MSG(s2.get("total_matches")->as_int() == 1, "nested edit was stale!");

    // Turn 3: Create brand-new file in nested subdir -> sup_search AND sup_files must see it!
    write_text(fws / "src" / "sub" / "brand_new.cpp", "created_token\n");
    auto s3 = call_tool(4, "sup_search", R"({"pattern":"created_token"})");
    CHECK_MSG(s3.get("total_matches")->as_int() == 1, "created file was stale in sup_search!");
    auto f3 = call_tool(5, "sup_files", R"({})");
    CHECK_MSG(f3.get("total_files")->as_int() == 2, "created file was stale in sup_files!");

    // Turn 4: Edit .gitignore to un-ignore `*.ign` -> `dropped.ign` must appear immediately!
    write_text(fws / ".gitignore", "# empty\n");
    auto s4 = call_tool(6, "sup_search", R"({"pattern":"ign_secret_token"})");
    CHECK_MSG(s4.get("total_matches")->as_int() == 1, ".gitignore edit was stale!");
  }

  // 4f. P0-4, P1-1, P1-3, P1-4, P1-10: MCP validation, pagination, batch resilience & JSON-RPC 2.0 edge cases
  {
    std::string rpc;
    // 1. P1-10: newer unknown protocolVersion -> defaults to "2025-06-18"
    rpc += R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2026-01-01"}})" "\n";
    // 2. P1-10: valid JSON non-object `[]` -> -32600 (NOT -32700)
    rpc += "[]\n";
    // 3. P1-10: missing jsonrpc -> -32600
    rpc += R"({"id":3,"method":"ping"})" "\n";
    // 4. P1-10: invalid id type (bool) -> -32600
    rpc += R"({"jsonrpc":"2.0","id":true,"method":"ping"})" "\n";
    // 5. P1-10: unknown tool name -> -32602
    rpc += R"({"jsonrpc":"2.0","id":5,"method":"tools/call","params":{"name":"no_such_tool","arguments":{}}})" "\n";
    // 6. P0-4: float 1e30 for max_results rejected cleanly (zero UB!)
    rpc += R"({"jsonrpc":"2.0","id":6,"method":"tools/call","params":{"name":"sup_search","arguments":{"pattern":"needle","max_results":1e30}}})" "\n";
    // 7. P1-1: mode="indexed" + include_ignored=true rejected cleanly
    rpc += R"({"jsonrpc":"2.0","id":7,"method":"tools/call","params":{"name":"sup_search","arguments":{"pattern":"needle","mode":"indexed","include_ignored":true}}})" "\n";
    // 8 & 9. P1-3 + P1-4: deterministic pagination with offset, next_offset, truncated_by, hint
    rpc += R"({"jsonrpc":"2.0","id":8,"method":"tools/call","params":{"name":"sup_search","arguments":{"pattern":"needle","max_results":2,"max_per_file":2,"offset":0}}})" "\n";
    rpc += R"({"jsonrpc":"2.0","id":9,"method":"tools/call","params":{"name":"sup_search","arguments":{"pattern":"needle","max_results":2,"max_per_file":2,"offset":2}}})" "\n";
    // 10. P1-4: sup_search_batch partial error resilience (1 bad regex + 1 good query)
    rpc += R"({"jsonrpc":"2.0","id":10,"method":"tools/call","params":{"name":"sup_search_batch","arguments":{"queries":[{"pattern":"[unclosed","regex":true},{"pattern":"helper","path":"src"}]}}})" "\n";

    auto rm = run_proc(sup_mcp_bin, {ws.string()}, rpc);
    CHECK_MSG(rm.exit_code == 0, rm.stderr_str);
    std::istringstream iss(rm.stdout_str);
    std::vector<splm::json::Value> resps;
    for (std::string l; std::getline(iss, l); ) {
      if (!l.empty()) resps.push_back(*splm::json::parse(l));
    }
    CHECK_MSG(resps.size() == 10, "expected 10 responses, got " + std::to_string(resps.size()));
    if (resps.size() == 10) {
      CHECK(resps[0].get("result")->get("protocolVersion")->as_string() == "2025-06-18");
      CHECK(resps[1].get("error")->get("code")->as_int() == -32600);
      CHECK(resps[2].get("error")->get("code")->as_int() == -32600);
      CHECK(resps[3].get("error")->get("code")->as_int() == -32600);
      CHECK(resps[4].get("error")->get("code")->as_int() == -32602);
      // 6: 1e30 rejected as tool error
      CHECK(resps[5].get("result")->get("isError")->as_bool() == true);
      // 7: mode=indexed + include_ignored=true rejected as tool error
      CHECK(resps[6].get("result")->get("isError")->as_bool() == true);

      // 8 & 9: deterministic pagination
      auto p1 = *splm::json::parse(resps[7].get("result")->get("content")->as_array()[0].get("text")->as_string());
      auto p2 = *splm::json::parse(resps[8].get("result")->get("content")->as_array()[0].get("text")->as_string());
      CHECK(p1.get("returned_matches")->as_int() == 2);
      CHECK(p1.get("truncated")->as_bool() == true);
      CHECK(p1.get("next_offset") != nullptr && p1.get("next_offset")->as_int() == 2);
      CHECK(p1.get("hint") != nullptr && !p1.get("hint")->as_string().empty());
      CHECK(p1.get("truncated_by")->as_array().size() >= 2);  // max_results + max_per_file
      CHECK(p2.get("returned_matches")->as_int() == 2);
      // Page 1 and Page 2 must be strictly ordered and non-overlapping
      const std::string& p1_last_path = p1.get("matches")->as_array()[1].get("path")->as_string();
      const std::string& p2_first_path = p2.get("matches")->as_array()[0].get("path")->as_string();
      CHECK(p1_last_path <= p2_first_path);
      if (p1_last_path == p2_first_path) {
        CHECK(p1.get("matches")->as_array()[1].get("line")->as_int() <
              p2.get("matches")->as_array()[0].get("line")->as_int());
      }

      // 10: partial batch resilience
      auto bres = *splm::json::parse(resps[9].get("result")->get("content")->as_array()[0].get("text")->as_string());
      CHECK(bres.get("query_count")->as_int() == 2);
      const auto& q0 = bres.get("results")->as_array()[0];
      const auto& q1 = bres.get("results")->as_array()[1];
      CHECK(q0.get("error") != nullptr && !q0.get("error")->as_string().empty());
      CHECK(q1.get("error") == nullptr);
      CHECK(q1.get("total_matches")->as_int() == 1);
    }
  }
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 4) {
    std::fprintf(stderr, "Usage: %s <sup_bin> <sup_aot_bin> <sup_mcp_bin>\n", argv[0]);
    return 2;
  }

  fs::path tmp_root = fs::temp_directory_path() /
      ("sup_agent_tests_" + std::to_string(static_cast<long long>(::getpid())));
  std::error_code ec;
  fs::remove_all(tmp_root, ec);
  fs::create_directories(tmp_root);

  try {
    test_path_filter_unit(tmp_root);
    test_mini_json_unit();
    test_cli_and_mcp_e2e(tmp_root, argv[1], argv[2], argv[3]);
  } catch (const std::exception& e) {
    ++g_failures;
    std::fprintf(stderr, "UNCAUGHT EXCEPTION: %s\n", e.what());
  }

  fs::remove_all(tmp_root, ec);
  if (g_failures == 0) {
    std::printf("sup_agent_tests: ALL PASSED\n");
    return 0;
  }
  std::fprintf(stderr, "sup_agent_tests: %d FAILED\n", g_failures);
  return 1;
}
