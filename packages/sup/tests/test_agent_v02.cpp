// sup_agent_tests: Zero-dependency C++23 unit & end-to-end test suite for Superior v0.3.0.
// Tests: path_filter (ignore stack + GlobFilter), mini_json, unified sup CLI (NEON + AOT), and multi-workspace sup-mcp stdio JSON-RPC + incremental dirty-file overlay + grouped-by-file JSON.

#include "splm/fast/mini_json.hpp"
#include "splm/fast/path_filter.hpp"

#include <algorithm>
#include <arpa/inet.h>
#include <atomic>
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
#include <mutex>
#include <netinet/in.h>
#include <sstream>
#include <stdexcept>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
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

struct ScopedEnvVar {
  std::string name;
  bool had_old = false;
  std::string old_val;

  ScopedEnvVar(std::string key, const char* new_val) : name(std::move(key)) {
    if (const char* cur = std::getenv(name.c_str())) {
      had_old = true;
      old_val = cur;
    }
    if (new_val) {
      ::setenv(name.c_str(), new_val, 1);
    } else {
      ::unsetenv(name.c_str());
    }
  }

  ~ScopedEnvVar() {
    if (had_old) {
      ::setenv(name.c_str(), old_val.c_str(), 1);
    } else {
      ::unsetenv(name.c_str());
    }
  }
};

