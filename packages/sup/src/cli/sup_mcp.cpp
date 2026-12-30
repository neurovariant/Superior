// sup-mcp (Superior): Native Zero-Dependency C++23 MCP Server over stdio JSON-RPC 2.0.
// Built for AI Coding Agents (Claude Code, Cursor, Antigravity, Codex):
//   - Safe default single-root sandbox on CWD, multi-root allowlist, or explicit --allow-any global mode
//   - Warm auto-managed SPLMIDX2 --snapshot indexes + incremental dirty-file overlay (sub-ms on small/medium repos; throttled metadata sync on huge trees)
//   - Token-compact grouped-by-file JSON responses (files: [{path, count, matches}])
//   - Unified ignore stack + glob filtering + strict per-workspace path-traversal sandbox
//   - 4 tools: sup_search, sup_search_batch, sup_files, sup_index_status
//   - Zero third-party runtime/build dependencies; logs strictly to stderr, JSON-RPC on stdout

#include "splm/grep_v2.hpp"
#include "splm/fast/mini_json.hpp"
#include "splm/fast/path_filter.hpp"
#include "splm/fast/telemetry.hpp"
#include "../fast/fast_regex.hpp"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <climits>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <filesystem>
#include <iostream>
#include <list>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <sys/wait.h>
#include <spawn.h>
#if defined(__APPLE__)
#include <mach-o/dyld.h>
#include <malloc/malloc.h>
#elif defined(__GLIBC__)
#include <malloc.h>
#endif
#include <thread>
#include <tuple>

extern char** environ;
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#ifndef SUP_VERSION
#define SUP_VERSION "dev"
#endif

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

namespace {

using Clock = std::chrono::steady_clock;
using splm::json::Value;
using namespace splm::grep_v2;

// ============================================================================
// Private 0700 mkdtemp root + 100% async-signal-safe multi-workspace cleanup
// ============================================================================
constexpr size_t kMaxWorkspaceSlots = 32;
constexpr size_t kDefaultMaxWorkspaces = 8;

static char g_tmp_dir[PATH_MAX] = {};
static std::atomic<bool> g_tmp_ready{false};
static std::atomic<uint64_t> g_slot_gen[kMaxWorkspaceSlots];
static std::atomic<uint64_t> g_slot_active_gen[kMaxWorkspaceSlots];
static std::atomic<bool> g_slot_active[kMaxWorkspaceSlots];

size_t append_u64_signal_safe(char* dst, size_t pos, size_t cap, uint64_t v) noexcept {
  char digits[24];
  size_t nd = 0;
  do {
    digits[nd++] = static_cast<char>('0' + (v % 10u));
    v /= 10u;
  } while (v > 0);
  if (pos + nd >= cap) return 0;
  while (nd > 0) dst[pos++] = digits[--nd];
  return pos;
}

size_t format_slot_snap_path_signal_safe(char* dst, size_t cap,
                                         size_t slot, uint64_t gen) noexcept {
  size_t dlen = 0;
  while (dlen < PATH_MAX && g_tmp_dir[dlen] != '\0') ++dlen;
  // "/w" + <=20 digits + "_s" + <=20 digits + ".idx" + '\0' = <=49 bytes
  if (dlen == 0 || dlen + 52 >= cap) return 0;

  std::memcpy(dst, g_tmp_dir, dlen);
  size_t pos = dlen;
  dst[pos++] = '/';
  dst[pos++] = 'w';
  pos = append_u64_signal_safe(dst, pos, cap, static_cast<uint64_t>(slot));
  if (pos == 0 || pos + 2 >= cap) return 0;
  dst[pos++] = '_';
  dst[pos++] = 's';
  pos = append_u64_signal_safe(dst, pos, cap, gen);
  if (pos == 0 || pos + 5 >= cap) return 0;

  dst[pos++] = '.';
  dst[pos++] = 'i';
  dst[pos++] = 'd';
  dst[pos++] = 'x';
  dst[pos] = '\0';
  return pos;
}

void cleanup_temp_dir_signal_safe() noexcept {
  if (!g_tmp_ready.load(std::memory_order_acquire)) return;
  char buf[PATH_MAX];
  for (size_t slot = 0; slot < kMaxWorkspaceSlots; ++slot) {
    if (!g_slot_active[slot].load(std::memory_order_acquire)) continue;
    const uint64_t gen = g_slot_gen[slot].load(std::memory_order_acquire);
    const uint64_t active_gen = g_slot_active_gen[slot].load(std::memory_order_acquire);
    if (gen > 0) {
      if (format_slot_snap_path_signal_safe(buf, sizeof(buf), slot, gen) > 0) {
        ::unlink(buf);
      }
      if (gen > 1 &&
          format_slot_snap_path_signal_safe(buf, sizeof(buf), slot, gen - 1) > 0) {
        ::unlink(buf);
      }
    }
    if (active_gen > 0 && active_gen != gen && (gen <= 1 || active_gen != gen - 1)) {
      if (format_slot_snap_path_signal_safe(buf, sizeof(buf), slot, active_gen) > 0) {
        ::unlink(buf);
      }
    }
  }
  ::rmdir(g_tmp_dir);
}

void signal_handler(int sig) {
  cleanup_temp_dir_signal_safe();
  std::_Exit(128 + sig);
}

void init_private_temp_dir() {
  const char* env_tmp = std::getenv("TMPDIR");
  std::string base;
  if (env_tmp && env_tmp[0] != '\0') {
    base = env_tmp;
  } else {
    std::error_code ec;
    auto td = std::filesystem::temp_directory_path(ec);
    base = ec ? std::string("/tmp") : td.string();
  }
  while (base.size() > 1 && base.back() == '/') base.pop_back();

  std::string tmpl = base + "/sup-mcp-XXXXXX";
  if (tmpl.size() + 1 >= sizeof(g_tmp_dir)) {
    throw std::runtime_error("Temporary directory path exceeds PATH_MAX");
  }
  std::memcpy(g_tmp_dir, tmpl.c_str(), tmpl.size() + 1);
  if (::mkdtemp(g_tmp_dir) == nullptr) {
    g_tmp_dir[0] = '\0';
    throw std::runtime_error("Failed to create private temporary directory via mkdtemp()");
  }
  ::chmod(g_tmp_dir, 0700);
  g_tmp_ready.store(true, std::memory_order_release);
}

inline int64_t stat_mtime_ns(const struct stat& st) noexcept {
#if defined(__APPLE__)
  return static_cast<int64_t>(st.st_mtimespec.tv_sec) * 1000000000LL +
         static_cast<int64_t>(st.st_mtimespec.tv_nsec);
#else
  return static_cast<int64_t>(st.st_mtim.tv_sec) * 1000000000LL +
         static_cast<int64_t>(st.st_mtim.tv_nsec);
#endif
}

inline int64_t stat_ctime_ns(const struct stat& st) noexcept {
#if defined(__APPLE__)
  return static_cast<int64_t>(st.st_ctimespec.tv_sec) * 1000000000LL +
         static_cast<int64_t>(st.st_ctimespec.tv_nsec);
#else
  return static_cast<int64_t>(st.st_ctim.tv_sec) * 1000000000LL +
         static_cast<int64_t>(st.st_ctim.tv_nsec);
#endif
}

void release_build_heap_memory() noexcept {
#if defined(__APPLE__)
  malloc_zone_pressure_relief(nullptr, 0);
#elif defined(__GLIBC__)
  malloc_trim(0);
#endif
}

static std::string g_self_exe;

void init_self_executable(const char* argv0) {
#if defined(__APPLE__)
  uint32_t sz = 0;
  _NSGetExecutablePath(nullptr, &sz);
  if (sz > 0) {
    std::string buf(sz, '\0');
    if (_NSGetExecutablePath(buf.data(), &sz) == 0) {
      buf.resize(std::strlen(buf.c_str()));
      std::error_code ec;
      auto canon = std::filesystem::weakly_canonical(buf, ec);
      g_self_exe = ec ? buf : canon.string();
      return;
    }
  }
#elif defined(__linux__)
  char buf[PATH_MAX];
  ssize_t n = ::readlink("/proc/self/exe", buf, sizeof(buf) - 1);
  if (n > 0) {
    buf[n] = '\0';
    g_self_exe.assign(buf, static_cast<size_t>(n));
    return;
  }
#endif
  if (argv0 && argv0[0] != '\0') {
    std::error_code ec;
    auto canon = std::filesystem::weakly_canonical(argv0, ec);
    if (!ec && std::filesystem::exists(canon, ec)) {
      g_self_exe = canon.string();
    }
  }
}

bool build_snapshot_in_subprocess(const std::string& workspace_root,
                                  const std::string& next_snap,
                                  IndexV2Stats& out_stats) {
  if (g_self_exe.empty()) return false;
  int out_pipe[2] = {-1, -1};
  int err_pipe[2] = {-1, -1};
  if (::pipe(out_pipe) != 0) return false;
  if (::pipe(err_pipe) != 0) {
    ::close(out_pipe[0]);
    ::close(out_pipe[1]);
    return false;
  }
  ::fcntl(out_pipe[0], F_SETFD, FD_CLOEXEC);
  ::fcntl(err_pipe[0], F_SETFD, FD_CLOEXEC);

  posix_spawn_file_actions_t actions;
  posix_spawn_file_actions_init(&actions);
  posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
  posix_spawn_file_actions_adddup2(&actions, out_pipe[1], STDOUT_FILENO);
  posix_spawn_file_actions_adddup2(&actions, err_pipe[1], STDERR_FILENO);
  posix_spawn_file_actions_addclose(&actions, out_pipe[0]);
  posix_spawn_file_actions_addclose(&actions, out_pipe[1]);
  posix_spawn_file_actions_addclose(&actions, err_pipe[0]);
  posix_spawn_file_actions_addclose(&actions, err_pipe[1]);

  std::string exe = g_self_exe;
  std::string flag = "--internal-build-snapshot";
  std::string ws = workspace_root;
  std::string snap = next_snap;
  char* child_argv[] = {exe.data(), flag.data(), ws.data(), snap.data(), nullptr};

  pid_t pid = -1;
  const int spawn_rc = ::posix_spawn(&pid, exe.c_str(), &actions, nullptr, child_argv, environ);
  posix_spawn_file_actions_destroy(&actions);
  ::close(out_pipe[1]);
  ::close(err_pipe[1]);

  if (spawn_rc != 0) {
    ::close(out_pipe[0]);
    ::close(err_pipe[0]);
    return false;
  }

  auto read_all = [](int fd) {
    std::string data;
    char buf[1024];
    for (;;) {
      ssize_t n = ::read(fd, buf, sizeof(buf));
      if (n < 0 && errno == EINTR) continue;
      if (n <= 0) break;
      data.append(buf, static_cast<size_t>(n));
    }
    ::close(fd);
    return data;
  };
  std::string stdout_s = read_all(out_pipe[0]);
  std::string stderr_s = read_all(err_pipe[0]);

  int status = 0;
  while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}

  if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
    while (!stderr_s.empty() && (stderr_s.back() == '\n' || stderr_s.back() == '\r')) {
      stderr_s.pop_back();
    }
    throw std::runtime_error(stderr_s.empty() ? "Snapshot build subprocess failed" : stderr_s);
  }

  size_t f_idx = 0, b_idx = 0, u_tri = 0, t_post = 0, i_bytes = 0;
  double e_ms = 0.0;
  if (std::sscanf(stdout_s.c_str(), "%zu %zu %zu %zu %zu %lf",
                  &f_idx, &b_idx, &u_tri, &t_post, &i_bytes, &e_ms) != 6) {
    throw std::runtime_error("Snapshot build subprocess returned malformed stats");
  }
  out_stats = {f_idx, b_idx, u_tri, t_post, i_bytes, e_ms};
  return true;
}

inline bool is_path_within(std::string_view candidate, std::string_view root) noexcept {
  if (candidate == root) return true;
  if (root == "/") return !candidate.empty() && candidate[0] == '/';
  return candidate.size() > root.size() &&
         candidate[root.size()] == '/' &&
         candidate.compare(0, root.size(), root) == 0;
}

