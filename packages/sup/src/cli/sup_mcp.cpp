// sup-mcp (Superior): Native Zero-Dependency C++23 MCP Server over stdio JSON-RPC 2.0.
// Built for AI Coding Agents (Claude Code, Cursor, Antigravity, Codex):
//   - Warm auto-managed SPLMIDX2 --snapshot index in memory (microsecond queries)
//   - Automatic stat()-based freshness detection (zero silent staleness on edits/creates/deletes/.gitignore)
//   - Hierarchical .gitignore + glob filtering + strict workspace path-traversal sandbox
//   - 4 tools: sup_search, sup_search_batch, sup_files, sup_index_status
//   - Zero third-party runtime/build dependencies; logs strictly to stderr, JSON-RPC on stdout

#include "splm/grep_v2.hpp"
#include "splm/fast/mini_json.hpp"
#include "splm/fast/path_filter.hpp"

#include <algorithm>
#include <atomic>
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
#include <memory>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_map>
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
// Private 0700 mkdtemp directory + 100% async-signal-safe cleanup state
// ============================================================================
static char g_tmp_dir[PATH_MAX] = {};
static std::atomic<bool> g_tmp_ready{false};
static std::atomic<uint64_t> g_snap_gen{0};

size_t format_snap_path_signal_safe(char* dst, size_t cap, uint64_t gen) noexcept {
  size_t dlen = 0;
  while (dlen < PATH_MAX && g_tmp_dir[dlen] != '\0') ++dlen;
  // "/s_" + up to 20 digits + ".idx" + '\0' = 28 bytes
  if (dlen == 0 || dlen + 28 >= cap) return 0;

  std::memcpy(dst, g_tmp_dir, dlen);
  size_t pos = dlen;
  dst[pos++] = '/';
  dst[pos++] = 's';
  dst[pos++] = '_';

  char digits[24];
  size_t nd = 0;
  uint64_t v = gen;
  do {
    digits[nd++] = static_cast<char>('0' + (v % 10u));
    v /= 10u;
  } while (v > 0);
  while (nd > 0) dst[pos++] = digits[--nd];

  dst[pos++] = '.';
  dst[pos++] = 'i';
  dst[pos++] = 'd';
  dst[pos++] = 'x';
  dst[pos] = '\0';
  return pos;
}