ProcResult run_proc(const std::string& exe,
                    const std::vector<std::string>& args,
                    const std::string& stdin_data = "",
                    const std::string& cwd = "",
                    const std::vector<std::pair<std::string, std::string>>& env_overrides = {}) {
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
    for (const auto& kv : env_overrides) {
      if (kv.second.empty()) {
        ::unsetenv(kv.first.c_str());
      } else {
        ::setenv(kv.first.c_str(), kv.second.c_str(), 1);
      }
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

  LiveMcpClient(const std::string& exe,
                const std::vector<std::string>& args,
                const std::vector<std::pair<std::string, std::string>>& env_overrides = {}) {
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
      for (const auto& kv : env_overrides) {
        if (kv.second.empty()) {
          ::unsetenv(kv.first.c_str());
        } else {
          ::setenv(kv.first.c_str(), kv.second.c_str(), 1);
        }
      }
      std::vector<char*> argv;
      argv.reserve(args.size() + 2);
      argv.push_back(const_cast<char*>(exe.c_str()));
      for (const auto& a : args) argv.push_back(const_cast<char*>(a.c_str()));
      argv.push_back(nullptr);
      ::execv(exe.c_str(), argv.data());
      _exit(127);
    }
    ::close(in_p[0]);
    ::close(out_p[1]);
    in_fd = in_p[1];
    out_fd = out_p[0];
  }

  LiveMcpClient(const std::string& exe, const std::string& ws_root)
      : LiveMcpClient(exe, std::vector<std::string>{ws_root}) {}

  void close_and_wait() {
    if (in_fd >= 0) { ::close(in_fd); in_fd = -1; }
    if (out_fd >= 0) { ::close(out_fd); out_fd = -1; }
    if (pid > 0) {
      int st = 0;
      while (::waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
      pid = -1;
    }
  }

  ~LiveMcpClient() {
    close_and_wait();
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
// 3. E2E Tests: unified sup CLI and sup-mcp stdio JSON-RPC 2.0
// ============================================================================
void test_cli_and_mcp_e2e(const fs::path& tmp_root,
                          const std::string& sup_bin,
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

    // Unified sup --explain streaming also respects .gitignore (exercises v2 streaming path)
    auto ra = run_proc(sup_bin, {"-c", "--explain", "needle", ws.string()});
    CHECK(ra.exit_code == 0);
    CHECK_MSG(ra.stdout_str == "9\n", "sup --explain got: " + ra.stdout_str);
    CHECK(ra.stderr_str.find("[sup] scan=") != std::string::npos);

    // Top-level sup --help is clean & hides internal benchmark flags
    auto rh = run_proc(sup_bin, {"--help"});
    CHECK(rh.exit_code == 0);
    CHECK(rh.stderr_str.find("--micro-bench") == std::string::npos);
    CHECK(rh.stderr_str.find("--session") == std::string::npos);
    CHECK(rh.stderr_str.find("--policy-weights") == std::string::npos);
    CHECK(rh.stderr_str.find("sup aot") == std::string::npos);
    CHECK(rh.stderr_str.find("sup gpu") == std::string::npos);
  }

  // 3b. Multi-path search & missing path -> exit 2
  {
    auto r = run_proc(sup_bin, {"-c", "needle", (ws / "src").string(), (ws / "docs").string()});
    CHECK(r.exit_code == 0);
    CHECK_MSG(r.stdout_str == "8\n", "multi-path got: " + r.stdout_str);

    auto r_miss = run_proc(sup_bin, {"needle", (ws / "src").string(), (ws / "does_not_exist").string()});
    CHECK(r_miss.exit_code == 2);
    CHECK(r_miss.stderr_str.find("No such file or directory") != std::string::npos);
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

  // 3h. Unified `sup index` builds SPLMIDX2 --snapshot by default & `sup -I` uses AOT engine
  {
    fs::path idx = tmp_root / "ws.idx";
    // Default snapshot without passing --snapshot
    auto ri = run_proc(sup_bin, {"index", ws.string(), idx.string()});
    CHECK_MSG(ri.exit_code == 0, ri.stderr_str);
    auto rs = run_proc(sup_bin, {"-c", "-I", idx.string(), "needle"});
    CHECK(rs.exit_code == 0);
    CHECK_MSG(rs.stdout_str == "9\n", "indexed .gitignore got: " + rs.stdout_str);

    auto rsg = run_proc(sup_bin, {"-c", "-I", idx.string(), "-g", "*.hpp", "needle"});
    CHECK(rsg.exit_code == 0);
    CHECK_MSG(rsg.stdout_str == "3\n", "indexed -g *.hpp got: " + rsg.stdout_str);

    auto rse = run_proc(sup_bin, {"-c", "-w", "--explain", "-I", idx.string(), "needle"});
    CHECK(rse.exit_code == 0);
    CHECK_MSG(rse.stdout_str == "8\n", "indexed -w --explain got: " + rse.stdout_str);
    CHECK(rse.stderr_str.find("[sup] scan=") != std::string::npos);

    // Also verify --no-snapshot option
    fs::path idx_nosnap = tmp_root / "ws_nosnap.idx";
    auto ri_ns = run_proc(sup_bin, {"index", "--no-snapshot", ws.string(), idx_nosnap.string()});
    CHECK_MSG(ri_ns.exit_code == 0, ri_ns.stderr_str);
    auto rs_ns = run_proc(sup_bin, {"-c", "-I", idx_nosnap.string(), "needle"});
    CHECK(rs_ns.exit_code == 0);
    CHECK_MSG(rs_ns.stdout_str == "9\n", "indexed --no-snapshot got: " + rs_ns.stdout_str);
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
      CHECK(st.get("rebuild_count") != nullptr && st.get("rebuild_count")->as_int() == 1);
      CHECK(st.get("overlay_dirty_files") != nullptr && st.get("overlay_dirty_files")->as_int() == 0);
      CHECK(st.get("overlay_created_files") != nullptr && st.get("overlay_created_files")->as_int() == 0);
      CHECK(st.get("overlay_deleted_files") != nullptr && st.get("overlay_deleted_files")->as_int() == 0);

      // id=5 sup_search (warm indexed, word=true, context_lines=1) -> grouped-by-file JSON!
      auto s1 = parse_tool_payload(resps[4]);
      CHECK(s1.get("mode_used")->as_string() == "indexed");
      CHECK(s1.get("total_matches")->as_int() == 8);
      CHECK(s1.get("total_files")->as_int() == 4);
      CHECK(s1.get("returned_matches")->as_int() == 8);
      CHECK(s1.get("matches") == nullptr);  // v0.3.0: grouped under files[]
      CHECK(s1.get("files") != nullptr && s1.get("files")->is_array());
      CHECK(s1.get("files")->as_array().size() == 4);
      CHECK(s1.get("hint") == nullptr);  // P1-4: hint ONLY when truncated
      // Verify paths are relative (no leading '/') and grouped matches carry context
      const auto& f0 = s1.get("files")->as_array()[0];
      const std::string& f0path = f0.get("path")->as_string();
      CHECK(!f0path.empty() && f0path[0] != '/');
      CHECK(f0.get("count")->as_int() >= 1);
      CHECK(f0.get("matches")->as_array().size() >= 1);
      CHECK(f0.get("matches")->as_array()[0].get("before") != nullptr);
      CHECK(f0.get("matches")->as_array()[0].get("after") != nullptr);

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

    // Also test bundled flags & --max-per-file=1 on indexed AOT path
    fs::path idx2 = tmp_root / "ws_flags.idx";
    CHECK(run_proc(sup_bin, {"index", ws.string(), idx2.string()}).exit_code == 0);
    auto ra_iw = run_proc(sup_bin, {"-iwc", "-n", "-I", idx2.string(), "NEEDLE"});
    CHECK(ra_iw.exit_code == 0);
    CHECK_MSG(ra_iw.stdout_str == "8\n", "sup -I -iwc got: " + ra_iw.stdout_str);

    auto ra_mpf = run_proc(sup_bin, {"--max-per-file=1", "-I", idx2.string(), "-g", "*.cpp", "needle"});
    CHECK(ra_mpf.exit_code == 0);
    const size_t ampf_lines = static_cast<size_t>(std::count(ra_mpf.stdout_str.begin(), ra_mpf.stdout_str.end(), '\n'));
    CHECK_MSG(ampf_lines == 1, "sup -I --max-per-file=1 lines=" + std::to_string(ampf_lines));

    // Unknown flags -> exit 2
    CHECK(run_proc(sup_bin, {"--no-such-flag", "needle", ws.string()}).exit_code == 2);
    CHECK(run_proc(sup_bin, {"-Z", "needle", ws.string()}).exit_code == 2);

    // Missing option value -> exit 2
    CHECK(run_proc(sup_bin, {"-g"}).exit_code == 2);
    CHECK(run_proc(sup_bin, {"-C"}).exit_code == 2);
    CHECK(run_proc(sup_bin, {"--max-matches"}).exit_code == 2);
    CHECK(run_proc(sup_bin, {"--max-per-file"}).exit_code == 2);
  }

  // 4b. P1-6: -w with -P (PCRE lookbehind works without consuming non-word char)
  {
    fs::path pcre_file = tmp_root / "pcre_word.txt";
    write_text(pcre_file, "foo bar\nfoo barbaz\nqux bar\n");
    auto r = run_proc(sup_bin, {"-c", "-w", "-P", "(?<=foo )bar", pcre_file.string()});
    CHECK_MSG(r.exit_code == 0, r.stderr_str);
    CHECK_MSG(r.stdout_str == "1\n", "sup -w -P lookbehind got: " + r.stdout_str);

    auto ra = run_proc(sup_bin, {"-c", "-w", "-P", "--explain", "(?<=foo )bar", pcre_file.string()});
    CHECK_MSG(ra.exit_code == 0, ra.stderr_str);
    CHECK_MSG(ra.stdout_str == "1\n", "sup v2 -w -P lookbehind got: " + ra.stdout_str);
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

    auto ra = run_proc(sup_bin, {"-c", "--explain", "ovtok", (ov / "src").string(), (ov / "src" / "sub").string()});
    CHECK(ra.exit_code == 0);
    CHECK_MSG(ra.stdout_str == "3\n", "sup v2 overlap got: " + ra.stdout_str);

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

      // 8 & 9: deterministic pagination across grouped files[]
      auto p1 = *splm::json::parse(resps[7].get("result")->get("content")->as_array()[0].get("text")->as_string());
      auto p2 = *splm::json::parse(resps[8].get("result")->get("content")->as_array()[0].get("text")->as_string());
      CHECK(p1.get("returned_matches")->as_int() == 2);
      CHECK(p1.get("truncated")->as_bool() == true);
      CHECK(p1.get("next_offset") != nullptr && p1.get("next_offset")->as_int() == 2);
      CHECK(p1.get("hint") != nullptr && !p1.get("hint")->as_string().empty());
      CHECK(p1.get("truncated_by")->as_array().size() >= 2);  // max_results + max_per_file
      CHECK(p2.get("returned_matches")->as_int() == 2);

      auto flatten_grouped = [](const splm::json::Value& page) {
        std::vector<std::pair<std::string, int64_t>> out;
        for (const auto& fobj : page.get("files")->as_array()) {
          const std::string& fpath = fobj.get("path")->as_string();
          for (const auto& m : fobj.get("matches")->as_array()) {
            out.emplace_back(fpath, m.get("line")->as_int());
          }
        }
        return out;
      };
      auto flat1 = flatten_grouped(p1);
      auto flat2 = flatten_grouped(p2);
      CHECK(flat1.size() == 2);
      CHECK(flat2.size() == 2);
      if (flat1.size() == 2 && flat2.size() == 2) {
        CHECK(flat1.back().first <= flat2.front().first);
        if (flat1.back().first == flat2.front().first) {
          CHECK(flat1.back().second < flat2.front().second);
        }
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

// ============================================================================
// 5. v0.2.1 Upgrades: Unified Ignore Stack + Multi-Workspace sup-mcp E2E
// ============================================================================
void test_v021_upgrades(const fs::path& tmp_root,
                        const std::string& sup_bin,
                        const std::string& sup_mcp_bin) {
  using namespace splm::fast;

  // 5a. Global gitignore via XDG_CONFIG_HOME/git/ignore inside .git (and NOT outside .git),
  //     plus core.excludesFile with ~/ expansion via $HOME/.gitconfig!
  {
    fs::path fake_home = tmp_root / "v021_home";
    fs::path fake_xdg = tmp_root / "v021_xdg";
    fs::create_directories(fake_home);
    write_text(fake_xdg / "git" / "ignore", "*.globalign\n/anchored_global.txt\n");

    fs::path git_repo = tmp_root / "v021_git_repo";
    fs::create_directories(git_repo / ".git");
    write_text(git_repo / "drop.globalign", "tok_g\n");
    write_text(git_repo / "anchored_global.txt", "tok_g\n");
    write_text(git_repo / "sub" / "anchored_global.txt", "tok_g\n");
    write_text(git_repo / "keep.cpp", "tok_g\n");

    fs::path non_git = tmp_root / "v021_non_git";
    fs::create_directories(non_git);
    write_text(non_git / "keep.globalign", "tok_g\n");

    {
      ScopedEnvVar env_home("HOME", fake_home.c_str());
      ScopedEnvVar env_xdg("XDG_CONFIG_HOME", fake_xdg.c_str());

      std::string repo_canon;
      std::vector<std::string> loaded;
      auto gi = load_root_gitignore(git_repo.string(), &repo_canon, &loaded);
      CHECK(gi != nullptr);
      if (gi) {
        CHECK(gi->is_ignored(repo_canon, "drop.globalign", false));
        CHECK(gi->is_ignored(repo_canon, "anchored_global.txt", false));
        CHECK(!gi->is_ignored(repo_canon + "/sub", "anchored_global.txt", false));
        CHECK(!gi->is_ignored(repo_canon, "keep.cpp", false));
      }
      CHECK(std::find(loaded.begin(), loaded.end(),
                      (fake_xdg / "git" / "ignore").string()) != loaded.end());

      // Outside `.git`, global gitignore MUST NOT be applied!
      std::string ng_canon;
      std::vector<std::string> ng_loaded;
      auto ng_gi = load_root_gitignore(non_git.string(), &ng_canon, &ng_loaded);
      CHECK(ng_gi == nullptr || !ng_gi->is_ignored(ng_canon, "keep.globalign", false));
      CHECK(ng_loaded.empty());

      // Now configure core.excludesFile = ~/custom_global_ignore in $HOME/.gitconfig
      write_text(fake_home / "custom_global_ignore", "*.customglob\n");
      write_text(fake_home / ".gitconfig",
                 "[user]\n"
                 "  name = Test\n"
                 "[core]\n"
                 "  excludesFile = ~/custom_global_ignore  # inline comment\n");
      std::vector<std::string> loaded2;
      auto gi2 = load_root_gitignore(git_repo.string(), &repo_canon, &loaded2);
      CHECK(gi2 != nullptr);
      if (gi2) {
        CHECK(gi2->is_ignored(repo_canon, "x.customglob", false));
        CHECK(!gi2->is_ignored(repo_canon, "drop.globalign", false));
      }
      CHECK(std::find(loaded2.begin(), loaded2.end(),
                      (fake_home / "custom_global_ignore").string()) != loaded2.end());
    }

    // E2E check via `sup` CLI with XDG_CONFIG_HOME override (no .gitconfig in clean_home)
    fs::path clean_home = tmp_root / "v021_clean_home";
    fs::create_directories(clean_home);
    auto r_git = run_proc(sup_bin, {"-c", "tok_g", git_repo.string()}, "", "",
                          {{"HOME", clean_home.string()}, {"XDG_CONFIG_HOME", fake_xdg.string()}});
    CHECK(r_git.exit_code == 0);
    // keep.cpp (1) + sub/anchored_global.txt (1) = 2 (drop.globalign & anchored_global.txt ignored)
    CHECK_MSG(r_git.stdout_str == "2\n", "global gitignore CLI in .git got: " + r_git.stdout_str);

    auto r_ng = run_proc(sup_bin, {"-c", "tok_g", non_git.string()}, "", "",
                         {{"HOME", clean_home.string()}, {"XDG_CONFIG_HOME", fake_xdg.string()}});
    CHECK(r_ng.exit_code == 0);
    CHECK_MSG(r_ng.stdout_str == "1\n", "global gitignore CLI outside .git got: " + r_ng.stdout_str);
  }

  // 5b. Per-directory precedence: .gitignore -> .ignore -> .rgignore -> .supignore + `!` un-ignore
  {
    fs::path prec = tmp_root / "v021_prec";
    fs::create_directories(prec / ".git");
    write_text(prec / ".gitignore", "*.a\n*.b\n*.c\n*.d\n");
    write_text(prec / ".ignore", "!keep.a\n*.from_ignore\n");
    write_text(prec / ".rgignore", "!keep.b\n!keep.from_ignore\n*.from_rg\n");
    write_text(prec / ".supignore", "!keep.c\n!keep.from_rg\n*.from_sup\n");

    std::string canon;
    std::vector<std::string> loaded;
    auto gi = load_root_gitignore(prec.string(), &canon, &loaded);
    CHECK(gi != nullptr);
    if (gi) {
      CHECK(gi->is_ignored(canon, "drop.a", false));
      CHECK(!gi->is_ignored(canon, "keep.a", false));           // .ignore un-ignores .gitignore
      CHECK(!gi->is_ignored(canon, "keep.b", false));           // .rgignore un-ignores .gitignore
      CHECK(gi->is_ignored(canon, "x.from_ignore", false));
      CHECK(!gi->is_ignored(canon, "keep.from_ignore", false)); // .rgignore un-ignores .ignore
      CHECK(!gi->is_ignored(canon, "keep.c", false));           // .supignore un-ignores .gitignore
      CHECK(gi->is_ignored(canon, "x.from_rg", false));
      CHECK(!gi->is_ignored(canon, "keep.from_rg", false));     // .supignore un-ignores .rgignore
      CHECK(gi->is_ignored(canon, "x.from_sup", false));
      CHECK(gi->is_ignored(canon, "still.d", false));
    }
    CHECK(loaded.size() >= 4);

    // Also verify load_child_gitignore merges all 4 in child subdir
    fs::path sub = prec / "child";
    fs::create_directories(sub);
    write_text(sub / ".gitignore", "*.sub\n");
    write_text(sub / ".supignore", "!unign.sub\n*.sup_only\n");
    int dfd = ::open(sub.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    CHECK(dfd >= 0);
    std::vector<std::string> child_loaded;
    auto cgi = load_child_gitignore(gi, dfd, canon + "/child", 0x0Fu, &child_loaded);
    ::close(dfd);
    CHECK(cgi != gi);
    CHECK(cgi->is_ignored(canon + "/child", "drop.sub", false));
    CHECK(!cgi->is_ignored(canon + "/child", "unign.sub", false));
    CHECK(cgi->is_ignored(canon + "/child", "x.sup_only", false));
    CHECK(child_loaded.size() == 2);
  }

  // 5c. Git worktree & submodule `.git` regular file (`gitdir:` + `commondir`) loading `info/exclude`
  {
    fs::path main_git = tmp_root / "v021_wt_main_git";
    fs::path wt_gitdir = main_git / "worktrees" / "wt1";
    fs::create_directories(main_git / "info");
    fs::create_directories(wt_gitdir / "info");
    write_text(main_git / "info" / "exclude", "*.common_excl\n*.override_me\n");
    write_text(wt_gitdir / "commondir", "../..\n");
    write_text(wt_gitdir / "info" / "exclude", "*.wt_excl\n!keep.override_me\n");

    fs::path wt_dir = tmp_root / "v021_worktree";
    fs::create_directories(wt_dir);
    write_text(wt_dir / ".git", "gitdir: ../v021_wt_main_git/worktrees/wt1\n");

    std::string wt_canon;
    std::vector<std::string> loaded;
    auto wgi = load_root_gitignore(wt_dir.string(), &wt_canon, &loaded);
    CHECK(wgi != nullptr);
    if (wgi) {
      CHECK(wgi->is_ignored(wt_canon, "a.common_excl", false));
      CHECK(wgi->is_ignored(wt_canon, "b.wt_excl", false));
      CHECK(wgi->is_ignored(wt_canon, "drop.override_me", false));
      CHECK(!wgi->is_ignored(wt_canon, "keep.override_me", false));
    }
    bool saw_common = false;
    bool saw_wt = false;
    for (const auto& p : loaded) {
      if (p.find("v021_wt_main_git/info/exclude") != std::string::npos) saw_common = true;
      if (p.find("worktrees/wt1/info/exclude") != std::string::npos) saw_wt = true;
    }
    CHECK(saw_common);
    CHECK(saw_wt);
  }

  // 5d. sup-mcp freshness invalidation on `.supignore` and `.ignore` edits!
  {
    fs::path fws = tmp_root / "v021_fresh_ignore";
    fs::create_directories(fws / ".git");
    write_text(fws / ".gitignore", "*.sup_target\n");
    write_text(fws / ".supignore", "# initial\n");
    write_text(fws / ".ignore", "# initial\n");
    write_text(fws / "a.sup_target", "sup_unignored_token\n");
    write_text(fws / "b.cpp", "ign_hide_token\n");

    LiveMcpClient client(sup_mcp_bin, fws.string());
    auto call_ok = [&](int id, const std::string& name, const std::string& args_json) {
      std::string req = R"({"jsonrpc":"2.0","id":)" + std::to_string(id) +
                        R"(,"method":"tools/call","params":{"name":")" + name +
                        R"(","arguments":)" + args_json + "}}";
      auto resp = client.send_recv(req);
      const auto* r = resp.get("result");
      CHECK(r != nullptr && !r->get("isError")->as_bool());
      return *splm::json::parse(r->get("content")->as_array()[0].get("text")->as_string());
    };

    // Initially a.sup_target is ignored by .gitignore, b.cpp is visible
    CHECK(call_ok(1, "sup_search", R"({"pattern":"sup_unignored_token"})").get("total_matches")->as_int() == 0);
    CHECK(call_ok(2, "sup_search", R"({"pattern":"ign_hide_token"})").get("total_matches")->as_int() == 1);

    // Edit .supignore to un-ignore a.sup_target -> must auto-refresh!
    write_text(fws / ".supignore", "!a.sup_target\n");
    auto s3 = call_ok(3, "sup_search", R"({"pattern":"sup_unignored_token"})");
    CHECK_MSG(s3.get("total_matches")->as_int() == 1, ".supignore edit was stale!");

    // Edit .ignore to hide b.cpp -> must auto-refresh!
    write_text(fws / ".ignore", "b.cpp\n");
    auto s4 = call_ok(4, "sup_search", R"({"pattern":"ign_hide_token"})");
    CHECK_MSG(s4.get("total_matches")->as_int() == 0, ".ignore edit was stale!");
  }

  // Prepare 3 distinct repositories for multi-workspace MCP E2E tests
  fs::path repoA = tmp_root / "v021_repoA";
  fs::path repoB = tmp_root / "v021_repoB";
  fs::path repoC = tmp_root / "v021_repoC";
  fs::create_directories(repoA / ".git");
  fs::create_directories(repoB / ".git");
  fs::create_directories(repoC / ".git");
  write_text(repoA / "src" / "a.cpp", "shared_tok\nonly_in_repo_a\n");
  write_text(repoB / "lib" / "b.cpp", "shared_tok\nonly_in_repo_b\n");
  write_text(repoC / "pkg" / "c.cpp", "only_in_repo_c\n");

  const std::string canonA = normalize_canon_dir(repoA.string());
  const std::string canonB = normalize_canon_dir(repoB.string());
  const std::string canonC = normalize_canon_dir(repoC.string());

  auto json_str = [](const std::string& s) {
    return splm::json::dump(splm::json::Value(s));
  };

  // 5e. Explicit global mode (`sup-mcp --allow-any`): cross-repo search, batch, files, index_status, path traversal blocked
  {
    std::string rpc;
    rpc += R"({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"sup_search","arguments":{"workspace":)" +
           json_str(repoA.string()) + R"(,"pattern":"only_in_repo_a"}}})" "\n";
    rpc += R"({"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"sup_search","arguments":{"workspace":)" +
           json_str(repoB.string()) + R"(,"pattern":"only_in_repo_b"}}})" "\n";
    // Cross-repo sup_search_batch: top-level workspace = repoA, query 1 overrides to repoB!
    rpc += R"({"jsonrpc":"2.0","id":3,"method":"tools/call","params":{"name":"sup_search_batch","arguments":{"workspace":)" +
           json_str(repoA.string()) + R"(,"queries":[{"pattern":"only_in_repo_a"},{"workspace":)" +
           json_str(repoB.string()) + R"(,"pattern":"only_in_repo_b"}]}}})" "\n";
    rpc += R"({"jsonrpc":"2.0","id":4,"method":"tools/call","params":{"name":"sup_files","arguments":{"workspace":)" +
           json_str(repoB.string()) + R"(}}})" "\n";
    rpc += R"({"jsonrpc":"2.0","id":5,"method":"tools/call","params":{"name":"sup_index_status","arguments":{"workspace":)" +
           json_str(repoA.string()) + R"(}}})" "\n";
    // Path traversal STILL blocked in global mode!
    rpc += R"({"jsonrpc":"2.0","id":6,"method":"tools/call","params":{"name":"sup_search","arguments":{"workspace":)" +
           json_str(repoA.string()) + R"(,"pattern":"root","path":"../../etc"}}})" "\n";

    auto rm = run_proc(sup_mcp_bin, {"--allow-any"}, rpc);
    CHECK_MSG(rm.exit_code == 0, rm.stderr_str);
    std::istringstream iss(rm.stdout_str);
    std::vector<splm::json::Value> resps;
    for (std::string l; std::getline(iss, l); ) {
      if (!l.empty()) resps.push_back(*splm::json::parse(l));
    }
    CHECK_MSG(resps.size() == 6, "global mode expected 6 responses, got " + std::to_string(resps.size()));
    if (resps.size() == 6) {
      auto parse_ok = [&](size_t idx) {
        const auto* r = resps[idx].get("result");
        CHECK(r != nullptr && !r->get("isError")->as_bool());
        return *splm::json::parse(r->get("content")->as_array()[0].get("text")->as_string());
      };

      auto sA = parse_ok(0);
      CHECK(sA.get("workspace")->as_string() == canonA);
      CHECK(sA.get("total_matches")->as_int() == 1);

      auto sB = parse_ok(1);
      CHECK(sB.get("workspace")->as_string() == canonB);
      CHECK(sB.get("total_matches")->as_int() == 1);

      auto batch = parse_ok(2);
      CHECK(batch.get("query_count")->as_int() == 2);
      const auto& br0 = batch.get("results")->as_array()[0];
      const auto& br1 = batch.get("results")->as_array()[1];
      CHECK(br0.get("workspace")->as_string() == canonA);
      CHECK(br0.get("total_matches")->as_int() == 1);
      CHECK(br1.get("workspace")->as_string() == canonB);
      CHECK(br1.get("total_matches")->as_int() == 1);

      auto filesB = parse_ok(3);
      CHECK(filesB.get("workspace")->as_string() == canonB);
      CHECK(filesB.get("total_files")->as_int() == 1);

      auto status = parse_ok(4);
      CHECK(status.get("sandbox_mode")->as_string() == "global");
      CHECK(status.get("allowed_roots")->as_array().empty());
      CHECK(status.get("cached_workspaces")->as_array().size() == 2);

      // Path traversal rejected
      CHECK(resps[5].get("result")->get("isError")->as_bool() == true);
      CHECK(resps[5].get("result")->get("content")->as_array()[0].get("text")->as_string().find("escapes") != std::string::npos);
    }
  }

  // 5f. Multi-root sandbox (`sup-mcp <repoA> <repoB>` and `--allow-root`): accepts A, A/src, B; rejects C!
  for (int mode_idx = 0; mode_idx < 2; ++mode_idx) {
    std::vector<std::string> cli_args = (mode_idx == 0)
        ? std::vector<std::string>{repoA.string(), repoB.string()}
        : std::vector<std::string>{"--allow-root", repoA.string(), "--allow-root", repoB.string()};

    std::string rpc;
    rpc += R"({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"sup_search","arguments":{"pattern":"only_in_repo_a"}}})" "\n";
    rpc += R"({"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"sup_search","arguments":{"workspace":)" +
           json_str((repoA / "src").string()) + R"(,"pattern":"only_in_repo_a"}}})" "\n";
    rpc += R"({"jsonrpc":"2.0","id":3,"method":"tools/call","params":{"name":"sup_search","arguments":{"workspace":)" +
           json_str(repoB.string()) + R"(,"pattern":"only_in_repo_b"}}})" "\n";
    rpc += R"({"jsonrpc":"2.0","id":4,"method":"tools/call","params":{"name":"sup_search","arguments":{"workspace":)" +
           json_str(repoC.string()) + R"(,"pattern":"only_in_repo_c"}}})" "\n";
    rpc += R"({"jsonrpc":"2.0","id":5,"method":"tools/call","params":{"name":"sup_index_status","arguments":{}}})" "\n";

    auto rm = run_proc(sup_mcp_bin, cli_args, rpc);
    CHECK_MSG(rm.exit_code == 0, rm.stderr_str);
    std::istringstream iss(rm.stdout_str);
    std::vector<splm::json::Value> resps;
    for (std::string l; std::getline(iss, l); ) {
      if (!l.empty()) resps.push_back(*splm::json::parse(l));
    }
    CHECK(resps.size() == 5);
    if (resps.size() == 5) {
      CHECK(!resps[0].get("result")->get("isError")->as_bool());
      CHECK(!resps[1].get("result")->get("isError")->as_bool());
      CHECK(!resps[2].get("result")->get("isError")->as_bool());
      // Repo C rejected!
      CHECK(resps[3].get("result")->get("isError")->as_bool() == true);
      CHECK(resps[3].get("result")->get("content")->as_array()[0].get("text")->as_string().find("escapes") != std::string::npos);

      auto st = *splm::json::parse(resps[4].get("result")->get("content")->as_array()[0].get("text")->as_string());
      CHECK(st.get("sandbox_mode")->as_string() == "multi_root");
      CHECK(st.get("allowed_roots")->as_array().size() == 2);
    }
  }

  // 5g. Single-root sandbox (`sup-mcp <repoA>`): accepts Repo A, rejects Repo B!
  {
    std::string rpc;
    rpc += R"({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"sup_search","arguments":{"workspace":)" +
           json_str(repoA.string()) + R"(,"pattern":"only_in_repo_a"}}})" "\n";
    rpc += R"({"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"sup_search","arguments":{"workspace":)" +
           json_str(repoB.string()) + R"(,"pattern":"only_in_repo_b"}}})" "\n";
    rpc += R"({"jsonrpc":"2.0","id":3,"method":"tools/call","params":{"name":"sup_index_status","arguments":{}}})" "\n";

    auto rm = run_proc(sup_mcp_bin, {repoA.string()}, rpc);
    CHECK_MSG(rm.exit_code == 0, rm.stderr_str);
    std::istringstream iss(rm.stdout_str);
    std::vector<splm::json::Value> resps;
    for (std::string l; std::getline(iss, l); ) {
      if (!l.empty()) resps.push_back(*splm::json::parse(l));
    }
    CHECK(resps.size() == 3);
    if (resps.size() == 3) {
      CHECK(!resps[0].get("result")->get("isError")->as_bool());
      CHECK(resps[1].get("result")->get("isError")->as_bool() == true);
      CHECK(resps[1].get("result")->get("content")->as_array()[0].get("text")->as_string().find("escapes") != std::string::npos);
      auto st = *splm::json::parse(resps[2].get("result")->get("content")->as_array()[0].get("text")->as_string());
      CHECK(st.get("sandbox_mode")->as_string() == "single_root");
      CHECK(st.get("allowed_roots")->as_array().size() == 1);
    }
  }

  // 5h. LRU eviction (`--allow-any --max-workspaces 1`): Repo A -> Repo B -> Repo A evicts cleanly
  //     and leaves ZERO orphan snapshot files or temp directories on exit!
  {
    fs::path isolated_tmp = tmp_root / "v021_lru_tmp";
    fs::create_directories(isolated_tmp);

    auto count_idx_files = [&]() -> size_t {
      size_t count = 0;
      std::error_code ec;
      for (const auto& entry : fs::recursive_directory_iterator(isolated_tmp, ec)) {
        if (entry.is_regular_file() && entry.path().extension() == ".idx") ++count;
      }
      return count;
    };

    {
      LiveMcpClient client(sup_mcp_bin,
                           {"--allow-any", "--max-workspaces", "1"},
                           {{"TMPDIR", isolated_tmp.string()}});
      auto call_ok = [&](int id, const std::string& name, const std::string& args_json) {
        std::string req = R"({"jsonrpc":"2.0","id":)" + std::to_string(id) +
                          R"(,"method":"tools/call","params":{"name":")" + name +
                          R"(","arguments":)" + args_json + "}}";
        auto resp = client.send_recv(req);
        const auto* r = resp.get("result");
        CHECK(r != nullptr && !r->get("isError")->as_bool());
        return *splm::json::parse(r->get("content")->as_array()[0].get("text")->as_string());
      };

      // Warm Repo A
      auto sA1 = call_ok(1, "sup_search",
                         R"({"workspace":)" + json_str(repoA.string()) + R"(,"pattern":"only_in_repo_a"})");
      CHECK(sA1.get("total_matches")->as_int() == 1);
      CHECK_MSG(count_idx_files() == 1, "expected 1 idx after Repo A, got " + std::to_string(count_idx_files()));

      // Switch to Repo B -> must evict Repo A and unlink its snapshot!
      auto sB1 = call_ok(2, "sup_search",
                         R"({"workspace":)" + json_str(repoB.string()) + R"(,"pattern":"only_in_repo_b"})");
      CHECK(sB1.get("total_matches")->as_int() == 1);
      CHECK_MSG(count_idx_files() == 1, "expected 1 idx after eviction to Repo B, got " + std::to_string(count_idx_files()));

      auto stB = call_ok(3, "sup_index_status", R"({"workspace":)" + json_str(repoB.string()) + "}");
      CHECK(stB.get("cached_workspaces")->as_array().size() == 1);
      CHECK(stB.get("cached_workspaces")->as_array()[0].get("workspace_root")->as_string() == canonB);

      // Switch back to Repo A -> must evict Repo B cleanly!
      auto sA2 = call_ok(4, "sup_search",
                         R"({"workspace":)" + json_str(repoA.string()) + R"(,"pattern":"only_in_repo_a"})");
      CHECK(sA2.get("total_matches")->as_int() == 1);
      CHECK_MSG(count_idx_files() == 1, "expected 1 idx after switch back to Repo A, got " + std::to_string(count_idx_files()));

      client.close_and_wait();
    }

    // After clean exit: zero leftover files OR temp directories!
    size_t remaining = 0;
    std::error_code ec;
    for (auto it = fs::recursive_directory_iterator(isolated_tmp, ec);
         it != fs::recursive_directory_iterator(); ++it) {
      ++remaining;
    }
    CHECK_MSG(remaining == 0, "orphan files/dirs left in TMPDIR after sup-mcp exit: " + std::to_string(remaining));
  }

  // 5i. P1-1: Subdir workspace_root + newly created ancestor `.supignore` triggers freshness invalidation!
  {
    fs::path mono = tmp_root / "v021_ancestor_fresh";
    fs::path pkg = mono / "packages" / "app";
    fs::create_directories(mono / ".git" / "info");
    write_text(pkg / "keep.cpp", "ancestor_tok\n");
    write_text(pkg / "hide_me.gen", "ancestor_tok\n");

    LiveMcpClient client(sup_mcp_bin, pkg.string());
    auto call_ok = [&](int id, const std::string& name, const std::string& args_json) {
      std::string req = R"({"jsonrpc":"2.0","id":)" + std::to_string(id) +
                        R"(,"method":"tools/call","params":{"name":")" + name +
                        R"(","arguments":)" + args_json + "}}";
      auto resp = client.send_recv(req);
      const auto* r = resp.get("result");
      CHECK(r != nullptr && !r->get("isError")->as_bool());
      return *splm::json::parse(r->get("content")->as_array()[0].get("text")->as_string());
    };

    // Initially both keep.cpp and hide_me.gen match
    auto s1 = call_ok(1, "sup_search", R"({"pattern":"ancestor_tok"})");
    CHECK_MSG(s1.get("total_matches")->as_int() == 2,
              "expected 2 initial matches in subdir ws, got " +
                  std::to_string(s1.get("total_matches")->as_int()));

    // Create a brand-new `.supignore` in ancestor repo root (ABOVE workspace_root!)
    write_text(mono / ".supignore", "*.gen\n");
    auto s2 = call_ok(2, "sup_search", R"({"pattern":"ancestor_tok"})");
    CHECK_MSG(s2.get("total_matches")->as_int() == 1,
              "newly created ancestor .supignore did not invalidate freshness!");

    // Also create `.git/info/exclude` to hide keep.cpp -> must invalidate too!
    write_text(mono / ".git" / "info" / "exclude", "keep.cpp\n");
    auto s3 = call_ok(3, "sup_search", R"({"pattern":"ancestor_tok"})");
    CHECK_MSG(s3.get("total_matches")->as_int() == 0,
              "newly created .git/info/exclude did not invalidate freshness!");
  }

  // 5j. P1-3 & P2-1: Symlinked global ~/.gitconfig -> target, core.excludesFile = "" disables default XDG ignore,
  //     and relative XDG_CONFIG_HOME is ignored per XDG spec!
  {
    fs::path dot_store = tmp_root / "v021_dotfiles";
    fs::path sym_home = tmp_root / "v021_sym_home";
    fs::path sym_xdg = tmp_root / "v021_sym_xdg";
    fs::create_directories(dot_store);
    fs::create_directories(sym_home);
    write_text(sym_xdg / "git" / "ignore", "*.from_xdg_default\n");
    write_text(dot_store / "global_ignore_real", "*.from_sym_global\n");
    write_text(dot_store / "gitconfig_real",
               "[core]\n"
               "  excludesFile = ~/linked_global_ignore\n");

    fs::create_symlink(dot_store / "gitconfig_real", sym_home / ".gitconfig");
    fs::create_symlink(dot_store / "global_ignore_real", sym_home / "linked_global_ignore");

    fs::path grepo = tmp_root / "v021_sym_repo";
    fs::create_directories(grepo / ".git");
    write_text(grepo / "a.from_sym_global", "sym_tok\n");
    write_text(grepo / "b.from_xdg_default", "sym_tok\n");

    {
      ScopedEnvVar env_home("HOME", sym_home.c_str());
      ScopedEnvVar env_xdg("XDG_CONFIG_HOME", sym_xdg.c_str());

      std::string rcanon;
      std::vector<std::string> loaded;
      std::vector<std::string> watched;
      auto gi = load_root_gitignore(grepo.string(), &rcanon, &loaded, &watched);
      CHECK(gi != nullptr);
      if (gi) {
        CHECK(gi->is_ignored(rcanon, "a.from_sym_global", false));
        CHECK(!gi->is_ignored(rcanon, "b.from_xdg_default", false));
      }
      // Symlinked ~/.gitconfig must be tracked in loaded_files_out
      CHECK(std::find(loaded.begin(), loaded.end(),
                      (sym_home / ".gitconfig").string()) != loaded.end());
      CHECK(std::find(loaded.begin(), loaded.end(),
                      (sym_home / "linked_global_ignore").string()) != loaded.end());
      // $XDG_CONFIG_HOME/git must be tracked in watched_dirs_out
      CHECK(std::find(watched.begin(), watched.end(),
                      (sym_xdg / "git").string()) != watched.end());

      // Now set core.excludesFile = "" in symlinked gitconfig -> MUST disable default XDG ignore!
      write_text(dot_store / "gitconfig_real",
                 "[core]\n"
                 "  excludesFile = \"\"\n");
      std::vector<std::string> loaded_empty;
      auto gi_empty = load_root_gitignore(grepo.string(), &rcanon, &loaded_empty);
      CHECK(gi_empty == nullptr || !gi_empty->is_ignored(rcanon, "b.from_xdg_default", false));
      CHECK(gi_empty == nullptr || !gi_empty->is_ignored(rcanon, "a.from_sym_global", false));

      // Verify relative XDG_CONFIG_HOME is ignored per XDG spec (falls back to $HOME/.config/git/ignore)
      fs::remove(sym_home / ".gitconfig");
      write_text(sym_home / ".config" / "git" / "ignore", "*.from_home_dotconfig\n");
      ScopedEnvVar env_rel_xdg("XDG_CONFIG_HOME", "relative/xdg/path");
      auto gi_rel = load_root_gitignore(grepo.string(), &rcanon);
      CHECK(gi_rel != nullptr);
      if (gi_rel) {
        CHECK(gi_rel->is_ignored(rcanon, "x.from_home_dotconfig", false));
        CHECK(!gi_rel->is_ignored(rcanon, "b.from_xdg_default", false));
      }
    }
  }

  // 5k. P1-5, P2-3, P2-4, P2-5: Under --max-workspaces 1:
  //     - Malformed query in sup_search_batch does NOT evict warm cached Repo A
  //     - Read-only sup_index_status on uncached Repo B does NOT evict warm cached Repo A
  //     - sup_index_status includes default_root & workspace alongside workspace_root
  //     - Relative per-query workspace in sup_search_batch resolves against batch workspace
  {
    LiveMcpClient client(sup_mcp_bin, {"--allow-any", "--max-workspaces", "1", repoA.string()});
    auto call_ok = [&](int id, const std::string& name, const std::string& args_json) {
      std::string req = R"({"jsonrpc":"2.0","id":)" + std::to_string(id) +
                        R"(,"method":"tools/call","params":{"name":")" + name +
                        R"(","arguments":)" + args_json + "}}";
      auto resp = client.send_recv(req);
      const auto* r = resp.get("result");
      CHECK(r != nullptr && !r->get("isError")->as_bool());
      return *splm::json::parse(r->get("content")->as_array()[0].get("text")->as_string());
    };

    // Warm Repo A
    auto sA = call_ok(1, "sup_search",
                      R"({"workspace":)" + json_str(repoA.string()) + R"(,"pattern":"only_in_repo_a"})");
    CHECK(sA.get("total_matches")->as_int() == 1);

    // Malformed batch queries targeting Repo B must fail validation BEFORE resolve_workspace() -> Repo A stays cached!
    auto bad_batch = call_ok(
        2, "sup_search_batch",
        R"({"queries":[)"
        R"({"workspace":)" + json_str(repoB.string()) + R"(,"pattern":""},)"
        R"({"workspace":)" + json_str(repoB.string()) + R"(,"pattern":"ok","mode":"bogus"},)"
        R"({"workspace":)" + json_str(repoB.string()) + R"(,"pattern":"ok","mode":"indexed","include_ignored":true},)"
        R"({"workspace":)" + json_str(repoB.string()) + R"(,"pattern":"ok","max_results":99999})"
        R"(]})");
    CHECK(bad_batch.get("query_count")->as_int() == 4);
    for (size_t qi = 0; qi < 4; ++qi) {
      CHECK(bad_batch.get("results")->as_array()[qi].get("error") != nullptr);
    }

    // Read-only sup_index_status on uncached Repo B must report indexed=false and keep Repo A cached!
    auto stB_ro = call_ok(3, "sup_index_status",
                          R"({"workspace":)" + json_str(repoB.string()) + "}");
    CHECK(stB_ro.get("workspace_root")->as_string() == canonB);
    CHECK(stB_ro.get("workspace")->as_string() == canonB);
    CHECK(stB_ro.get("default_root")->as_string() == canonA);
    CHECK(stB_ro.get("indexed")->as_bool() == false);
    CHECK(stB_ro.get("cached_workspaces")->as_array().size() == 1);
    CHECK_MSG(stB_ro.get("cached_workspaces")->as_array()[0].get("workspace_root")->as_string() == canonA,
              "malformed batch or read-only status evicted warm Repo A!");
    CHECK(stB_ro.get("cached_workspaces")->as_array()[0].get("indexed")->as_bool() == true);

    // Relative per-query workspace in sup_search_batch resolves against top-level batch workspace (repoB -> repoB/lib)!
    const std::string canonB_lib = normalize_canon_dir((repoB / "lib").string());
    auto rel_batch = call_ok(
        4, "sup_search_batch",
        R"({"workspace":)" + json_str(repoB.string()) +
        R"(,"queries":[{"workspace":"lib","pattern":"only_in_repo_b"}]})");
    const auto& rq0 = rel_batch.get("results")->as_array()[0];
    CHECK(rq0.get("error") == nullptr);
    CHECK_MSG(rq0.get("workspace")->as_string() == canonB_lib,
              "expected relative query workspace to resolve against batch workspace");
    CHECK(rq0.get("total_matches")->as_int() == 1);
  }

  // 5l. P2-6: Out-of-range --max-workspaces exits with code 2
  {
    auto r0 = run_proc(sup_mcp_bin, {"--max-workspaces", "0"});
    CHECK_MSG(r0.exit_code == 2, "expected exit 2 for --max-workspaces 0, got " + std::to_string(r0.exit_code));
    auto r0eq = run_proc(sup_mcp_bin, {"--max-workspaces=0"});
    CHECK_MSG(r0eq.exit_code == 2, "expected exit 2 for --max-workspaces=0, got " + std::to_string(r0eq.exit_code));
    auto r33 = run_proc(sup_mcp_bin, {"--max-workspaces", "33"});
    CHECK_MSG(r33.exit_code == 2, "expected exit 2 for --max-workspaces 33, got " + std::to_string(r33.exit_code));
    auto rneg = run_proc(sup_mcp_bin, {"--max-workspaces", "-5"});
    CHECK_MSG(rneg.exit_code == 2, "expected exit 2 for --max-workspaces -5, got " + std::to_string(rneg.exit_code));
  }
}

