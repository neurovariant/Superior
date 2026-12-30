#include "splm/fast/path_filter.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <optional>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_set>

namespace splm::fast {

namespace {

// Find closing ']' for a character class starting at `pat[pi] == '['`.
// Returns index right after ']' if closed, or `pi` if unclosed.
size_t find_char_class_end(std::string_view pat, size_t pi) noexcept {
  const size_t n = pat.size();
  size_t i = pi + 1;
  if (i >= n) return pi;
  if (pat[i] == '!' || pat[i] == '^') ++i;
  bool first = true;
  while (i < n) {
    if (pat[i] == ']' && !first) return i + 1;
    first = false;
    if (pat[i] == '\\' && i + 1 < n) {
      i += 2;
    } else {
      ++i;
    }
  }
  return pi;
}

bool match_char_class_at(std::string_view pat, size_t pi, size_t class_end, char ch) noexcept {
  if (ch == '/') return false;
  size_t i = pi + 1;
  const size_t body_end = class_end - 1;  // index of closing ']'
  bool negated = false;
  if (i < body_end && (pat[i] == '!' || pat[i] == '^')) {
    negated = true;
    ++i;
  }
  bool matched = false;
  while (i < body_end) {
    char lo = pat[i++];
    if (lo == '\\' && i < body_end) lo = pat[i++];
    if (i + 1 < body_end && pat[i] == '-') {
      ++i;  // skip '-'
      char hi = pat[i++];
      if (hi == '\\' && i < body_end) hi = pat[i++];
      if (static_cast<unsigned char>(lo) <= static_cast<unsigned char>(ch) &&
          static_cast<unsigned char>(ch) <= static_cast<unsigned char>(hi)) {
        matched = true;
      }
    } else {
      if (ch == lo) matched = true;
    }
  }
  return negated ? !matched : matched;
}

// True iterative O(P * T) time, O(T) space rolling-row DP glob matcher.
// Zero recursion and zero exponential backtracking for any pattern/text length.
bool glob_match_dp(std::string_view p, std::string_view t) noexcept {
  const size_t pn = p.size();
  const size_t tn = t.size();
  const size_t row_sz = tn + 1;

  std::array<uint8_t, 256> stack_dp{};
  std::array<uint8_t, 256> stack_next{};
  std::vector<uint8_t> heap_dp;
  std::vector<uint8_t> heap_next;

  uint8_t* dp = nullptr;
  uint8_t* next = nullptr;
  if (row_sz <= stack_dp.size()) {
    dp = stack_dp.data();
    next = stack_next.data();
  } else {
    heap_dp.assign(row_sz, 0);
    heap_next.assign(row_sz, 0);
    dp = heap_dp.data();
    next = heap_next.data();
  }

  dp[0] = 1;
  size_t pi = 0;

  while (pi < pn) {
    std::memset(next, 0, row_sz);
    bool any_next = false;

    if (p[pi] == '*' && pi + 1 < pn && p[pi + 1] == '*') {
      size_t pnext = pi + 2;
      while (pnext < pn && p[pnext] == '*') ++pnext;

      if (pnext < pn && p[pnext] == '/') {
        // `**/`: matches 0 or more directory prefixes
        bool seen = false;
        for (size_t j = 0; j <= tn; ++j) {
          if (dp[j]) {
            next[j] = 1;
            any_next = true;
            seen = true;
          }
          if (seen && j < tn && t[j] == '/') {
            next[j + 1] = 1;
            any_next = true;
          }
        }
        pi = pnext + 1;
      } else if (pnext == pn) {
        // Trailing `**`: matches everything remaining
        for (size_t j = 0; j <= tn; ++j) {
          if (dp[j]) return true;
        }
        return false;
      } else {
        // General `**`: matches 0 or more of any char including '/'
        bool seen = false;
        for (size_t j = 0; j <= tn; ++j) {
          if (dp[j]) seen = true;
          if (seen) {
            next[j] = 1;
            any_next = true;
          }
        }
        pi = pnext;
      }
    } else if (p[pi] == '*') {
      // Single `*`: matches 0 or more non-'/' characters
      bool active = false;
      for (size_t j = 0; j <= tn; ++j) {
        if (dp[j]) active = true;
        if (active) {
          next[j] = 1;
          any_next = true;
        }
        if (j < tn && t[j] == '/') active = false;
      }
      ++pi;
    } else if (p[pi] == '?') {
      for (size_t j = 0; j < tn; ++j) {
        if (dp[j] && t[j] != '/') {
          next[j + 1] = 1;
          any_next = true;
        }
      }
      ++pi;
    } else if (p[pi] == '[') {
      const size_t class_end = find_char_class_end(p, pi);
      if (class_end > pi) {
        for (size_t j = 0; j < tn; ++j) {
          if (dp[j] && match_char_class_at(p, pi, class_end, t[j])) {
            next[j + 1] = 1;
            any_next = true;
          }
        }
        pi = class_end;
      } else {
        // Unclosed '[': match literal '['
        for (size_t j = 0; j < tn; ++j) {
          if (dp[j] && t[j] == '[') {
            next[j + 1] = 1;
            any_next = true;
          }
        }
        ++pi;
      }
    } else if (p[pi] == '\\' && pi + 1 < pn) {
      const char lit = p[pi + 1];
      for (size_t j = 0; j < tn; ++j) {
        if (dp[j] && t[j] == lit) {
          next[j + 1] = 1;
          any_next = true;
        }
      }
      pi += 2;
    } else {
      const char lit = p[pi];
      for (size_t j = 0; j < tn; ++j) {
        if (dp[j] && t[j] == lit) {
          next[j + 1] = 1;
          any_next = true;
        }
      }
      ++pi;
    }

    if (!any_next) return false;
    std::swap(dp, next);
  }
  return dp[tn] != 0;
}

inline bool has_glob_meta(std::string_view s) noexcept {
  for (char c : s) {
    if (c == '*' || c == '?' || c == '[' || c == '\\') return true;
  }
  return false;
}

constexpr std::array<const char*, 4> kDirIgnoreFiles = {
    ".gitignore",
    ".ignore",
    ".rgignore",
    ".supignore",
};

struct ReadFileResult {
  bool exists_regular = false;
  std::string content;
};

ReadFileResult read_regular_file_fd(int fd) {
  ReadFileResult res;
  struct stat st{};
  if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) return res;
  res.exists_regular = true;
  // Cap single ignore/config file at 2 MiB to stay bounded
  const size_t max_sz = 2 * 1024 * 1024;
  const size_t sz = std::min<size_t>(static_cast<size_t>(std::max<off_t>(0, st.st_size)), max_sz);
  res.content.resize(sz);
  size_t got = 0;
  while (got < sz) {
    ssize_t r = ::read(fd, res.content.data() + got, sz - got);
    if (r < 0) {
      if (errno == EINTR) continue;
      break;
    }
    if (r == 0) break;
    got += static_cast<size_t>(r);
  }
  res.content.resize(got);
  return res;
}

ReadFileResult read_regular_file_path(const std::string& path, bool follow_symlinks = false) {
  int flags = O_RDONLY | O_CLOEXEC;
  if (!follow_symlinks) flags |= O_NOFOLLOW;
  int fd = ::open(path.c_str(), flags);
  if (fd < 0) return {};
  ReadFileResult res = read_regular_file_fd(fd);
  ::close(fd);
  return res;
}

inline std::string_view trim_ascii_ws(std::string_view s) noexcept {
  while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r' || s.front() == '\n')) {
    s.remove_prefix(1);
  }
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n')) {
    s.remove_suffix(1);
  }
  return s;
}