void cleanup_temp_dir_signal_safe() noexcept {
  if (!g_tmp_ready.load(std::memory_order_acquire)) return;
  const uint64_t gen = g_snap_gen.load(std::memory_order_acquire);
  char buf[PATH_MAX];
  if (gen > 0) {
    if (format_snap_path_signal_safe(buf, sizeof(buf), gen) > 0) {
      ::unlink(buf);
    }
    if (gen > 1 && format_snap_path_signal_safe(buf, sizeof(buf), gen - 1) > 0) {
      ::unlink(buf);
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
  // Ensure strict 0700 permissions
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

void usage(const char* argv0) {
  std::fprintf(stderr,
               "sup-mcp (Superior %s) - Native Zero-Dependency MCP Server for AI Coding Agents\n"
               "Usage:\n"
               "  %s [workspace_root]\n"
               "  %s -V, --version\n"
               "  %s -h, --help\n"
               "\nProtocol: MCP over stdio JSON-RPC 2.0 (newline-delimited JSON).\n"
               "Tools: sup_search, sup_search_batch, sup_files, sup_index_status\n",
               SUP_VERSION, argv0, argv0, argv0);
}

// Helper: make JSON Schema property helpers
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

Value build_tools_list() {
  Value tools = Value::array();

  // 1. sup_search
  {
    Value t = Value::object();
    t.set("name", "sup_search");
    t.set("description",
          "Search code across the workspace using Superior's warm AOT trigram snapshot or live NEON/AVX2 scanner. "
          "Respects .gitignore by default, automatically refreshes on file edits, and returns deterministic sorted matches with pagination.");

    Value schema = Value::object();
    schema.set("type", "object");
    Value props = Value::object();
    props.set("pattern", schema_prop("string", "Search pattern (literal by default; regex if regex=true or pcre=true)."));
    props.set("path", schema_prop("string", "Optional relative file or directory path within the workspace."));
    props.set("paths", schema_string_array_prop("Optional list of relative file or directory paths within the workspace."));
    props.set("glob", schema_prop("string", "Optional include/exclude glob (prefix '!' to exclude)."));
    props.set("globs", schema_string_array_prop("Optional list of include/exclude globs."));
    props.set("case_insensitive", schema_prop("boolean", "Case-insensitive search (default false)."));
    props.set("regex", schema_prop("boolean", "Interpret pattern as regular expression (default false)."));
    props.set("pcre", schema_prop("boolean", "Enable PCRE2 lookarounds/backreferences (default false)."));
    props.set("word", schema_prop("boolean", "Whole-word boundary matching (default false)."));
    props.set("context_lines", schema_prop("integer", "Number of context lines before/after each match (0..20, default 0)."));
    props.set("max_results", schema_prop("integer", "Maximum matches to return (1..500, default 50)."));
    props.set("max_per_file", schema_prop("integer", "Maximum matches returned per file (1..200, default 10)."));
    props.set("max_line_chars", schema_prop("integer", "Truncate emitted line text at N bytes with '...' (40..2000, default 300)."));
    props.set("offset", schema_prop("integer", "Pagination offset into deterministic sorted matches (0..100000, default 0)."));
    props.set("mode", schema_prop("string", "Search mode: 'auto' (default), 'indexed', or 'live'."));
    props.set("include_ignored", schema_prop("boolean", "Include .gitignore-ignored and hidden files (default false; requires mode 'auto' or 'live')."));
    schema.set("properties", std::move(props));
    Value req = Value::array();
    req.push("pattern");
    schema.set("required", std::move(req));
    t.set("inputSchema", std::move(schema));
    tools.push(std::move(t));
  }

  // 2. sup_search_batch
  {
    Value t = Value::object();
    t.set("name", "sup_search_batch");
    t.set("description",
          "Run 1..25 search queries in a single round-trip against the warm in-memory snapshot session. "
          "Per-query errors are returned inline without failing sibling queries.");

    Value schema = Value::object();
    schema.set("type", "object");
    Value props = Value::object();

    Value qprops = Value::object();
    qprops.set("pattern", schema_prop("string", "Search pattern."));
    qprops.set("case_insensitive", schema_prop("boolean", "Case-insensitive search."));
    qprops.set("regex", schema_prop("boolean", "Regular expression mode."));
    qprops.set("pcre", schema_prop("boolean", "PCRE2 mode."));
    qprops.set("word", schema_prop("boolean", "Whole-word matching."));
    qprops.set("glob", schema_prop("string", "Single include/exclude glob."));
    qprops.set("globs", schema_string_array_prop("List of include/exclude globs."));
    qprops.set("path", schema_prop("string", "Relative path filter."));
    qprops.set("paths", schema_string_array_prop("Relative path filters."));
    qprops.set("context_lines", schema_prop("integer", "Context lines (0..20, default 0)."));
    qprops.set("max_results", schema_prop("integer", "Max results for this query (1..500, default 20)."));
    qprops.set("max_per_file", schema_prop("integer", "Max results per file for this query (1..200, default 5)."));
    qprops.set("offset", schema_prop("integer", "Pagination offset (0..100000, default 0)."));
    qprops.set("include_ignored", schema_prop("boolean", "Include ignored files (default false)."));

    Value qitem = Value::object();
    qitem.set("type", "object");
    qitem.set("properties", std::move(qprops));
    Value qreq = Value::array();
    qreq.push("pattern");
    qitem.set("required", std::move(qreq));

    Value queries_prop = Value::object();
    queries_prop.set("type", "array");
    queries_prop.set("minItems", 1);
    queries_prop.set("maxItems", 25);
    queries_prop.set("items", std::move(qitem));
    queries_prop.set("description", "Array of 1..25 search query objects.");
    props.set("queries", std::move(queries_prop));
    props.set("max_line_chars", schema_prop("integer", "Shared line truncation limit (40..2000, default 300)."));
    props.set("mode", schema_prop("string", "Shared search mode: 'auto' (default), 'indexed', or 'live'."));
    schema.set("properties", std::move(props));
    Value req = Value::array();
    req.push("queries");
    schema.set("required", std::move(req));
    t.set("inputSchema", std::move(schema));
    tools.push(std::move(t));
  }

  // 3. sup_files
  {
    Value t = Value::object();
    t.set("name", "sup_files");
    t.set("description",
          "List workspace files respecting .gitignore and optional glob/path filters.");
    Value schema = Value::object();
    schema.set("type", "object");
    Value props = Value::object();
    props.set("path", schema_prop("string", "Optional relative directory or file path within the workspace."));
    props.set("glob", schema_prop("string", "Optional include/exclude glob."));
    props.set("globs", schema_string_array_prop("Optional list of include/exclude globs."));
    props.set("max_files", schema_prop("integer", "Maximum files to return (1..5000, default 200)."));
    props.set("include_ignored", schema_prop("boolean", "Include .gitignore-ignored and hidden files (default false)."));
    schema.set("properties", std::move(props));
    t.set("inputSchema", std::move(schema));
    tools.push(std::move(t));
  }

  // 4. sup_index_status
  {
    Value t = Value::object();
    t.set("name", "sup_index_status");
    t.set("description",
          "Report status and freshness of the warm in-memory SPLMIDX2 snapshot index, optionally triggering a rebuild.");
    Value schema = Value::object();
    schema.set("type", "object");
    Value props = Value::object();
    props.set("rebuild", schema_prop("boolean", "Force rebuild of the warm workspace snapshot index (default false)."));
    schema.set("properties", std::move(props));
    t.set("inputSchema", std::move(schema));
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

  auto is_same_or_child = [](const std::string& child, const std::string& parent) noexcept {
    if (child == parent) return true;
    if (parent == "/") return !child.empty() && child[0] == '/';
    return child.size() > parent.size() &&
           child[parent.size()] == '/' &&
           child.compare(0, parent.size(), parent) == 0;
  };

  std::vector<Item> kept;
  kept.reserve(items.size());
  for (auto& it : items) {
    if (!kept.empty() && is_same_or_child(it.rp.abs_path, kept.back().rp.abs_path)) {
      continue;
    }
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

struct StatStamp {
  std::string abs_path;
  int64_t mtime_ns = 0;
  int64_t size = 0;  // -1 for directories
};

struct FreshnessState {
  std::vector<StatStamp> dirs;
  std::vector<StatStamp> ignore_files;
  std::vector<StatStamp> files;

  size_t total_entries() const noexcept {
    return dirs.size() + ignore_files.size() + files.size();
  }
};

class WorkspaceEngine {
 public:
  explicit WorkspaceEngine(const std::string& root) {
    std::error_code ec;
    std::filesystem::path p(root);
    if (!std::filesystem::exists(p, ec) || !std::filesystem::is_directory(p, ec)) {
      throw std::runtime_error("Workspace root does not exist or is not a directory: " + root);
    }
    auto canon = std::filesystem::weakly_canonical(p, ec);
    workspace_root_ = ec ? p.lexically_normal().string() : canon.string();
    while (workspace_root_.size() > 1 && workspace_root_.back() == '/') {
      workspace_root_.pop_back();
    }
  }

  ~WorkspaceEngine() {
    session_.reset();
    if (!active_snapshot_path_.empty()) {
      ::unlink(active_snapshot_path_.c_str());
      active_snapshot_path_.clear();
    }
    cleanup_temp_dir_signal_safe();
  }

  // Validate and resolve a user-provided path strictly inside workspace_root_.
  ResolvedPath resolve_workspace_path(std::string_view raw) const {
    if (raw.empty() || raw == ".") {
      return {workspace_root_, ""};
    }
    if (raw.find('\0') != std::string_view::npos) {
      throw std::invalid_argument("Invalid path containing NUL byte");
    }

    std::filesystem::path input(raw);
    std::filesystem::path combined = input.is_absolute()
        ? input
        : (std::filesystem::path(workspace_root_) / input);

    std::error_code ec;
    std::filesystem::path canon = std::filesystem::weakly_canonical(combined, ec);
    if (ec) {
      throw std::invalid_argument("Invalid path: " + std::string(raw));
    }
    std::string abs_str = canon.string();
    while (abs_str.size() > 1 && abs_str.back() == '/') abs_str.pop_back();

    // Strict containment check: must equal workspace_root_ or be under workspace_root_ + "/"
    bool inside = false;
    if (abs_str == workspace_root_) {
      inside = true;
    } else if (workspace_root_ == "/") {
      inside = !abs_str.empty() && abs_str[0] == '/';
    } else if (abs_str.size() > workspace_root_.size() &&
               abs_str[workspace_root_.size()] == '/' &&
               abs_str.compare(0, workspace_root_.size(), workspace_root_) == 0) {
      inside = true;
    }

    if (!inside) {
      throw std::invalid_argument("Path escapes workspace root: " + std::string(raw));
    }
    if (!std::filesystem::exists(canon, ec)) {
      throw std::invalid_argument("Path does not exist: " + std::string(raw));
    }

    std::string rel;
    if (abs_str != workspace_root_) {
      rel = (workspace_root_ == "/") ? abs_str.substr(1) : abs_str.substr(workspace_root_.size() + 1);
    }
    return {std::move(abs_str), std::move(rel)};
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

    // 1. Track ancestor .gitignore / .git/info/exclude (only walking up if inside a git repo).
    {
      std::vector<std::filesystem::path> chain;
      std::filesystem::path cur(workspace_root_);
      std::filesystem::path git_dir_root;
      std::error_code ec;
      for (int depth = 0; depth < 128; ++depth) {
        chain.push_back(cur);
        if (std::filesystem::exists(cur / ".git", ec)) {
          git_dir_root = cur;
          break;
        }
        auto parent = cur.parent_path();
        if (parent.empty() || parent == cur) break;
        cur = std::move(parent);
      }

      auto record_ignore_file = [&](const std::string& p) {
        struct stat st{};
        if (::lstat(p.c_str(), &st) == 0 && S_ISREG(st.st_mode)) {
          state.ignore_files.push_back({p, stat_mtime_ns(st), static_cast<int64_t>(st.st_size)});
        }
      };

      if (!git_dir_root.empty()) {
        record_ignore_file((git_dir_root / ".git" / "info" / "exclude").string());
        // Record ancestor .gitignore files strictly above workspace_root_ (root itself is recorded in walk)
        for (size_t i = 1; i < chain.size(); ++i) {
          record_ignore_file((chain[i] / ".gitignore").string());
        }
      }
    }

    // 2. Walk workspace_root_ respecting .gitignore & skip_hidden=true (matching index build).
    std::string root_canon;
    auto root_gi = splm::fast::load_root_gitignore(workspace_root_, &root_canon);

    struct WalkItem {
      std::string abs_path;
      std::string canon;
      std::shared_ptr<const splm::fast::GitignoreNode> gi;
      bool is_root = false;
    };

    std::vector<WalkItem> stack;
    stack.push_back({workspace_root_, root_canon, root_gi, true});
    std::set<std::pair<dev_t, ino_t>> visited;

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

      state.dirs.push_back({item.abs_path, stat_mtime_ns(dst), -1});

      // Record .gitignore in this directory if present (regular file, non-symlink)
      struct stat gst{};
      if (::fstatat(dfd, ".gitignore", &gst, AT_SYMLINK_NOFOLLOW) == 0 && S_ISREG(gst.st_mode)) {
        std::string gpath = item.abs_path;
        if (!gpath.empty() && gpath.back() != '/') gpath.push_back('/');
        gpath.append(".gitignore");
        state.ignore_files.push_back({std::move(gpath), stat_mtime_ns(gst), static_cast<int64_t>(gst.st_size)});
      }

      auto cur_gi = item.gi;
      if (!item.is_root) {
        cur_gi = splm::fast::load_child_gitignore(cur_gi, dfd, item.canon);
      }

      DIR* d = ::fdopendir(dfd);
      if (!d) {
        ::close(dfd);
        continue;
      }

      while (const dirent* ent = ::readdir(d)) {
        const char* nm = ent->d_name;
        if (nm[0] == '.') continue;  // skip '.', '..', '.git', and hidden entries (skip_hidden=true)

        bool is_dir = (ent->d_type == DT_DIR);
        bool is_reg = (ent->d_type == DT_REG);
        struct stat est{};
        bool have_stat = false;
        if (ent->d_type == DT_UNKNOWN) {
          if (::fstatat(dfd, nm, &est, AT_SYMLINK_NOFOLLOW) != 0) continue;
          have_stat = true;
          is_dir = S_ISDIR(est.st_mode);
          is_reg = S_ISREG(est.st_mode);
        }

        const std::string_view name_sv(nm);
        if (is_dir) {
          if (cur_gi && cur_gi->is_ignored(item.canon, name_sv, true)) continue;
          std::string child_abs = item.abs_path;
          if (!child_abs.empty() && child_abs.back() != '/') child_abs.push_back('/');
          child_abs.append(name_sv);
          std::string child_canon = item.canon;
          if (!child_canon.empty() && child_canon.back() != '/') child_canon.push_back('/');
          child_canon.append(name_sv);
          stack.push_back({std::move(child_abs), std::move(child_canon), cur_gi, false});
        } else if (is_reg) {
          if (cur_gi && cur_gi->is_ignored(item.canon, name_sv, false)) continue;
          if (!have_stat) {
            if (::fstatat(dfd, nm, &est, AT_SYMLINK_NOFOLLOW) != 0 || !S_ISREG(est.st_mode)) continue;
          }
          std::string file_abs = item.abs_path;
          if (!file_abs.empty() && file_abs.back() != '/') file_abs.push_back('/');
          file_abs.append(name_sv);
          state.files.push_back({std::move(file_abs), stat_mtime_ns(est), static_cast<int64_t>(est.st_size)});
        }
      }
      ::closedir(d);
    }

    return state;
  }

  bool is_snapshot_stale(bool force_check = false) {
    if (!session_) return true;
    const auto now = Clock::now();
    if (!force_check && freshness_.total_entries() > 5000) {
      const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
          now - last_freshness_check_).count();
      if (elapsed_ms < 250) return false;
    }
    last_freshness_check_ = now;

    auto check_list = [](const std::vector<StatStamp>& list, bool is_dir) noexcept -> bool {
      for (const auto& s : list) {
        struct stat st{};
        if (::stat(s.abs_path.c_str(), &st) != 0) return true;
        if (is_dir) {
          if (!S_ISDIR(st.st_mode)) return true;
          if (stat_mtime_ns(st) != s.mtime_ns) return true;
        } else {
          if (!S_ISREG(st.st_mode)) return true;
          if (stat_mtime_ns(st) != s.mtime_ns || static_cast<int64_t>(st.st_size) != s.size) {
            return true;
          }
        }
      }
      return false;
    };

    if (check_list(freshness_.dirs, true)) return true;
    if (check_list(freshness_.ignore_files, false)) return true;
    if (check_list(freshness_.files, false)) return true;
    return false;
  }

  void ensure_fresh_index(bool force_rebuild = false) {
    if (!force_rebuild && session_ != nullptr && !is_snapshot_stale(false)) {
      return;
    }

    // Snapshot freshness BEFORE building index so any edit during build is detected on next call.
    FreshnessState next_freshness = collect_freshness_state();

    const uint64_t next_gen = g_snap_gen.fetch_add(1, std::memory_order_acq_rel) + 1;
    char next_buf[PATH_MAX];
    if (format_snap_path_signal_safe(next_buf, sizeof(next_buf), next_gen) == 0) {
      throw std::runtime_error("Failed to format temporary snapshot path");
    }
    std::string next_snap(next_buf);

    GrepV2Options idx_opts;
    idx_opts.snapshot = true;
    idx_opts.no_ignore = false;
    idx_opts.skip_hidden = true;
    idx_opts.skip_binary = true;
    idx_opts.use_aot_policy = true;

    IndexV2Stats st{};
    std::unique_ptr<GrepV2Session> next_session;
    try {
      st = build_trigram_index_v2(workspace_root_, next_snap, idx_opts);
      GrepV2Options init_opts;
      init_opts.use_aot_policy = true;
      init_opts.model_kind = "aot";
      next_session = std::make_unique<GrepV2Session>(next_snap, init_opts);
    } catch (...) {
      ::unlink(next_snap.c_str());
      throw;  // Previous session_ and stats remain completely intact!
    }

    // Atomic swap: commit new session & stats, then unlink previous snapshot file.
    std::string old_snap = std::move(active_snapshot_path_);
    session_ = std::move(next_session);
    active_snapshot_path_ = std::move(next_snap);
    files_indexed_ = st.files_indexed;
    bytes_indexed_ = st.bytes_indexed;
    index_bytes_ = st.index_bytes;
    build_ms_ = st.elapsed_ms;
    freshness_ = std::move(next_freshness);
    indexed_at_ = Clock::now();
    last_freshness_check_ = indexed_at_;

    if (!old_snap.empty()) {
      ::unlink(old_snap.c_str());
    }
  }

  Value handle_index_status(const Value& args) {
    bool rebuild = false;
    if (const Value* v = args.get("rebuild")) {
      if (!v->is_bool()) throw std::invalid_argument("'rebuild' must be a boolean");
      rebuild = v->as_bool();
    }
    if (rebuild) {
      ensure_fresh_index(true);
    }
    const bool is_indexed = (session_ != nullptr);
    const bool stale = is_indexed ? is_snapshot_stale(true) : false;
    const int64_t age_ms = is_indexed
        ? std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - indexed_at_).count()
        : 0;

    Value res = Value::object();
    res.set("workspace_root", workspace_root_);
    res.set("indexed", is_indexed);
    res.set("stale", stale);
    res.set("index_age_ms", age_ms);
    res.set("files_indexed", files_indexed_);
    res.set("bytes_indexed", bytes_indexed_);
    res.set("index_bytes", index_bytes_);
    res.set("build_ms", build_ms_);
    return res;
  }

  Value handle_files(const Value& args) {
    const auto t0 = Clock::now();

    std::string rel_path_arg;
    if (const Value* v = args.get("path")) {
      if (!v->is_string()) throw std::invalid_argument("'path' must be a string");
      rel_path_arg = v->as_string();
    }
    ResolvedPath target = resolve_workspace_path(rel_path_arg);

    std::vector<std::string> globs;
    if (const Value* v = args.get("glob")) {
      if (!v->is_string()) throw std::invalid_argument("'glob' must be a string");
      if (!v->as_string().empty()) globs.push_back(v->as_string());
    }
    if (const Value* v = args.get("globs")) {
      if (!v->is_array()) throw std::invalid_argument("'globs' must be an array of strings");
      for (const auto& elem : v->as_array()) {
        if (!elem.is_string()) throw std::invalid_argument("'globs' elements must be strings");
        if (!elem.as_string().empty()) globs.push_back(elem.as_string());
      }
    }

    const int64_t max_files = parse_strict_int_param(args, "max_files", 200, 1, 5000);

    bool include_ignored = false;
    if (const Value* v = args.get("include_ignored")) {
      if (!v->is_bool()) throw std::invalid_argument("'include_ignored' must be a boolean");
      include_ignored = v->as_bool();
    }

    std::vector<std::string> files;
    if (!include_ignored && session_ != nullptr) {
      ensure_fresh_index(false);
      GrepV2Options lopts;
      lopts.globs = globs;
      lopts.strip_root = workspace_root_;
      if (!target.rel_path.empty()) lopts.path_prefixes.push_back(target.rel_path);
      session_->list_files(files, lopts);
    } else {
      GrepV2Options lopts;
      lopts.globs = globs;
      lopts.strip_root = workspace_root_;
      lopts.no_ignore = include_ignored;
      lopts.skip_hidden = !include_ignored;
      std::vector<std::string> abs_files;
      list_files_v2_streaming(target.abs_path, lopts, -1, &abs_files);
      files.reserve(abs_files.size());
      for (const auto& af : abs_files) {
        files.push_back(to_relative_path(af));
      }
    }

    std::sort(files.begin(), files.end());
    const size_t total_files = files.size();
    const bool truncated = total_files > static_cast<size_t>(max_files);
    if (truncated) files.resize(static_cast<size_t>(max_files));

    const double elapsed_us = std::chrono::duration<double, std::micro>(Clock::now() - t0).count();

    Value res = Value::object();
    res.set("total_files", total_files);
    res.set("returned_files", files.size());
    res.set("truncated", truncated);
    res.set("elapsed_us", elapsed_us);
    Value farr = Value::array();
    for (const auto& f : files) farr.push(f);
    res.set("files", std::move(farr));
    return res;
  }

  Value run_single_search(const Value& args,
                          int64_t default_max_results,
                          int64_t default_max_per_file,
                          int64_t default_max_line_chars,
                          const std::string& default_mode,
                          bool skip_freshness_check = false) {
    const Value* pat_v = args.get("pattern");
    if (!pat_v || !pat_v->is_string() || pat_v->as_string().empty()) {
      throw std::invalid_argument("'pattern' is required and must be a non-empty string");
    }
    const std::string pattern = pat_v->as_string();

    bool case_insensitive = false;
    if (const Value* v = args.get("case_insensitive")) {
      if (!v->is_bool()) throw std::invalid_argument("'case_insensitive' must be a boolean");
      case_insensitive = v->as_bool();
    }
    bool regex = false;
    if (const Value* v = args.get("regex")) {
      if (!v->is_bool()) throw std::invalid_argument("'regex' must be a boolean");
      regex = v->as_bool();
    }
    bool pcre = false;
    if (const Value* v = args.get("pcre")) {
      if (!v->is_bool()) throw std::invalid_argument("'pcre' must be a boolean");
      pcre = v->as_bool();
      if (pcre) regex = true;
    }
    bool word = false;
    if (const Value* v = args.get("word")) {
      if (!v->is_bool()) throw std::invalid_argument("'word' must be a boolean");
      word = v->as_bool();
    }
    if (!regex && pattern.find('\n') != std::string::npos) {
      throw std::invalid_argument("Literal pattern must not contain newline characters");
    }

    const int64_t context_lines = parse_strict_int_param(args, "context_lines", 0, 0, 20);
    const int64_t max_results = parse_strict_int_param(args, "max_results", default_max_results, 1, 500);
    const int64_t max_per_file = parse_strict_int_param(args, "max_per_file", default_max_per_file, 1, 200);
    const int64_t max_line_chars = parse_strict_int_param(args, "max_line_chars", default_max_line_chars, 40, 2000);
    const int64_t offset = parse_strict_int_param(args, "offset", 0, 0, 100000);

    bool include_ignored = false;
    if (const Value* v = args.get("include_ignored")) {
      if (!v->is_bool()) throw std::invalid_argument("'include_ignored' must be a boolean");
      include_ignored = v->as_bool();
    }

    std::string mode = default_mode;
    if (const Value* v = args.get("mode")) {
      if (!v->is_string()) throw std::invalid_argument("'mode' must be a string");
      mode = v->as_string();
    }
    if (mode != "auto" && mode != "indexed" && mode != "live") {
      throw std::invalid_argument("'mode' must be one of 'auto', 'indexed', or 'live'");
    }
    if (mode == "indexed" && include_ignored) {
      throw std::invalid_argument(
          "mode='indexed' cannot be combined with include_ignored=true; "
          "use mode='live' or mode='auto' when include_ignored is true");
    }

    std::vector<ResolvedPath> targets;
    if (const Value* v = args.get("path")) {
      if (!v->is_string()) throw std::invalid_argument("'path' must be a string");
      if (!v->as_string().empty()) targets.push_back(resolve_workspace_path(v->as_string()));
    }
    if (const Value* v = args.get("paths")) {
      if (!v->is_array()) throw std::invalid_argument("'paths' must be an array of strings");
      for (const auto& elem : v->as_array()) {
        if (!elem.is_string()) throw std::invalid_argument("'paths' elements must be strings");
        if (!elem.as_string().empty()) targets.push_back(resolve_workspace_path(elem.as_string()));
      }
    }
    targets = deduplicate_resolved_paths(std::move(targets));

    std::vector<std::string> globs;
    if (const Value* v = args.get("glob")) {
      if (!v->is_string()) throw std::invalid_argument("'glob' must be a string");
      if (!v->as_string().empty()) globs.push_back(v->as_string());
    }
    if (const Value* v = args.get("globs")) {
      if (!v->is_array()) throw std::invalid_argument("'globs' must be an array of strings");
      for (const auto& elem : v->as_array()) {
        if (!elem.is_string()) throw std::invalid_argument("'globs' elements must be strings");
        if (!elem.as_string().empty()) globs.push_back(elem.as_string());
      }
    }

    const bool use_indexed = (mode == "indexed") || (mode == "auto" && !include_ignored);
    const std::string mode_used = use_indexed ? "indexed" : "live";

    if (use_indexed) {
      if (!skip_freshness_check || !session_) {
        ensure_fresh_index(false);
      }
    }

    const auto t0 = Clock::now();
    GrepV2Options sopts;
    sopts.use_aot_policy = true;
    sopts.model_kind = "aot";
    sopts.case_insensitive = case_insensitive;
    sopts.regex = regex;
    sopts.pcre = pcre;
    sopts.word_regexp = word;
    sopts.globs = globs;
    sopts.strip_root = workspace_root_;
    sopts.before_context = static_cast<uint32_t>(context_lines);
    sopts.after_context = static_cast<uint32_t>(context_lines);
    // Cap per file deterministically; apply global offset + max_results AFTER deterministic sort.
    sopts.max_emitted_per_file = static_cast<size_t>(max_per_file);
    sopts.max_matches = 0;
    sopts.max_line_chars = static_cast<size_t>(max_line_chars);
    sopts.collect_file_counts = true;
    sopts.no_ignore = include_ignored;
    sopts.skip_hidden = !include_ignored;

    GrepV2Stats total{};
    std::vector<GrepMatch> matches;

    if (use_indexed) {
      for (const auto& tp : targets) {
        if (!tp.rel_path.empty()) sopts.path_prefixes.push_back(tp.rel_path);
      }
      total = session_->search(pattern, sopts, &matches);
    } else {
      if (targets.empty()) {
        targets.push_back({workspace_root_, ""});
      }
      for (const auto& tp : targets) {
        auto st = grep_v2_streaming(tp.abs_path, pattern, sopts, nullptr, &matches);
        total.files_scanned += st.files_scanned;
        total.files_matched += st.files_matched;
        total.lines_matched += st.lines_matched;
        total.bytes_scanned += st.bytes_scanned;
        total.file_counts.insert(total.file_counts.end(),
                                 std::make_move_iterator(st.file_counts.begin()),
                                 std::make_move_iterator(st.file_counts.end()));
      }
    }

    const double elapsed_us = std::chrono::duration<double, std::micro>(Clock::now() - t0).count();

    // Normalize all paths to relative workspace paths and merge file counts
    std::unordered_map<std::string, size_t> merged_counts;
    merged_counts.reserve(total.file_counts.size());
    for (const auto& kv : total.file_counts) {
      merged_counts[to_relative_path(kv.first)] += kv.second;
    }
    std::vector<std::pair<std::string, size_t>> sorted_files;
    sorted_files.reserve(merged_counts.size());
    bool trunc_per_file = false;
    for (const auto& kv : merged_counts) {
      if (kv.second > static_cast<size_t>(max_per_file)) trunc_per_file = true;
      sorted_files.emplace_back(kv.first, kv.second);
    }
    std::sort(sorted_files.begin(), sorted_files.end(), [](const auto& a, const auto& b) {
      if (a.second != b.second) return a.second > b.second;
      return a.first < b.first;
    });

    for (auto& m : matches) {
      m.path = to_relative_path(m.path);
    }
    std::sort(matches.begin(), matches.end(), [](const GrepMatch& a, const GrepMatch& b) {
      if (a.path != b.path) return a.path < b.path;
      return a.line_no < b.line_no;
    });

    const size_t total_available = matches.size();
    const size_t start_idx = std::min<size_t>(static_cast<size_t>(offset), total_available);
    const size_t end_idx = std::min<size_t>(start_idx + static_cast<size_t>(max_results), total_available);
    const bool has_more = end_idx < total_available;
    const bool trunc_max_results = has_more || (offset > 0 && (end_idx - start_idx) < total_available);

    auto line_was_truncated = [max_line_chars](const std::string& s) noexcept {
      return s.size() >= static_cast<size_t>(max_line_chars) && s.ends_with("...");
    };
    bool trunc_line_chars = false;
    for (size_t i = start_idx; i < end_idx && !trunc_line_chars; ++i) {
      const auto& m = matches[i];
      if (line_was_truncated(m.line)) {
        trunc_line_chars = true;
        break;
      }
      for (const auto& b : m.before) {
        if (line_was_truncated(b)) { trunc_line_chars = true; break; }
      }
      for (const auto& a : m.after) {
        if (line_was_truncated(a)) { trunc_line_chars = true; break; }
      }
    }

    const size_t returned_count = end_idx - start_idx;
    const bool truncated = (returned_count < total.lines_matched) ||
                           trunc_max_results || trunc_per_file || trunc_line_chars;

    Value res = Value::object();
    res.set("pattern", pattern);
    res.set("mode_used", mode_used);
    res.set("total_matches", total.lines_matched);
    res.set("total_files", sorted_files.size());
    res.set("returned_matches", returned_count);
    res.set("truncated", truncated);

    Value trunc_by = Value::array();
    if (trunc_max_results) trunc_by.push("max_results");
    if (trunc_per_file) trunc_by.push("max_per_file");
    if (trunc_line_chars) trunc_by.push("max_line_chars");
    res.set("truncated_by", std::move(trunc_by));

    if (has_more) {
      res.set("next_offset", end_idx);
    }
    if (truncated) {
      if (has_more) {
        res.set("hint",
                "Pass offset=" + std::to_string(end_idx) +
                    " for the next page, or narrow with path/glob/word.");
      } else if (trunc_per_file) {
        res.set("hint", "Increase max_per_file or filter to a specific file from top_files.");
      } else if (trunc_line_chars) {
        res.set("hint", "Increase max_line_chars to view untruncated lines.");
      } else {
        res.set("hint", "Narrow the search with path, glob, or word filters.");
      }
    }
    res.set("elapsed_us", elapsed_us);

    Value top_files = Value::array();
    const size_t top_n = std::min<size_t>(20, sorted_files.size());
    for (size_t i = 0; i < top_n; ++i) {
      Value fo = Value::object();
      fo.set("path", sorted_files[i].first);
      fo.set("count", sorted_files[i].second);
      top_files.push(std::move(fo));
    }
    res.set("top_files", std::move(top_files));

    Value marr = Value::array();
    for (size_t i = start_idx; i < end_idx; ++i) {
      const auto& m = matches[i];
      Value mo = Value::object();
      mo.set("path", m.path);
      mo.set("line", m.line_no);
      mo.set("text", m.line);
      if (context_lines > 0) {
        Value barr = Value::array();
        for (const auto& s : m.before) barr.push(s);
        mo.set("before", std::move(barr));
        Value aarr = Value::array();
        for (const auto& s : m.after) aarr.push(s);
        mo.set("after", std::move(aarr));
      }
      marr.push(std::move(mo));
    }
    res.set("matches", std::move(marr));
    return res;
  }

  Value handle_search(const Value& args) {
    return run_single_search(args, /*max_results=*/50, /*max_per_file=*/10,
                             /*max_line_chars=*/300, /*mode=*/"auto",
                             /*skip_freshness_check=*/false);
  }

  Value handle_search_batch(const Value& args) {
    const Value* qv = args.get("queries");
    if (!qv || !qv->is_array()) {
      throw std::invalid_argument("'queries' is required and must be an array of 1..25 query objects");
    }
    const auto& queries = qv->as_array();
    if (queries.empty() || queries.size() > 25) {
      throw std::invalid_argument("'queries' must contain between 1 and 25 query objects");
    }

    const int64_t shared_max_line_chars = parse_strict_int_param(args, "max_line_chars", 300, 40, 2000);
    std::string shared_mode = "auto";
    if (const Value* v = args.get("mode")) {
      if (!v->is_string()) throw std::invalid_argument("'mode' must be a string");
      shared_mode = v->as_string();
    }
    if (shared_mode != "auto" && shared_mode != "indexed" && shared_mode != "live") {
      throw std::invalid_argument("'mode' must be one of 'auto', 'indexed', or 'live'");
    }

    // Check freshness & warm the index ONCE per batch call (NOT per query inside the batch!)
    if (shared_mode != "live") {
      bool any_indexed = false;
      for (const auto& q : queries) {
        if (!q.is_object()) continue;
        const Value* inc = q.get("include_ignored");
        const bool inc_ign = (inc && inc->is_bool() && inc->as_bool());
        const Value* qm = q.get("mode");
        const std::string m = (qm && qm->is_string()) ? qm->as_string() : shared_mode;
        if (m == "indexed" || (m == "auto" && !inc_ign)) {
          any_indexed = true;
          break;
        }
      }
      if (any_indexed) ensure_fresh_index(false);
    }

    const auto t0 = Clock::now();
    Value results = Value::array();
    for (const auto& q : queries) {
      try {
        if (!q.is_object()) {
          throw std::invalid_argument("Each entry in 'queries' must be an object");
        }
        results.push(run_single_search(q, /*max_results=*/20, /*max_per_file=*/5,
                                       shared_max_line_chars, shared_mode,
                                       /*skip_freshness_check=*/true));
      } catch (const std::exception& e) {
        Value err_obj = Value::object();
        std::string pat;
        if (q.is_object()) {
          if (const Value* pv = q.get("pattern"); pv && pv->is_string()) {
            pat = pv->as_string();
          }
        }
        err_obj.set("pattern", pat);
        err_obj.set("error", std::string(e.what()));
        results.push(std::move(err_obj));
      }
    }
    const double elapsed_us = std::chrono::duration<double, std::micro>(Clock::now() - t0).count();

    Value res = Value::object();
    res.set("elapsed_us", elapsed_us);
    res.set("query_count", queries.size());
    res.set("results", std::move(results));
    return res;
  }

 private:
  std::string workspace_root_;
  std::string active_snapshot_path_;
  std::unique_ptr<GrepV2Session> session_;
  FreshnessState freshness_;
  Clock::time_point indexed_at_{};
  Clock::time_point last_freshness_check_{};
  size_t files_indexed_ = 0;
  size_t bytes_indexed_ = 0;
  size_t index_bytes_ = 0;
  double build_ms_ = 0.0;
};

void send_json(const Value& msg) {
  std::string line = splm::json::dump(msg);
  line.push_back('\n');
  std::fwrite(line.data(), 1, line.size(), stdout);
  std::fflush(stdout);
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

}  // namespace

int main(int argc, char** argv) try {
  std::string workspace_root = ".";
  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    if (a == "-V" || a == "--version") {
      std::printf("sup-mcp %s\n", SUP_VERSION);
      return 0;
    } else if (a == "-h" || a == "--help") {
      usage(argv[0]);
      return 0;
    } else if (!a.empty() && a[0] == '-') {
      std::fprintf(stderr, "sup-mcp: unknown option '%s'\n", a.c_str());
      usage(argv[0]);
      return 2;
    } else {
      workspace_root = a;
    }
  }

  // Create private 0700 mkdtemp directory BEFORE installing signal handlers.
  init_private_temp_dir();
  std::signal(SIGINT, signal_handler);
  std::signal(SIGTERM, signal_handler);

  WorkspaceEngine engine(workspace_root);

  std::ios::sync_with_stdio(false);
  std::cin.tie(nullptr);

  std::string line;
  while (std::getline(std::cin, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (line.empty()) continue;

    std::string parse_err;
    auto parsed = splm::json::parse(line, &parse_err);
    if (!parsed) {
      send_json(make_rpc_error(Value(nullptr), -32700,
                               parse_err.empty() ? "Parse error" : ("Parse error: " + parse_err)));
      continue;
    }
    if (!parsed->is_object()) {
      send_json(make_rpc_error(Value(nullptr), -32600,
                               "Invalid Request: JSON-RPC message must be an object"));
      continue;
    }

    const Value& req = *parsed;
    const Value* id_ptr = req.get("id");
    if (!is_valid_rpc_id(id_ptr)) {
      send_json(make_rpc_error(Value(nullptr), -32600,
                               "Invalid Request: 'id' must be a string, integer, or null"));
      continue;
    }
    const Value resp_id = id_ptr ? *id_ptr : Value(nullptr);

    const Value* jrpc_ptr = req.get("jsonrpc");
    if (!jrpc_ptr || !jrpc_ptr->is_string() || jrpc_ptr->as_string() != "2.0") {
      send_json(make_rpc_error(resp_id, -32600, "Invalid Request: 'jsonrpc' must be '2.0'"));
      continue;
    }

    const Value* method_ptr = req.get("method");
    if (!method_ptr || !method_ptr->is_string()) {
      send_json(make_rpc_error(resp_id, -32600, "Invalid Request: missing or non-string 'method'"));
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
      send_json(make_rpc_result(*id_ptr, std::move(res)));
      continue;
    }

    if (method == "ping") {
      send_json(make_rpc_result(*id_ptr, Value::object()));
      continue;
    }

    if (method == "tools/list") {
      send_json(make_rpc_result(*id_ptr, build_tools_list()));
      continue;
    }

    if (method == "tools/call") {
      const Value* name_v = params.get("name");
      if (!name_v || !name_v->is_string()) {
        send_json(make_rpc_error(*id_ptr, -32602, "Invalid params: missing tool 'name'"));
        continue;
      }
      const std::string& tool_name = name_v->as_string();
      const Value& tool_args = (params.get("arguments") && params.get("arguments")->is_object())
          ? *params.get("arguments")
          : empty_obj;

      if (tool_name != "sup_search" && tool_name != "sup_search_batch" &&
          tool_name != "sup_files" && tool_name != "sup_index_status") {
        send_json(make_rpc_error(*id_ptr, -32602, "Invalid params: unknown tool '" + tool_name + "'"));
        continue;
      }

      try {
        Value tool_out;
        if (tool_name == "sup_search") {
          tool_out = engine.handle_search(tool_args);
        } else if (tool_name == "sup_search_batch") {
          tool_out = engine.handle_search_batch(tool_args);
        } else if (tool_name == "sup_files") {
          tool_out = engine.handle_files(tool_args);
        } else {
          tool_out = engine.handle_index_status(tool_args);
        }
        send_json(make_rpc_result(*id_ptr, make_tool_response(splm::json::dump(tool_out), false)));
      } catch (const std::exception& e) {
        send_json(make_rpc_result(*id_ptr, make_tool_response(std::string("Error: ") + e.what(), true)));
      }
      continue;
    }

    send_json(make_rpc_error(*id_ptr, -32601, "Method not found: " + method));
  }

  return 0;
} catch (const std::exception& e) {
  cleanup_temp_dir_signal_safe();
  std::fprintf(stderr, "sup-mcp: %s\n", e.what());
  return 2;
}