// ============================================================================
// 6. v0.3.0 Upgrades: Incremental Dirty-File Overlay + Grouped-by-File JSON
// ============================================================================
void test_v030_overlay_and_grouped_json(const fs::path& tmp_root,
                                        const std::string& sup_mcp_bin) {
  // 6a. Incremental overlay lifecycle: edit, create in new subdir, delete,
  //     ignore-file rebuild escalation, and explicit rebuild compaction.
  {
    fs::path ows = tmp_root / "v030_overlay_ws";
    fs::create_directories(ows / ".git");
    write_text(ows / "src" / "sub" / "nested.cpp",
               "int old_symbol = 1;\n"
               "int shared_sym = 10;\n");
    write_text(ows / "src" / "deleteme.cpp",
               "int vanish_symbol = 2;\n"
               "int shared_sym = 20;\n");
    write_text(ows / "src" / "hideable.gen",
               "int gen_symbol = 3;\n");

    LiveMcpClient client(sup_mcp_bin, ows.string());
    auto call_ok = [&](int id, const std::string& name, const std::string& args_json) {
      std::string req = R"({"jsonrpc":"2.0","id":)" + std::to_string(id) +
                        R"(,"method":"tools/call","params":{"name":")" + name +
                        R"(","arguments":)" + args_json + "}}";
      auto resp = client.send_recv(req);
      const auto* r = resp.get("result");
      CHECK_MSG(r != nullptr && !r->get("isError")->as_bool(),
                "tool " + name + " failed: " + splm::json::dump(resp));
      return *splm::json::parse(r->get("content")->as_array()[0].get("text")->as_string());
    };

    // 1) Initial build -> rebuild_count == 1, overlay == 0/0/0
    auto init_s = call_ok(1, "sup_search", R"({"pattern":"old_symbol"})");
    CHECK(init_s.get("total_matches")->as_int() == 1);
    auto st1 = call_ok(2, "sup_index_status", R"({})");
    CHECK(st1.get("indexed")->as_bool() == true);
    CHECK(st1.get("stale")->as_bool() == false);
    CHECK_MSG(st1.get("rebuild_count")->as_int() == 1,
              "expected rebuild_count=1, got " + std::to_string(st1.get("rebuild_count")->as_int()));
    CHECK(st1.get("overlay_dirty_files")->as_int() == 0);
    CHECK(st1.get("overlay_created_files")->as_int() == 0);
    CHECK(st1.get("overlay_deleted_files")->as_int() == 0);

    // 2) Edit 1 nested file -> finds new symbol, stops returning old symbol,
    //    AND rebuild_count stays 1 with overlay_dirty_files == 1!
    write_text(ows / "src" / "sub" / "nested.cpp",
               "int brand_new_symbol = 42;\n"
               "int shared_sym = 10;\n");
    auto s_new = call_ok(3, "sup_search", R"({"pattern":"brand_new_symbol"})");
    CHECK_MSG(s_new.get("total_matches")->as_int() == 1, "overlay missed edited new symbol");
    auto s_old = call_ok(4, "sup_search", R"({"pattern":"old_symbol"})");
    CHECK_MSG(s_old.get("total_matches")->as_int() == 0, "overlay still returned tombstoned old symbol");
    auto st2 = call_ok(5, "sup_index_status", R"({})");
    CHECK(st2.get("stale")->as_bool() == false);
    CHECK_MSG(st2.get("rebuild_count")->as_int() == 1,
              "edit triggered unexpected full rebuild! rebuild_count=" +
                  std::to_string(st2.get("rebuild_count")->as_int()));
    CHECK_MSG(st2.get("overlay_dirty_files")->as_int() == 1,
              "expected overlay_dirty_files=1, got " +
                  std::to_string(st2.get("overlay_dirty_files")->as_int()));
    CHECK(st2.get("overlay_created_files")->as_int() == 0);
    CHECK(st2.get("overlay_deleted_files")->as_int() == 0);

    // 3) Create brand-new file inside a brand-new subdir -> sup_search AND sup_files see it
    //    immediately with rebuild_count == 1 and overlay_created_files == 1!
    write_text(ows / "fresh_pkg" / "deep" / "added.cpp",
               "int brand_new_dir_sym = 99;\n"
               "int shared_sym = 30;\n");
    auto s_add = call_ok(6, "sup_search", R"({"pattern":"brand_new_dir_sym"})");
    CHECK_MSG(s_add.get("total_matches")->as_int() == 1, "overlay missed file in new subdir");
    auto s_add_path = call_ok(7, "sup_search", R"({"pattern":"brand_new_dir_sym","path":"fresh_pkg","glob":"*.cpp"})");
    CHECK_MSG(s_add_path.get("total_matches")->as_int() == 1, "overlay path+glob filter missed new file");
    auto f_add = call_ok(8, "sup_files", R"({"path":"fresh_pkg"})");
    CHECK_MSG(f_add.get("total_files")->as_int() == 1, "sup_files missed file in new subdir");
    CHECK(f_add.get("files")->as_array()[0].as_string() == "fresh_pkg/deep/added.cpp");

    auto st3 = call_ok(9, "sup_index_status", R"({})");
    CHECK(st3.get("stale")->as_bool() == false);
    CHECK_MSG(st3.get("rebuild_count")->as_int() == 1,
              "create triggered unexpected full rebuild! rebuild_count=" +
                  std::to_string(st3.get("rebuild_count")->as_int()));
    CHECK(st3.get("overlay_dirty_files")->as_int() == 1);
    CHECK_MSG(st3.get("overlay_created_files")->as_int() == 1,
              "expected overlay_created_files=1, got " +
                  std::to_string(st3.get("overlay_created_files")->as_int()));
    CHECK(st3.get("overlay_deleted_files")->as_int() == 0);

    // 4) Delete an indexed file -> sup_search AND sup_files stop returning it immediately
    //    with rebuild_count == 1 and overlay_deleted_files == 1!
    fs::remove(ows / "src" / "deleteme.cpp");
    auto s_del = call_ok(10, "sup_search", R"({"pattern":"vanish_symbol"})");
    CHECK_MSG(s_del.get("total_matches")->as_int() == 0, "deleted file still matched in sup_search");
    // shared_sym should now match ONLY nested.cpp (1) + fresh_pkg/deep/added.cpp (1) = 2
    auto s_shared = call_ok(11, "sup_search", R"({"pattern":"shared_sym"})");
    CHECK_MSG(s_shared.get("total_matches")->as_int() == 2,
              "expected 2 shared_sym matches across dirty+created, got " +
                  std::to_string(s_shared.get("total_matches")->as_int()));
    auto f_del = call_ok(12, "sup_files", R"({})");
    CHECK_MSG(f_del.get("total_files")->as_int() == 3,
              "expected 3 live files after delete, got " +
                  std::to_string(f_del.get("total_files")->as_int()));
    bool found_deleted = false;
    for (const auto& fv : f_del.get("files")->as_array()) {
      if (fv.as_string() == "src/deleteme.cpp") found_deleted = true;
    }
    CHECK(!found_deleted);

    auto st4 = call_ok(13, "sup_index_status", R"({})");
    CHECK(st4.get("stale")->as_bool() == false);
    CHECK_MSG(st4.get("rebuild_count")->as_int() == 1,
              "delete triggered unexpected full rebuild! rebuild_count=" +
                  std::to_string(st4.get("rebuild_count")->as_int()));
    CHECK(st4.get("overlay_dirty_files")->as_int() == 1);
    CHECK(st4.get("overlay_created_files")->as_int() == 1);
    CHECK_MSG(st4.get("overlay_deleted_files")->as_int() == 1,
              "expected overlay_deleted_files=1, got " +
                  std::to_string(st4.get("overlay_deleted_files")->as_int()));

    // 5) Creating `.supignore` DOES trigger atomic full rebuild (rebuild_count == 2, overlay == 0/0/0)!
    // Ensure Linux ext4 coarse directory mtime tick (~4ms) advances past previous mutation in `ows`.
    std::this_thread::sleep_for(std::chrono::milliseconds(15));
    write_text(ows / ".supignore", "*.gen\n");
    auto s_ign = call_ok(14, "sup_search", R"({"pattern":"gen_symbol"})");
    CHECK_MSG(s_ign.get("total_matches")->as_int() == 0, ".supignore did not hide gen_symbol");
    auto st5 = call_ok(15, "sup_index_status", R"({})");
    CHECK(st5.get("stale")->as_bool() == false);
    CHECK_MSG(st5.get("rebuild_count")->as_int() == 2,
              "expected rebuild_count=2 after .supignore creation, got " +
                  std::to_string(st5.get("rebuild_count")->as_int()));
    CHECK(st5.get("overlay_dirty_files")->as_int() == 0);
    CHECK(st5.get("overlay_created_files")->as_int() == 0);
    CHECK(st5.get("overlay_deleted_files")->as_int() == 0);

    // 6) Explicit `rebuild: true` compacts overlay back to 0 and increments rebuild_count to 3!
    write_text(ows / "src" / "sub" / "nested.cpp",
               "int compacted_symbol = 7;\n"
               "int shared_sym = 10;\n");
    auto s_pre_compact = call_ok(16, "sup_search", R"({"pattern":"compacted_symbol"})");
    CHECK(s_pre_compact.get("total_matches")->as_int() == 1);
    auto st_pre = call_ok(17, "sup_index_status", R"({})");
    CHECK(st_pre.get("rebuild_count")->as_int() == 2);
    CHECK(st_pre.get("overlay_dirty_files")->as_int() == 1);

    auto st_compact = call_ok(18, "sup_index_status", R"({"rebuild":true})");
    CHECK(st_compact.get("stale")->as_bool() == false);
    CHECK_MSG(st_compact.get("rebuild_count")->as_int() == 3,
              "expected rebuild_count=3 after explicit rebuild, got " +
                  std::to_string(st_compact.get("rebuild_count")->as_int()));
    CHECK(st_compact.get("overlay_dirty_files")->as_int() == 0);
    CHECK(st_compact.get("overlay_created_files")->as_int() == 0);
    CHECK(st_compact.get("overlay_deleted_files")->as_int() == 0);
  }

  // 6b. Grouped-by-file JSON structure & cross-file pagination test
  {
    fs::path gws = tmp_root / "v030_grouped_ws";
    fs::create_directories(gws / ".git");
    write_text(gws / "a.cpp",
               "alpha_0\n"
               "grp_tok line2\n"
               "mid\n"
               "grp_tok line4\n"
               "grp_tok line5\n"
               "tail\n");
    write_text(gws / "b.cpp",
               "grp_tok b1\n"
               "grp_tok b2\n");

    LiveMcpClient client(sup_mcp_bin, gws.string());
    auto call_ok = [&](int id, const std::string& name, const std::string& args_json) {
      std::string req = R"({"jsonrpc":"2.0","id":)" + std::to_string(id) +
                        R"(,"method":"tools/call","params":{"name":")" + name +
                        R"(","arguments":)" + args_json + "}}";
      auto resp = client.send_recv(req);
      const auto* r = resp.get("result");
      CHECK_MSG(r != nullptr && !r->get("isError")->as_bool(),
                "tool " + name + " failed: " + splm::json::dump(resp));
      return *splm::json::parse(r->get("content")->as_array()[0].get("text")->as_string());
    };

    // Full unpaginated search: 2 files -> a.cpp (count=3, 3 sorted matches) + b.cpp (count=2, 2 sorted matches)
    auto full = call_ok(1, "sup_search", R"({"pattern":"grp_tok","context_lines":1})");
    CHECK(full.get("matches") == nullptr);
    CHECK(full.get("total_matches")->as_int() == 5);
    CHECK(full.get("total_files")->as_int() == 2);
    CHECK(full.get("returned_matches")->as_int() == 5);
    const auto& files = full.get("files")->as_array();
    CHECK(files.size() == 2);
    if (files.size() == 2) {
      CHECK(files[0].get("path")->as_string() == "a.cpp");
      CHECK(files[0].get("count")->as_int() == 3);
      const auto& am = files[0].get("matches")->as_array();
      CHECK(am.size() == 3);
      if (am.size() == 3) {
        CHECK(am[0].get("line")->as_int() == 2);
        CHECK(am[1].get("line")->as_int() == 4);
        CHECK(am[2].get("line")->as_int() == 5);
        CHECK(am[0].get("path") == nullptr);  // No redundant per-match path!
        CHECK(am[0].get("before") != nullptr);
        CHECK(am[0].get("after") != nullptr);
      }

      CHECK(files[1].get("path")->as_string() == "b.cpp");
      CHECK(files[1].get("count")->as_int() == 2);
      const auto& bm = files[1].get("matches")->as_array();
      CHECK(bm.size() == 2);
      if (bm.size() == 2) {
        CHECK(bm[0].get("line")->as_int() == 1);
        CHECK(bm[1].get("line")->as_int() == 2);
      }
    }

    // Paginate with max_results=2 across grouped files (pages: [a:2, a:4], [a:5, b:1], [b:2])
    auto pg1 = call_ok(2, "sup_search", R"({"pattern":"grp_tok","max_results":2,"offset":0})");
    CHECK(pg1.get("returned_matches")->as_int() == 2);
    CHECK(pg1.get("truncated")->as_bool() == true);
    CHECK(pg1.get("next_offset")->as_int() == 2);
    CHECK(pg1.get("files")->as_array().size() == 1);
    CHECK(pg1.get("files")->as_array()[0].get("path")->as_string() == "a.cpp");
    CHECK(pg1.get("files")->as_array()[0].get("count")->as_int() == 3);  // True file count preserved!
    CHECK(pg1.get("files")->as_array()[0].get("matches")->as_array().size() == 2);

    auto pg2 = call_ok(3, "sup_search", R"({"pattern":"grp_tok","max_results":2,"offset":2})");
    CHECK(pg2.get("returned_matches")->as_int() == 2);
    CHECK(pg2.get("next_offset")->as_int() == 4);
    CHECK(pg2.get("files")->as_array().size() == 2);
    CHECK(pg2.get("files")->as_array()[0].get("path")->as_string() == "a.cpp");
    CHECK(pg2.get("files")->as_array()[0].get("matches")->as_array()[0].get("line")->as_int() == 5);
    CHECK(pg2.get("files")->as_array()[1].get("path")->as_string() == "b.cpp");
    CHECK(pg2.get("files")->as_array()[1].get("matches")->as_array()[0].get("line")->as_int() == 1);

    auto pg3 = call_ok(4, "sup_search", R"({"pattern":"grp_tok","max_results":2,"offset":4})");
    CHECK(pg3.get("returned_matches")->as_int() == 1);
    CHECK(pg3.get("next_offset") == nullptr);
    CHECK(pg3.get("files")->as_array().size() == 1);
    CHECK(pg3.get("files")->as_array()[0].get("path")->as_string() == "b.cpp");
    CHECK(pg3.get("files")->as_array()[0].get("count")->as_int() == 2);
    CHECK(pg3.get("files")->as_array()[0].get("matches")->as_array()[0].get("line")->as_int() == 2);
  }
}