inline bool ascii_iequals(std::string_view a, std::string_view b) noexcept {
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); ++i) {
    unsigned char ca = static_cast<unsigned char>(a[i]);
    unsigned char cb = static_cast<unsigned char>(b[i]);
    if (ca >= 'A' && ca <= 'Z') ca = static_cast<unsigned char>(ca - 'A' + 'a');
    if (cb >= 'A' && cb <= 'Z') cb = static_cast<unsigned char>(cb - 'A' + 'a');
    if (ca != cb) return false;
  }
  return true;
}

// Lightweight zero-subprocess parser for `[core]` -> `excludesFile = ...` in gitconfig files.
std::optional<std::string> parse_gitconfig_excludes_file(std::string_view content) {
  bool in_core = false;
  std::optional<std::string> result;

  size_t pos = 0;
  const size_t n = content.size();
  while (pos < n) {
    size_t eol = content.find('\n', pos);
    if (eol == std::string_view::npos) eol = n;
    std::string_view line = content.substr(pos, eol - pos);
    pos = (eol < n) ? (eol + 1) : n;

    if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
    while (!line.empty() && (line.front() == ' ' || line.front() == '\t')) line.remove_prefix(1);
    if (line.empty() || line[0] == '#' || line[0] == ';') continue;

    if (line[0] == '[') {
      const size_t close = line.find(']');
      if (close == std::string_view::npos) {
        in_core = false;
        continue;
      }
      const std::string_view header = trim_ascii_ws(line.substr(1, close - 1));
      in_core = ascii_iequals(header, "core");
      continue;
    }

    if (!in_core) continue;

    const size_t eq = line.find('=');
    if (eq == std::string_view::npos) continue;
    const std::string_view key = trim_ascii_ws(line.substr(0, eq));
    if (!ascii_iequals(key, "excludesfile")) continue;

    std::string_view raw = line.substr(eq + 1);
    while (!raw.empty() && (raw.front() == ' ' || raw.front() == '\t')) raw.remove_prefix(1);

    std::string val;
    val.reserve(raw.size());
    bool in_quotes = false;
    size_t last_significant = 0;
    for (size_t i = 0; i < raw.size(); ++i) {
      const char c = raw[i];
      if (c == '\\' && i + 1 < raw.size()) {
        const char nc = raw[++i];
        char out_c = nc;
        if (nc == 't') out_c = '\t';
        else if (nc == 'n') out_c = '\n';
        else if (nc == 'b') out_c = '\b';
        val.push_back(out_c);
        last_significant = val.size();
      } else if (c == '"') {
        in_quotes = !in_quotes;
        last_significant = val.size();
      } else if (!in_quotes && (c == '#' || c == ';')) {
        break;
      } else {
        val.push_back(c);
        if (in_quotes || (c != ' ' && c != '\t')) {
          last_significant = val.size();
        }
      }
    }
    val.resize(last_significant);
    result = std::move(val);
  }
  return result;
}

