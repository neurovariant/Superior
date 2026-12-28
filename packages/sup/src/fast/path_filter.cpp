#include "splm/fast/path_filter.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <sys/stat.h>
#include <unistd.h>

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

std::string read_small_file_fd(int fd) {
  std::string out;
  struct stat st{};
  if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) return out;
  // Cap single .gitignore file at 2 MiB to stay bounded
  const size_t max_sz = 2 * 1024 * 1024;
  const size_t sz = std::min<size_t>(static_cast<size_t>(std::max<off_t>(0, st.st_size)), max_sz);
  out.resize(sz);
  size_t got = 0;
  while (got < sz) {
    ssize_t r = ::read(fd, out.data() + got, sz - got);
    if (r < 0) {
      if (errno == EINTR) continue;
      break;
    }
    if (r == 0) break;
    got += static_cast<size_t>(r);
  }
  out.resize(got);
  return out;
}

std::string read_small_file_path(const std::string& path) {
  int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
  if (fd < 0) return {};
  std::string content = read_small_file_fd(fd);
  ::close(fd);
  return content;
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

  auto is_same_or_child = [](const std::string& child, const std::string& parent) noexcept {
    if (child == parent) return true;
    if (parent == "/") return !child.empty() && child[0] == '/';
    return child.size() > parent.size() &&
           child[parent.size()] == '/' &&
           child.compare(0, parent.size(), parent) == 0;
  };

  std::vector<Entry> kept;
  kept.reserve(entries.size());
  for (const auto& e : entries) {
    if (!kept.empty() && is_same_or_child(e.canon, kept.back().canon)) {
      continue;
    }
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

bool GitignoreNode::is_ignored(std::string_view entry_dir_canon,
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

  bool ignored = false;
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
      // Short-circuit: a non-negated rule cannot change already-ignored state,
      // and a negated rule cannot change already-not-ignored state.
      if (rule.negated != ignored) continue;

      bool matched = false;
      if (!rule.anchored) {
        matched = glob_match(rule.pattern, name);
      } else {
        matched = glob_match(rule.pattern, get_rel_path());
      }
      if (matched) {
        ignored = !rule.negated;
      }
    }
  }
  return ignored;
}

std::shared_ptr<const GitignoreNode> load_root_gitignore(const std::string& start_dir,
                                                         std::string* start_canon_out) {
  std::string canon = normalize_canon_dir(start_dir);
  if (start_canon_out) *start_canon_out = canon;

  // Walk UP from canon until finding `.git` or hitting filesystem root.
  std::vector<std::filesystem::path> chain;
  std::filesystem::path cur(canon);
  std::filesystem::path git_dir_root;
  std::error_code ec;

  for (int depth = 0; depth < 128; ++depth) {
    chain.push_back(cur);
    std::filesystem::path dot_git = cur / ".git";
    if (std::filesystem::exists(dot_git, ec)) {
      git_dir_root = cur;
      break;
    }
    std::filesystem::path parent = cur.parent_path();
    if (parent.empty() || parent == cur) break;
    cur = std::move(parent);
  }

  std::shared_ptr<const GitignoreNode> head;

  // Load .git/info/exclude first (lowest precedence, so .gitignore files override it)
  if (!git_dir_root.empty()) {
    std::string base = git_dir_root.string();
    while (base.size() > 1 && base.back() == '/') base.pop_back();
    std::string exclude_path = (git_dir_root / ".git" / "info" / "exclude").string();
    std::string content = read_small_file_path(exclude_path);
    if (!content.empty()) {
      head = make_node(head, base, parse_gitignore_content(content));
    }
  }

  // Only chain ancestor .gitignore files when inside a git repository;
  // outside a git repo, load only start_dir/.gitignore (plus child .gitignore while walking).
  if (git_dir_root.empty() && chain.size() > 1) {
    chain.resize(1);
  }

  // Chain ancestor .gitignore files from outermost -> innermost (ending at start_dir/.gitignore)
  for (auto it = chain.rbegin(); it != chain.rend(); ++it) {
    std::string base = it->string();
    while (base.size() > 1 && base.back() == '/') base.pop_back();
    std::string gi_path = (*it / ".gitignore").string();
    std::string content = read_small_file_path(gi_path);
    if (!content.empty()) {
      head = make_node(head, base, parse_gitignore_content(content));
    }
  }

  return head;
}

std::shared_ptr<const GitignoreNode> load_child_gitignore(
    const std::shared_ptr<const GitignoreNode>& parent,
    int dirfd,
    const std::string& canon_dir_path) {
  if (dirfd < 0) return parent;
  int fd = ::openat(dirfd, ".gitignore", O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
  if (fd < 0) return parent;
  std::string content = read_small_file_fd(fd);
  ::close(fd);
  if (content.empty()) return parent;
  auto rules = parse_gitignore_content(content);
  return make_node(parent, canon_dir_path, std::move(rules));
}

// ============================================================================
// GlobFilter (-g / --glob)
// ============================================================================
GlobFilter::GlobFilter(const std::vector<std::string>& globs) {
  rules_.reserve(globs.size());
  for (const auto& g : globs) add(g);
}

void GlobFilter::add(std::string_view glob) {
  if (glob.empty()) return;
  Rule r;
  if (glob.front() == '!') {
    r.negated = true;
    glob.remove_prefix(1);
    if (glob.empty()) return;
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
    if (glob.empty()) return;
  }
  if (glob.find('/') != std::string_view::npos) {
    r.has_slash = true;
  }
  r.pattern.assign(glob.data(), glob.size());
  if (!r.negated) has_positive_ = true;
  rules_.push_back(std::move(r));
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

bool GlobFilter::match_file(std::string_view rel_path, std::string_view basename) const noexcept {
  if (rules_.empty()) return true;
  while (rel_path.size() >= 2 && rel_path[0] == '.' && rel_path[1] == '/') {
    rel_path.remove_prefix(2);
  }
  bool matched = !has_positive_;
  for (const auto& r : rules_) {
    bool hit = false;
    if (r.dir_only) {
      // Directory-only glob like `!vendor/` or `src/`: match any file inside that directory
      if (!r.has_slash) {
        // Check every directory segment of rel_path
        size_t start = 0;
        while (start < rel_path.size()) {
          size_t slash = rel_path.find('/', start);
          if (slash == std::string_view::npos) break;  // last segment is filename, not dir
          if (glob_match(r.pattern, rel_path.substr(start, slash - start))) {
            hit = true;
            break;
          }
          start = slash + 1;
        }
      } else {
        // Check every prefix directory of rel_path
        size_t pos = 0;
        while ((pos = rel_path.find('/', pos)) != std::string_view::npos) {
          if (glob_match(r.pattern, rel_path.substr(0, pos))) {
            hit = true;
            break;
          }
          ++pos;
        }
      }
    } else if (r.has_slash) {
      hit = glob_match(r.pattern, rel_path);
    } else {
      hit = glob_match(r.pattern, basename) || glob_match(r.pattern, rel_path);
    }
    if (hit) matched = !r.negated;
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