// ============================================================================
// 7. v0.3.0 Hardening Regressions (Astra 6.3 / Helium Adjudicated Fixes)
// ============================================================================
void test_v030_hardening_regressions(const fs::path& tmp_root,
                                     const std::string& sup_bin,
                                     const std::string& sup_mcp_bin) {
  using namespace splm::fast;
  auto json_str = [](const std::string& s) {
    return splm::json::dump(splm::json::Value(s));
  };

  // 7a. P0-1: Bare `sup-mcp` (no args) defaults to `single_root` sandbox on CWD and rejects outside workspaces
  {
    fs::path cwd_repo = tmp_root / "v030f_cwd_repo";
    fs::path outside_repo = tmp_root / "v030f_outside_repo";
    fs::create_directories(cwd_repo / ".git");
    fs::create_directories(outside_repo / ".git");
    write_text(cwd_repo / "inside.cpp", "inside_token\n");
    write_text(outside_repo / "outside.cpp", "outside_token\n");
    const std::string canon_cwd = normalize_canon_dir(cwd_repo.string());

    std::string rpc;
    rpc += R"({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"sup_index_status","arguments":{}}})" "\n";
    rpc += R"({"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"sup_search","arguments":{"pattern":"inside_token"}}})" "\n";
    rpc += R"({"jsonrpc":"2.0","id":3,"method":"tools/call","params":{"name":"sup_search","arguments":{"workspace":)" +
           json_str(outside_repo.string()) + R"(,"pattern":"outside_token"}}})" "\n";

    auto rm = run_proc(sup_mcp_bin, {}, rpc, cwd_repo.string());
    CHECK_MSG(rm.exit_code == 0, rm.stderr_str);
    std::istringstream iss(rm.stdout_str);
    std::vector<splm::json::Value> resps;
    for (std::string l; std::getline(iss, l); ) {
      if (!l.empty()) resps.push_back(*splm::json::parse(l));
    }
    CHECK(resps.size() == 3);
    if (resps.size() == 3) {
      auto st = *splm::json::parse(resps[0].get("result")->get("content")->as_array()[0].get("text")->as_string());
      CHECK_MSG(st.get("sandbox_mode")->as_string() == "single_root",
                "bare sup-mcp must default to single_root, got " + st.get("sandbox_mode")->as_string());
      CHECK(st.get("allowed_roots")->as_array().size() == 1);
      if (st.get("allowed_roots")->as_array().size() == 1) {
        CHECK(st.get("allowed_roots")->as_array()[0].as_string() == canon_cwd);
      }

      auto s_in = *splm::json::parse(resps[1].get("result")->get("content")->as_array()[0].get("text")->as_string());
      CHECK(s_in.get("total_matches")->as_int() == 1);
      // P1-7: Verify freshness_us, elapsed_us, total_us telemetry
      CHECK(s_in.get("freshness_us") != nullptr && s_in.get("freshness_us")->as_double() >= 0.0);
      CHECK(s_in.get("elapsed_us") != nullptr && s_in.get("elapsed_us")->as_double() >= 0.0);
      CHECK(s_in.get("total_us") != nullptr &&
            s_in.get("total_us")->as_double() >= s_in.get("elapsed_us")->as_double());

      // Outside workspace MUST be rejected in default bare mode!
      CHECK(resps[2].get("result")->get("isError")->as_bool() == true);
      CHECK(resps[2].get("result")->get("content")->as_array()[0].get("text")->as_string().find("escapes") != std::string::npos);
    }
  }

  // 7b. P1-15: deduplicate_paths & MCP deduplicate_resolved_paths on {"src", "src-old", "src/sub"}
  {
    fs::path dws = tmp_root / "v030f_dedup";
    fs::create_directories(dws / ".git");
    write_text(dws / "src" / "a.cpp", "dedup_tok\n");
    write_text(dws / "src" / "sub" / "b.cpp", "dedup_tok\n");
    write_text(dws / "src-old" / "c.cpp", "dedup_tok\n");

    auto deduped = deduplicate_paths({
        (dws / "src").string(),
        (dws / "src-old").string(),
        (dws / "src" / "sub").string(),
    });
    CHECK_MSG(deduped.size() == 2, "expected 2 deduped paths, got " + std::to_string(deduped.size()));
    if (deduped.size() == 2) {
      CHECK(deduped[0] == (dws / "src").string());
      CHECK(deduped[1] == (dws / "src-old").string());
    }

    auto rc_cli = run_proc(sup_bin, {"-c", "dedup_tok",
                                     (dws / "src").string(),
                                     (dws / "src-old").string(),
                                     (dws / "src" / "sub").string()});
    CHECK(rc_cli.exit_code == 0);
    CHECK_MSG(rc_cli.stdout_str == "3\n", "CLI dedup with src-old got: " + rc_cli.stdout_str);

    std::string rpc;
    rpc += R"({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"sup_search","arguments":{"pattern":"dedup_tok","paths":["src","src-old","src/sub"],"mode":"live"}}})" "\n";
    rpc += R"({"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"sup_search","arguments":{"pattern":"dedup_tok","paths":["src","src-old","src/sub"],"mode":"indexed"}}})" "\n";
    auto rm = run_proc(sup_mcp_bin, {dws.string()}, rpc);
    CHECK(rm.exit_code == 0);
    std::istringstream iss(rm.stdout_str);
    std::vector<splm::json::Value> resps;
    for (std::string l; std::getline(iss, l); ) {
      if (!l.empty()) resps.push_back(*splm::json::parse(l));
    }
    CHECK(resps.size() == 2);
    if (resps.size() == 2) {
      auto p0 = *splm::json::parse(resps[0].get("result")->get("content")->as_array()[0].get("text")->as_string());
      auto p1 = *splm::json::parse(resps[1].get("result")->get("content")->as_array()[0].get("text")->as_string());
      CHECK_MSG(p0.get("total_matches")->as_int() == 3, "MCP live dedup got: " + std::to_string(p0.get("total_matches")->as_int()));
      CHECK_MSG(p1.get("total_matches")->as_int() == 3, "MCP indexed dedup got: " + std::to_string(p1.get("total_matches")->as_int()));
    }
  }

  // 7c. P1-16: `--batch-count -m 1` across 3 matching files returns 3 (per-file cap, not per-worker!)
  {
    fs::path bws = tmp_root / "v030f_batch_m";
    write_text(bws / "f1.txt", "hit\nhit\nhit\n");
    write_text(bws / "f2.txt", "hit\nhit\n");
    write_text(bws / "f3.txt", "hit\nhit\nhit\nhit\n");

    auto r = run_proc(sup_bin, {"--batch-count", "-j1", "-m", "1", bws.string(), "hit"});
    CHECK_MSG(r.exit_code == 0, r.stderr_str);
    CHECK_MSG(r.stdout_str == "3\n", "--batch-count -m 1 got: " + r.stdout_str);
  }

  // 7d. P1-11: Single-file `-g` parity between default and `--explain`
  {
    fs::path sf = tmp_root / "v030f_single.cpp";
    write_text(sf, "match_single_tok\n");
    auto r1 = run_proc(sup_bin, {"-g", "*.md", "match_single_tok", sf.string()});
    auto r2 = run_proc(sup_bin, {"--explain", "-g", "*.md", "match_single_tok", sf.string()});
    CHECK_MSG(r1.exit_code == 1 && r1.stdout_str.empty(),
              "sup -g '*.md' file.cpp should return 0 matches, got rc=" + std::to_string(r1.exit_code));
    CHECK_MSG(r2.exit_code == 1 && r2.stdout_str.empty(),
              "sup --explain -g '*.md' file.cpp should return 0 matches, got rc=" + std::to_string(r2.exit_code));
  }

  // 7e. P1-10 & P1-12: Reject extra positional paths with -I (exit 2) & indexed directory globs (`-g 'src/**'`)
  {
    fs::path iws = tmp_root / "v030f_idx_glob";
    fs::create_directories(iws / ".git");
    write_text(iws / "src" / "a.cpp", "idx_glob_tok\n");
    write_text(iws / "src" / "nested" / "b.cpp", "idx_glob_tok\n");
    write_text(iws / "docs" / "c.md", "idx_glob_tok\n");
    fs::path idx = tmp_root / "v030f_idx_glob.idx";

    CHECK(run_proc(sup_bin, {"index", iws.string(), idx.string()}).exit_code == 0);

    // Extra positional path with -I -> exit 2
    auto r_extra = run_proc(sup_bin, {"-I", idx.string(), "idx_glob_tok", "extra_path"});
    CHECK_MSG(r_extra.exit_code == 2, "expected exit 2 for extra path with -I, got " + std::to_string(r_extra.exit_code));

    // Directory glob `src/**` works from repo root!
    auto r_glob = run_proc(sup_bin, {"-c", "-I", idx.string(), "-g", "src/**", "idx_glob_tok"}, "", iws.string());
    CHECK_MSG(r_glob.exit_code == 0, r_glob.stderr_str);
    CHECK_MSG(r_glob.stdout_str == "2\n", "sup -I -g 'src/**' from repo root got: " + r_glob.stdout_str);

    // Explicit --strip-root also works from any CWD!
    auto r_sr = run_proc(sup_bin, {"-c", "-I", idx.string(), "--strip-root", iws.string(), "-g", "src/**", "idx_glob_tok"});
    CHECK_MSG(r_sr.exit_code == 0, r_sr.stderr_str);
    CHECK_MSG(r_sr.stdout_str == "2\n", "sup -I --strip-root -g 'src/**' got: " + r_sr.stdout_str);
  }

  // 7f. P0-4: 65 MiB non-ignored binary file does NOT abort snapshot indexing;
  //           65 MiB non-binary text file cleanly falls back to mode_used="live" with fallback_reason in mode="auto"!
  {
    fs::path bws = tmp_root / "v030f_big_files";
    fs::create_directories(bws / ".git");
    write_text(bws / "small.cpp", "find_around_big_file\n");

    // Create 65 MiB sparse binary file (leading NUL bytes) via ftruncate
    const fs::path big_bin = bws / "weights.bin";
    {
      int fd = ::open(big_bin.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
      CHECK(fd >= 0);
      if (fd >= 0) {
        CHECK(::ftruncate(fd, static_cast<off_t>(65ULL * 1024ULL * 1024ULL)) == 0);
        ::close(fd);
      }
    }

    {
      std::string rpc = R"({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"sup_search","arguments":{"pattern":"find_around_big_file"}}})" "\n";
      auto rm = run_proc(sup_mcp_bin, {bws.string()}, rpc);
      CHECK_MSG(rm.exit_code == 0, rm.stderr_str);
      auto resp = *splm::json::parse(rm.stdout_str);
      CHECK(!resp.get("result")->get("isError")->as_bool());
      auto payload = *splm::json::parse(resp.get("result")->get("content")->as_array()[0].get("text")->as_string());
      CHECK_MSG(payload.get("mode_used")->as_string() == "indexed",
                "65 MiB binary should be skipped, keeping mode_used=indexed; got " + payload.get("mode_used")->as_string());
      CHECK(payload.get("total_matches")->as_int() == 1);
    }

    // Now remove binary and create a 65 MiB non-binary text file -> mode="auto" must fall back to "live"!
    fs::remove(big_bin);
    const fs::path big_txt = bws / "huge_log.txt";
    {
      std::ofstream ofs(big_txt, std::ios::binary | std::ios::trunc);
      std::string chunk(1024 * 1024, 'a');
      chunk.back() = '\n';
      for (int mb = 0; mb < 65; ++mb) {
        ofs.write(chunk.data(), static_cast<std::streamsize>(chunk.size()));
      }
    }

    {
      std::string rpc;
      rpc += R"({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"sup_search","arguments":{"pattern":"find_around_big_file","mode":"auto"}}})" "\n";
      rpc += R"({"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"sup_search","arguments":{"pattern":"find_around_big_file","mode":"indexed"}}})" "\n";
      auto rm = run_proc(sup_mcp_bin, {bws.string()}, rpc);
      CHECK_MSG(rm.exit_code == 0, rm.stderr_str);
      std::istringstream iss(rm.stdout_str);
      std::vector<splm::json::Value> resps;
      for (std::string l; std::getline(iss, l); ) {
        if (!l.empty()) resps.push_back(*splm::json::parse(l));
      }
      CHECK(resps.size() == 2);
      if (resps.size() == 2) {
        CHECK(!resps[0].get("result")->get("isError")->as_bool());
        auto p0 = *splm::json::parse(resps[0].get("result")->get("content")->as_array()[0].get("text")->as_string());
        CHECK_MSG(p0.get("mode_used")->as_string() == "live",
                  "mode=auto should fall back to live on >64 MiB text file, got " + p0.get("mode_used")->as_string());
        CHECK(p0.get("fallback_reason") != nullptr && !p0.get("fallback_reason")->as_string().empty());
        CHECK(p0.get("total_matches")->as_int() == 1);

        // Explicit mode="indexed" still surfaces the error
        CHECK(resps[1].get("result")->get("isError")->as_bool() == true);
      }
    }
    fs::remove(big_txt);
  }

  // 7g. P1-13: Newly created previously-absent ~/.gitconfig + core.excludesFile triggers rebuild
  {
    fs::path ghome = tmp_root / "v030f_absent_home";
    fs::path gxdg = tmp_root / "v030f_absent_xdg";
    fs::path grepo = tmp_root / "v030f_absent_repo";
    fs::create_directories(ghome);
    fs::create_directories(grepo / ".git");
    write_text(grepo / "keep.cpp", "absent_cfg_tok\n");
    write_text(grepo / "secret.later", "absent_cfg_tok\n");

    LiveMcpClient client(sup_mcp_bin, {grepo.string()},
                         {{"HOME", ghome.string()}, {"XDG_CONFIG_HOME", gxdg.string()}});
    auto call_ok = [&](int id, const std::string& name, const std::string& args_json) {
      std::string req = R"({"jsonrpc":"2.0","id":)" + std::to_string(id) +
                        R"(,"method":"tools/call","params":{"name":")" + name +
                        R"(","arguments":)" + args_json + "}}";
      auto resp = client.send_recv(req);
      const auto* r = resp.get("result");
      CHECK(r != nullptr && !r->get("isError")->as_bool());
      return *splm::json::parse(r->get("content")->as_array()[0].get("text")->as_string());
    };

    // Initially neither ~/.gitconfig nor $XDG_CONFIG_HOME/git exists -> both files match
    auto s1 = call_ok(1, "sup_search", R"({"pattern":"absent_cfg_tok"})");
    CHECK_MSG(s1.get("total_matches")->as_int() == 2,
              "expected 2 matches before ~/.gitconfig created, got " + std::to_string(s1.get("total_matches")->as_int()));

    // Now create previously-absent ~/.gitconfig pointing to ~/my_global_excludes
    write_text(ghome / "my_global_excludes", "*.later\n");
    write_text(ghome / ".gitconfig", "[core]\n  excludesFile = ~/my_global_excludes\n");

    auto s2 = call_ok(2, "sup_search", R"({"pattern":"absent_cfg_tok"})");
    CHECK_MSG(s2.get("total_matches")->as_int() == 1,
              "creating previously-absent ~/.gitconfig did not trigger rebuild!");
    auto st2 = call_ok(3, "sup_index_status", R"({})");
    CHECK(st2.get("rebuild_count")->as_int() == 2);
  }

  // 7h. P1-9 & Helium P2 #4:
  //     - sup_files invalid args, sup_files include_ignored=true, and invalid regex in sup_search
  //       targeting Repo B do NOT evict warm cached Repo A under --max-workspaces 1!
  //     - Exact line_truncated check: literal "..." at length == max_line_chars is NOT flagged as truncated!
  {
    fs::path rA = tmp_root / "v030f_lru_A";
    fs::path rB = tmp_root / "v030f_lru_B";
    fs::create_directories(rA / ".git");
    fs::create_directories(rB / ".git");
    // Exact 40-char line ending with "..." (matching default min max_line_chars=40)
    const std::string exact_40_dots = "literal_dots_tok_" + std::string(20, 'x') + "...";
    CHECK(exact_40_dots.size() == 40);
    write_text(rA / "a.cpp", exact_40_dots + "\n");
    write_text(rB / "b.cpp", "repo_b_tok\n");
    const std::string canonA = normalize_canon_dir(rA.string());

    LiveMcpClient client(sup_mcp_bin, {"--allow-any", "--max-workspaces", "1", rA.string()});
    auto send_call = [&](int id, const std::string& name, const std::string& args_json) {
      std::string req = R"({"jsonrpc":"2.0","id":)" + std::to_string(id) +
                        R"(,"method":"tools/call","params":{"name":")" + name +
                        R"(","arguments":)" + args_json + "}}";
      return client.send_recv(req);
    };

    // 1. Warm Repo A + check exact 40-char line ending in "..." is NOT reported as truncated_by max_line_chars!
    auto r1 = send_call(1, "sup_search",
                        R"({"workspace":)" + json_str(rA.string()) + R"(,"pattern":"literal_dots_tok","max_line_chars":40})");
    CHECK(!r1.get("result")->get("isError")->as_bool());
    auto p1 = *splm::json::parse(r1.get("result")->get("content")->as_array()[0].get("text")->as_string());
    CHECK(p1.get("total_matches")->as_int() == 1);
    CHECK_MSG(p1.get("truncated")->as_bool() == false,
              "exact 40-char line ending in '...' falsely marked truncated!");
    CHECK(p1.get("truncated_by")->as_array().empty());

    // 2. Invalid sup_files args targeting Repo B -> must fail BEFORE touching LRU!
    auto r2 = send_call(2, "sup_files",
                        R"({"workspace":)" + json_str(rB.string()) + R"(,"max_files":999999})");
    CHECK(r2.get("result")->get("isError")->as_bool() == true);

    // 3. sup_files with include_ignored=true targeting Repo B -> must NOT evict Repo A!
    auto r3 = send_call(3, "sup_files",
                        R"({"workspace":)" + json_str(rB.string()) + R"(,"include_ignored":true})");
    CHECK(!r3.get("result")->get("isError")->as_bool());

    // 4. Invalid regex in sup_search targeting Repo B -> must fail BEFORE touching LRU!
    auto r4 = send_call(4, "sup_search",
                        R"({"workspace":)" + json_str(rB.string()) + R"(,"pattern":"[unclosed","regex":true})");
    CHECK(r4.get("result")->get("isError")->as_bool() == true);

    // 5. Verify Repo A is STILL the warm cached workspace!
    auto r5 = send_call(5, "sup_index_status", R"({"workspace":)" + json_str(rA.string()) + "}");
    CHECK(!r5.get("result")->get("isError")->as_bool());
    auto st5 = *splm::json::parse(r5.get("result")->get("content")->as_array()[0].get("text")->as_string());
    CHECK(st5.get("indexed")->as_bool() == true);
    CHECK(st5.get("cached_workspaces")->as_array().size() == 1);
    CHECK_MSG(st5.get("cached_workspaces")->as_array()[0].get("workspace_root")->as_string() == canonA,
              "invalid sup_files / include_ignored / bad regex evicted warm Repo A!");

    // 6. Verify sup_search_batch reports freshness_us & elapsed_us
    auto r6 = send_call(6, "sup_search_batch",
                        R"({"workspace":)" + json_str(rA.string()) + R"(,"queries":[{"pattern":"literal_dots_tok"}]})");
    CHECK(!r6.get("result")->get("isError")->as_bool());
    auto p6 = *splm::json::parse(r6.get("result")->get("content")->as_array()[0].get("text")->as_string());
    CHECK(p6.get("freshness_us") != nullptr && p6.get("freshness_us")->as_double() >= 0.0);
    CHECK(p6.get("elapsed_us") != nullptr && p6.get("elapsed_us")->as_double() >= 0.0);
  }
}