std::optional<std::string> resolve_global_gitignore_path(
    std::vector<std::string>* loaded_files_out,
    std::vector<std::string>* watched_dirs_out,
    std::vector<std::string>* candidate_files_out) {
  const char* xdg_env = std::getenv("XDG_CONFIG_HOME");
  const char* home_env = std::getenv("HOME");

  // Per XDG Base Directory specification, relative XDG_CONFIG_HOME paths must be ignored.
  std::string xdg;
  if (xdg_env && xdg_env[0] == '/') {
    xdg = xdg_env;
    while (xdg.size() > 1 && xdg.back() == '/') xdg.pop_back();
  }
  std::string home = (home_env && home_env[0] != '\0') ? std::string(home_env) : std::string();
  while (home.size() > 1 && home.back() == '/') home.pop_back();

  std::string xdg_git_dir;
  if (!xdg.empty()) {
    xdg_git_dir = xdg + "/git";
  } else if (!home.empty()) {
    xdg_git_dir = home + "/.config/git";
  }
  if (watched_dirs_out && !xdg_git_dir.empty()) {
    watched_dirs_out->push_back(xdg_git_dir);
  }

  std::optional<std::string> configured;

  // 1. Check $XDG_CONFIG_HOME/git/config (or $HOME/.config/git/config) first
  if (!xdg_git_dir.empty()) {
    const std::string xdg_cfg = xdg_git_dir + "/config";
    if (candidate_files_out) candidate_files_out->push_back(xdg_cfg);
    auto r = read_regular_file_path(xdg_cfg, /*follow_symlinks=*/true);
    if (r.exists_regular) {
      if (loaded_files_out) loaded_files_out->push_back(xdg_cfg);
      if (auto ef = parse_gitconfig_excludes_file(r.content); ef.has_value()) {
        configured = std::move(*ef);
      }
    }
  }

  // 2. Check $HOME/.gitconfig (higher precedence than XDG git config, matching git)
  if (!home.empty()) {
    const std::string home_cfg = home + "/.gitconfig";
    if (candidate_files_out) candidate_files_out->push_back(home_cfg);
    auto r = read_regular_file_path(home_cfg, /*follow_symlinks=*/true);
    if (r.exists_regular) {
      if (loaded_files_out) loaded_files_out->push_back(home_cfg);
      if (auto ef = parse_gitconfig_excludes_file(r.content); ef.has_value()) {
        configured = std::move(*ef);
      }
    }
  }

  if (configured.has_value()) {
    // Explicitly setting core.excludesFile = "" disables global excludes (matching Git).
    if (configured->empty()) return std::nullopt;
    if ((*configured == "~" || configured->rfind("~/", 0) == 0) && !home.empty()) {
      *configured = home + configured->substr(1);
    }
    return configured;
  }

  // 3. Default fallback when core.excludesFile is unset
  if (!xdg_git_dir.empty()) {
    return xdg_git_dir + "/ignore";
  }
  return std::nullopt;
}