std::string canonicalize_existing_directory(const std::string& raw, const char* label) {
  if (raw.find('\0') != std::string::npos) {
    throw std::invalid_argument(std::string(label) + " contains NUL byte");
  }
  int fd = ::open(raw.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (fd < 0) {
    throw std::invalid_argument(
        std::string(label) + " does not exist or is not a readable directory: " + raw);
  }
  ::close(fd);

  std::error_code ec;
  std::filesystem::path p(raw);
  auto canon = std::filesystem::weakly_canonical(p, ec);
  if (ec) {
    throw std::invalid_argument(
        std::string(label) + " could not be canonicalized: " + raw + " (" + ec.message() + ")");
  }
  std::string out = canon.string();
  while (out.size() > 1 && out.back() == '/') out.pop_back();
  return out;
}

void usage(const char* argv0) {
  std::fprintf(
      stderr,
      "sup-mcp (Superior %s) - Native Zero-Dependency Multi-Workspace MCP Server\n"
      "Usage:\n"
      "  %s                                      Single-root sandbox on current directory ('.')\n"
      "  %s <root>                               Single-root sandbox mode (restricted to <root>)\n"
      "  %s <root1> <root2> [...]                Multi-root sandbox mode (restricted to listed roots)\n"
      "  %s --allow-root <dir> [--allow-root ..] Multi-root sandbox mode (repeatable)\n"
      "  %s --allow-any [default_root]           Explicit global developer mode (any readable workspace allowed)\n"
      "  %s -V, --version\n"
      "  %s -h, --help\n"
      "\nOptions:\n"
      "  --allow-root <dir>        Add an allowed workspace root (repeatable; first root is default)\n"
      "  --allow-any               Explicitly allow any readable directory via tool 'workspace' parameter\n"
      "  --max-workspaces <N>      Max warm cached workspaces in LRU cache (1..32, default 8)\n"
      "\nProtocol: MCP over stdio JSON-RPC 2.0 (newline-delimited JSON).\n"
      "Tools: sup_search, sup_search_batch, sup_files, sup_index_status\n",
      SUP_VERSION, argv0, argv0, argv0, argv0, argv0, argv0, argv0);
}

Value schema_prop(const char* type, const char* desc) {
  Value p = Value::object();
  p.set("type", type);
  p.set("description", desc);
  return p;
}

Value schema_string_array_prop(const char* desc) {
  Value p = Value::object();
  p.set("type", "array");
  Value items = Value::object();
  items.set("type", "string");
  p.set("items", std::move(items));
  p.set("description", desc);
  return p;
}

int64_t parse_strict_int_param(const Value& args, const char* name,
                               int64_t def_val, int64_t min_val, int64_t max_val) {
  const Value* v = args.get(name);
  if (!v) return def_val;
  if (!v->is_int()) {
    throw std::invalid_argument(
        std::string("'") + name + "' must be an integer between " +
        std::to_string(min_val) + " and " + std::to_string(max_val));
  }
  const int64_t val = v->as_int();
  if (val < min_val || val > max_val) {
    throw std::invalid_argument(
        std::string("'") + name + "' must be between " +
        std::to_string(min_val) + " and " + std::to_string(max_val) +
        " (got " + std::to_string(val) + ")");
  }
  return val;
}

void validate_known_keys(const Value& obj,
                         std::initializer_list<const char*> allowed,
                         const char* context) {
  if (!obj.is_object()) return;
  for (const auto& [k, _] : obj.as_object()) {
    if (!k.empty() && k[0] == '_') continue;  // Ignore internal client metadata (e.g. _meta)
    bool ok = false;
    for (const char* a : allowed) {
      if (k == a) {
        ok = true;
        break;
      }
    }
    if (!ok) {
      std::string msg = std::string("Unknown parameter '") + k + "' for " + context + ". Valid parameters: ";
      bool first = true;
      for (const char* a : allowed) {
        if (!first) msg += ", ";
        msg += a;
        first = false;
      }
      throw std::invalid_argument(msg);
    }
  }
}

bool pattern_looks_like_regex(std::string_view pat) noexcept {
  if (pat.empty()) return false;
  if (pat.find('|') != std::string_view::npos) return true;
  if (pat.find(".*") != std::string_view::npos || pat.find(".+") != std::string_view::npos) return true;
  for (size_t i = 0; i + 1 < pat.size(); ++i) {
    if (pat[i] == '\\') {
      const char next = pat[i + 1];
      if (next == 's' || next == 'S' || next == 'd' || next == 'D' ||
          next == 'w' || next == 'W' || next == 'b' || next == 'B') {
        return true;
      }
    }
  }
  if (pat.front() == '^' || pat.back() == '$') return true;
  return false;
}

std::optional<std::string_view> extract_optional_workspace(const Value& args) {
  std::optional<std::string_view> ws;
  std::optional<std::string_view> cwd;
  if (const Value* v = args.get("workspace")) {
    if (!v->is_string()) {
      throw std::invalid_argument("'workspace' must be a string");
    }
    if (!v->as_string().empty()) ws = std::string_view(v->as_string());
  }
  if (const Value* v = args.get("cwd")) {
    if (!v->is_string()) {
      throw std::invalid_argument("'cwd' must be a string");
    }
    if (!v->as_string().empty()) cwd = std::string_view(v->as_string());
  }
  if (ws.has_value() && cwd.has_value() && *ws != *cwd) {
    throw std::invalid_argument("Conflicting 'workspace' and 'cwd' parameters; specify only one");
  }
  return ws.has_value() ? ws : cwd;
}

Value schema_enum_prop(const char* desc, std::initializer_list<const char*> values) {
  Value p = Value::object();
  p.set("type", "string");
  Value arr = Value::array();
  for (const char* v : values) arr.push(v);
  p.set("enum", std::move(arr));
  p.set("description", desc);
  return p;
}

Value build_read_only_annotations() {
  Value ann = Value::object();
  ann.set("readOnlyHint", true);
  ann.set("destructiveHint", false);
  ann.set("idempotentHint", true);
  ann.set("openWorldHint", false);
  return ann;
}

Value build_tools_list() {
  Value tools = Value::array();

  // 1. sup_search
  {
    Value t = Value::object();
    t.set("name", "sup_search");
    t.set("description",
          "Search code in a workspace for one pattern. "
          "Use sup_search_batch instead when you have 2 or more patterns to search. "
          "Do not call sup_index_status first; the server builds and updates the index automatically. "
          "Applies .gitignore, .ignore, .rgignore, .supignore, global gitignore, and git info/exclude by default. "
          "Supports output_mode='content' (default grouped-by-file JSON), 'files_with_matches', or 'count'.");

    Value schema = Value::object();
    schema.set("type", "object");
    Value props = Value::object();
    props.set("workspace", schema_prop(
        "string",
        "Optional workspace directory path (alias: cwd). Defaults to the server root. Must stay inside allowed_roots when sandboxed."));
    props.set("cwd", schema_prop(
        "string",
        "Alias for 'workspace'. Optional workspace directory path to search."));
    props.set("pattern", schema_prop("string", "Required search pattern (alias: query). Literal text by default; set regex=true or pcre=true for regex."));
    props.set("query", schema_prop("string", "Alias for 'pattern'. Search pattern."));
    props.set("path", schema_prop("string", "Optional relative file or directory path inside the workspace."));
    props.set("paths", schema_string_array_prop("Optional list of relative file or directory paths inside the workspace."));
    props.set("glob", schema_prop("string", "Optional glob filter (e.g. '*.cpp'). Prefix '!' to exclude (e.g. '!tests/**')."));
    props.set("globs", schema_string_array_prop("Optional list of include or exclude globs."));
    props.set("type", schema_prop("string", "Optional language type filter (e.g. 'ts', 'js', 'py', 'cpp', 'rust', 'go', 'json', 'md')."));
    props.set("case_insensitive", schema_prop("boolean", "Ignore letter case including Unicode simple case folding (default false)."));
    props.set("regex", schema_prop("boolean", "Treat pattern as a regular expression (default false). Supports (?i)/(?s)/(?m), named groups, \\p{L}/\\p{N}."));
    props.set("pcre", schema_prop("boolean", "Enable PCRE2 lookarounds and backreferences (default false)."));
    props.set("word", schema_prop("boolean", "Match whole words only. Use this for short symbols or identifiers (default false)."));
    props.set("context_lines", schema_prop("integer", "Lines of context before and after each match (0..20, default 0)."));
    props.set("max_results", schema_prop("integer", "Maximum matches (or files in files_with_matches/count mode) to return per page (1..500, default 50)."));
    props.set("max_per_file", schema_prop("integer", "Maximum matches returned per file (1..200, default 10)."));
    props.set("max_line_chars", schema_prop("integer", "Truncate long lines at N bytes (40..2000, default 300)."));
    props.set("offset", schema_prop("integer", "Pagination offset from a previous response's next_offset (0..100000, default 0)."));
    props.set("output_mode", schema_enum_prop("Response format: 'content' (matched lines), 'files_with_matches' (paths only), or 'count' (per-file counts).", {"content", "files_with_matches", "count"}));
    props.set("mode", schema_enum_prop("Search engine mode. Leave 'auto' unless debugging.", {"auto", "indexed", "live"}));
    props.set("include_hidden", schema_prop("boolean", "Search hidden dotfiles and dot-directories too while still respecting ignore files (default false; uses live mode)."));
    props.set("include_ignored", schema_prop("boolean", "Search ignored and hidden files too (default false; uses live mode)."));
    schema.set("properties", std::move(props));
    t.set("inputSchema", std::move(schema));
    t.set("annotations", build_read_only_annotations());
    tools.push(std::move(t));
  }

  // 2. sup_search_batch
  {
    Value t = Value::object();
    t.set("name", "sup_search_batch");
    t.set("description",
          "PREFERRED tool when you need to search for 2 to 25 patterns, symbols, callers, or error strings. "
          "Runs all queries in one round-trip against warm in-memory snapshots with live edit tracking, "
          "optionally across multiple workspaces. "
          "Use this instead of calling sup_search or shell grep multiple times. "
          "Returns grouped-by-file JSON per query; an error in one query does not fail the other queries.");

    Value schema = Value::object();
    schema.set("type", "object");
    Value props = Value::object();

    Value qprops = Value::object();
    qprops.set("workspace", schema_prop("string", "Optional workspace override for this query (alias: cwd)."));
    qprops.set("cwd", schema_prop("string", "Alias for 'workspace' for this query."));
    qprops.set("pattern", schema_prop("string", "Required search pattern for this query (alias: query)."));
    qprops.set("query", schema_prop("string", "Alias for 'pattern' for this query."));
    qprops.set("case_insensitive", schema_prop("boolean", "Ignore letter case (default false)."));
    qprops.set("regex", schema_prop("boolean", "Treat pattern as a regular expression (default false)."));
    qprops.set("pcre", schema_prop("boolean", "Enable PCRE2 mode (default false)."));
    qprops.set("word", schema_prop("boolean", "Match whole words only (default false)."));
    qprops.set("glob", schema_prop("string", "Single include or exclude glob."));
    qprops.set("globs", schema_string_array_prop("List of include or exclude globs."));
    qprops.set("type", schema_prop("string", "Optional language type filter (e.g. 'ts', 'py', 'cpp', 'rust', 'go')."));
    qprops.set("path", schema_prop("string", "Relative path filter inside workspace."));
    qprops.set("paths", schema_string_array_prop("List of relative path filters inside workspace."));
    qprops.set("context_lines", schema_prop("integer", "Context lines before and after each match (0..20, default 0)."));
    qprops.set("max_results", schema_prop("integer", "Max results for this query (1..500, default 20)."));
    qprops.set("max_per_file", schema_prop("integer", "Max results per file for this query (1..200, default 5)."));
    qprops.set("offset", schema_prop("integer", "Pagination offset (0..100000, default 0)."));
    qprops.set("output_mode", schema_enum_prop("Response format for this query.", {"content", "files_with_matches", "count"}));
    qprops.set("include_hidden", schema_prop("boolean", "Include hidden dotfiles while still respecting ignore files (default false)."));
    qprops.set("include_ignored", schema_prop("boolean", "Include ignored and hidden files (default false)."));
    qprops.set("mode", schema_enum_prop("Per-query search mode override.", {"auto", "indexed", "live"}));

    Value qitem = Value::object();
    qitem.set("type", "object");
    qitem.set("properties", std::move(qprops));

    Value queries_prop = Value::object();
    queries_prop.set("type", "array");
    queries_prop.set("minItems", 1);
    queries_prop.set("maxItems", 25);
    queries_prop.set("items", std::move(qitem));
    queries_prop.set("description", "Array of 1 to 25 search query objects (or plain pattern strings). Alias: patterns.");
    props.set("workspace", schema_prop(
        "string",
        "Optional default workspace for all queries in this batch (alias: cwd)."));
    props.set("cwd", schema_prop(
        "string",
        "Alias for 'workspace'. Optional default workspace directory for this batch."));
    props.set("queries", std::move(queries_prop));
    props.set("path", schema_prop("string", "Optional default relative path filter inherited by queries that omit path/paths."));
    props.set("paths", schema_string_array_prop("Optional default list of relative path filters inherited by queries that omit path/paths."));
    props.set("glob", schema_prop("string", "Optional default glob filter inherited by queries that omit glob/globs."));
    props.set("globs", schema_string_array_prop("Optional default list of globs inherited by queries that omit glob/globs."));
    props.set("type", schema_prop("string", "Optional default language type filter (e.g. 'ts', 'py', 'cpp', 'rust', 'go') inherited by queries that omit type."));
    props.set("case_insensitive", schema_prop("boolean", "Default case-insensitive flag for queries that omit it (default false)."));
    props.set("regex", schema_prop("boolean", "Default regex flag for queries that omit it (default false)."));
    props.set("pcre", schema_prop("boolean", "Default PCRE2 flag for queries that omit it (default false)."));
    props.set("word", schema_prop("boolean", "Default whole-word flag for queries that omit it (default false)."));
    props.set("context_lines", schema_prop("integer", "Default context lines before and after each match (0..20, default 0)."));
    props.set("max_results", schema_prop("integer", "Default max results per query (1..500, default 20)."));
    props.set("max_per_file", schema_prop("integer", "Default max results per file per query (1..200, default 5)."));
    props.set("max_line_chars", schema_prop("integer", "Shared line truncation limit (40..2000, default 300)."));
    props.set("output_mode", schema_enum_prop("Default response format for queries that omit output_mode: 'content', 'files_with_matches', or 'count'.", {"content", "files_with_matches", "count"}));
    props.set("include_hidden", schema_prop("boolean", "Default include_hidden flag for queries that omit it (default false)."));
    props.set("include_ignored", schema_prop("boolean", "Default include_ignored flag for queries that omit it (default false)."));
    props.set("mode", schema_enum_prop("Shared search mode (default 'auto').", {"auto", "indexed", "live"}));
    schema.set("properties", std::move(props));
    t.set("inputSchema", std::move(schema));
    t.set("annotations", build_read_only_annotations());
    tools.push(std::move(t));
  }

  // 3. sup_files
  {
    Value t = Value::object();
    t.set("name", "sup_files");
    t.set("description",
          "List files in a workspace by optional path, glob (e.g. '*.ts', '!dist/**'), or language type. "
          "Use this to explore directory layout or find file paths instead of shell find/ls. "
          "Applies .gitignore, .ignore, .rgignore, .supignore, global gitignore, and git info/exclude by default.");
    Value schema = Value::object();
    schema.set("type", "object");
    Value props = Value::object();
    props.set("workspace", schema_prop(
        "string",
        "Optional workspace directory path (alias: cwd). Defaults to the server root."));
    props.set("cwd", schema_prop(
        "string",
        "Alias for 'workspace'. Optional workspace directory path."));
    props.set("path", schema_prop("string", "Optional relative directory or file path inside the workspace."));
    props.set("glob", schema_prop("string", "Optional glob filter (prefix '!' to exclude)."));
    props.set("globs", schema_string_array_prop("Optional list of include or exclude globs."));
    props.set("type", schema_prop("string", "Optional language type filter (e.g. 'ts', 'py', 'cpp', 'rust', 'go')."));
    props.set("max_files", schema_prop("integer", "Maximum files to return (1..5000, default 200)."));
    props.set("include_hidden", schema_prop("boolean", "Include hidden dotfiles while still respecting ignore files (default false)."));
    props.set("include_ignored", schema_prop("boolean", "Include ignored and hidden files (default false)."));
    schema.set("properties", std::move(props));
    t.set("inputSchema", std::move(schema));
    t.set("annotations", build_read_only_annotations());
    tools.push(std::move(t));
  }

  // 4. sup_index_status
  {
    Value t = Value::object();
    t.set("name", "sup_index_status");
    t.set("description",
          "Inspect workspace index stats, sandbox_mode, allowed_roots, and cached_workspaces, or force rebuild=true. "
          "Do NOT call this before normal searches; sup_search and sup_search_batch auto-index and track file edits incrementally. "
          "Read-only unless rebuild=true (does not evict cached workspaces).");
    Value schema = Value::object();
    schema.set("type", "object");
    Value props = Value::object();
    props.set("workspace", schema_prop(
        "string",
        "Optional workspace directory path (alias: cwd). Defaults to the server root."));
    props.set("cwd", schema_prop(
        "string",
        "Alias for 'workspace'. Optional workspace directory path."));
    props.set("rebuild", schema_prop("boolean", "Force a full snapshot rebuild for the workspace (default false)."));
    schema.set("properties", std::move(props));
    t.set("inputSchema", std::move(schema));
    t.set("annotations", build_read_only_annotations());
    tools.push(std::move(t));
  }

  Value result = Value::object();
  result.set("tools", std::move(tools));
  return result;
}

struct ResolvedPath {
  std::string abs_path;
  std::string rel_path;  // "" for workspace root
};

std::vector<ResolvedPath> deduplicate_resolved_paths(std::vector<ResolvedPath> targets) {
  if (targets.size() <= 1) return targets;
  for (const auto& t : targets) {
    if (t.rel_path.empty()) {
      return {t};
    }
  }
  struct Item {
    ResolvedPath rp;
    size_t idx;
  };
  std::vector<Item> items;
  items.reserve(targets.size());
  for (size_t i = 0; i < targets.size(); ++i) {
    items.push_back({std::move(targets[i]), i});
  }
  std::sort(items.begin(), items.end(), [](const Item& a, const Item& b) {
    if (a.rp.abs_path != b.rp.abs_path) return a.rp.abs_path < b.rp.abs_path;
    return a.idx < b.idx;
  });

  auto has_kept_ancestor = [](const std::string& p,
                              const std::unordered_set<std::string>& kept_set) -> bool {
    if (kept_set.contains(p)) return true;
    if (kept_set.contains("/")) return !p.empty() && p[0] == '/';
    size_t pos = p.size();
    while (pos > 0) {
      pos = p.rfind('/', pos - 1);
      if (pos == std::string::npos) break;
      if (pos == 0) {
        if (kept_set.contains("/")) return true;
        break;
      }
      if (kept_set.contains(p.substr(0, pos))) return true;
    }
    return false;
  };

  std::vector<Item> kept;
  kept.reserve(items.size());
  std::unordered_set<std::string> kept_set;
  kept_set.reserve(items.size());
  for (auto& it : items) {
    if (has_kept_ancestor(it.rp.abs_path, kept_set)) {
      continue;
    }
    kept_set.insert(it.rp.abs_path);
    kept.push_back(std::move(it));
  }
  std::sort(kept.begin(), kept.end(), [](const Item& a, const Item& b) {
    return a.idx < b.idx;
  });

  std::vector<ResolvedPath> out;
  out.reserve(kept.size());
  for (auto& k : kept) out.push_back(std::move(k.rp));
  return out;
}

constexpr size_t kOverlayCompactThreshold = 256;

inline bool path_matches_prefix(std::string_view rel, std::string_view prefix) noexcept {
  if (prefix.empty()) return true;
  if (rel == prefix) return true;
  return rel.size() > prefix.size() &&
         rel[prefix.size()] == '/' &&
         rel.compare(0, prefix.size(), prefix) == 0;
}

inline bool path_matches_targets(std::string_view rel,
                                 const std::vector<ResolvedPath>& targets) noexcept {
  if (targets.empty()) return true;
  for (const auto& tp : targets) {
    if (path_matches_prefix(rel, tp.rel_path)) return true;
  }
  return false;
}

inline std::string join_path_segment(const std::string& base, std::string_view seg) {
  std::string out;
  out.reserve(base.size() + 1 + seg.size());
  out.append(base);
  if (!out.empty() && out.back() != '/') out.push_back('/');
  out.append(seg);
  return out;
}

inline std::string join_rel_segment(const std::string& rel_base, std::string_view seg) {
  if (rel_base.empty()) return std::string(seg);
  std::string out;
  out.reserve(rel_base.size() + 1 + seg.size());
  out.append(rel_base);
  out.push_back('/');
  out.append(seg);
  return out;
}

struct StatStamp {
  std::string abs_path;
  std::string rel_path;  // relative to workspace_root_ (empty for external ignore files/dirs)
  int64_t mtime_ns = 0;
  int64_t ctime_ns = 0;
  int64_t size = 0;  // -1 for directories
  ino_t ino = 0;
  bool follow_symlinks = false;
  bool existed = true;
};

struct DirStamp {
  std::string abs_path;
  std::string rel_path;  // "" for workspace_root_
  std::string canon;     // canonical dir path for GitignoreNode::is_ignored()
  int64_t mtime_ns = 0;
  ino_t ino = 0;
  std::shared_ptr<const splm::fast::GitignoreNode> gi;
  bool is_root = false;
};

struct FreshnessState {
  std::vector<DirStamp> dirs;
  std::unordered_set<std::string> dir_set;
  std::vector<StatStamp> watched_ignore_dirs;
  std::vector<StatStamp> ignore_files;
  std::unordered_set<std::string> ignore_file_set;
  std::vector<StatStamp> files;
  std::unordered_set<std::string> file_set;

  size_t total_entries() const noexcept {
    return dirs.size() + watched_ignore_dirs.size() + ignore_files.size() + files.size();
  }
};

struct ValidatedSearchArgs {
  std::string pattern;
  bool case_insensitive = false;
  bool regex = false;
  bool pcre = false;
  bool word = false;
  int64_t context_lines = 0;
  int64_t max_results = 50;
  int64_t max_per_file = 10;
  int64_t max_line_chars = 300;
  int64_t offset = 0;
  bool include_hidden = false;
  bool include_ignored = false;
  std::string output_mode = "content";
  std::string mode;
  bool use_indexed = true;
  std::vector<std::string> raw_paths;
  std::vector<std::string> globs;
  std::vector<std::string> type_globs;
};

ValidatedSearchArgs validate_search_query_args(const Value& args,
                                               int64_t default_max_results,
                                               int64_t default_max_per_file,
                                               int64_t default_max_line_chars,
                                               const std::string& default_mode,
                                               const char* context = "sup_search") {
  validate_known_keys(
      args,
      {"workspace", "cwd", "pattern", "query", "path", "paths", "glob", "globs", "type",
       "case_insensitive", "regex", "pcre", "word", "context_lines",
       "max_results", "max_per_file", "max_line_chars", "offset",
       "output_mode", "mode", "include_hidden", "include_ignored"},
      context);
  ValidatedSearchArgs out;
  const Value* pat_v = args.get("pattern");
  const Value* qry_v = args.get("query");
  if (pat_v && !pat_v->is_string()) {
    throw std::invalid_argument("'pattern' must be a string");
  }
  if (qry_v && !qry_v->is_string()) {
    throw std::invalid_argument("'query' must be a string");
  }
  const bool has_pat = pat_v && !pat_v->as_string().empty();
  const bool has_qry = qry_v && !qry_v->as_string().empty();
  if (has_pat && has_qry && pat_v->as_string() != qry_v->as_string()) {
    throw std::invalid_argument("Conflicting 'pattern' and 'query' parameters; specify only one");
  }
  if (!has_pat && !has_qry) {
    throw std::invalid_argument("'pattern' (or alias 'query') is required and must be a non-empty string");
  }
  out.pattern = has_pat ? pat_v->as_string() : qry_v->as_string();

  if (const Value* v = args.get("case_insensitive")) {
    if (!v->is_bool()) throw std::invalid_argument("'case_insensitive' must be a boolean");
    out.case_insensitive = v->as_bool();
  }
  if (const Value* v = args.get("regex")) {
    if (!v->is_bool()) throw std::invalid_argument("'regex' must be a boolean");
    out.regex = v->as_bool();
  }
  if (const Value* v = args.get("pcre")) {
    if (!v->is_bool()) throw std::invalid_argument("'pcre' must be a boolean");
    out.pcre = v->as_bool();
    if (out.pcre) out.regex = true;
  }
  if (const Value* v = args.get("word")) {
    if (!v->is_bool()) throw std::invalid_argument("'word' must be a boolean");
    out.word = v->as_bool();
  }
  if (!out.regex && out.pattern.find('\n') != std::string::npos) {
    throw std::invalid_argument("Literal pattern must not contain newline characters");
  }

  out.context_lines = parse_strict_int_param(args, "context_lines", 0, 0, 20);
  out.max_results = parse_strict_int_param(args, "max_results", default_max_results, 1, 500);
  out.max_per_file = parse_strict_int_param(args, "max_per_file", default_max_per_file, 1, 200);
  out.max_line_chars = parse_strict_int_param(args, "max_line_chars", default_max_line_chars, 40, 2000);
  out.offset = parse_strict_int_param(args, "offset", 0, 0, 100000);

  if (const Value* v = args.get("include_hidden")) {
    if (!v->is_bool()) throw std::invalid_argument("'include_hidden' must be a boolean");
    out.include_hidden = v->as_bool();
  }
  if (const Value* v = args.get("include_ignored")) {
    if (!v->is_bool()) throw std::invalid_argument("'include_ignored' must be a boolean");
    out.include_ignored = v->as_bool();
  }
  if (const Value* v = args.get("output_mode")) {
    if (!v->is_string()) throw std::invalid_argument("'output_mode' must be a string");
    out.output_mode = v->as_string();
    if (out.output_mode != "content" && out.output_mode != "files_with_matches" &&
        out.output_mode != "count") {
      throw std::invalid_argument("'output_mode' must be one of 'content', 'files_with_matches', or 'count'");
    }
  }

  out.mode = default_mode;
  if (const Value* v = args.get("mode")) {
    if (!v->is_string()) throw std::invalid_argument("'mode' must be a string");
    out.mode = v->as_string();
  }
  if (out.mode != "auto" && out.mode != "indexed" && out.mode != "live") {
    throw std::invalid_argument("'mode' must be one of 'auto', 'indexed', or 'live'");
  }
  if (out.mode == "indexed" && (out.include_ignored || out.include_hidden)) {
    throw std::invalid_argument(
        "mode='indexed' cannot be combined with include_ignored=true or include_hidden=true; "
        "use mode='live' or mode='auto' instead");
  }
  out.use_indexed = (out.mode == "indexed") || (out.mode == "auto" && !out.include_ignored && !out.include_hidden);

  if (const Value* v = args.get("path")) {
    if (!v->is_string()) throw std::invalid_argument("'path' must be a string");
    if (!v->as_string().empty()) out.raw_paths.push_back(v->as_string());
  }
  if (const Value* v = args.get("paths")) {
    if (!v->is_array()) throw std::invalid_argument("'paths' must be an array of strings");
    for (const auto& elem : v->as_array()) {
      if (!elem.is_string()) throw std::invalid_argument("'paths' elements must be strings");
      if (!elem.as_string().empty()) out.raw_paths.push_back(elem.as_string());
    }
  }

  if (const Value* v = args.get("glob")) {
    if (!v->is_string()) throw std::invalid_argument("'glob' must be a string");
    if (!v->as_string().empty()) out.globs.push_back(v->as_string());
  }
  if (const Value* v = args.get("globs")) {
    if (!v->is_array()) throw std::invalid_argument("'globs' must be an array of strings");
    for (const auto& elem : v->as_array()) {
      if (!elem.is_string()) throw std::invalid_argument("'globs' elements must be strings");
      if (!elem.as_string().empty()) out.globs.push_back(elem.as_string());
    }
  }
  if (const Value* v = args.get("type")) {
    if (!v->is_string()) throw std::invalid_argument("'type' must be a string");
    if (!v->as_string().empty()) {
      if (!splm::fast::expand_type_to_globs(v->as_string(), out.type_globs)) {
        throw std::invalid_argument("Unknown file type: '" + v->as_string() + "'");
      }
    }
  }

  // Validate regex / PCRE2 syntax eagerly BEFORE LRU workspace admission or eviction.
  if (out.regex) {
    const std::string rx_pat = out.word
        ? (out.pcre ? ("\\b(?:" + out.pattern + ")\\b")
                    : ("(?:^|[^A-Za-z0-9_])(?:" + out.pattern + ")(?:$|[^A-Za-z0-9_])"))
        : out.pattern;
    splm::fast::detail::Regex validate_rx(rx_pat, out.case_insensitive, out.pcre);
    (void)validate_rx;
  }

  return out;
}

struct ValidatedFilesArgs {
  std::string raw_path;
  std::vector<std::string> globs;
  std::vector<std::string> type_globs;
  int64_t max_files = 200;
  bool include_hidden = false;
  bool include_ignored = false;
};

ValidatedFilesArgs validate_files_args(const Value& args) {
  validate_known_keys(
      args,
      {"workspace", "cwd", "path", "glob", "globs", "type", "max_files", "include_hidden", "include_ignored"},
      "sup_files");
  ValidatedFilesArgs out;
  if (const Value* v = args.get("path")) {
    if (!v->is_string()) throw std::invalid_argument("'path' must be a string");
    out.raw_path = v->as_string();
  }
  if (const Value* v = args.get("glob")) {
    if (!v->is_string()) throw std::invalid_argument("'glob' must be a string");
    if (!v->as_string().empty()) out.globs.push_back(v->as_string());
  }
  if (const Value* v = args.get("globs")) {
    if (!v->is_array()) throw std::invalid_argument("'globs' must be an array of strings");
    for (const auto& elem : v->as_array()) {
      if (!elem.is_string()) throw std::invalid_argument("'globs' elements must be strings");
      if (!elem.as_string().empty()) out.globs.push_back(elem.as_string());
    }
  }
  if (const Value* v = args.get("type")) {
    if (!v->is_string()) throw std::invalid_argument("'type' must be a string");
    if (!v->as_string().empty()) {
      if (!splm::fast::expand_type_to_globs(v->as_string(), out.type_globs)) {
        throw std::invalid_argument("Unknown file type: '" + v->as_string() + "'");
      }
    }
  }
  out.max_files = parse_strict_int_param(args, "max_files", 200, 1, 5000);
  if (const Value* v = args.get("include_hidden")) {
    if (!v->is_bool()) throw std::invalid_argument("'include_hidden' must be a boolean");
    out.include_hidden = v->as_bool();
  }
  if (const Value* v = args.get("include_ignored")) {
    if (!v->is_bool()) throw std::invalid_argument("'include_ignored' must be a boolean");
    out.include_ignored = v->as_bool();
  }
  return out;
}

std::string to_relative_path_for_root(const std::string& workspace_root, std::string_view path) {
  if (workspace_root == "/") {
    if (!path.empty() && path[0] == '/') return std::string(path.substr(1));
    return std::string(path);
  }
  if (path.size() > workspace_root.size() &&
      path[workspace_root.size()] == '/' &&
      path.compare(0, workspace_root.size(), workspace_root) == 0) {
    return std::string(path.substr(workspace_root.size() + 1));
  }
  return std::string(path);
}

Value build_files_response(const std::string& workspace_root,
                           std::vector<std::string> files,
                           int64_t max_files,
                           double elapsed_us) {
  std::sort(files.begin(), files.end());
  files.erase(std::unique(files.begin(), files.end()), files.end());
  const size_t total_files = files.size();
  const bool truncated = total_files > static_cast<size_t>(max_files);
  if (truncated) files.resize(static_cast<size_t>(max_files));

  Value res = Value::object();
  res.set("workspace", workspace_root);
  res.set("total_files", total_files);
  res.set("returned_files", files.size());
  res.set("truncated", truncated);
  res.set("elapsed_us", elapsed_us);
  Value farr = Value::array();
  for (const auto& f : files) farr.push(f);
  res.set("files", std::move(farr));
  return res;
}

Value run_streaming_files_for_root(const std::string& workspace_root,
                                   const ValidatedFilesArgs& vf,
                                   const ResolvedPath& target,
                                   Clock::time_point t0) {
  GrepV2Options lopts;
  lopts.globs = vf.globs;
  lopts.type_globs = vf.type_globs;
  lopts.strip_root = workspace_root;
  lopts.no_ignore = vf.include_ignored;
  lopts.skip_hidden = !(vf.include_ignored || vf.include_hidden);
  std::vector<std::string> abs_files;
  list_files_v2_streaming(target.abs_path, lopts, -1, &abs_files);
  std::vector<std::string> files;
  files.reserve(abs_files.size());
  for (const auto& af : abs_files) {
    files.push_back(to_relative_path_for_root(workspace_root, af));
  }
  const double elapsed_us = std::chrono::duration<double, std::micro>(Clock::now() - t0).count();
  return build_files_response(workspace_root, std::move(files), vf.max_files, elapsed_us);
}

ResolvedPath resolve_workspace_path_for_root(const std::string& workspace_root, std::string_view raw) {
  if (raw.empty() || raw == ".") {
    return {workspace_root, ""};
  }
  if (raw.find('\0') != std::string_view::npos) {
    throw std::invalid_argument("Invalid path containing NUL byte");
  }

  std::filesystem::path input(raw);
  std::filesystem::path combined = input.is_absolute()
      ? input
      : (std::filesystem::path(workspace_root) / input);

  std::error_code ec;
  std::filesystem::path canon = std::filesystem::weakly_canonical(combined, ec);
  if (ec) {
    throw std::invalid_argument("Invalid path: " + std::string(raw));
  }
  std::string abs_str = canon.string();
  while (abs_str.size() > 1 && abs_str.back() == '/') abs_str.pop_back();

  if (!is_path_within(abs_str, workspace_root)) {
    throw std::invalid_argument("Path escapes workspace root: " + std::string(raw));
  }
  if (!std::filesystem::exists(canon, ec)) {
    throw std::invalid_argument("Path does not exist: " + std::string(raw));
  }

  std::string rel;
  if (abs_str != workspace_root) {
    rel = (workspace_root == "/")
        ? abs_str.substr(1)
        : abs_str.substr(workspace_root.size() + 1);
  }
  return {std::move(abs_str), std::move(rel)};
}

std::vector<ResolvedPath> resolve_search_targets(const std::string& workspace_root,
                                                 const std::vector<std::string>& raw_paths) {
  std::vector<ResolvedPath> targets;
  targets.reserve(raw_paths.size());
  for (const auto& rp : raw_paths) {
    targets.push_back(resolve_workspace_path_for_root(workspace_root, rp));
  }
  return deduplicate_resolved_paths(std::move(targets));
}

Value build_uncached_status_summary(const std::string& workspace_root) {
  Value res = Value::object();
  res.set("workspace_root", workspace_root);
  res.set("workspace", workspace_root);
  res.set("ready_to_search", true);
  res.set("auto_indexes_on_first_search", true);
  res.set("status", "ready_will_auto_index");
  res.set("indexed", false);
  res.set("stale", false);
  res.set("index_age_ms", static_cast<int64_t>(0));
  res.set("files_indexed", static_cast<size_t>(0));
  res.set("bytes_indexed", static_cast<size_t>(0));
  res.set("index_bytes", static_cast<size_t>(0));
  res.set("build_ms", 0.0);
  res.set("rebuild_count", static_cast<size_t>(0));
  res.set("overlay_dirty_files", static_cast<size_t>(0));
  res.set("overlay_created_files", static_cast<size_t>(0));
  res.set("overlay_deleted_files", static_cast<size_t>(0));
  res.set("hint",
          "Ready to search now: call sup_search or sup_search_batch directly. "
          "The workspace snapshot builds automatically on the first search (typically milliseconds) and tracks edits live.");
  return res;
}

// ============================================================================
// WorkspaceEngine: Pure single-workspace snapshot & search unit owning 1 slot
// ============================================================================
class WorkspaceEngine {
 public:
  WorkspaceEngine(std::string canonical_root, size_t slot_id)
      : workspace_root_(std::move(canonical_root)), slot_id_(slot_id) {
    g_slot_active_gen[slot_id_].store(0, std::memory_order_release);
    g_slot_active[slot_id_].store(true, std::memory_order_release);
  }

  ~WorkspaceEngine() {
    session_.reset();
    if (!active_snapshot_path_.empty()) {
      ::unlink(active_snapshot_path_.c_str());
      active_snapshot_path_.clear();
    }
    g_slot_active_gen[slot_id_].store(0, std::memory_order_release);
    g_slot_active[slot_id_].store(false, std::memory_order_release);
  }

  WorkspaceEngine(const WorkspaceEngine&) = delete;
  WorkspaceEngine& operator=(const WorkspaceEngine&) = delete;

  const std::string& workspace_root() const noexcept { return workspace_root_; }
  size_t slot_id() const noexcept { return slot_id_; }
  bool has_session() const noexcept { return session_ != nullptr; }

  // Validate and resolve a user-provided path strictly inside workspace_root_.
  ResolvedPath resolve_workspace_path(std::string_view raw) const {
    return resolve_workspace_path_for_root(workspace_root_, raw);
  }

  std::string to_relative_path(std::string_view path) const {
    if (workspace_root_ == "/") {
      if (!path.empty() && path[0] == '/') return std::string(path.substr(1));
      return std::string(path);
    }
    if (path.size() > workspace_root_.size() &&
        path[workspace_root_.size()] == '/' &&
        path.compare(0, workspace_root_.size(), workspace_root_) == 0) {
      return std::string(path.substr(workspace_root_.size() + 1));
    }
    return std::string(path);
  }

  FreshnessState collect_freshness_state() const {
    FreshnessState state;

    // 1. Load unified ignore stack and collect every inspected ignore/config file path,
    //    every watched ancestor/git-info/XDG-git directory, AND absent candidate config/ignore files.
    std::vector<std::string> loaded_ignore_paths;
    std::vector<std::string> watched_dirs;
    std::vector<std::string> candidate_ignore_paths;
    std::string root_canon;
    auto root_gi = splm::fast::load_root_gitignore(
        workspace_root_, &root_canon, &loaded_ignore_paths, &watched_dirs, &candidate_ignore_paths);

    // 2. Walk workspace_root_ respecting ignore stack & skip_hidden=true (matching index build).
    struct WalkItem {
      std::string abs_path;
      std::string rel_path;
      std::string canon;
      std::shared_ptr<const splm::fast::GitignoreNode> gi;
      bool is_root = false;
    };
    struct RawEntry {
      std::string name;
      bool is_dir = false;
      bool have_stat = false;
      struct stat st{};
    };

    std::vector<WalkItem> stack;
    stack.push_back({workspace_root_, "", root_canon, root_gi, true});
    std::set<std::pair<dev_t, ino_t>> visited;
    std::vector<RawEntry> raw_entries;
    raw_entries.reserve(128);

    while (!stack.empty()) {
      WalkItem item = std::move(stack.back());
      stack.pop_back();

      const int open_flags = O_RDONLY | O_DIRECTORY | O_CLOEXEC | (item.is_root ? 0 : O_NOFOLLOW);
      int dfd = ::open(item.abs_path.c_str(), open_flags);
      if (dfd < 0) continue;

      struct stat dst{};
      if (::fstat(dfd, &dst) != 0 || !visited.insert({dst.st_dev, dst.st_ino}).second) {
        ::close(dfd);
        continue;
      }

      DIR* d = ::fdopendir(dfd);
      if (!d) {
        ::close(dfd);
        continue;
      }
      const int active_fd = ::dirfd(d);

      raw_entries.clear();
      uint8_t present_mask = 0;

      while (const dirent* ent = ::readdir(d)) {
        const char* nm = ent->d_name;
        if (nm[0] == '.') {
          if (nm[1] == '\0' || (nm[1] == '.' && nm[2] == '\0')) continue;
          if (std::strcmp(nm, ".git") == 0) continue;
          if (!item.is_root) {
            present_mask |= splm::fast::ignore_file_mask(nm);
          }
        }

        bool is_dir = (ent->d_type == DT_DIR);
        bool is_reg = (ent->d_type == DT_REG);
        struct stat est{};
        bool have_stat = false;
        if (ent->d_type == DT_UNKNOWN) {
          if (::fstatat(active_fd, nm, &est, AT_SYMLINK_NOFOLLOW) != 0) continue;
          have_stat = true;
          is_dir = S_ISDIR(est.st_mode);
          is_reg = S_ISREG(est.st_mode);
        }

        if (is_dir || is_reg) {
          raw_entries.push_back({std::string(nm), is_dir, have_stat, est});
        }
      }

      auto cur_gi = item.gi;
      if (!item.is_root && present_mask != 0) {
        cur_gi = splm::fast::load_child_gitignore(
            cur_gi, active_fd, item.canon, present_mask, &loaded_ignore_paths);
      }

      if (state.dir_set.insert(item.abs_path).second) {
        state.dirs.push_back({
            item.abs_path,
            item.rel_path,
            item.canon,
            stat_mtime_ns(dst),
            dst.st_ino,
            cur_gi,
            item.is_root,
        });
      }

      for (auto& re : raw_entries) {
        const std::string_view name_sv(re.name);
        if (splm::fast::should_skip_entry(cur_gi, item.canon, name_sv, re.is_dir, /*skip_hidden=*/true)) {
          continue;
        }
        if (re.is_dir) {
          stack.push_back({
              join_path_segment(item.abs_path, name_sv),
              join_rel_segment(item.rel_path, name_sv),
              join_path_segment(item.canon, name_sv),
              cur_gi,
              false,
          });
        } else {
          if (!re.have_stat) {
            if (::fstatat(active_fd, re.name.c_str(), &re.st, AT_SYMLINK_NOFOLLOW) != 0 ||
                !S_ISREG(re.st.st_mode)) {
              continue;
            }
          }
          std::string file_abs = join_path_segment(item.abs_path, name_sv);
          std::string file_rel = join_rel_segment(item.rel_path, name_sv);
          if (state.file_set.insert(file_abs).second) {
            state.files.push_back({
                std::move(file_abs),
                std::move(file_rel),
                stat_mtime_ns(re.st),
                stat_ctime_ns(re.st),
                static_cast<int64_t>(re.st.st_size),
                re.st.st_ino,
                false,
                true,
            });
          }
        }
      }
      ::closedir(d);
    }

    // 3. Watch ancestor ignore dirs (strictly outside walked workspace dirs), <gitdir>/info,
    //    <commondir>/info, and XDG git config dir (including absent candidate dirs so their
    //    creation triggers immediate full rebuild).
    std::unordered_set<std::string> watched_seen;
    for (const auto& wd : watched_dirs) {
      if (wd.empty() || state.dir_set.contains(wd) || !watched_seen.insert(wd).second) continue;
      struct stat wst{};
      if (::stat(wd.c_str(), &wst) == 0 && S_ISDIR(wst.st_mode)) {
        state.watched_ignore_dirs.push_back(
            {wd, "", stat_mtime_ns(wst), stat_ctime_ns(wst), -1, wst.st_ino, false, true});
      } else {
        state.watched_ignore_dirs.push_back(
            {wd, "", 0, 0, -1, 0, false, false});
      }
    }

    // 4. Deduplicate and stat every ignore/config file discovered by path_filter
    //    (preserve strict lstat for repo files; allow stat on symlinked user-owned global dotfiles),
    //    plus record absent candidate global/git ignore & config files so their creation triggers rebuild.
    std::sort(loaded_ignore_paths.begin(), loaded_ignore_paths.end());
    loaded_ignore_paths.erase(
        std::unique(loaded_ignore_paths.begin(), loaded_ignore_paths.end()),
        loaded_ignore_paths.end());
    state.ignore_files.reserve(loaded_ignore_paths.size() + candidate_ignore_paths.size());
    for (const auto& ip : loaded_ignore_paths) {
      struct stat ist{};
      if (::lstat(ip.c_str(), &ist) != 0) continue;
      if (S_ISREG(ist.st_mode)) {
        state.ignore_file_set.insert(ip);
        state.ignore_files.push_back({
            ip, "", stat_mtime_ns(ist), stat_ctime_ns(ist), static_cast<int64_t>(ist.st_size), ist.st_ino, false, true});
      } else if (S_ISLNK(ist.st_mode)) {
        struct stat tst{};
        if (::stat(ip.c_str(), &tst) == 0 && S_ISREG(tst.st_mode)) {
          state.ignore_file_set.insert(ip);
          state.ignore_files.push_back({
              ip, "", stat_mtime_ns(tst), stat_ctime_ns(tst), static_cast<int64_t>(tst.st_size), tst.st_ino, true, true});
        }
      }
    }

    std::sort(candidate_ignore_paths.begin(), candidate_ignore_paths.end());
    candidate_ignore_paths.erase(
        std::unique(candidate_ignore_paths.begin(), candidate_ignore_paths.end()),
        candidate_ignore_paths.end());
    for (const auto& cp : candidate_ignore_paths) {
      if (cp.empty() || state.ignore_file_set.contains(cp)) continue;
      struct stat tst{};
      if (::stat(cp.c_str(), &tst) == 0 && S_ISREG(tst.st_mode)) {
        state.ignore_files.push_back({
            cp, "", stat_mtime_ns(tst), stat_ctime_ns(tst), static_cast<int64_t>(tst.st_size), tst.st_ino, true, true});
      } else {
        state.ignore_files.push_back({
            cp, "", 0, 0, 0, 0, true, false});
      }
    }

    return state;
  }

  size_t overlay_size() const noexcept {
    return dirty_files_.size() + created_files_.size() + deleted_files_.size();
  }

  bool should_compact_overlay() const noexcept {
    const size_t n = overlay_size();
    if (n >= kOverlayCompactThreshold) return true;
    if (files_indexed_ >= 64 && n * 10 > files_indexed_) return true;
    return false;
  }

  // Read-only staleness check: returns true iff disk differs from current (base + overlay) state.
  // Zero staleness window: always verifies live metadata (using ctime + mtime + size + ino).
  bool has_unsynced_changes(bool /*force_check*/ = false) noexcept {
    if (!session_ || needs_reconcile_) {
      known_stale_ = true;
      return true;
    }
    if (known_stale_) return true;

    for (const auto& s : freshness_.watched_ignore_dirs) {
      struct stat st{};
      const bool exists_dir = (::stat(s.abs_path.c_str(), &st) == 0 && S_ISDIR(st.st_mode));
      if (!s.existed) {
        if (exists_dir) { known_stale_ = true; return true; }
      } else {
        if (!exists_dir || stat_mtime_ns(st) != s.mtime_ns || st.st_ino != s.ino) {
          known_stale_ = true;
          return true;
        }
      }
    }

    for (const auto& s : freshness_.ignore_files) {
      struct stat st{};
      const int rc = s.follow_symlinks ? ::stat(s.abs_path.c_str(), &st)
                                       : ::lstat(s.abs_path.c_str(), &st);
      const bool exists_reg = (rc == 0 && S_ISREG(st.st_mode));
      if (!s.existed) {
        if (exists_reg) { known_stale_ = true; return true; }
      } else {
        if (!exists_reg ||
            stat_mtime_ns(st) != s.mtime_ns ||
            stat_ctime_ns(st) != s.ctime_ns ||
            static_cast<int64_t>(st.st_size) != s.size ||
            st.st_ino != s.ino) {
          known_stale_ = true;
          return true;
        }
      }
    }

    for (const auto& d : freshness_.dirs) {
      struct stat st{};
      const int rc = d.is_root ? ::stat(d.abs_path.c_str(), &st)
                               : ::lstat(d.abs_path.c_str(), &st);
      if (rc != 0 || !S_ISDIR(st.st_mode) ||
          stat_mtime_ns(st) != d.mtime_ns || st.st_ino != d.ino) {
        known_stale_ = true;
        return true;
      }
    }

    for (const auto& f : freshness_.files) {
      struct stat st{};
      if (::lstat(f.abs_path.c_str(), &st) != 0 || !S_ISREG(st.st_mode) ||
          stat_mtime_ns(st) != f.mtime_ns ||
          stat_ctime_ns(st) != f.ctime_ns ||
          static_cast<int64_t>(st.st_size) != f.size ||
          st.st_ino != f.ino) {
        known_stale_ = true;
        return true;
      }
    }

    return false;
  }

  void rebuild_full_snapshot() {
    // Snapshot freshness BEFORE building index so any edit during build is caught on next call.
    FreshnessState next_freshness = collect_freshness_state();

    const uint64_t next_gen = g_slot_gen[slot_id_].fetch_add(1, std::memory_order_acq_rel) + 1;
    char next_buf[PATH_MAX];
    const size_t nlen = format_slot_snap_path_signal_safe(next_buf, sizeof(next_buf), slot_id_, next_gen);
    if (nlen == 0) {
      throw std::runtime_error("Failed to format temporary snapshot path");
    }
    std::string next_snap(next_buf, nlen);

    GrepV2Options idx_opts;
    idx_opts.snapshot = true;
    idx_opts.no_ignore = false;
    idx_opts.skip_hidden = true;
    idx_opts.skip_binary = true;
    idx_opts.use_aot_policy = true;

    IndexV2Stats st{};
    std::unique_ptr<GrepV2Session> next_session;
    std::unordered_set<std::string> next_base_files;
    try {
      // For large workspaces (>=512 files), build the snapshot file in a short-lived child
      // process so 100% of temporary index-building heap pages are immediately returned to
      // the OS on exit instead of pinning empty Malloc magazines in the long-lived MCP server.
      if (next_freshness.files.size() < 512 ||
          !build_snapshot_in_subprocess(workspace_root_, next_snap, st)) {
        st = build_trigram_index_v2(workspace_root_, next_snap, idx_opts);
      }
      GrepV2Options init_opts;
      init_opts.use_aot_policy = true;
      init_opts.model_kind = "aot";
      next_session = std::make_unique<GrepV2Session>(next_snap, init_opts);

      // Record the exact set of relative paths embedded in the snapshot to prevent
      // any snapshot-vs-freshness race from misclassifying base files as created_files_.
      std::vector<std::string> raw_base;
      GrepV2Options lopts;
      lopts.strip_root = workspace_root_;
      next_session->list_files(raw_base, lopts);
      next_base_files.reserve(raw_base.size());
      for (auto& p : raw_base) next_base_files.insert(std::move(p));
    } catch (...) {
      ::unlink(next_snap.c_str());
      throw;  // Previous session_, overlay, base_files_, and stats remain completely intact!
    }

    // Atomic swap: commit new session & stats, clear overlay, unlink previous snapshot file.
    std::string old_snap = std::move(active_snapshot_path_);
    session_ = std::move(next_session);
    active_snapshot_path_ = std::move(next_snap);
    base_files_ = std::move(next_base_files);
    g_slot_active_gen[slot_id_].store(next_gen, std::memory_order_release);

    dirty_files_.clear();
    created_files_.clear();
    deleted_files_.clear();
    ++rebuild_count_;

    files_indexed_ = st.files_indexed;
    bytes_indexed_ = st.bytes_indexed;
    index_bytes_ = st.index_bytes;
    build_ms_ = st.elapsed_ms;
    freshness_ = std::move(next_freshness);
    needs_reconcile_ = false;
    known_stale_ = false;
    indexed_at_ = Clock::now();
    last_freshness_check_ = indexed_at_;

    if (!old_snap.empty()) {
      ::unlink(old_snap.c_str());
    }
    release_build_heap_memory();
  }

  // Incremental freshness sync: patches dirty/created/deleted overlay without full rebuild.
  // Escalates to atomic full rebuild ONLY on ignore-file/config changes, compaction threshold,
  // reconciliation required, or force_rebuild.
  // Zero staleness window: uses parallel lstat on large repos and tracks ctime + mtime + size + ino.
  void sync_freshness(bool force_rebuild = false) {
    if (force_rebuild || session_ == nullptr || needs_reconcile_) {
      rebuild_full_snapshot();
      return;
    }

    // Step A: Read-only check of tracked ignore files & watched dirs -> full rebuild on any change.
    for (const auto& s : freshness_.watched_ignore_dirs) {
      struct stat st{};
      const bool exists_dir = (::stat(s.abs_path.c_str(), &st) == 0 && S_ISDIR(st.st_mode));
      const bool changed = !s.existed
          ? exists_dir
          : (!exists_dir || stat_mtime_ns(st) != s.mtime_ns || st.st_ino != s.ino);
      if (changed) {
        rebuild_full_snapshot();
        return;
      }
    }
    for (const auto& s : freshness_.ignore_files) {
      struct stat st{};
      const int rc = s.follow_symlinks ? ::stat(s.abs_path.c_str(), &st)
                                       : ::lstat(s.abs_path.c_str(), &st);
      const bool exists_reg = (rc == 0 && S_ISREG(st.st_mode));
      const bool changed = !s.existed
          ? exists_reg
          : (!exists_reg ||
             stat_mtime_ns(st) != s.mtime_ns ||
             stat_ctime_ns(st) != s.ctime_ns ||
             static_cast<int64_t>(st.st_size) != s.size ||
             st.st_ino != s.ino);
      if (changed) {
        rebuild_full_snapshot();
        return;
      }
    }

    // Step B: Read-only scan of walked workspace directories; stage ALL discovered mutations locally
    //         so if any directory requires full rebuild (new ignore file, root changed) and the
    //         rebuild throws, `this` remains 100% untouched and consistent!
    const size_t orig_dir_count = freshness_.dirs.size();
    std::vector<bool> keep_dir_flags;
    std::vector<std::tuple<size_t, int64_t, ino_t>> updated_dir_stamps;
    std::vector<DirStamp> added_dirs;
    std::unordered_set<std::string> added_dir_set;
    std::vector<StatStamp> added_files;
    std::unordered_set<std::string> added_file_set;
    bool need_full_rebuild = false;

    auto mark_dir_removed = [&](size_t idx) {
      if (keep_dir_flags.empty()) keep_dir_flags.assign(orig_dir_count, true);
      keep_dir_flags[idx] = false;
    };

    auto stage_new_file = [&](std::string file_abs,
                              std::string file_rel,
                              const struct stat& st) {
      if (freshness_.file_set.contains(file_abs) || !added_file_set.insert(file_abs).second) {
        return;
      }
      added_files.push_back({
          std::move(file_abs),
          std::move(file_rel),
          stat_mtime_ns(st),
          stat_ctime_ns(st),
          static_cast<int64_t>(st.st_size),
          st.st_ino,
          false,
          true,
      });
    };

    auto walk_new_subdir = [&](const std::string& start_abs,
                               const std::string& start_rel,
                               const std::string& start_canon,
                               const std::shared_ptr<const splm::fast::GitignoreNode>& parent_gi) -> bool {
      struct SubItem {
        std::string abs_path;
        std::string rel_path;
        std::string canon;
        std::shared_ptr<const splm::fast::GitignoreNode> gi;
      };
      std::vector<SubItem> sub_stack;
      sub_stack.push_back({start_abs, start_rel, start_canon, parent_gi});
      std::set<std::pair<dev_t, ino_t>> visited;

      while (!sub_stack.empty()) {
        SubItem cur = std::move(sub_stack.back());
        sub_stack.pop_back();

        int sfd = ::open(cur.abs_path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        if (sfd < 0) continue;

        struct stat sst{};
        if (::fstat(sfd, &sst) != 0 || !visited.insert({sst.st_dev, sst.st_ino}).second) {
          ::close(sfd);
          continue;
        }

        DIR* sd = ::fdopendir(sfd);
        if (!sd) {
          ::close(sfd);
          continue;
        }
        const int active_sfd = ::dirfd(sd);

        struct SubRaw {
          std::string name;
          bool is_dir = false;
          bool have_stat = false;
          struct stat st{};
        };
        std::vector<SubRaw> entries;
        bool saw_ignore_file = false;

        while (const dirent* ent = ::readdir(sd)) {
          const char* nm = ent->d_name;
          if (nm[0] == '.') {
            if (nm[1] == '\0' || (nm[1] == '.' && nm[2] == '\0')) continue;
            if (std::strcmp(nm, ".git") == 0) continue;
            if (splm::fast::ignore_file_mask(nm) != 0) {
              saw_ignore_file = true;
              break;
            }
          }
          bool is_dir = (ent->d_type == DT_DIR);
          bool is_reg = (ent->d_type == DT_REG);
          struct stat est{};
          bool have_stat = false;
          if (ent->d_type == DT_UNKNOWN) {
            if (::fstatat(active_sfd, nm, &est, AT_SYMLINK_NOFOLLOW) != 0) continue;
            have_stat = true;
            is_dir = S_ISDIR(est.st_mode);
            is_reg = S_ISREG(est.st_mode);
          }
          if (is_dir || is_reg) {
            entries.push_back({std::string(nm), is_dir, have_stat, est});
          }
        }

        if (saw_ignore_file) {
          ::closedir(sd);
          return false;  // New ignore file inside new subdir -> escalate to full rebuild!
        }

        if (!freshness_.dir_set.contains(cur.abs_path) && added_dir_set.insert(cur.abs_path).second) {
          added_dirs.push_back({
              cur.abs_path,
              cur.rel_path,
              cur.canon,
              stat_mtime_ns(sst),
              sst.st_ino,
              cur.gi,
              false,
          });
        }

        for (auto& re : entries) {
          const std::string_view name_sv(re.name);
          if (splm::fast::should_skip_entry(cur.gi, cur.canon, name_sv, re.is_dir, /*skip_hidden=*/true)) {
            continue;
          }
          if (re.is_dir) {
            std::string child_abs = join_path_segment(cur.abs_path, name_sv);
            if (freshness_.dir_set.contains(child_abs) || added_dir_set.contains(child_abs)) continue;
            sub_stack.push_back({
                std::move(child_abs),
                join_rel_segment(cur.rel_path, name_sv),
                join_path_segment(cur.canon, name_sv),
                cur.gi,
            });
          } else {
            if (!re.have_stat) {
              if (::fstatat(active_sfd, re.name.c_str(), &re.st, AT_SYMLINK_NOFOLLOW) != 0 ||
                  !S_ISREG(re.st.st_mode)) {
                continue;
              }
            }
            stage_new_file(join_path_segment(cur.abs_path, name_sv),
                           join_rel_segment(cur.rel_path, name_sv),
                           re.st);
          }
        }
        ::closedir(sd);
      }
      return true;
    };

    for (size_t i = 0; i < orig_dir_count; ++i) {
      const auto& ds = freshness_.dirs[i];
      struct stat st{};
      const int rc = ds.is_root ? ::stat(ds.abs_path.c_str(), &st)
                                : ::lstat(ds.abs_path.c_str(), &st);
      if (rc != 0 || !S_ISDIR(st.st_mode)) {
        if (ds.is_root) {
          need_full_rebuild = true;
          break;
        }
        mark_dir_removed(i);
        continue;  // Directory disappeared; its files are tombstoned in Step C.
      }

      const int64_t cur_mtime = stat_mtime_ns(st);
      if (cur_mtime != ds.mtime_ns || st.st_ino != ds.ino) {
        const int open_flags = O_RDONLY | O_DIRECTORY | O_CLOEXEC | (ds.is_root ? 0 : O_NOFOLLOW);
        int dfd = ::open(ds.abs_path.c_str(), open_flags);
        if (dfd < 0) {
          if (ds.is_root) {
            need_full_rebuild = true;
            break;
          }
          mark_dir_removed(i);
          continue;
        }

        struct stat fst{};
        const bool have_fst = (::fstat(dfd, &fst) == 0);
        const int64_t opened_mtime = have_fst ? stat_mtime_ns(fst) : cur_mtime;
        const ino_t opened_ino = have_fst ? fst.st_ino : st.st_ino;

        DIR* d = ::fdopendir(dfd);
        if (!d) {
          ::close(dfd);
          if (ds.is_root) {
            need_full_rebuild = true;
            break;
          }
          mark_dir_removed(i);
          continue;
        }
        const int active_fd = ::dirfd(d);

        while (const dirent* ent = ::readdir(d)) {
          const char* nm = ent->d_name;
          if (nm[0] == '.') {
            if (nm[1] == '\0' || (nm[1] == '.' && nm[2] == '\0')) continue;
            if (std::strcmp(nm, ".git") == 0) continue;
            if (splm::fast::ignore_file_mask(nm) != 0) {
              std::string ign_abs = join_path_segment(ds.abs_path, nm);
              if (!freshness_.ignore_file_set.contains(ign_abs)) {
                need_full_rebuild = true;
                break;
              }
            }
          }

          bool is_dir = (ent->d_type == DT_DIR);
          bool is_reg = (ent->d_type == DT_REG);
          struct stat est{};
          bool have_stat = false;
          if (ent->d_type == DT_UNKNOWN) {
            if (::fstatat(active_fd, nm, &est, AT_SYMLINK_NOFOLLOW) != 0) continue;
            have_stat = true;
            is_dir = S_ISDIR(est.st_mode);
            is_reg = S_ISREG(est.st_mode);
          }

          const std::string_view name_sv(nm);
          if (is_dir) {
            std::string child_abs = join_path_segment(ds.abs_path, name_sv);
            if (freshness_.dir_set.contains(child_abs) || added_dir_set.contains(child_abs)) continue;
            if (splm::fast::should_skip_entry(ds.gi, ds.canon, name_sv, true, /*skip_hidden=*/true)) continue;
            if (!walk_new_subdir(child_abs,
                                 join_rel_segment(ds.rel_path, name_sv),
                                 join_path_segment(ds.canon, name_sv),
                                 ds.gi)) {
              need_full_rebuild = true;
              break;
            }
          } else if (is_reg) {
            std::string file_abs = join_path_segment(ds.abs_path, name_sv);
            if (freshness_.file_set.contains(file_abs) || added_file_set.contains(file_abs)) continue;
            if (splm::fast::should_skip_entry(ds.gi, ds.canon, name_sv, false, /*skip_hidden=*/true)) continue;
            if (!have_stat) {
              if (::fstatat(active_fd, nm, &est, AT_SYMLINK_NOFOLLOW) != 0 ||
                  !S_ISREG(est.st_mode)) {
                continue;
              }
            }
            stage_new_file(std::move(file_abs),
                           join_rel_segment(ds.rel_path, name_sv),
                           est);
          }
        }
        ::closedir(d);

        if (need_full_rebuild) break;
        updated_dir_stamps.emplace_back(i, opened_mtime, opened_ino);
      }
    }

    if (need_full_rebuild) {
      rebuild_full_snapshot();
      return;
    }

    // Commit Step B + Step C atomically with a reconcile guard in case of OOM mid-commit.
    struct ReconcileGuard {
      bool& flag;
      bool committed = false;
      ~ReconcileGuard() {
        if (!committed) flag = true;
      }
    } reconcile_guard{needs_reconcile_};

    for (const auto& [idx, mtime, ino] : updated_dir_stamps) {
      freshness_.dirs[idx].mtime_ns = mtime;
      freshness_.dirs[idx].ino = ino;
    }
    if (!keep_dir_flags.empty()) {
      size_t keep_d = 0;
      for (size_t i = 0; i < orig_dir_count; ++i) {
        if (!keep_dir_flags[i]) {
          freshness_.dir_set.erase(freshness_.dirs[i].abs_path);
          continue;
        }
        if (keep_d != i) freshness_.dirs[keep_d] = std::move(freshness_.dirs[i]);
        ++keep_d;
      }
      freshness_.dirs.resize(keep_d);
    }
    if (!added_dirs.empty()) {
      for (auto& ad : added_dirs) {
        if (freshness_.dir_set.insert(ad.abs_path).second) {
          freshness_.dirs.push_back(std::move(ad));
        }
      }
    }

    const size_t orig_file_count = freshness_.files.size();
    for (auto& nf : added_files) {
      if (freshness_.file_set.insert(nf.abs_path).second) {
        std::string rel = nf.rel_path;
        freshness_.files.push_back(std::move(nf));
        // If this path exists in the base snapshot (base_files_), NEVER classify it as created_files_!
        if (base_files_.contains(rel)) {
          deleted_files_.erase(rel);
          created_files_.erase(rel);
          dirty_files_.insert(std::move(rel));
        } else {
          deleted_files_.erase(rel);
          created_files_.insert(std::move(rel));
        }
      }
    }

    // Step C: Check tracked regular files for modifications or deletions.
    // Parallelize lstat across up to 8 threads on large workspaces (>= 1024 files).
    size_t write_f = 0;
    if (orig_file_count >= 1024) {
      struct FileCheck {
        uint8_t status = 0;  // 0 = unchanged, 1 = deleted, 2 = modified
        int64_t mns = 0;
        int64_t cns = 0;
        int64_t sz = 0;
        ino_t ino = 0;
      };
      std::vector<FileCheck> checks(orig_file_count);
      const size_t nthreads = std::min<size_t>(
          8, std::max<size_t>(1, static_cast<size_t>(std::thread::hardware_concurrency())));
      const size_t chunk = (orig_file_count + nthreads - 1) / nthreads;

      auto check_range = [&](size_t begin, size_t end) {
        for (size_t i = begin; i < end; ++i) {
          const auto& f = freshness_.files[i];
          struct stat st{};
          if (::lstat(f.abs_path.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) {
            checks[i].status = 1;
            continue;
          }
          const int64_t mns = stat_mtime_ns(st);
          const int64_t cns = stat_ctime_ns(st);
          const int64_t sz = static_cast<int64_t>(st.st_size);
          if (mns != f.mtime_ns || cns != f.ctime_ns || sz != f.size || st.st_ino != f.ino) {
            checks[i] = {2, mns, cns, sz, st.st_ino};
          }
        }
      };

      if (nthreads > 1) {
        std::vector<std::jthread> workers;
        workers.reserve(nthreads - 1);
        for (size_t t = 1; t < nthreads; ++t) {
          const size_t b = t * chunk;
          if (b >= orig_file_count) break;
          const size_t e = std::min(orig_file_count, b + chunk);
          workers.emplace_back([&, b, e] { check_range(b, e); });
        }
        check_range(0, std::min(orig_file_count, chunk));
      } else {
        check_range(0, orig_file_count);
      }

      for (size_t i = 0; i < orig_file_count; ++i) {
        auto& f = freshness_.files[i];
        const auto& c = checks[i];
        if (c.status == 1) {
          freshness_.file_set.erase(f.abs_path);
          created_files_.erase(f.rel_path);
          dirty_files_.erase(f.rel_path);
          if (base_files_.contains(f.rel_path)) {
            deleted_files_.insert(f.rel_path);
          }
          continue;
        }
        if (c.status == 2) {
          f.mtime_ns = c.mns;
          f.ctime_ns = c.cns;
          f.size = c.sz;
          f.ino = c.ino;
          if (base_files_.contains(f.rel_path)) {
            deleted_files_.erase(f.rel_path);
            created_files_.erase(f.rel_path);
            dirty_files_.insert(f.rel_path);
          } else {
            deleted_files_.erase(f.rel_path);
            created_files_.insert(f.rel_path);
          }
        }
        if (write_f != i) freshness_.files[write_f] = std::move(f);
        ++write_f;
      }
    } else {
      for (size_t i = 0; i < orig_file_count; ++i) {
        auto& f = freshness_.files[i];
        struct stat st{};
        if (::lstat(f.abs_path.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) {
          freshness_.file_set.erase(f.abs_path);
          created_files_.erase(f.rel_path);
          dirty_files_.erase(f.rel_path);
          if (base_files_.contains(f.rel_path)) {
            deleted_files_.insert(f.rel_path);
          }
          continue;
        }
        const int64_t mns = stat_mtime_ns(st);
        const int64_t cns = stat_ctime_ns(st);
        const int64_t sz = static_cast<int64_t>(st.st_size);
        if (mns != f.mtime_ns || cns != f.ctime_ns || sz != f.size || st.st_ino != f.ino) {
          f.mtime_ns = mns;
          f.ctime_ns = cns;
          f.size = sz;
          f.ino = st.st_ino;
          if (base_files_.contains(f.rel_path)) {
            deleted_files_.erase(f.rel_path);
            created_files_.erase(f.rel_path);
            dirty_files_.insert(f.rel_path);
          } else {
            deleted_files_.erase(f.rel_path);
            created_files_.insert(f.rel_path);
          }
        }
        if (write_f != i) freshness_.files[write_f] = std::move(f);
        ++write_f;
      }
    }
    for (size_t i = orig_file_count; i < freshness_.files.size(); ++i) {
      if (write_f != i) freshness_.files[write_f] = std::move(freshness_.files[i]);
      ++write_f;
    }
    freshness_.files.resize(write_f);

    reconcile_guard.committed = true;

    // Step D: Compact overlay into a fresh atomic snapshot once threshold is reached.
    // Note: freshness_ + overlay sets are already 100% consistent with live session_ even if
    // compaction throws; leaving known_stale_ clear would skip retry on >5000-entry repos, so
    // only mark fresh AFTER compaction (or if compaction is not needed).
    if (should_compact_overlay()) {
      rebuild_full_snapshot();
      return;
    }

    known_stale_ = false;
    last_freshness_check_ = Clock::now();
  }

  void ensure_fresh_index(bool force_rebuild = false) {
    sync_freshness(force_rebuild);
  }

  Value build_status_summary(bool check_disk, bool force_stale_check) {
    const bool is_indexed = (session_ != nullptr);
    bool stale = false;
    if (is_indexed) {
      stale = check_disk ? has_unsynced_changes(force_stale_check) : (known_stale_ || needs_reconcile_);
    }
    const int64_t age_ms = is_indexed
        ? std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - indexed_at_).count()
        : 0;

    Value res = Value::object();
    res.set("workspace_root", workspace_root_);
    res.set("workspace", workspace_root_);
    res.set("ready_to_search", true);
    res.set("auto_indexes_on_first_search", true);
    res.set("status", is_indexed ? "ready_indexed" : "ready_will_auto_index");
    res.set("indexed", is_indexed);
    res.set("stale", stale);
    res.set("index_age_ms", age_ms);
    res.set("files_indexed", files_indexed_);
    res.set("bytes_indexed", bytes_indexed_);
    res.set("index_bytes", index_bytes_);
    res.set("build_ms", build_ms_);
    res.set("rebuild_count", rebuild_count_);
    res.set("overlay_dirty_files", dirty_files_.size());
    res.set("overlay_created_files", created_files_.size());
    res.set("overlay_deleted_files", deleted_files_.size());
    if (!is_indexed) {
      res.set("hint",
              "Ready to search now: call sup_search or sup_search_batch directly. "
              "The workspace snapshot builds automatically on the first search (typically milliseconds) and tracks edits live.");
    }
    return res;
  }

  Value handle_validated_files(const ValidatedFilesArgs& vf,
                               const ResolvedPath& target,
                               Clock::time_point t0) {
    std::vector<std::string> files;
    if (!vf.include_ignored && !vf.include_hidden && session_ != nullptr) {
      bool use_indexed_list = true;
      try {
        sync_freshness(false);
      } catch (const std::exception&) {
        use_indexed_list = false;
      }
      if (use_indexed_list && session_ != nullptr) {
        GrepV2Options lopts;
        lopts.globs = vf.globs;
        lopts.type_globs = vf.type_globs;
        lopts.strip_root = workspace_root_;
        if (!target.rel_path.empty()) lopts.path_prefixes.push_back(target.rel_path);
        session_->list_files(files, lopts);

        if (!deleted_files_.empty()) {
          std::erase_if(files, [&](const std::string& p) { return deleted_files_.contains(p); });
        }
        if (!created_files_.empty()) {
          splm::fast::GlobFilter gf(vf.globs, vf.type_globs);
          for (const auto& rel : created_files_) {
            if (!path_matches_prefix(rel, target.rel_path)) continue;
            if (!gf.empty() && !gf.match_file(rel, splm::fast::GlobFilter::basename_of(rel))) continue;
            files.push_back(rel);
          }
        }
        const double elapsed_us = std::chrono::duration<double, std::micro>(Clock::now() - t0).count();
        return build_files_response(workspace_root_, std::move(files), vf.max_files, elapsed_us);
      }
    }
    return run_streaming_files_for_root(workspace_root_, vf, target, t0);
  }

  Value execute_validated_search(const ValidatedSearchArgs& vq,
                                 std::vector<ResolvedPath> targets,
                                 bool skip_freshness_check = false,
                                 double pre_freshness_us = 0.0,
                                 std::string pre_fallback_reason = {}) {
    bool use_indexed = vq.use_indexed;
    double freshness_us = pre_freshness_us;
    std::string fallback_reason = std::move(pre_fallback_reason);

    if (!fallback_reason.empty()) {
      use_indexed = false;
    } else if (use_indexed) {
      if (!skip_freshness_check || !session_) {
        const auto tf0 = Clock::now();
        try {
          sync_freshness(false);
        } catch (const std::exception& e) {
          if (vq.mode == "auto") {
            use_indexed = false;
            fallback_reason = e.what();
          } else {
            throw;
          }
        }
        freshness_us += std::chrono::duration<double, std::micro>(Clock::now() - tf0).count();
      }
      // If mode=='auto' and an explicit regular-file target is hidden/ignored (not in the
      // snapshot or overlay), run live streaming so explicit paths match sup CLI / ripgrep.
      if (use_indexed && vq.mode == "auto" && !targets.empty()) {
        for (const auto& tp : targets) {
          if (tp.rel_path.empty()) continue;
          std::error_code ec;
          if (std::filesystem::is_regular_file(tp.abs_path, ec) && !ec) {
            const bool in_index =
                (base_files_.contains(tp.rel_path) && !deleted_files_.contains(tp.rel_path)) ||
                created_files_.contains(tp.rel_path);
            if (!in_index) {
              use_indexed = false;
              break;
            }
          }
        }
      }
    }

    const std::string mode_used = use_indexed ? "indexed" : "live";

    const auto t0 = Clock::now();
    GrepV2Options sopts;
    sopts.use_aot_policy = true;
    sopts.model_kind = "aot";
    sopts.case_insensitive = vq.case_insensitive;
    sopts.regex = vq.regex;
    sopts.pcre = vq.pcre;
    sopts.word_regexp = vq.word;
    sopts.globs = vq.globs;
    sopts.type_globs = vq.type_globs;
    sopts.strip_root = workspace_root_;
    sopts.before_context = static_cast<uint32_t>(vq.context_lines);
    sopts.after_context = static_cast<uint32_t>(vq.context_lines);
    const bool files_only_mode = (vq.output_mode == "files_with_matches");
    const bool count_only_mode = (vq.output_mode == "count");
    sopts.files_only = files_only_mode;
    sopts.count_only = count_only_mode;
    sopts.max_emitted_per_file = (files_only_mode || count_only_mode) ? 0 : static_cast<size_t>(vq.max_per_file);
    sopts.max_matches = 0;
    const size_t retain_cap = (files_only_mode || count_only_mode)
        ? 0
        : (static_cast<size_t>(vq.offset + vq.max_results) + 1);
    sopts.max_retained_matches = retain_cap;
    sopts.max_line_chars = static_cast<size_t>(vq.max_line_chars);
    sopts.collect_file_counts = true;
    sopts.no_ignore = vq.include_ignored;
    sopts.skip_hidden = !(vq.include_ignored || vq.include_hidden);

    GrepV2Stats total{};
    std::vector<GrepMatch> matches;
    std::unordered_map<std::string, size_t> merged_counts;

    if (use_indexed) {
      for (const auto& tp : targets) {
        if (!tp.rel_path.empty()) sopts.path_prefixes.push_back(tp.rel_path);
      }

      // Skip all dirty, deleted, and created paths directly in base snapshot candidate filtering
      // so (1) base never double-counts any raced file, and (2) max_retained_matches is exact!
      const bool has_tombstones = !dirty_files_.empty() || !deleted_files_.empty() || !created_files_.empty();
      if (has_tombstones) {
        sopts.excluded_paths.reserve(dirty_files_.size() + deleted_files_.size() + created_files_.size());
        for (const auto& p : dirty_files_) sopts.excluded_paths.push_back(p);
        for (const auto& p : deleted_files_) sopts.excluded_paths.push_back(p);
        for (const auto& p : created_files_) sopts.excluded_paths.push_back(p);
        std::sort(sopts.excluded_paths.begin(), sopts.excluded_paths.end());
        sopts.excluded_paths.erase(
            std::unique(sopts.excluded_paths.begin(), sopts.excluded_paths.end()),
            sopts.excluded_paths.end());
      }

      total = session_->search(vq.pattern, sopts, (files_only_mode || count_only_mode) ? nullptr : &matches);

      auto is_suppressed_in_base = [&](const std::string& rel) noexcept {
        return dirty_files_.contains(rel) || deleted_files_.contains(rel) || created_files_.contains(rel);
      };

      for (auto& m : matches) {
        m.path = to_relative_path(m.path);
      }
      if (has_tombstones) {
        std::erase_if(matches, [&](const GrepMatch& m) {
          return is_suppressed_in_base(m.path);
        });
      }

      merged_counts.reserve(total.file_counts.size() + dirty_files_.size() + created_files_.size());
      size_t exact_lines_matched = 0;
      for (const auto& kv : total.file_counts) {
        std::string rel = to_relative_path(kv.first);
        if (has_tombstones && is_suppressed_in_base(rel)) {
          continue;
        }
        merged_counts[rel] += kv.second;
        exact_lines_matched += kv.second;
      }

      // Live-scan dirty & newly created overlay files matching targets + globs.
      if (!dirty_files_.empty() || !created_files_.empty()) {
        splm::fast::GlobFilter gf(vq.globs, vq.type_globs);
        GrepV2Options live_opts = sopts;
        live_opts.threads = 1;
        live_opts.globs.clear();
        live_opts.type_globs.clear();
        live_opts.path_prefixes.clear();
        live_opts.excluded_paths.clear();
        live_opts.max_retained_matches = 0;
        live_opts.no_ignore = true;
        live_opts.skip_hidden = false;
        live_opts.skip_binary = true;

        auto scan_overlay_set = [&](const std::unordered_set<std::string>& set) {
          for (const auto& rel : set) {
            if (!path_matches_targets(rel, targets)) continue;
            if (!gf.empty() && !gf.match_file(rel, splm::fast::GlobFilter::basename_of(rel))) {
              continue;
            }
            const std::string abs_path = join_path_segment(workspace_root_, rel);
            std::vector<GrepMatch> overlay_matches;
            auto ost = grep_v2_streaming(abs_path, vq.pattern, live_opts, nullptr,
                                         (files_only_mode || count_only_mode) ? nullptr : &overlay_matches);
            if (ost.lines_matched > 0) {
              merged_counts[rel] += ost.lines_matched;
              exact_lines_matched += ost.lines_matched;
              for (auto& om : overlay_matches) {
                om.path = rel;
                matches.push_back(std::move(om));
              }
            }
          }
        };

        scan_overlay_set(dirty_files_);
        scan_overlay_set(created_files_);
      }

      total.lines_matched = exact_lines_matched;
    } else {
      if (targets.empty()) {
        targets.push_back({workspace_root_, ""});
      }
      for (const auto& tp : targets) {
        auto st = grep_v2_streaming(tp.abs_path, vq.pattern, sopts, nullptr,
                                    (files_only_mode || count_only_mode) ? nullptr : &matches);
        total.files_scanned += st.files_scanned;
        total.files_matched += st.files_matched;
        total.lines_matched += st.lines_matched;
        total.bytes_scanned += st.bytes_scanned;
        total.file_counts.insert(total.file_counts.end(),
                                 std::make_move_iterator(st.file_counts.begin()),
                                 std::make_move_iterator(st.file_counts.end()));
        if (retain_cap > 0 && matches.size() > retain_cap * 2) {
          std::sort(matches.begin(), matches.end(), [](const GrepMatch& a, const GrepMatch& b) {
            if (a.path != b.path) return a.path < b.path;
            return a.line_no < b.line_no;
          });
          matches.resize(retain_cap);
        }
      }
      merged_counts.reserve(total.file_counts.size());
      for (const auto& kv : total.file_counts) {
        merged_counts[to_relative_path(kv.first)] += kv.second;
      }
      for (auto& m : matches) {
        m.path = to_relative_path(m.path);
      }
    }

    const double elapsed_us = std::chrono::duration<double, std::micro>(Clock::now() - t0).count();

    auto maybe_zero_match_hint = [&]() -> std::string {
      if (total.lines_matched != 0) return {};
      if (!vq.regex && !vq.pcre && pattern_looks_like_regex(vq.pattern)) {
        return "No literal matches; pattern looks like a regex (pass regex=true to match as regex).";
      }
      if (use_indexed && session_ && !vq.case_insensitive && !vq.regex && !vq.pcre && vq.pattern.size() >= 3) {
        GrepV2Options probe_opts = sopts;
        probe_opts.case_insensitive = true;
        probe_opts.files_only = true;
        probe_opts.count_only = false;
        probe_opts.collect_file_counts = false;
        probe_opts.max_matches = 1;
        probe_opts.max_retained_matches = 0;
        const auto pst = session_->search(vq.pattern, probe_opts, nullptr);
        if (pst.files_matched > 0) {
          return "No exact-case matches; case-insensitive matches exist (pass case_insensitive=true).";
        }
      }
      return {};
    };

    if (files_only_mode || count_only_mode) {
      std::vector<std::pair<std::string, size_t>> file_entries;
      file_entries.reserve(merged_counts.size());
      for (const auto& kv : merged_counts) {
        file_entries.emplace_back(kv.first, kv.second);
      }
      if (files_only_mode) {
        std::sort(file_entries.begin(), file_entries.end(), [](const auto& a, const auto& b) {
          return a.first < b.first;
        });
      } else {
        std::sort(file_entries.begin(), file_entries.end(), [](const auto& a, const auto& b) {
          if (a.second != b.second) return a.second > b.second;
          return a.first < b.first;
        });
      }
      const size_t total_f = file_entries.size();
      const size_t f_start = std::min<size_t>(static_cast<size_t>(vq.offset), total_f);
      const size_t f_end = std::min<size_t>(f_start + static_cast<size_t>(vq.max_results), total_f);
      const bool has_more_f = f_end < total_f;
      const bool trunc_f = has_more_f || (vq.offset > 0 && (f_end - f_start) < total_f);

      Value res = Value::object();
      res.set("workspace", workspace_root_);
      res.set("pattern", vq.pattern);
      res.set("output_mode", vq.output_mode);
      res.set("mode_used", mode_used);
      if (!fallback_reason.empty()) res.set("fallback_reason", fallback_reason);
      if (count_only_mode) res.set("total_matches", total.lines_matched);
      res.set("total_files", total_f);
      res.set("returned_files", f_end - f_start);
      res.set("truncated", trunc_f);
      constexpr size_t kMaxOffset = 100000;
      if (has_more_f && f_end <= kMaxOffset) {
        res.set("next_offset", f_end);
        res.set("hint", "Pass offset=" + std::to_string(f_end) + " for the next page, or narrow with path/glob.");
      } else {
        std::string zhint = maybe_zero_match_hint();
        if (!zhint.empty()) res.set("hint", std::move(zhint));
      }
      res.set("freshness_us", freshness_us);
      res.set("elapsed_us", elapsed_us);
      res.set("total_us", freshness_us + elapsed_us);

      Value farr = Value::array();
      for (size_t i = f_start; i < f_end; ++i) {
        if (files_only_mode) {
          farr.push(file_entries[i].first);
        } else {
          Value fo = Value::object();
          fo.set("path", file_entries[i].first);
          fo.set("count", file_entries[i].second);
          farr.push(std::move(fo));
        }
      }
      res.set("files", std::move(farr));
      return res;
    }

    std::vector<std::pair<std::string, size_t>> sorted_files;
    sorted_files.reserve(merged_counts.size());
    bool trunc_per_file = false;
    for (const auto& kv : merged_counts) {
      if (kv.second > static_cast<size_t>(vq.max_per_file)) trunc_per_file = true;
      sorted_files.emplace_back(kv.first, kv.second);
    }
    std::sort(sorted_files.begin(), sorted_files.end(), [](const auto& a, const auto& b) {
      if (a.second != b.second) return a.second > b.second;
      return a.first < b.first;
    });

    std::sort(matches.begin(), matches.end(), [](const GrepMatch& a, const GrepMatch& b) {
      if (a.path != b.path) return a.path < b.path;
      return a.line_no < b.line_no;
    });

    const size_t total_available = matches.size();
    const size_t start_idx = std::min<size_t>(static_cast<size_t>(vq.offset), total_available);
    const size_t end_idx = std::min<size_t>(start_idx + static_cast<size_t>(vq.max_results), total_available);
    const bool has_more = end_idx < total_available;
    const bool trunc_max_results = has_more || (vq.offset > 0 && (end_idx - start_idx) < total_available);

    bool trunc_line_chars = false;
    for (size_t i = start_idx; i < end_idx; ++i) {
      if (matches[i].line_truncated) {
        trunc_line_chars = true;
        break;
      }
    }

    const size_t returned_count = end_idx - start_idx;
    const bool truncated = (returned_count < total.lines_matched) ||
                           trunc_max_results || trunc_per_file || trunc_line_chars;

    Value res = Value::object();
    res.set("workspace", workspace_root_);
    res.set("pattern", vq.pattern);
    res.set("mode_used", mode_used);
    if (!fallback_reason.empty()) {
      res.set("fallback_reason", fallback_reason);
    }
    res.set("total_matches", total.lines_matched);
    res.set("total_files", sorted_files.size());
    res.set("returned_matches", returned_count);
    res.set("truncated", truncated);

    Value trunc_by = Value::array();
    if (trunc_max_results) trunc_by.push("max_results");
    if (trunc_per_file) trunc_by.push("max_per_file");
    if (trunc_line_chars) trunc_by.push("max_line_chars");
    res.set("truncated_by", std::move(trunc_by));

    constexpr size_t kMaxOffset = 100000;
    const bool can_paginate_next = has_more && (end_idx <= kMaxOffset);
    if (can_paginate_next) {
      res.set("next_offset", end_idx);
    }
    if (truncated) {
      if (can_paginate_next) {
        res.set("hint",
                "Pass offset=" + std::to_string(end_idx) +
                    " for the next page, or narrow with path/glob/word.");
      } else if (has_more) {
        res.set("hint",
                "Pagination limit (offset 100000) reached; narrow with path, glob, or word filters.");
      } else if (trunc_per_file) {
        res.set("hint", "Increase max_per_file or filter to a specific file from top_files.");
      } else if (trunc_line_chars) {
        res.set("hint", "Increase max_line_chars to view untruncated lines.");
      } else {
        res.set("hint", "Narrow the search with path, glob, or word filters.");
      }
    } else {
      std::string zhint = maybe_zero_match_hint();
      if (!zhint.empty()) res.set("hint", std::move(zhint));
    }
    res.set("freshness_us", freshness_us);
    res.set("elapsed_us", elapsed_us);
    res.set("total_us", freshness_us + elapsed_us);

    Value top_files = Value::array();
    const size_t top_n = std::min<size_t>(20, sorted_files.size());
    for (size_t i = 0; i < top_n; ++i) {
      Value fo = Value::object();
      fo.set("path", sorted_files[i].first);
      fo.set("count", sorted_files[i].second);
      top_files.push(std::move(fo));
    }
    res.set("top_files", std::move(top_files));

    // Token-compact grouped-by-file response: files: [{path, count, matches: [{line, text, before?, after?}]}]
    Value files_arr = Value::array();
    size_t idx = start_idx;
    while (idx < end_idx) {
      const std::string& cur_path = matches[idx].path;
      Value fobj = Value::object();
      fobj.set("path", cur_path);
      const auto cnt_it = merged_counts.find(cur_path);
      const size_t file_total_count = (cnt_it != merged_counts.end()) ? cnt_it->second : 0;
      fobj.set("count", file_total_count);

      Value marr = Value::array();
      while (idx < end_idx && matches[idx].path == cur_path) {
        const auto& m = matches[idx];
        Value mo = Value::object();
        mo.set("line", m.line_no);
        mo.set("text", m.line);
        if (vq.context_lines > 0) {
          Value barr = Value::array();
          for (const auto& s : m.before) barr.push(s);
          mo.set("before", std::move(barr));
          Value aarr = Value::array();
          for (const auto& s : m.after) aarr.push(s);
          mo.set("after", std::move(aarr));
        }
        marr.push(std::move(mo));
        ++idx;
      }
      fobj.set("matches", std::move(marr));
      files_arr.push(std::move(fobj));
    }
    res.set("files", std::move(files_arr));
    return res;
  }

 private:
  std::string workspace_root_;
  size_t slot_id_ = 0;
  std::string active_snapshot_path_;
  std::unique_ptr<GrepV2Session> session_;
  FreshnessState freshness_;
  std::unordered_set<std::string> base_files_;
  std::unordered_set<std::string> dirty_files_;
  std::unordered_set<std::string> created_files_;
  std::unordered_set<std::string> deleted_files_;
  bool known_stale_ = false;
  bool needs_reconcile_ = false;
  size_t rebuild_count_ = 0;
  Clock::time_point indexed_at_{};
  Clock::time_point last_freshness_check_{};
  size_t files_indexed_ = 0;
  size_t bytes_indexed_ = 0;
  size_t index_bytes_ = 0;
  double build_ms_ = 0.0;
};

// ============================================================================
// WorkspaceManager: LRU cache of WorkspaceEngines + sandbox enforcement
// ============================================================================
enum class SandboxMode {
  Global,
  SingleRoot,
  MultiRoot,
};

const char* sandbox_mode_name(SandboxMode mode) noexcept {
  switch (mode) {
    case SandboxMode::Global: return "global";
    case SandboxMode::SingleRoot: return "single_root";
    case SandboxMode::MultiRoot: return "multi_root";
  }
  return "global";
}

class WorkspaceManager {
 public:
  WorkspaceManager(SandboxMode mode,
                   std::string default_root,
                   std::vector<std::string> allowed_roots,
                   size_t max_workspaces)
      : sandbox_mode_(mode),
        default_root_(std::move(default_root)),
        allowed_roots_(std::move(allowed_roots)),
        max_workspaces_(std::clamp<size_t>(max_workspaces, 1, kMaxWorkspaceSlots)) {}

  ~WorkspaceManager() {
    cache_map_.clear();
    lru_list_.clear();
    cleanup_temp_dir_signal_safe();
  }

  WorkspaceManager(const WorkspaceManager&) = delete;
  WorkspaceManager& operator=(const WorkspaceManager&) = delete;

  std::string resolve_workspace_root(
      std::optional<std::string_view> workspace_arg,
      std::optional<std::string_view> relative_base = std::nullopt) const {
    const std::string_view base = (relative_base.has_value() && !relative_base->empty())
        ? *relative_base
        : std::string_view(default_root_);
    if (!workspace_arg.has_value() || workspace_arg->empty()) {
      return std::string(base);
    }
    if (workspace_arg->find('\0') != std::string_view::npos) {
      throw std::invalid_argument("Invalid 'workspace' containing NUL byte");
    }

    std::filesystem::path input(*workspace_arg);
    std::filesystem::path combined = input.is_absolute()
        ? input
        : (std::filesystem::path(base) / input);

    const std::string canon = canonicalize_existing_directory(combined.string(), "Workspace");

    if (sandbox_mode_ != SandboxMode::Global) {
      bool allowed = false;
      for (const auto& root : allowed_roots_) {
        if (is_path_within(canon, root)) {
          allowed = true;
          break;
        }
      }
      if (!allowed) {
        throw std::invalid_argument(
            "Workspace escapes allowed roots: " + std::string(*workspace_arg));
      }
    }
    return canon;
  }

  WorkspaceEngine& get_or_create_workspace(const std::string& canon) {
    if (auto it = cache_map_.find(canon); it != cache_map_.end()) {
      lru_list_.splice(lru_list_.begin(), lru_list_, it->second);
      return *(it->second->second);
    }

    bool evicted = false;
    while (lru_list_.size() >= max_workspaces_) {
      auto& back = lru_list_.back();
      cache_map_.erase(back.first);
      lru_list_.pop_back();  // Destroys WorkspaceEngine, unlinks snapshot, frees slot!
      evicted = true;
    }
    if (evicted) {
      release_build_heap_memory();
    }

    const size_t slot_id = allocate_slot();
    auto eng = std::make_unique<WorkspaceEngine>(canon, slot_id);
    lru_list_.emplace_front(canon, std::move(eng));
    cache_map_[canon] = lru_list_.begin();
    return *(lru_list_.front().second);
  }

  WorkspaceEngine& resolve_workspace(
      std::optional<std::string_view> workspace_arg,
      std::optional<std::string_view> relative_base = std::nullopt) {
    return get_or_create_workspace(resolve_workspace_root(workspace_arg, relative_base));
  }

  Value handle_search(const Value& args) {
    // Validate query args and target paths BEFORE touching or evicting the LRU workspace cache.
    const ValidatedSearchArgs vq = validate_search_query_args(
        args, /*max_results=*/50, /*max_per_file=*/10, /*max_line_chars=*/300, /*mode=*/"auto");
    const std::string canon = resolve_workspace_root(extract_optional_workspace(args));
    std::vector<ResolvedPath> targets = resolve_search_targets(canon, vq.raw_paths);
    auto& eng = get_or_create_workspace(canon);
    return eng.execute_validated_search(vq, std::move(targets), /*skip_freshness_check=*/false);
  }

  Value handle_files(const Value& args) {
    // Validate ALL arguments and target path BEFORE touching or evicting the LRU cache.
    const auto t0 = Clock::now();
    const ValidatedFilesArgs vf = validate_files_args(args);
    const std::string canon = resolve_workspace_root(extract_optional_workspace(args));
    const ResolvedPath target = resolve_workspace_path_for_root(canon, vf.raw_path);

    std::error_code target_ec;
    const bool explicit_regular_file =
        !target.rel_path.empty() && std::filesystem::is_regular_file(target.abs_path, target_ec) && !target_ec;

    if (!vf.include_ignored && !vf.include_hidden && !explicit_regular_file) {
      if (auto it = cache_map_.find(canon); it != cache_map_.end() && it->second->second->has_session()) {
        lru_list_.splice(lru_list_.begin(), lru_list_, it->second);
        return it->second->second->handle_validated_files(vf, target, t0);
      }
    }
    // include_ignored=true or uncached workspace: stream directly without populating/evicting LRU!
    return run_streaming_files_for_root(canon, vf, target, t0);
  }

  Value handle_index_status(const Value& args) {
    validate_known_keys(args, {"workspace", "cwd", "rebuild"}, "sup_index_status");
    bool rebuild = false;
    if (const Value* v = args.get("rebuild")) {
      if (!v->is_bool()) throw std::invalid_argument("'rebuild' must be a boolean");
      rebuild = v->as_bool();
    }

    const std::string target_canon = resolve_workspace_root(extract_optional_workspace(args));

    Value target_summary;
    if (rebuild) {
      auto& eng = get_or_create_workspace(target_canon);
      eng.ensure_fresh_index(true);
      target_summary = eng.build_status_summary(/*check_disk=*/true, /*force_stale_check=*/true);
    } else if (auto it = cache_map_.find(target_canon); it != cache_map_.end()) {
      target_summary = it->second->second->build_status_summary(/*check_disk=*/true, /*force_stale_check=*/true);
    } else {
      // Read-only status on an uncached workspace must NOT populate or evict the LRU cache!
      target_summary = build_uncached_status_summary(target_canon);
    }

    Value res = target_summary;
    res.set("default_root", default_root_);
    res.set("sandbox_mode", sandbox_mode_name(sandbox_mode_));

    Value roots = Value::array();
    for (const auto& r : allowed_roots_) roots.push(r);
    res.set("allowed_roots", std::move(roots));

    Value cached = Value::array();
    for (auto& entry : lru_list_) {
      if (entry.first == target_canon) {
        // Reuse already-computed target summary instead of double-stat'ing freshness.
        cached.push(target_summary);
      } else {
        // Non-target cached workspaces return cached metadata only (no cross-repo stat sweeps).
        cached.push(entry.second->build_status_summary(/*check_disk=*/false, /*force_stale_check=*/false));
      }
    }
    res.set("cached_workspaces", std::move(cached));
    return res;
  }

  Value handle_search_batch(const Value& args) {
    validate_known_keys(
        args,
        {"workspace", "cwd", "queries", "patterns",
         "path", "paths", "glob", "globs", "type",
         "case_insensitive", "regex", "pcre", "word",
         "context_lines", "max_results", "max_per_file", "max_line_chars",
         "output_mode", "include_hidden", "include_ignored", "mode"},
        "sup_search_batch");
    const Value* qv = args.get("queries");
    const Value* pv = args.get("patterns");
    if (qv && pv) {
      throw std::invalid_argument("Specify either 'queries' or alias 'patterns', not both");
    }
    const Value* list_v = qv ? qv : pv;
    if (!list_v || !list_v->is_array()) {
      throw std::invalid_argument("'queries' (or alias 'patterns') is required and must be an array of 1..25 query objects or pattern strings");
    }
    const auto& queries = list_v->as_array();
    if (queries.empty() || queries.size() > 25) {
      throw std::invalid_argument("'queries' must contain between 1 and 25 query entries");
    }

    const int64_t shared_max_line_chars = parse_strict_int_param(args, "max_line_chars", 300, 40, 2000);
    const int64_t shared_max_results = parse_strict_int_param(args, "max_results", 20, 1, 500);
    const int64_t shared_max_per_file = parse_strict_int_param(args, "max_per_file", 5, 1, 200);
    // Validate top-level batch defaults eagerly before resolving workspaces or mutating LRU.
    if (const Value* v = args.get("context_lines")) {
      (void)parse_strict_int_param(args, "context_lines", 0, 0, 20);
      (void)v;
    }
    for (const char* bk : {"case_insensitive", "regex", "pcre", "word", "include_hidden", "include_ignored"}) {
      if (const Value* v = args.get(bk); v && !v->is_bool()) {
        throw std::invalid_argument(std::string("'") + bk + "' must be a boolean");
      }
    }
    if (const Value* v = args.get("output_mode")) {
      if (!v->is_string()) throw std::invalid_argument("'output_mode' must be a string");
      const auto& om = v->as_string();
      if (om != "content" && om != "files_with_matches" && om != "count") {
        throw std::invalid_argument("'output_mode' must be one of 'content', 'files_with_matches', or 'count'");
      }
    }
    if (const Value* v = args.get("path"); v && !v->is_string()) {
      throw std::invalid_argument("'path' must be a string");
    }
    if (const Value* v = args.get("paths")) {
      if (!v->is_array()) throw std::invalid_argument("'paths' must be an array of strings");
      for (const auto& elem : v->as_array()) {
        if (!elem.is_string()) throw std::invalid_argument("'paths' entries must be strings");
      }
    }
    if (const Value* v = args.get("glob"); v && !v->is_string()) {
      throw std::invalid_argument("'glob' must be a string");
    }
    if (const Value* v = args.get("globs")) {
      if (!v->is_array()) throw std::invalid_argument("'globs' must be an array of strings");
      for (const auto& elem : v->as_array()) {
        if (!elem.is_string()) throw std::invalid_argument("'globs' entries must be strings");
      }
    }
    if (const Value* v = args.get("type")) {
      if (!v->is_string()) throw std::invalid_argument("'type' must be a string");
      if (!v->as_string().empty()) {
        std::vector<std::string> check_globs;
        if (!splm::fast::expand_type_to_globs(v->as_string(), check_globs)) {
          throw std::invalid_argument("Unknown file type: '" + v->as_string() + "'");
        }
      }
    }
    std::string shared_mode = "auto";
    if (const Value* v = args.get("mode")) {
      if (!v->is_string()) throw std::invalid_argument("'mode' must be a string");
      shared_mode = v->as_string();
    }
    if (shared_mode != "auto" && shared_mode != "indexed" && shared_mode != "live") {
      throw std::invalid_argument("'mode' must be one of 'auto', 'indexed', or 'live'");
    }

    const auto batch_ws_arg = extract_optional_workspace(args);
    std::optional<std::string> batch_ws_canon;
    if (batch_ws_arg.has_value()) {
      batch_ws_canon = resolve_workspace_root(batch_ws_arg);
    }

    auto apply_batch_defaults = [&](Value& q_obj) {
      if (!q_obj.get("path") && !q_obj.get("paths")) {
        if (const Value* v = args.get("path")) q_obj.set("path", *v);
        if (const Value* v = args.get("paths")) q_obj.set("paths", *v);
      }
      if (!q_obj.get("glob") && !q_obj.get("globs")) {
        if (const Value* v = args.get("glob")) q_obj.set("glob", *v);
        if (const Value* v = args.get("globs")) q_obj.set("globs", *v);
      }
      for (const char* k : {"type", "case_insensitive", "regex", "pcre", "word",
                            "context_lines", "output_mode", "include_hidden", "include_ignored"}) {
        if (!q_obj.get(k)) {
          if (const Value* v = args.get(k)) q_obj.set(k, *v);
        }
      }
    };

    const auto t0 = Clock::now();
    std::unordered_set<std::string> freshness_checked;
    std::unordered_map<std::string, std::string> freshness_errors;
    double total_freshness_us = 0.0;
    Value results = Value::array();

    for (const auto& raw_q : queries) {
      try {
        Value merged_q;
        if (raw_q.is_string()) {
          merged_q = Value::object();
          merged_q.set("pattern", raw_q.as_string());
        } else if (raw_q.is_object()) {
          merged_q = raw_q;
        } else {
          throw std::invalid_argument("Each entry in 'queries' must be a query object or pattern string");
        }
        apply_batch_defaults(merged_q);
        const Value& q = merged_q;
        // Validate ALL query arguments BEFORE resolving workspace / touching LRU / building index!
        const ValidatedSearchArgs vq = validate_search_query_args(
            q, shared_max_results, shared_max_per_file, shared_max_line_chars, shared_mode, "sup_search_batch.queries[]");
        const auto query_ws_arg = extract_optional_workspace(q);
        const std::optional<std::string_view> rel_base =
            batch_ws_canon.has_value()
                ? std::optional<std::string_view>(*batch_ws_canon)
                : std::nullopt;
        const std::string eff_canon = resolve_workspace_root(query_ws_arg, rel_base);
        std::vector<ResolvedPath> targets = resolve_search_targets(eff_canon, vq.raw_paths);

        WorkspaceEngine& eng = get_or_create_workspace(eff_canon);

        double q_freshness_us = 0.0;
        std::string q_fallback_reason;
        if (vq.use_indexed) {
          if (auto err_it = freshness_errors.find(eff_canon); err_it != freshness_errors.end()) {
            if (vq.mode == "auto") {
              q_fallback_reason = err_it->second;
            } else {
              throw std::runtime_error(err_it->second);
            }
          } else if (!freshness_checked.contains(eff_canon) || !eng.has_session()) {
            const auto tf0 = Clock::now();
            try {
              eng.ensure_fresh_index(false);
              freshness_checked.insert(eff_canon);
            } catch (const std::exception& e) {
              freshness_errors[eff_canon] = e.what();
              if (vq.mode == "auto") {
                q_fallback_reason = e.what();
              } else {
                q_freshness_us = std::chrono::duration<double, std::micro>(Clock::now() - tf0).count();
                total_freshness_us += q_freshness_us;
                throw;
              }
            }
            q_freshness_us = std::chrono::duration<double, std::micro>(Clock::now() - tf0).count();
            total_freshness_us += q_freshness_us;
          }
        }

        results.push(eng.execute_validated_search(
            vq, std::move(targets), /*skip_freshness_check=*/true,
            q_freshness_us, std::move(q_fallback_reason)));
      } catch (const std::exception& e) {
        Value err_obj = Value::object();
        std::string pat;
        if (raw_q.is_string()) {
          pat = raw_q.as_string();
        } else if (raw_q.is_object()) {
          if (const Value* pat_p = raw_q.get("pattern"); pat_p && pat_p->is_string()) {
            pat = pat_p->as_string();
          } else if (const Value* qry_p = raw_q.get("query"); qry_p && qry_p->is_string()) {
            pat = qry_p->as_string();
          }
        }
        err_obj.set("pattern", pat);
        err_obj.set("error", std::string(e.what()));
        results.push(std::move(err_obj));
      }
    }
    const double elapsed_us = std::chrono::duration<double, std::micro>(Clock::now() - t0).count();

    Value res = Value::object();
    res.set("freshness_us", total_freshness_us);
    res.set("elapsed_us", elapsed_us);
    res.set("query_count", queries.size());
    res.set("results", std::move(results));
    return res;
  }

 private:
  size_t allocate_slot() const {
    for (size_t i = 0; i < kMaxWorkspaceSlots; ++i) {
      if (!g_slot_active[i].load(std::memory_order_acquire)) {
        return i;
      }
    }
    throw std::runtime_error("Internal error: no free workspace snapshot slots available");
  }

  SandboxMode sandbox_mode_;
  std::string default_root_;
  std::vector<std::string> allowed_roots_;
  size_t max_workspaces_;

  using CacheEntry = std::pair<std::string, std::unique_ptr<WorkspaceEngine>>;
  std::list<CacheEntry> lru_list_;
  std::unordered_map<std::string, std::list<CacheEntry>::iterator> cache_map_;
};

bool send_json(const Value& msg) {
  std::string line = splm::json::dump(msg);
  line.push_back('\n');
  const size_t written = std::fwrite(line.data(), 1, line.size(), stdout);
  const int flush_rc = std::fflush(stdout);
  return (written == line.size()) && (flush_rc == 0) && !std::ferror(stdout);
}

Value make_rpc_result(const Value& id, Value result) {
  Value resp = Value::object();
  resp.set("jsonrpc", "2.0");
  resp.set("id", id);
  resp.set("result", std::move(result));
  return resp;
}

Value make_rpc_error(const Value& id, int code, const std::string& message) {
  Value err = Value::object();
  err.set("code", code);
  err.set("message", message);
  Value resp = Value::object();
  resp.set("jsonrpc", "2.0");
  resp.set("id", id);
  resp.set("error", std::move(err));
  return resp;
}

Value make_tool_response(const std::string& text, bool is_error) {
  Value item = Value::object();
  item.set("type", "text");
  item.set("text", text);
  Value content = Value::array();
  content.push(std::move(item));
  Value res = Value::object();
  res.set("content", std::move(content));
  res.set("isError", is_error);
  return res;
}

bool is_valid_rpc_id(const Value* id_ptr) noexcept {
  if (id_ptr == nullptr) return true;  // notification
  return id_ptr->is_string() || id_ptr->is_int() || id_ptr->is_null();
}

int parse_cli_int(std::string_view val, const char* flag) {
  int out = 0;
  auto [ptr, ec] = std::from_chars(val.data(), val.data() + val.size(), out);
  if (ec != std::errc{} || ptr != val.data() + val.size()) {
    throw std::invalid_argument(std::string("Invalid integer for ") + flag + ": " + std::string(val));
  }
  return out;
}

}  // namespace

int main(int argc, char** argv) try {
  if (argc == 4 && std::strcmp(argv[1], "--internal-build-snapshot") == 0) {
    try {
      GrepV2Options idx_opts;
      idx_opts.snapshot = true;
      idx_opts.no_ignore = false;
      idx_opts.skip_hidden = true;
      idx_opts.skip_binary = true;
      idx_opts.use_aot_policy = true;
      const IndexV2Stats st = build_trigram_index_v2(argv[2], argv[3], idx_opts);
      std::printf("%zu %zu %zu %zu %zu %.6f\n",
                  st.files_indexed, st.bytes_indexed, st.unique_trigrams,
                  st.total_postings, st.index_bytes, st.elapsed_ms);
      std::fflush(stdout);
      return 0;
    } catch (const std::exception& e) {
      std::fprintf(stderr, "%s\n", e.what());
      return 1;
    }
  }
  init_self_executable(argc > 0 ? argv[0] : nullptr);

  bool allow_any = false;
  size_t max_workspaces = kDefaultMaxWorkspaces;
  std::vector<std::string> positional_roots;
  std::vector<std::string> flag_roots;

  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    if (a == "-V" || a == "--version") {
      std::printf("sup-mcp %s\n", SUP_VERSION);
      return 0;
    } else if (a == "-h" || a == "--help") {
      usage(argv[0]);
      return 0;
    } else if (a == "--allow-any") {
      allow_any = true;
    } else if (a == "--allow-root") {
      if (i + 1 >= argc) {
        std::fprintf(stderr, "sup-mcp: missing value for --allow-root\n");
        usage(argv[0]);
        return 2;
      }
      flag_roots.emplace_back(argv[++i]);
    } else if (a.rfind("--allow-root=", 0) == 0) {
      std::string v = a.substr(13);
      if (v.empty()) {
        std::fprintf(stderr, "sup-mcp: empty value for --allow-root\n");
        usage(argv[0]);
        return 2;
      }
      flag_roots.push_back(std::move(v));
    } else if (a == "--max-workspaces") {
      if (i + 1 >= argc) {
        std::fprintf(stderr, "sup-mcp: missing value for --max-workspaces\n");
        usage(argv[0]);
        return 2;
      }
      int n = parse_cli_int(argv[++i], "--max-workspaces");
      if (n < 1 || n > static_cast<int>(kMaxWorkspaceSlots)) {
        throw std::invalid_argument(
            "--max-workspaces must be between 1 and " +
            std::to_string(kMaxWorkspaceSlots) + " (got " + std::to_string(n) + ")");
      }
      max_workspaces = static_cast<size_t>(n);
    } else if (a.rfind("--max-workspaces=", 0) == 0) {
      int n = parse_cli_int(std::string_view(a).substr(17), "--max-workspaces");
      if (n < 1 || n > static_cast<int>(kMaxWorkspaceSlots)) {
        throw std::invalid_argument(
            "--max-workspaces must be between 1 and " +
            std::to_string(kMaxWorkspaceSlots) + " (got " + std::to_string(n) + ")");
      }
      max_workspaces = static_cast<size_t>(n);
    } else if (!a.empty() && a[0] == '-') {
      std::fprintf(stderr, "sup-mcp: unknown option '%s'\n", a.c_str());
      usage(argv[0]);
      return 2;
    } else {
      positional_roots.push_back(std::move(a));
    }
  }

  SandboxMode sandbox_mode = SandboxMode::Global;
  std::string default_root;
  std::vector<std::string> allowed_roots;

  if (allow_any) {
    if (!flag_roots.empty()) {
      throw std::invalid_argument("Cannot combine --allow-any with --allow-root");
    }
    if (positional_roots.size() > 1) {
      throw std::invalid_argument("--allow-any accepts at most one optional default_root");
    }
    sandbox_mode = SandboxMode::Global;
    default_root = canonicalize_existing_directory(
        positional_roots.empty() ? std::string(".") : positional_roots[0],
        "Default workspace root");
  } else {
    std::vector<std::string> raw_roots;
    raw_roots.reserve(positional_roots.size() + flag_roots.size());
    for (auto& r : positional_roots) raw_roots.push_back(std::move(r));
    for (auto& r : flag_roots) raw_roots.push_back(std::move(r));

    if (raw_roots.empty()) {
      default_root = canonicalize_existing_directory(".", "Default workspace root");
      allowed_roots.push_back(default_root);
      sandbox_mode = SandboxMode::SingleRoot;
    } else {
      std::unordered_set<std::string> seen;
      for (const auto& r : raw_roots) {
        std::string canon = canonicalize_existing_directory(r, "Workspace root");
        if (seen.insert(canon).second) {
          allowed_roots.push_back(std::move(canon));
        }
      }
      default_root = allowed_roots.front();
      sandbox_mode = (allowed_roots.size() == 1)
          ? SandboxMode::SingleRoot
          : SandboxMode::MultiRoot;
    }
  }

  // Create private 0700 mkdtemp directory BEFORE installing signal handlers.
  init_private_temp_dir();
  std::signal(SIGPIPE, SIG_IGN);
  std::signal(SIGINT, signal_handler);
  std::signal(SIGTERM, signal_handler);
  std::signal(SIGHUP, signal_handler);

  WorkspaceManager manager(sandbox_mode, std::move(default_root),
                           std::move(allowed_roots), max_workspaces);

  splm::telemetry::McpCallCounts telemetry_mcp_counts;
  auto last_telemetry_check = Clock::now();
  // Fire opt-in daily ping at most once per 24h (zero-op when disabled).
  splm::telemetry::maybe_ping(SUP_VERSION, "mcp", &telemetry_mcp_counts);

  std::ios::sync_with_stdio(false);
  std::cin.tie(nullptr);

  std::string line;
  while (std::getline(std::cin, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (line.empty()) continue;

    std::string parse_err;
    auto parsed = splm::json::parse(line, &parse_err);
    if (!parsed) {
      if (!send_json(make_rpc_error(Value(nullptr), -32700,
                                    parse_err.empty() ? "Parse error" : ("Parse error: " + parse_err)))) {
        break;
      }
      continue;
    }
    if (!parsed->is_object()) {
      if (!send_json(make_rpc_error(Value(nullptr), -32600,
                                    "Invalid Request: JSON-RPC message must be an object"))) {
        break;
      }
      continue;
    }

    const Value& req = *parsed;
    const Value* id_ptr = req.get("id");
    if (!is_valid_rpc_id(id_ptr)) {
      if (!send_json(make_rpc_error(Value(nullptr), -32600,
                                    "Invalid Request: 'id' must be a string, integer, or null"))) {
        break;
      }
      continue;
    }
    const Value resp_id = id_ptr ? *id_ptr : Value(nullptr);

    const Value* jrpc_ptr = req.get("jsonrpc");
    if (!jrpc_ptr || !jrpc_ptr->is_string() || jrpc_ptr->as_string() != "2.0") {
      if (!send_json(make_rpc_error(resp_id, -32600, "Invalid Request: 'jsonrpc' must be '2.0'"))) {
        break;
      }
      continue;
    }

    const Value* method_ptr = req.get("method");
    if (!method_ptr || !method_ptr->is_string()) {
      if (!send_json(make_rpc_error(resp_id, -32600, "Invalid Request: missing or non-string 'method'"))) {
        break;
      }
      continue;
    }
    const std::string& method = method_ptr->as_string();
    const Value empty_obj = Value::object();
    const Value& params = (req.get("params") && req.get("params")->is_object())
        ? *req.get("params")
        : empty_obj;

    // Notifications (no id, or notifications/*): do not send a response
    if (id_ptr == nullptr || method == "notifications/initialized" ||
        method.rfind("notifications/", 0) == 0) {
      continue;
    }

    if (method == "initialize") {
      std::string proto = "2025-06-18";
      if (const Value* pv = params.get("protocolVersion"); pv && pv->is_string()) {
        const std::string& client_proto = pv->as_string();
        if (client_proto == "2024-11-05" || client_proto == "2025-03-26" ||
            client_proto == "2025-06-18") {
          proto = client_proto;
        }
      }
      Value caps = Value::object();
      caps.set("tools", Value::object());
      Value info = Value::object();
      info.set("name", "sup-mcp");
      info.set("version", SUP_VERSION);
      Value res = Value::object();
      res.set("protocolVersion", proto);
      res.set("capabilities", std::move(caps));
      res.set("serverInfo", std::move(info));
      res.set("instructions",
              "Prefer sup_search_batch for 2-25 searches in one call: "
              "{\"queries\":[\"foo\",\"bar\"],\"workspace\":\"/abs/path\",\"type\":\"ts\",\"output_mode\":\"files_with_matches\"} "
              "(queries[] accepts objects or plain strings; aliases query/cwd/patterns and batch-level path/glob/type/output_mode/regex/word/include_hidden defaults are supported). "
              "Use sup_search for 1 search: {\"pattern\":\"foo\",\"workspace\":\"/abs/path\",\"path\":\"src\",\"glob\":\"*.ts\",\"type\":\"ts\",\"output_mode\":\"content\",\"regex\":false,\"word\":false,\"context_lines\":0}. "
              "Use output_mode='files_with_matches' or 'count' during discovery to save context tokens. "
              "Use sup_files to list files: {\"workspace\":\"/abs/path\",\"path\":\"src\",\"glob\":\"*.ts\",\"type\":\"ts\",\"include_hidden\":false}. "
              "Never call sup_index_status before searching: workspaces auto-index in milliseconds and verify file freshness with zero staleness on every query.");
      if (!send_json(make_rpc_result(*id_ptr, std::move(res)))) break;
      continue;
    }

    if (method == "ping") {
      if (!send_json(make_rpc_result(*id_ptr, Value::object()))) break;
      continue;
    }

    if (method == "tools/list") {
      if (!send_json(make_rpc_result(*id_ptr, build_tools_list()))) break;
      continue;
    }

    if (method == "tools/call") {
      const Value* name_v = params.get("name");
      if (!name_v || !name_v->is_string()) {
        if (!send_json(make_rpc_error(*id_ptr, -32602, "Invalid params: missing tool 'name'"))) break;
        continue;
      }
      const std::string& tool_name = name_v->as_string();
      const Value& tool_args = (params.get("arguments") && params.get("arguments")->is_object())
          ? *params.get("arguments")
          : empty_obj;

      if (tool_name != "sup_search" && tool_name != "sup_search_batch" &&
          tool_name != "sup_files" && tool_name != "sup_index_status") {
        if (!send_json(make_rpc_error(*id_ptr, -32602, "Invalid params: unknown tool '" + tool_name + "'"))) break;
        continue;
      }

      try {
        Value tool_out;
        if (tool_name == "sup_search") {
          tool_out = manager.handle_search(tool_args);
          ++telemetry_mcp_counts.sup_search;
        } else if (tool_name == "sup_search_batch") {
          tool_out = manager.handle_search_batch(tool_args);
          ++telemetry_mcp_counts.sup_search_batch;
        } else if (tool_name == "sup_files") {
          tool_out = manager.handle_files(tool_args);
          ++telemetry_mcp_counts.sup_files;
        } else {
          tool_out = manager.handle_index_status(tool_args);
          ++telemetry_mcp_counts.sup_index_status;
        }
        if (!send_json(make_rpc_result(*id_ptr, make_tool_response(splm::json::dump(tool_out), false)))) {
          break;
        }

        // For long-lived MCP servers, check at most every 15 minutes in memory (0 syscalls per query).
        const auto now_tp = Clock::now();
        if (now_tp - last_telemetry_check >= std::chrono::minutes(15)) {
          last_telemetry_check = now_tp;
          splm::telemetry::maybe_ping(SUP_VERSION, "mcp", &telemetry_mcp_counts);
        }
      } catch (const std::exception& e) {
        if (!send_json(make_rpc_result(*id_ptr, make_tool_response(std::string("Error: ") + e.what(), true)))) {
          break;
        }
      }
      continue;
    }

    if (!send_json(make_rpc_error(*id_ptr, -32601, "Method not found: " + method))) break;
  }

  // On clean shutdown, attempt a daily ping if due, otherwise persist pending MCP totals locally.
  splm::telemetry::maybe_ping(SUP_VERSION, "mcp", &telemetry_mcp_counts);
  splm::telemetry::flush_pending_mcp_calls(telemetry_mcp_counts);
  return 0;
} catch (const std::exception& e) {
  cleanup_temp_dir_signal_safe();
  std::fprintf(stderr, "sup-mcp: %s\n", e.what());
  return 2;
}