// ============================================================================
// 8. Opt-in Privacy-First Telemetry (CLI + sup-mcp + Loopback HTTP Collector)
// ============================================================================
class LoopbackTelemetryServer {
 public:
  LoopbackTelemetryServer() {
    listen_fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd_ < 0) throw std::runtime_error("socket() failed");
    int opt = 1;
    ::setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    if (::bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
      ::close(listen_fd_);
      throw std::runtime_error("bind() failed");
    }
    socklen_t len = sizeof(addr);
    if (::getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
      ::close(listen_fd_);
      throw std::runtime_error("getsockname() failed");
    }
    port_ = ntohs(addr.sin_port);
    if (::listen(listen_fd_, 16) != 0) {
      ::close(listen_fd_);
      throw std::runtime_error("listen() failed");
    }

    worker_ = std::thread([this]() { serve_loop(); });
  }

  ~LoopbackTelemetryServer() {
    stop_.store(true);
    if (listen_fd_ >= 0) {
      ::shutdown(listen_fd_, SHUT_RDWR);
      ::close(listen_fd_);
      listen_fd_ = -1;
    }
    if (worker_.joinable()) worker_.join();
  }

  std::string url() const {
    return "http://127.0.0.1:" + std::to_string(port_) + "/v1/ping";
  }

  size_t count() {
    std::lock_guard<std::mutex> lk(mu_);
    return payloads_.size();
  }

  bool wait_for_count(size_t target, int timeout_ms = 2500) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
      if (count() >= target) return true;
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return count() >= target;
  }

  std::vector<std::string> payloads() {
    std::lock_guard<std::mutex> lk(mu_);
    return payloads_;
  }

 private:
  void serve_loop() {
    while (!stop_.load()) {
      sockaddr_in peer{};
      socklen_t plen = sizeof(peer);
      int cfd = ::accept(listen_fd_, reinterpret_cast<sockaddr*>(&peer), &plen);
      if (cfd < 0) {
        if (stop_.load()) break;
        if (errno == EINTR) continue;
        break;
      }

      timeval tv{};
      tv.tv_sec = 1;
      ::setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

      std::string req;
      char buf[2048];
      size_t header_end = std::string::npos;
      size_t content_length = 0;
      for (;;) {
        ssize_t n = ::recv(cfd, buf, sizeof(buf), 0);
        if (n <= 0) break;
        req.append(buf, static_cast<size_t>(n));
        if (header_end == std::string::npos) {
          header_end = req.find("\r\n\r\n");
          if (header_end != std::string::npos) {
            std::string hdrs = req.substr(0, header_end);
            for (char& c : hdrs) {
              if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
            }
            const size_t cl = hdrs.find("content-length:");
            if (cl != std::string::npos) {
              content_length = static_cast<size_t>(std::strtoull(hdrs.c_str() + cl + 15, nullptr, 10));
            }
          }
        }
        if (header_end != std::string::npos && req.size() >= header_end + 4 + content_length) {
          break;
        }
      }

      if (header_end != std::string::npos) {
        std::string body = req.substr(header_end + 4, content_length);
        std::lock_guard<std::mutex> lk(mu_);
        payloads_.push_back(std::move(body));
      }

      static constexpr const char kResp[] =
          "HTTP/1.1 202 Accepted\r\nContent-Type: application/json\r\nContent-Length: 11\r\nConnection: close\r\n\r\n{\"ok\":true}";
      (void)::send(cfd, kResp, sizeof(kResp) - 1, 0);
      ::close(cfd);
    }
  }

  int listen_fd_ = -1;
  uint16_t port_ = 0;
  std::atomic<bool> stop_{false};
  std::mutex mu_;
  std::vector<std::string> payloads_;
  std::thread worker_;
};