std::vector<std::string> resolve_git_exclude_paths(
    const std::filesystem::path& git_dir_root,
    std::vector<std::string>* loaded_files_out,
    std::vector<std::string>* watched_dirs_out) {
  std::vector<std::string> excludes;
  const std::filesystem::path dot_git = git_dir_root / ".git";
  struct stat st{};
  if (::lstat(dot_git.c_str(), &st) != 0) return excludes;

  if (S_ISDIR(st.st_mode)) {
    if (watched_dirs_out) watched_dirs_out->push_back((dot_git / "info").string());
    excludes.push_back((dot_git / "info" / "exclude").string());
    return excludes;
  }

  if (!S_ISREG(st.st_mode)) return excludes;

  // Worktree or submodule: `.git` is a regular file containing `gitdir: <target>`
  auto dot_git_res = read_regular_file_path(dot_git.string());
  if (!dot_git_res.exists_regular) return excludes;
  if (loaded_files_out) loaded_files_out->push_back(dot_git.string());

  std::string_view first_line = dot_git_res.content;
  const size_t nl = first_line.find('\n');
  if (nl != std::string_view::npos) first_line = first_line.substr(0, nl);
  first_line = trim_ascii_ws(first_line);

  constexpr std::string_view kPrefix = "gitdir:";
  if (first_line.size() < kPrefix.size() ||
      !ascii_iequals(first_line.substr(0, kPrefix.size()), kPrefix)) {
    return excludes;
  }
  const std::string_view target_sv = trim_ascii_ws(first_line.substr(kPrefix.size()));
  if (target_sv.empty()) return excludes;

  std::filesystem::path target_p(target_sv);
  std::filesystem::path gitdir_p = target_p.is_relative() ? (git_dir_root / target_p) : target_p;
  const std::string gitdir_canon = normalize_canon_dir(gitdir_p.string());

  // Check `<gitdir>/commondir` (used by git worktrees to point back to shared repo `.git`)
  std::string common_canon;
  const std::string commondir_file = gitdir_canon + "/commondir";
  auto common_res = read_regular_file_path(commondir_file);
  if (common_res.exists_regular) {
    if (loaded_files_out) loaded_files_out->push_back(commondir_file);
    std::string_view cline = common_res.content;
    const size_t cnl = cline.find('\n');
    if (cnl != std::string_view::npos) cline = cline.substr(0, cnl);
    cline = trim_ascii_ws(cline);
    if (!cline.empty()) {
      std::filesystem::path cp(cline);
      std::filesystem::path resolved_common =
          cp.is_relative() ? (std::filesystem::path(gitdir_canon) / cp) : cp;
      common_canon = normalize_canon_dir(resolved_common.string());
    }
  }

  // Shared commondir exclude first (lower precedence), then worktree-local gitdir exclude
  if (!common_canon.empty() && common_canon != gitdir_canon) {
    if (watched_dirs_out) watched_dirs_out->push_back(common_canon + "/info");
    excludes.push_back(common_canon + "/info/exclude");
  }
  if (watched_dirs_out) watched_dirs_out->push_back(gitdir_canon + "/info");
  excludes.push_back(gitdir_canon + "/info/exclude");
  return excludes;
}

std::shared_ptr<const GitignoreNode> make_node(
    const std::shared_ptr<const GitignoreNode>& parent,
    const std::string& base_dir,
    std::vector<GitignoreRule> rules) {
  if (rules.empty()) return parent;
  auto node = std::make_shared<GitignoreNode>();
  node->parent = parent;
  node->base_dir = base_dir;
  for (const auto& r : rules) {
    if (r.anchored) {
      node->has_anchored_rules = true;
      break;
    }
  }
  node->rules = std::move(rules);
  return node;
}

}  // namespace

bool glob_match(std::string_view pattern, std::string_view text) noexcept {
  if (pattern.empty()) return text.empty();

  // Ultra-fast paths for the 95%+ common patterns in .gitignore and -g flags:
  // 1. Exact literal (no meta characters)
  if (!has_glob_meta(pattern)) {
    return pattern == text;
  }
  // 2. Single leading '*' + literal suffix (e.g. "*.cpp", "*.o", "*.safetensors")
  if (pattern.size() >= 2 && pattern[0] == '*' && pattern[1] != '*') {
    const std::string_view suffix = pattern.substr(1);
    if (!has_glob_meta(suffix)) {
      if (text.size() < suffix.size()) return false;
      const size_t prefix_len = text.size() - suffix.size();
      if (text.substr(prefix_len) != suffix) return false;
      return text.substr(0, prefix_len).find('/') == std::string_view::npos;
    }
  }
  // 3. Literal prefix + single trailing '*' (e.g. "cmake-build-*")
  if (pattern.size() >= 2 && pattern.back() == '*' && pattern[pattern.size() - 2] != '*') {
    const std::string_view prefix = pattern.substr(0, pattern.size() - 1);
    if (!has_glob_meta(prefix)) {
      if (text.size() < prefix.size()) return false;
      if (text.substr(0, prefix.size()) != prefix) return false;
      return text.substr(prefix.size()).find('/') == std::string_view::npos;
    }
  }

  return glob_match_dp(pattern, text);
}