void test_opt_in_telemetry(const fs::path& tmp_root,
                           const std::string& sup_bin,
                           const std::string& sup_mcp_bin) {
  fs::path tdir = tmp_root / "telemetry_cfg";
  fs::path repo = tmp_root / "telemetry_repo";
  fs::create_directories(repo / ".git");
  write_text(repo / "secret_project_file.cpp", "const char* secret_query_token = \"ok\";\n");

  LoopbackTelemetryServer srv;
  const std::vector<std::pair<std::string, std::string>> base_env = {
      {"SUP_TELEMETRY_DIR", tdir.string()},
      {"SUP_TELEMETRY_ENDPOINT", srv.url()},
      {"DO_NOT_TRACK", ""},
      {"CI", ""},
      {"SUP_TELEMETRY", ""},
  };

  // 8a. Default off: zero config files created and zero network pings sent
  {
    auto st = run_proc(sup_bin, {"telemetry", "status"}, "", "", base_env);
    CHECK_MSG(st.exit_code == 0, "sup telemetry status failed: " + st.stderr_str);
    CHECK(st.stdout_str.find("telemetry: off (default (opt-in))") != std::string::npos);
    CHECK(!fs::exists(tdir / "telemetry.json"));

    auto s = run_proc(sup_bin, {"-c", "secret_query_token", repo.string()}, "", "", base_env);
    CHECK(s.exit_code == 0);
    CHECK(s.stdout_str == "1\n");
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    CHECK_MSG(srv.count() == 0, "default-off telemetry sent unexpected ping!");
    CHECK_MSG(!fs::exists(tdir / "telemetry.json"), "default-off search created telemetry.json!");
  }

  // 8b. Opt-in via `sup telemetry on` -> creates 0600 config with UUIDv4, sends 1 anonymous ping,
  //     and throttles subsequent runs within 24h.
  std::string install_id;
  {
    auto on_res = run_proc(sup_bin, {"telemetry", "on"}, "", "", base_env);
    CHECK_MSG(on_res.exit_code == 0, "sup telemetry on failed: " + on_res.stderr_str);
    CHECK(fs::exists(tdir / "telemetry.json"));

    struct stat st_cfg {};
    CHECK(::stat((tdir / "telemetry.json").c_str(), &st_cfg) == 0);
    CHECK_MSG((st_cfg.st_mode & 0777) == 0600, "telemetry.json should be mode 0600");

    std::ifstream ifs(tdir / "telemetry.json");
    std::string cfg_raw((std::istreambuf_iterator<char>(ifs)), {});
    auto cfg = splm::json::parse(cfg_raw);
    CHECK(cfg.has_value() && cfg->is_object());
    CHECK(cfg->get("enabled")->as_bool() == true);
    install_id = cfg->get("install_id")->as_string();
    CHECK(install_id.size() == 36);

    auto s1 = run_proc(sup_bin, {"-c", "secret_query_token", repo.string()}, "", "", base_env);
    CHECK(s1.exit_code == 0);
    CHECK_MSG(srv.wait_for_count(1), "expected 1 telemetry ping after opting in");

    auto payloads = srv.payloads();
    CHECK(payloads.size() == 1);
    const std::string& body = payloads[0];
    // Privacy invariant: never leak query text or file/repo paths
    CHECK(body.find("secret_query_token") == std::string::npos);
    CHECK(body.find("secret_project_file") == std::string::npos);
    CHECK(body.find("telemetry_repo") == std::string::npos);

    auto p = splm::json::parse(body);
    CHECK(p.has_value() && p->is_object());
    CHECK(p->get("schema")->as_int() == 1);
    CHECK(p->get("install_id")->as_string() == install_id);
    CHECK(p->get("source")->as_string() == "cli");
    CHECK(!p->get("version")->as_string().empty());
    CHECK(!p->get("os")->as_string().empty());
    CHECK(!p->get("arch")->as_string().empty());

    // Second immediate run must be throttled (24h window) -> still exactly 1 ping!
    auto s2 = run_proc(sup_bin, {"-c", "secret_query_token", repo.string()}, "", "", base_env);
    CHECK(s2.exit_code == 0);
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    CHECK_MSG(srv.count() == 1, "expected 24h throttle to prevent duplicate ping");
  }

  // 8c. DO_NOT_TRACK=1 and CI=true override opted-in config
  {
    // Reset last_ping_epoch to 0 while keeping enabled=true
    write_text(tdir / "telemetry.json",
               "{\"enabled\":true,\"install_id\":\"" + install_id +
               "\",\"last_ping_epoch\":0,\"pending_mcp_calls\":{\"sup_search\":0,\"sup_search_batch\":0,\"sup_files\":0,\"sup_index_status\":0}}\n");

    auto dnt_env = base_env;
    dnt_env[2] = {"DO_NOT_TRACK", "1"};
    auto dnt_st = run_proc(sup_bin, {"telemetry", "status"}, "", "", dnt_env);
    CHECK(dnt_st.stdout_str.find("telemetry: off (disabled by DO_NOT_TRACK)") != std::string::npos);
    auto dnt_s = run_proc(sup_bin, {"-c", "secret_query_token", repo.string()}, "", "", dnt_env);
    CHECK(dnt_s.exit_code == 0);

    auto ci_env = base_env;
    ci_env[3] = {"CI", "true"};
    auto ci_s = run_proc(sup_bin, {"-c", "secret_query_token", repo.string()}, "", "", ci_env);
    CHECK(ci_s.exit_code == 0);

    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    CHECK_MSG(srv.count() == 1, "DO_NOT_TRACK=1 or CI=true leaked a telemetry ping!");
  }

  // 8d. sup-mcp accumulates daily per-tool counts while throttled, then ships totals on next daily ping
  {
    const int64_t recent_epoch = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    write_text(tdir / "telemetry.json",
               "{\"enabled\":true,\"install_id\":\"" + install_id +
               "\",\"last_ping_epoch\":" + std::to_string(recent_epoch) +
               ",\"pending_mcp_calls\":{\"sup_search\":0,\"sup_search_batch\":0,\"sup_files\":0,\"sup_index_status\":0}}\n");

    // Session 1 (throttled): run 1 sup_search, 1 sup_files, 1 sup_index_status -> flushed locally on EOF
    const std::string mcp_stdin_1 =
        R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2024-11-05","capabilities":{},"clientInfo":{"name":"t","version":"1"}}})" "\n"
        R"({"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"sup_search","arguments":{"pattern":"secret_query_token"}}})" "\n"
        R"({"jsonrpc":"2.0","id":3,"method":"tools/call","params":{"name":"sup_files","arguments":{}}})" "\n"
        R"({"jsonrpc":"2.0","id":4,"method":"tools/call","params":{"name":"sup_index_status","arguments":{}}})" "\n";
    auto m1 = run_proc(sup_mcp_bin, {repo.string()}, mcp_stdin_1, "", base_env);
    CHECK_MSG(m1.exit_code == 0, "sup-mcp telemetry session 1 failed: " + m1.stderr_str);
    CHECK(srv.count() == 1);

    std::ifstream ifs1(tdir / "telemetry.json");
    std::string raw1((std::istreambuf_iterator<char>(ifs1)), {});
    auto st1 = splm::json::parse(raw1);
    CHECK(st1.has_value());
    const auto* mc1 = st1->get("pending_mcp_calls");
    CHECK(mc1 != nullptr && mc1->is_object());
    CHECK(mc1->get("sup_search")->as_int() == 1);
    CHECK(mc1->get("sup_search_batch")->as_int() == 0);
    CHECK(mc1->get("sup_files")->as_int() == 1);
    CHECK(mc1->get("sup_index_status")->as_int() == 1);
    CHECK(raw1.find("secret_query_token") == std::string::npos);

    // Session 2 (past 24h): reset last_ping_epoch to 0, run 1 sup_search_batch -> ships accumulated totals!
    write_text(tdir / "telemetry.json",
               "{\"enabled\":true,\"install_id\":\"" + install_id +
               "\",\"last_ping_epoch\":0,\"pending_mcp_calls\":{\"sup_search\":1,\"sup_search_batch\":0,\"sup_files\":1,\"sup_index_status\":1}}\n");
    const std::string mcp_stdin_2 =
        R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2024-11-05","capabilities":{},"clientInfo":{"name":"t","version":"1"}}})" "\n"
        R"({"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"sup_search_batch","arguments":{"queries":[{"pattern":"secret_query_token"}]}}})" "\n";
    auto m2 = run_proc(sup_mcp_bin, {repo.string()}, mcp_stdin_2, "", base_env);
    CHECK_MSG(m2.exit_code == 0, "sup-mcp telemetry session 2 failed: " + m2.stderr_str);
    CHECK_MSG(srv.wait_for_count(2), "expected sup-mcp daily ping with accumulated tool counts");

    auto payloads = srv.payloads();
    CHECK(payloads.size() == 2);
    CHECK(payloads[1].find("secret_query_token") == std::string::npos);
    auto p2 = splm::json::parse(payloads[1]);
    CHECK(p2.has_value() && p2->is_object());
    CHECK(p2->get("source")->as_string() == "mcp");
    const auto* mc2 = p2->get("mcp_calls");
    CHECK(mc2 != nullptr && mc2->is_object());
    CHECK(mc2->get("sup_search")->as_int() == 1);
    CHECK(mc2->get("sup_files")->as_int() == 1);
    CHECK(mc2->get("sup_index_status")->as_int() == 1);
  }

  // 8e. `sup telemetry off` and `sup telemetry reset`
  {
    auto off_res = run_proc(sup_bin, {"telemetry", "off"}, "", "", base_env);
    CHECK(off_res.exit_code == 0);
    auto st_off = run_proc(sup_bin, {"telemetry", "status"}, "", "", base_env);
    CHECK(st_off.stdout_str.find("telemetry: off (default (opt-in))") != std::string::npos);

    auto rst_res = run_proc(sup_bin, {"telemetry", "reset"}, "", "", base_env);
    CHECK(rst_res.exit_code == 0);
    CHECK(!fs::exists(tdir / "telemetry.json"));
  }
}

// ============================================================================
// 9. Multi-Agent Field Feedback Fixes (MCP cwd alias, CLI regex-default + -F,
//    --files "" guard, and -n / -F documentation in --help)
// ============================================================================
void test_agent_feedback_fixes(const fs::path& tmp_root,
                               const std::string& sup_bin,
                               const std::string& sup_mcp_bin) {
  fs::path wt_parent = tmp_root / "fb_parent_wt";
  fs::path wt_child = tmp_root / "fb_child_wt";
  fs::create_directories(wt_parent / ".git");
  fs::create_directories(wt_child / ".git");
  write_text(wt_parent / "parent.cpp",
             "int parent_only_sym = 1;\n"
             "int literal_pipe = 0; // alpha_tok|beta_tok\n");
  write_text(wt_child / "child.cpp",
             "int child_worktree_sym = 2;\n"
             "int alpha_tok = 10;\n"
             "int beta_tok = 20;\n");

  // 9a. MCP `cwd` alias across sup_search_batch (top-level & per-query), sup_search, sup_files, sup_index_status
  {
    auto json_str = [](const std::string& s) { return splm::json::dump(splm::json::Value(s)); };
    LiveMcpClient client(sup_mcp_bin, {"--allow-any", wt_parent.string()});
    auto send_call = [&](int id, const std::string& name, const std::string& args_json) {
      std::string req = R"({"jsonrpc":"2.0","id":)" + std::to_string(id) +
                        R"(,"method":"tools/call","params":{"name":")" + name +
                        R"(","arguments":)" + args_json + "}}";
      return client.send_recv(req);
    };
    const std::string canon_child = splm::fast::normalize_canon_dir(wt_child.string());

    // Top-level cwd in sup_search_batch must target wt_child, NOT wt_parent!
    auto r1 = send_call(1, "sup_search_batch",
                        R"({"cwd":)" + json_str(wt_child.string()) +
                        R"(,"queries":[{"pattern":"child_worktree_sym"},{"pattern":"parent_only_sym"}]})");
    CHECK(!r1.get("result")->get("isError")->as_bool());
    auto p1 = *splm::json::parse(r1.get("result")->get("content")->as_array()[0].get("text")->as_string());
    const auto& res1 = p1.get("results")->as_array();
    CHECK_MSG(res1[0].get("workspace")->as_string() == canon_child, "sup_search_batch ignored top-level cwd!");
    CHECK_MSG(res1[0].get("total_matches")->as_int() == 1, "expected child_worktree_sym match in cwd worktree");
    CHECK_MSG(res1[1].get("total_matches")->as_int() == 0, "parent_only_sym should not match in child worktree");

    // Per-query cwd override inside sup_search_batch
    auto r2 = send_call(2, "sup_search_batch",
                        R"({"queries":[{"pattern":"parent_only_sym"},{"cwd":)" + json_str(wt_child.string()) +
                        R"(,"pattern":"child_worktree_sym"}]})");
    CHECK(!r2.get("result")->get("isError")->as_bool());
    auto p2 = *splm::json::parse(r2.get("result")->get("content")->as_array()[0].get("text")->as_string());
    CHECK(p2.get("results")->as_array()[0].get("total_matches")->as_int() == 1);
    CHECK(p2.get("results")->as_array()[1].get("total_matches")->as_int() == 1);
    CHECK(p2.get("results")->as_array()[1].get("workspace")->as_string() == canon_child);

    // cwd on sup_search, sup_files, and sup_index_status + regex-like 0-hit hint
    auto r3 = send_call(3, "sup_search",
                        R"({"cwd":)" + json_str(wt_child.string()) + R"(,"pattern":"alpha_tok|beta_tok"})");
    CHECK(!r3.get("result")->get("isError")->as_bool());
    auto p3 = *splm::json::parse(r3.get("result")->get("content")->as_array()[0].get("text")->as_string());
    CHECK(p3.get("workspace")->as_string() == canon_child);
    CHECK(p3.get("total_matches")->as_int() == 0);
    CHECK_MSG(p3.get("hint") != nullptr && p3.get("hint")->as_string().find("regex=true") != std::string::npos,
              "expected regex=true hint on 0-hit literal regex-like MCP search");

    auto r4 = send_call(4, "sup_files", R"({"cwd":)" + json_str(wt_child.string()) + "}");
    CHECK(!r4.get("result")->get("isError")->as_bool());
    auto p4 = *splm::json::parse(r4.get("result")->get("content")->as_array()[0].get("text")->as_string());
    CHECK(p4.get("workspace")->as_string() == canon_child);
    CHECK(p4.get("total_files")->as_int() == 1);

    auto r5 = send_call(5, "sup_index_status", R"({"cwd":)" + json_str(wt_child.string()) + "}");
    CHECK(!r5.get("result")->get("isError")->as_bool());
    auto p5 = *splm::json::parse(r5.get("result")->get("content")->as_array()[0].get("text")->as_string());
    CHECK(p5.get("workspace")->as_string() == canon_child);

    // Conflicting workspace + cwd must fail loudly
    auto r6 = send_call(6, "sup_search",
                        R"({"workspace":)" + json_str(wt_parent.string()) +
                        R"(,"cwd":)" + json_str(wt_child.string()) + R"(,"pattern":"alpha_tok"})");
    CHECK(r6.get("result")->get("isError")->as_bool() == true);

    // Unknown parameter must fail loudly instead of silently being ignored
    auto r7 = send_call(7, "sup_search", R"({"root":)" + json_str(wt_child.string()) + R"(,"pattern":"alpha_tok"})");
    CHECK(r7.get("result")->get("isError")->as_bool() == true);
    CHECK(r7.get("result")->get("content")->as_array()[0].get("text")->as_string().find("Unknown parameter 'root'") != std::string::npos);

    // 9a-2. `query` alias for `pattern`, plain-string `queries[]`, `patterns` alias, and
    //       unindexed `sup_index_status` ready_to_search + hint (prevents false bail-out!)
    fs::path wt_cold = tmp_root / "fb_cold_wt";
    fs::create_directories(wt_cold / ".git");
    write_text(wt_cold / "cold.cpp", "int cold_alpha = 1;\nint cold_beta = 2;\n");

    // Uncached sup_index_status MUST report ready_to_search=true, auto_indexes_on_first_search=true, and hint
    auto r_cold_st = send_call(8, "sup_index_status", R"({"cwd":)" + json_str(wt_cold.string()) + "}");
    CHECK(!r_cold_st.get("result")->get("isError")->as_bool());
    auto p_cold_st = *splm::json::parse(r_cold_st.get("result")->get("content")->as_array()[0].get("text")->as_string());
    CHECK(p_cold_st.get("indexed")->as_bool() == false);
    CHECK_MSG(p_cold_st.get("ready_to_search")->as_bool() == true, "expected ready_to_search=true when unindexed");
    CHECK(p_cold_st.get("auto_indexes_on_first_search")->as_bool() == true);
    CHECK(p_cold_st.get("status")->as_string() == "ready_will_auto_index");
    CHECK(p_cold_st.get("hint") != nullptr &&
          p_cold_st.get("hint")->as_string().find("Ready to search now") != std::string::npos);

    // sup_search with `query` alias instead of `pattern`
    auto r_qry = send_call(9, "sup_search",
                           R"({"cwd":)" + json_str(wt_cold.string()) + R"(,"query":"cold_alpha"})");
    CHECK_MSG(!r_qry.get("result")->get("isError")->as_bool(), "sup_search rejected 'query' alias!");
    auto p_qry = *splm::json::parse(r_qry.get("result")->get("content")->as_array()[0].get("text")->as_string());
    CHECK(p_qry.get("total_matches")->as_int() == 1);

    // Conflicting `pattern` + `query` fails loudly
    auto r_qconf = send_call(10, "sup_search",
                             R"({"cwd":)" + json_str(wt_cold.string()) + R"(,"pattern":"cold_alpha","query":"cold_beta"})");
    CHECK(r_qconf.get("result")->get("isError")->as_bool() == true);

    // sup_search_batch with `query` alias objects + plain string elements
    auto r_bstr = send_call(11, "sup_search_batch",
                            R"({"cwd":)" + json_str(wt_cold.string()) +
                            R"(,"queries":["cold_alpha",{"query":"cold_beta"}]})");
    CHECK_MSG(!r_bstr.get("result")->get("isError")->as_bool(), "sup_search_batch rejected string/query entries!");
    auto p_bstr = *splm::json::parse(r_bstr.get("result")->get("content")->as_array()[0].get("text")->as_string());
    CHECK(p_bstr.get("query_count")->as_int() == 2);
    CHECK(p_bstr.get("results")->as_array()[0].get("total_matches")->as_int() == 1);
    CHECK(p_bstr.get("results")->as_array()[1].get("total_matches")->as_int() == 1);

    // sup_search_batch with `patterns` alias
    auto r_bpats = send_call(12, "sup_search_batch",
                             R"({"cwd":)" + json_str(wt_cold.string()) +
                             R"(,"patterns":["cold_alpha","cold_beta"]})");
    CHECK_MSG(!r_bpats.get("result")->get("isError")->as_bool(), "sup_search_batch rejected 'patterns' alias!");
    auto p_bpats = *splm::json::parse(r_bpats.get("result")->get("content")->as_array()[0].get("text")->as_string());
    CHECK(p_bpats.get("query_count")->as_int() == 2);
    CHECK(p_bpats.get("results")->as_array()[0].get("total_matches")->as_int() == 1);
    CHECK(p_bpats.get("results")->as_array()[1].get("total_matches")->as_int() == 1);

    // Indexed status now reports ready_indexed
    auto r_warm_st = send_call(13, "sup_index_status", R"({"cwd":)" + json_str(wt_cold.string()) + "}");
    auto p_warm_st = *splm::json::parse(r_warm_st.get("result")->get("content")->as_array()[0].get("text")->as_string());
    CHECK(p_warm_st.get("indexed")->as_bool() == true);
    CHECK(p_warm_st.get("ready_to_search")->as_bool() == true);
    CHECK(p_warm_st.get("status")->as_string() == "ready_indexed");
  }

  // 9b. CLI regex-by-default ("alpha_tok|beta_tok" works without -E), -F literal mode, and auto-regex -F tip
  {
    auto r_alt = run_proc(sup_bin, {"-n", "-c", "alpha_tok|beta_tok", wt_child.string()});
    CHECK_MSG(r_alt.exit_code == 0, "expected regex alternation to work by default without -E");
    CHECK_MSG(r_alt.stdout_str == "2\n", "expected 2 matches for alpha_tok|beta_tok, got: " + r_alt.stdout_str);

    auto r_lit_child = run_proc(sup_bin, {"-F", "-c", "alpha_tok|beta_tok", wt_child.string()});
    CHECK(r_lit_child.exit_code == 1);
    CHECK(r_lit_child.stdout_str == "0\n");

    auto r_lit_parent = run_proc(sup_bin, {"-F", "-c", "alpha_tok|beta_tok", wt_parent.string()});
    CHECK(r_lit_parent.exit_code == 0);
    CHECK(r_lit_parent.stdout_str == "1\n");

    auto r_bad_rx = run_proc(sup_bin, {"unclosed(", wt_child.string()});
    CHECK(r_bad_rx.exit_code == 2);
    CHECK(r_bad_rx.stderr_str.find("-F") != std::string::npos);
  }

  // 9c. `sup --files ""` and `sup ""` return immediate actionable exit 2 (never hang)
  {
    auto r_fe = run_proc(sup_bin, {"--files", ""});
    CHECK(r_fe.exit_code == 2);
    CHECK(r_fe.stderr_str.find("--files takes") != std::string::npos);

    auto r_fg = run_proc(sup_bin, {"--files", "*.cpp"});
    CHECK(r_fg.exit_code == 2);
    CHECK(r_fg.stderr_str.find("-g") != std::string::npos);

    auto r_ep = run_proc(sup_bin, {"", wt_child.string()});
    CHECK(r_ep.exit_code == 2);
    CHECK(r_ep.stderr_str.find("empty search pattern") != std::string::npos);
  }

  // 9d. `sup --help` documents `-n, --line-number`, `-F, --fixed-strings`, `-S`, `-t`, and `-.`
  {
    auto rh = run_proc(sup_bin, {"--help"});
    CHECK(rh.exit_code == 0);
    CHECK(rh.stderr_str.find("-n, --line-number") != std::string::npos);
    CHECK(rh.stderr_str.find("-F, --fixed-strings") != std::string::npos);
    CHECK(rh.stderr_str.find("-S, --smart-case") != std::string::npos);
    CHECK(rh.stderr_str.find("-t, --type") != std::string::npos);
    CHECK(rh.stderr_str.find("-., --hidden") != std::string::npos);
  }
}