std::vector<GitignoreRule> parse_gitignore_content(std::string_view content) {
  std::vector<GitignoreRule> rules;
  size_t pos = 0;
  const size_t n = content.size();
  while (pos < n) {
    size_t eol = content.find('\n', pos);
    if (eol == std::string_view::npos) eol = n;
    std::string_view line = content.substr(pos, eol - pos);
    pos = (eol < n) ? (eol + 1) : n;

    // Strip trailing '\r'
    if (!line.empty() && line.back() == '\r') line.remove_suffix(1);

    // Strip unescaped trailing spaces/tabs
    while (!line.empty() && (line.back() == ' ' || line.back() == '\t')) {
      // Count preceding backslashes
      size_t bs = 0;
      size_t k = line.size() - 1;
      while (k > 0 && line[k - 1] == '\\') {
        ++bs;
        --k;
      }
      if ((bs & 1u) != 0) break;  // Escaped space, keep it
      line.remove_suffix(1);
    }

    if (line.empty()) continue;
    if (line[0] == '#') continue;  // Unescaped comment

    GitignoreRule rule;
    if (line[0] == '!') {
      rule.negated = true;
      line.remove_prefix(1);
      if (line.empty()) continue;
    }

    // Trailing '/' means directory-only (unless escaped)
    if (line.back() == '/') {
      bool escaped = (line.size() >= 2 && line[line.size() - 2] == '\\');
      if (!escaped) {
        rule.dir_only = true;
        while (!line.empty() && line.back() == '/') line.remove_suffix(1);
        if (line.empty()) continue;
      }
    }

    // Leading '/' anchors to this .gitignore's directory
    if (line.front() == '/') {
      rule.anchored = true;
      line.remove_prefix(1);
      if (line.empty()) continue;
    }

    // Any remaining '/' also anchors relative to this .gitignore's directory
    if (line.find('/') != std::string_view::npos) {
      rule.anchored = true;
      rule.has_slash = true;
    }

    rule.pattern.assign(line.data(), line.size());
    rules.push_back(std::move(rule));
  }
  return rules;
}

std::string normalize_canon_dir(const std::string& path) {
  std::error_code ec;
  std::filesystem::path p(path);
  auto canon = std::filesystem::weakly_canonical(p, ec);
  std::string s = ec ? p.lexically_normal().string() : canon.string();
  while (s.size() > 1 && s.back() == '/') s.pop_back();
  return s;
}

std::vector<std::string> deduplicate_paths(const std::vector<std::string>& paths) {
  if (paths.size() <= 1) return paths;
  struct Entry {
    std::string canon;
    size_t idx;
  };
  std::vector<Entry> entries;
  entries.reserve(paths.size());
  for (size_t i = 0; i < paths.size(); ++i) {
    entries.push_back({normalize_canon_dir(paths[i]), i});
  }
  std::sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b) {
    if (a.canon != b.canon) return a.canon < b.canon;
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

  std::vector<Entry> kept;
  kept.reserve(entries.size());
  std::unordered_set<std::string> kept_set;
  kept_set.reserve(entries.size());
  for (const auto& e : entries) {
    if (has_kept_ancestor(e.canon, kept_set)) {
      continue;
    }
    kept_set.insert(e.canon);
    kept.push_back(e);
  }

  std::sort(kept.begin(), kept.end(), [](const Entry& a, const Entry& b) {
    return a.idx < b.idx;
  });
  std::vector<std::string> out;
  out.reserve(kept.size());
  for (const auto& k : kept) {
    out.push_back(paths[k.idx]);
  }
  return out;
}

IgnoreMatch GitignoreNode::match_entry(std::string_view entry_dir_canon,
                                       std::string_view name,
                                       bool is_dir) const noexcept {
  // Collect chain from innermost to outermost on stack (zero heap alloc for <= 64 depth)
  std::array<const GitignoreNode*, 64> stack_chain{};
  size_t count = 0;
  std::vector<const GitignoreNode*> heap_chain;

  for (const GitignoreNode* cur = this; cur != nullptr; cur = cur->parent.get()) {
    if (count < stack_chain.size()) {
      stack_chain[count++] = cur;
    } else {
      if (heap_chain.empty()) {
        heap_chain.assign(stack_chain.begin(), stack_chain.end());
      }
      heap_chain.push_back(cur);
    }
  }

  const size_t total = heap_chain.empty() ? count : heap_chain.size();
  auto node_at = [&](size_t rev_idx) noexcept -> const GitignoreNode* {
    // Evaluate outermost -> innermost
    const size_t idx = total - 1 - rev_idx;
    return heap_chain.empty() ? stack_chain[idx] : heap_chain[idx];
  };

  IgnoreMatch state = IgnoreMatch::Unmatched;
  // Reusable stack buffer for rel_path to avoid heap allocation on the hot path
  char rel_stack[512];
  std::string rel_heap;

  for (size_t ni = 0; ni < total; ++ni) {
    const GitignoreNode* node = node_at(ni);
    std::string_view rel_path;
    bool rel_computed = false;

    auto get_rel_path = [&]() noexcept -> std::string_view {
      if (rel_computed) return rel_path;
      rel_computed = true;
      const std::string_view base = node->base_dir;
      std::string_view sub_dir;
      if (entry_dir_canon.size() == base.size() && entry_dir_canon == base) {
        rel_path = name;
        return rel_path;
      }
      if (base == "/" && !entry_dir_canon.empty() && entry_dir_canon[0] == '/') {
        sub_dir = entry_dir_canon.substr(1);
      } else if (entry_dir_canon.size() > base.size() &&
                 entry_dir_canon[base.size()] == '/' &&
                 entry_dir_canon.substr(0, base.size()) == base) {
        sub_dir = entry_dir_canon.substr(base.size() + 1);
      } else {
        rel_path = name;
        return rel_path;
      }

      if (sub_dir.empty()) {
        rel_path = name;
        return rel_path;
      }

      const size_t need = sub_dir.size() + 1 + name.size();
      if (need <= sizeof(rel_stack)) {
        std::memcpy(rel_stack, sub_dir.data(), sub_dir.size());
        rel_stack[sub_dir.size()] = '/';
        std::memcpy(rel_stack + sub_dir.size() + 1, name.data(), name.size());
        rel_path = std::string_view(rel_stack, need);
      } else {
        rel_heap.clear();
        rel_heap.reserve(need);
        rel_heap.append(sub_dir);
        rel_heap.push_back('/');
        rel_heap.append(name);
        rel_path = rel_heap;
      }
      return rel_path;
    };

    for (const auto& rule : node->rules) {
      if (rule.dir_only && !is_dir) continue;
      bool matched = false;
      if (!rule.anchored) {
        matched = glob_match(rule.pattern, name);
      } else {
        matched = glob_match(rule.pattern, get_rel_path());
      }
      if (matched) {
        state = rule.negated ? IgnoreMatch::Unignored : IgnoreMatch::Ignored;
      }
    }
  }
  return state;
}

bool GitignoreNode::is_ignored(std::string_view entry_dir_canon,
                               std::string_view name,
                               bool is_dir) const noexcept {
  return match_entry(entry_dir_canon, name, is_dir) == IgnoreMatch::Ignored;
}

bool expand_type_to_globs(std::string_view type_name, std::vector<std::string>& globs_out) {
  struct TypeDef {
    std::string_view name;
    std::initializer_list<const char*> globs;
  };
  static const TypeDef kTypes[] = {
      {"ts", {"*.ts", "*.tsx", "*.mts", "*.cts"}},
      {"js", {"*.js", "*.jsx", "*.mjs", "*.cjs"}},
      {"py", {"*.py", "*.pyi"}},
      {"python", {"*.py", "*.pyi"}},
      {"cpp", {"*.cpp", "*.cc", "*.cxx", "*.hpp", "*.hh", "*.hxx", "*.h", "*.inl", "*.inc"}},
      {"c", {"*.c", "*.h"}},
      {"rust", {"*.rs"}},
      {"rs", {"*.rs"}},
      {"go", {"*.go"}},
      {"java", {"*.java"}},
      {"kt", {"*.kt", "*.kts"}},
      {"kotlin", {"*.kt", "*.kts"}},
      {"swift", {"*.swift"}},
      {"rb", {"*.rb", "*.rake"}},
      {"ruby", {"*.rb", "*.rake"}},
      {"php", {"*.php"}},
      {"sh", {"*.sh", "*.bash", "*.zsh"}},
      {"md", {"*.md", "*.mdx", "*.markdown"}},
      {"markdown", {"*.md", "*.mdx", "*.markdown"}},
      {"json", {"*.json", "*.jsonc", "*.jsonl"}},
      {"yaml", {"*.yml", "*.yaml"}},
      {"toml", {"*.toml"}},
      {"html", {"*.html", "*.htm"}},
      {"css", {"*.css", "*.scss", "*.sass", "*.less"}},
      {"sql", {"*.sql"}},
      {"xml", {"*.xml", "*.xsd", "*.svg"}},
      {"zig", {"*.zig"}},
      {"cmake", {"CMakeLists.txt", "*.cmake"}},
      {"proto", {"*.proto"}},
  };
  std::string lower(type_name);
  for (char& ch : lower) {
    if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch | 0x20);
  }
  for (const auto& td : kTypes) {
    if (td.name == lower) {
      for (const char* g : td.globs) globs_out.emplace_back(g);
      return true;
    }
  }
  return false;
}