void test_v040_features(const fs::path& tmp_root,
                        const std::string& sup_bin,
                        const std::string& mcp_bin) {
  std::printf("[test] v0.4.0 features (readOnlyHint, output_mode, type, hidden, batch defaults, Unicode/regex)...\n");

  const fs::path repo = tmp_root / "v040_repo";
  fs::create_directories(repo);
  write_text(repo / ".gitignore", "*.log\n!.env.example\n");
  write_text(repo / ".env.example", "VISIBLE_DOTFILE_TOKEN=1\n");
  write_text(repo / ".hidden_secret", "HIDDEN_ONLY_TOKEN=1\n");
  write_text(repo / "ignored.log", "HIDDEN_ONLY_TOKEN=ignored\n");
  write_text(repo / "src" / "app.ts",
             "export const SharedToken = 'ts_hit';\n"
             "export const AlphaSym = 'a';\n"
             "export const BetaSym = 'b';\n"
             "export const CafeLabel = 'CAFÉ_ORDER_42';\n");
  write_text(repo / "src" / "worker.py",
             "SharedToken = 'py_hit'\n"
             "AlphaSym = 'py_a'\n"
             "CamelCaseOnly = 1\n");
  write_text(repo / "src" / "core.cpp",
             "// SharedToken in cpp\n"
             "int value = 12345;\n");

  // 1. CLI: -t / --type, -S / --smart-case, -. / --hidden, negated hidden gitignore, Unicode/regex
  {
    auto r_ts = run_proc(sup_bin, {"-t", "ts", "-c", "SharedToken", repo.string()});
    CHECK(r_ts.exit_code == 0);
    CHECK_MSG(r_ts.stdout_str == "1\n", "expected 1 ts match, got: " + r_ts.stdout_str);

    auto r_bad_t = run_proc(sup_bin, {"--type=nonexistent_lang", "SharedToken", repo.string()});
    CHECK(r_bad_t.exit_code == 2);

    // -S smart-case: lowercase matches CamelCaseOnly, mixed case is case-sensitive
    auto r_sc_lo = run_proc(sup_bin, {"-S", "-c", "camelcaseonly", repo.string()});
    CHECK(r_sc_lo.exit_code == 0);
    CHECK(r_sc_lo.stdout_str == "1\n");
    auto r_sc_hi = run_proc(sup_bin, {"-S", "-c", "Camelcaseonly", repo.string()});
    CHECK(r_sc_hi.exit_code == 1);

    // Negated hidden file (!.env.example) is searchable by default, while .hidden_secret requires -.
    auto r_neg = run_proc(sup_bin, {"-c", "VISIBLE_DOTFILE_TOKEN", repo.string()});
    CHECK_MSG(r_neg.exit_code == 0 && r_neg.stdout_str == "1\n", "negated hidden file should be included");

    auto r_hid_off = run_proc(sup_bin, {"-c", "HIDDEN_ONLY_TOKEN", repo.string()});
    CHECK(r_hid_off.exit_code == 1);

    auto r_hid_on = run_proc(sup_bin, {"-.", "-c", "HIDDEN_ONLY_TOKEN", repo.string()});
    CHECK_MSG(r_hid_on.exit_code == 0 && r_hid_on.stdout_str == "1\n",
              "expected -. to find .hidden_secret without matching ignored.log, got: " + r_hid_on.stdout_str);

    // Unicode case folding + inline (?i) + named group + \p{Nd}
    auto r_uni = run_proc(sup_bin, {"-i", "-c", "café_order", repo.string()});
    CHECK_MSG(r_uni.exit_code == 0 && r_uni.stdout_str == "1\n", "Unicode case folding failed");

    auto r_rx = run_proc(sup_bin, {"-c", "(?i)(?P<tag>sharedtoken).*\\p{Nd}+", repo.string()});
    CHECK(r_rx.exit_code == 1);
    auto r_rx2 = run_proc(sup_bin, {"-c", "(?i)(?P<tag>cafe_order)_\\p{Nd}+", repo.string()});
    CHECK(r_rx2.exit_code == 1);
    auto r_rx3 = run_proc(sup_bin, {"-c", "(?i)(?P<tag>café_order)_\\p{Nd}+", repo.string()});
    CHECK_MSG(r_rx3.exit_code == 0 && r_rx3.stdout_str == "1\n", "Inline (?i) + named group + \\p{Nd} failed");
  }

  // 2. MCP: readOnlyHint annotations, output_mode, type, include_hidden, batch defaults & overrides
  {
    int to_child[2]{-1, -1};
    int from_child[2]{-1, -1};
    CHECK(::pipe(to_child) == 0 && ::pipe(from_child) == 0);
    pid_t pid = ::fork();
    CHECK(pid >= 0);
    if (pid == 0) {
      ::dup2(to_child[0], STDIN_FILENO);
      ::dup2(from_child[1], STDOUT_FILENO);
      ::close(to_child[0]); ::close(to_child[1]);
      ::close(from_child[0]); ::close(from_child[1]);
      std::string a1 = repo.string();
      char* argv[] = {const_cast<char*>(mcp_bin.c_str()), const_cast<char*>(a1.c_str()), nullptr};
      ::execv(mcp_bin.c_str(), argv);
      _exit(127);
    }
    ::close(to_child[0]);
    ::close(from_child[1]);
    FILE* rx = ::fdopen(from_child[0], "r");
    CHECK(rx != nullptr);

    auto send_raw = [&](const std::string& line) -> splm::json::Value {
      std::string payload = line + "\n";
      ssize_t w = ::write(to_child[1], payload.data(), payload.size());
      CHECK(w == static_cast<ssize_t>(payload.size()));
      char buf[65536];
      CHECK(std::fgets(buf, sizeof(buf), rx) != nullptr);
      auto parsed = splm::json::parse(buf);
      CHECK(parsed.has_value());
      return *parsed;
    };

    auto send_call = [&](int id, const std::string& tool, const std::string& args_json) -> splm::json::Value {
      return send_raw(R"({"jsonrpc":"2.0","id":)" + std::to_string(id) +
                      R"(,"method":"tools/call","params":{"name":")" + tool +
                      R"(","arguments":)" + args_json + "}}");
    };

    // tools/list: all 4 tools advertise readOnlyHint=true annotations
    auto r_list = send_raw(R"({"jsonrpc":"2.0","id":1,"method":"tools/list","params":{}})");
    const auto& tools = r_list.get("result")->get("tools")->as_array();
    CHECK(tools.size() == 4);
    for (const auto& t : tools) {
      const auto* ann = t.get("annotations");
      CHECK_MSG(ann != nullptr && ann->is_object(), "missing annotations on tool");
      if (ann && ann->is_object()) {
        CHECK(ann->get("readOnlyHint")->as_bool() == true);
        CHECK(ann->get("destructiveHint")->as_bool() == false);
        CHECK(ann->get("idempotentHint")->as_bool() == true);
        CHECK(ann->get("openWorldHint")->as_bool() == false);
      }
    }

    // sup_search with output_mode='files_with_matches' and type='ts'
    auto r_fwm = send_call(2, "sup_search", R"({"pattern":"SharedToken","type":"ts","output_mode":"files_with_matches"})");
    CHECK(!r_fwm.get("result")->get("isError")->as_bool());
    auto p_fwm = *splm::json::parse(r_fwm.get("result")->get("content")->as_array()[0].get("text")->as_string());
    CHECK(p_fwm.get("output_mode")->as_string() == "files_with_matches");
    CHECK(p_fwm.get("total_files")->as_int() == 1);
    CHECK(p_fwm.get("files")->as_array().size() == 1);
    CHECK(p_fwm.get("files")->as_array()[0].as_string() == "src/app.ts");

    // sup_search with output_mode='count'
    auto r_cnt = send_call(3, "sup_search", R"({"pattern":"SharedToken","output_mode":"count"})");
    CHECK(!r_cnt.get("result")->get("isError")->as_bool());
    auto p_cnt = *splm::json::parse(r_cnt.get("result")->get("content")->as_array()[0].get("text")->as_string());
    CHECK(p_cnt.get("output_mode")->as_string() == "count");
    CHECK(p_cnt.get("total_matches")->as_int() == 3);
    CHECK(p_cnt.get("files")->as_array().size() == 3);

    // sup_search with include_hidden=true finds .hidden_secret but still respects .gitignore (ignored.log)
    auto r_hid = send_call(4, "sup_search", R"({"pattern":"HIDDEN_ONLY_TOKEN","include_hidden":true})");
    CHECK(!r_hid.get("result")->get("isError")->as_bool());
    auto p_hid = *splm::json::parse(r_hid.get("result")->get("content")->as_array()[0].get("text")->as_string());
    CHECK(p_hid.get("total_matches")->as_int() == 1);
    CHECK(p_hid.get("files")->as_array()[0].get("path")->as_string() == ".hidden_secret");

    // sup_files with type='py' and include_hidden=true
    auto r_fpy = send_call(5, "sup_files", R"({"type":"py"})");
    auto p_fpy = *splm::json::parse(r_fpy.get("result")->get("content")->as_array()[0].get("text")->as_string());
    CHECK(p_fpy.get("total_files")->as_int() == 1);
    CHECK(p_fpy.get("files")->as_array()[0].as_string() == "src/worker.py");

    // sup_search_batch with shared batch defaults + plain strings + per-query override!
    auto r_bdef = send_call(6, "sup_search_batch",
                            R"({"queries":["AlphaSym",{"pattern":"AlphaSym","type":"py","output_mode":"content"}],)"
                            R"("type":"ts","output_mode":"files_with_matches"})");
    CHECK_MSG(!r_bdef.get("result")->get("isError")->as_bool(), "sup_search_batch rejected shared batch defaults!");
    auto p_bdef = *splm::json::parse(r_bdef.get("result")->get("content")->as_array()[0].get("text")->as_string());
    const auto& bres = p_bdef.get("results")->as_array();
    CHECK(bres.size() == 2);
    // Query 0 inherited type='ts' + output_mode='files_with_matches'
    CHECK(bres[0].get("output_mode")->as_string() == "files_with_matches");
    CHECK(bres[0].get("total_files")->as_int() == 1);
    CHECK(bres[0].get("files")->as_array()[0].as_string() == "src/app.ts");
    // Query 1 overrode type='py' + output_mode='content'
    CHECK(bres[1].get("total_files")->as_int() == 1);
    CHECK(bres[1].get("files")->as_array()[0].get("path")->as_string() == "src/worker.py");

    // Invalid batch-level type fails loudly
    auto r_bbad = send_call(7, "sup_search_batch", R"({"queries":["AlphaSym"],"type":"not_a_real_lang"})");
    CHECK(r_bbad.get("result")->get("isError")->as_bool() == true);

    // Bug #1 regression: type + negative !glob AND type + positive glob intersection (AND, not OR!)
    write_text(repo / "tests" / "spec.ts", "export const SharedToken = 'test_ts_hit';\n");
    write_text(repo / "tests" / "spec.py", "SharedToken = 'test_py_hit'\n");

    auto r_tg_neg = send_call(8, "sup_files", R"({"type":"ts","glob":"!tests/**"})");
    auto p_tg_neg = *splm::json::parse(r_tg_neg.get("result")->get("content")->as_array()[0].get("text")->as_string());
    CHECK_MSG(p_tg_neg.get("total_files")->as_int() == 1 &&
                  p_tg_neg.get("files")->as_array()[0].as_string() == "src/app.ts",
              "sup_files(type='ts', glob='!tests/**') must exclude tests/spec.ts");

    auto r_tg_pos = send_call(9, "sup_files", R"({"type":"ts","glob":"tests/**"})");
    auto p_tg_pos = *splm::json::parse(r_tg_pos.get("result")->get("content")->as_array()[0].get("text")->as_string());
    CHECK_MSG(p_tg_pos.get("total_files")->as_int() == 1 &&
                  p_tg_pos.get("files")->as_array()[0].as_string() == "tests/spec.ts",
              "sup_files(type='ts', glob='tests/**') must intersect type AND glob");

    auto r_stg_neg = send_call(10, "sup_search",
                               R"({"pattern":"SharedToken","type":"ts","glob":"!tests/**","output_mode":"files_with_matches"})");
    auto p_stg_neg = *splm::json::parse(r_stg_neg.get("result")->get("content")->as_array()[0].get("text")->as_string());
    CHECK_MSG(p_stg_neg.get("total_files")->as_int() == 1 &&
                  p_stg_neg.get("files")->as_array()[0].as_string() == "src/app.ts",
              "sup_search(type='ts', glob='!tests/**') must exclude tests/spec.ts");

    // Bug #2 regression: explicit hidden regular file path works identically when workspace is warm
    auto r_hid_f = send_call(11, "sup_files", R"({"path":".hidden_secret"})");
    auto p_hid_f = *splm::json::parse(r_hid_f.get("result")->get("content")->as_array()[0].get("text")->as_string());
    CHECK_MSG(p_hid_f.get("total_files")->as_int() == 1 &&
                  p_hid_f.get("files")->as_array()[0].as_string() == ".hidden_secret",
              "warm sup_files(path='.hidden_secret') must return explicit hidden file");

    auto r_hid_s = send_call(12, "sup_search", R"({"pattern":"HIDDEN_ONLY_TOKEN","path":".hidden_secret"})");
    auto p_hid_s = *splm::json::parse(r_hid_s.get("result")->get("content")->as_array()[0].get("text")->as_string());
    CHECK_MSG(p_hid_s.get("total_matches")->as_int() == 1,
              "warm sup_search(path='.hidden_secret', mode='auto') must find match in explicit hidden file");

    ::close(to_child[1]);
    std::fclose(rx);
    int st = 0;
    ::waitpid(pid, &st, 0);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0);
  }

  // 3. CLI regressions: type+glob order independence/intersection, -j clamp, -S regex escapes & Unicode
  {
    auto r_cli_neg = run_proc(sup_bin, {"--files", "-g", "!tests/**", "-t", "ts", repo.string()});
    CHECK(r_cli_neg.exit_code == 0);
    CHECK_MSG(r_cli_neg.stdout_str.find("spec.ts") == std::string::npos &&
                  r_cli_neg.stdout_str.find("app.ts") != std::string::npos,
              "CLI -g '!tests/**' -t ts must exclude tests/spec.ts, got: " + r_cli_neg.stdout_str);

    auto r_cli_pos = run_proc(sup_bin, {"--files", "-t", "ts", "-g", "tests/**", repo.string()});
    CHECK(r_cli_pos.exit_code == 0);
    CHECK_MSG(r_cli_pos.stdout_str.find("spec.ts") != std::string::npos &&
                  r_cli_pos.stdout_str.find("app.ts") == std::string::npos &&
                  r_cli_pos.stdout_str.find("spec.py") == std::string::npos,
              "CLI -t ts -g 'tests/**' must intersect type AND glob, got: " + r_cli_pos.stdout_str);

    // -j huge value must be clamped and finish fast
    auto r_j = run_proc(sup_bin, {"-j", "999999", "-c", "SharedToken", repo.string()});
    CHECK_MSG(r_j.exit_code == 0, "CLI -j 999999 failed");

    // -S smart-case must ignore regex class escapes (\D, \S) and detect non-ASCII Unicode uppercase
    write_text(repo / "smart_case_extra.txt", "abc DEF\ncafé lower\n");
    auto r_sc_esc = run_proc(sup_bin, {"-S", "-c", "\\D+def", (repo / "smart_case_extra.txt").string()});
    CHECK_MSG(r_sc_esc.exit_code == 0 && r_sc_esc.stdout_str == "1\n",
              "CLI -S '\\D+def' should remain case-insensitive, got: " + r_sc_esc.stdout_str);

    auto r_sc_uni_upper = run_proc(sup_bin, {"-S", "-c", "cafÉ", (repo / "smart_case_extra.txt").string()});
    CHECK_MSG(r_sc_uni_upper.exit_code == 1,
              "CLI -S 'cafÉ' should be case-sensitive and NOT match lowercase 'café'");
  }
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 3) {
    std::fprintf(stderr, "Usage: %s <sup_bin> <sup_mcp_bin>\n", argv[0]);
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
    test_cli_and_mcp_e2e(tmp_root, argv[1], argv[2]);
    test_v021_upgrades(tmp_root, argv[1], argv[2]);
    test_v030_overlay_and_grouped_json(tmp_root, argv[2]);
    test_v030_hardening_regressions(tmp_root, argv[1], argv[2]);
    test_opt_in_telemetry(tmp_root, argv[1], argv[2]);
    test_agent_feedback_fixes(tmp_root, argv[1], argv[2]);
    test_v040_features(tmp_root, argv[1], argv[2]);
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