std::shared_ptr<const GitignoreNode> load_root_gitignore(
    const std::string& start_dir,
    std::string* start_canon_out,
    std::vector<std::string>* loaded_files_out,
    std::vector<std::string>* watched_dirs_out,
    std::vector<std::string>* candidate_files_out) {
  std::string canon = normalize_canon_dir(start_dir);
  if (start_canon_out) *start_canon_out = canon;

  // Walk UP from canon until finding `.git` (directory or worktree/submodule regular file)
  // or hitting filesystem root.
  std::vector<std::filesystem::path> chain;
  std::filesystem::path cur(canon);
  std::filesystem::path git_dir_root;

  for (int depth = 0; depth < 128; ++depth) {
    chain.push_back(cur);
    std::filesystem::path dot_git = cur / ".git";
    struct stat gst{};
    if (::lstat(dot_git.c_str(), &gst) == 0 && (S_ISDIR(gst.st_mode) || S_ISREG(gst.st_mode))) {
      git_dir_root = cur;
      break;
    }
    std::filesystem::path parent = cur.parent_path();
    if (parent.empty() || parent == cur) break;
    cur = std::move(parent);
  }

  std::shared_ptr<const GitignoreNode> head;

  if (!git_dir_root.empty()) {
    std::string repo_base = git_dir_root.string();
    while (repo_base.size() > 1 && repo_base.back() == '/') repo_base.pop_back();

    // 1. Global gitignore (lowest precedence, loaded ONLY inside a `.git` repository)
    const auto global_path = resolve_global_gitignore_path(
        loaded_files_out, watched_dirs_out, candidate_files_out);
    if (global_path.has_value() && !global_path->empty()) {
      if (candidate_files_out) candidate_files_out->push_back(*global_path);
      auto r = read_regular_file_path(*global_path, /*follow_symlinks=*/true);
      if (r.exists_regular) {
        if (loaded_files_out) loaded_files_out->push_back(*global_path);
        if (!r.content.empty()) {
          head = make_node(head, repo_base, parse_gitignore_content(r.content));
        }
      }
    }

    // 2. Git `info/exclude` (standard `.git/` dir or worktree/submodule `gitdir:` + `commondir`)
    auto exclude_paths = resolve_git_exclude_paths(git_dir_root, loaded_files_out, watched_dirs_out);
    std::vector<GitignoreRule> exclude_rules;
    for (const auto& ep : exclude_paths) {
      if (candidate_files_out) candidate_files_out->push_back(ep);
      auto r = read_regular_file_path(ep);
      if (r.exists_regular) {
        if (loaded_files_out) loaded_files_out->push_back(ep);
        if (!r.content.empty()) {
          auto parsed = parse_gitignore_content(r.content);
          exclude_rules.insert(exclude_rules.end(),
                               std::make_move_iterator(parsed.begin()),
                               std::make_move_iterator(parsed.end()));
        }
      }
    }
    head = make_node(head, repo_base, std::move(exclude_rules));
  } else if (chain.size() > 1) {
    // Outside a git repo, do NOT walk up to ancestor ignore files; load only start_dir
    // (plus child directories while walking).
    chain.resize(1);
  }

  // 3. Per-directory ignore files from outermost -> innermost (ending at start_dir):
  //    `.gitignore` -> `.ignore` -> `.rgignore` -> `.supignore`
  for (auto it = chain.rbegin(); it != chain.rend(); ++it) {
    std::string base = it->string();
    while (base.size() > 1 && base.back() == '/') base.pop_back();
    if (watched_dirs_out) watched_dirs_out->push_back(base);
    int dfd = ::open(base.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dfd < 0) continue;
    head = load_child_gitignore(head, dfd, base, 0x0Fu, loaded_files_out);
    ::close(dfd);
  }

  return head;
}

std::shared_ptr<const GitignoreNode> load_child_gitignore(
    const std::shared_ptr<const GitignoreNode>& parent,
    int dirfd,
    const std::string& canon_dir_path,
    uint8_t present_mask,
    std::vector<std::string>* loaded_files_out) {
  if (dirfd < 0 || present_mask == 0) return parent;
  std::vector<GitignoreRule> merged;
  for (size_t idx = 0; idx < kDirIgnoreFiles.size(); ++idx) {
    if ((present_mask & static_cast<uint8_t>(1u << idx)) == 0) continue;
    const char* fname = kDirIgnoreFiles[idx];
    int fd = ::openat(dirfd, fname, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) continue;
    auto res = read_regular_file_fd(fd);
    ::close(fd);
    if (!res.exists_regular) continue;
    if (loaded_files_out) {
      std::string full = canon_dir_path;
      if (!full.empty() && full.back() != '/') full.push_back('/');
      full.append(fname);
      loaded_files_out->push_back(std::move(full));
    }
    if (!res.content.empty()) {
      auto rules = parse_gitignore_content(res.content);
      merged.insert(merged.end(),
                    std::make_move_iterator(rules.begin()),
                    std::make_move_iterator(rules.end()));
    }
  }
  return make_node(parent, canon_dir_path, std::move(merged));
}

// ============================================================================
// GlobFilter (-g / --glob and -t / --type)
// ============================================================================
GlobFilter::GlobFilter(const std::vector<std::string>& globs,
                       const std::vector<std::string>& type_globs) {
  rules_.reserve(globs.size());
  for (const auto& g : globs) add(g);
  type_rules_.reserve(type_globs.size());
  for (const auto& tg : type_globs) add_type_glob(tg);
}

bool GlobFilter::parse_rule(std::string_view glob, Rule& out) {
  if (glob.empty()) return false;
  Rule r;
  if (glob.front() == '!') {
    r.negated = true;
    glob.remove_prefix(1);
    if (glob.empty()) return false;
  }
  while (glob.size() >= 2 && glob[0] == '.' && glob[1] == '/') {
    glob.remove_prefix(2);
  }
  if (!glob.empty() && glob.front() == '/') {
    glob.remove_prefix(1);
    r.has_slash = true;
  }
  if (!glob.empty() && glob.back() == '/') {
    r.dir_only = true;
    while (!glob.empty() && glob.back() == '/') glob.remove_suffix(1);
    if (glob.empty()) return false;
  }
  if (glob.find('/') != std::string_view::npos) {
    r.has_slash = true;
  }
  r.pattern.assign(glob.data(), glob.size());
  out = std::move(r);
  return true;
}

void GlobFilter::add(std::string_view glob) {
  Rule r;
  if (!parse_rule(glob, r)) return;
  if (!r.negated) has_positive_ = true;
  rules_.push_back(std::move(r));
}

void GlobFilter::add_type_glob(std::string_view glob) {
  Rule r;
  if (!parse_rule(glob, r)) return;
  type_rules_.push_back(std::move(r));
}

std::string_view GlobFilter::strip_root(std::string_view path, std::string_view root) noexcept {
  while (path.size() >= 2 && path[0] == '.' && path[1] == '/') path.remove_prefix(2);
  while (root.size() >= 2 && root[0] == '.' && root[1] == '/') root.remove_prefix(2);
  while (root.size() > 1 && root.back() == '/') root.remove_suffix(1);
  if (root == "." || root.empty()) return path;
  if (path == root) return {};
  if (path.size() > root.size() && path[root.size()] == '/' && path.substr(0, root.size()) == root) {
    return path.substr(root.size() + 1);
  }
  return path;
}

std::string_view GlobFilter::basename_of(std::string_view path) noexcept {
  const size_t slash = path.rfind('/');
  return (slash == std::string_view::npos) ? path : path.substr(slash + 1);
}

bool GlobFilter::rule_matches_file(const Rule& r,
                                   std::string_view rel_path,
                                   std::string_view basename) noexcept {
  if (r.dir_only) {
    // Directory-only glob like `!vendor/` or `src/`: match any file inside that directory
    if (!r.has_slash) {
      size_t start = 0;
      while (start < rel_path.size()) {
        size_t slash = rel_path.find('/', start);
        if (slash == std::string_view::npos) break;  // last segment is filename, not dir
        if (glob_match(r.pattern, rel_path.substr(start, slash - start))) {
          return true;
        }
        start = slash + 1;
      }
      return false;
    }
    size_t pos = 0;
    while ((pos = rel_path.find('/', pos)) != std::string_view::npos) {
      if (glob_match(r.pattern, rel_path.substr(0, pos))) {
        return true;
      }
      ++pos;
    }
    return false;
  }
  if (r.has_slash) {
    return glob_match(r.pattern, rel_path);
  }
  return glob_match(r.pattern, basename) || glob_match(r.pattern, rel_path);
}

bool GlobFilter::match_file(std::string_view rel_path, std::string_view basename) const noexcept {
  if (rules_.empty() && type_rules_.empty()) return true;
  while (rel_path.size() >= 2 && rel_path[0] == '.' && rel_path[1] == '/') {
    rel_path.remove_prefix(2);
  }
  // Evaluate language-type rules (`-t` / `type`) independently and AND with user `-g` globs.
  if (!type_rules_.empty()) {
    bool type_matched = false;
    for (const auto& r : type_rules_) {
      if (rule_matches_file(r, rel_path, basename)) {
        type_matched = !r.negated;
      }
    }
    if (!type_matched) return false;
  }
  if (rules_.empty()) return true;
  bool matched = !has_positive_;
  for (const auto& r : rules_) {
    if (rule_matches_file(r, rel_path, basename)) {
      matched = !r.negated;
    }
  }
  return matched;
}

bool GlobFilter::should_skip_dir(std::string_view rel_path, std::string_view basename) const noexcept {
  if (rules_.empty()) return false;
  while (rel_path.size() >= 2 && rel_path[0] == '.' && rel_path[1] == '/') {
    rel_path.remove_prefix(2);
  }
  bool excluded = false;
  for (const auto& r : rules_) {
    if (r.negated) {
      // Only prune directories on explicit directory-only rules (`!dir/`) or recursive
      // subtree rules (`!dir/**`), so file rules like `!*.d` never prune `conf.d/`.
      bool hit = false;
      if (r.dir_only) {
        hit = r.has_slash ? glob_match(r.pattern, rel_path)
                          : glob_match(r.pattern, basename);
      } else if (r.pattern.size() > 3 && r.pattern.ends_with("/**")) {
        const std::string_view sub(r.pattern.data(), r.pattern.size() - 3);
        hit = glob_match(sub, rel_path);
      }
      if (hit) excluded = true;
    } else if (excluded) {
      // If a later positive rule could match inside this excluded dir, don't prune!
      // Conservative: any later positive rule un-skips directory pruning so we evaluate per-file.
      excluded = false;
    }
  }
  return excluded;
}

}  // namespace splm::fast
