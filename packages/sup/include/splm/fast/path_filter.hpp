#pragma once

#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace splm::fast {

// Match a POSIX/gitignore-style glob pattern against `text`.
// Supports:
//   *      matches 0+ characters except '/'
//   ?      matches 1 character except '/'
//   [abc]  character class (supports ranges a-z and negation [!abc] / [^abc]; never matches '/')
//   **/    matches 0 or more directory prefixes
//   /**    matches '/' followed by anything
//   /**/   matches '/' or any intermediate directories
//   **     matches any sequence of characters including '/'
//   \x     escapes the next character
bool glob_match(std::string_view pattern, std::string_view text) noexcept;

struct GitignoreRule {
  std::string pattern;
  bool negated = false;
  bool dir_only = false;
  bool anchored = false;
  bool has_slash = false;
};

// Immutable, thread-safe hierarchical .gitignore node.
// Nodes form a parent chain from outermost ancestor (e.g. .git/info/exclude, repo root .gitignore)
// to innermost directory .gitignore.
struct GitignoreNode {
  std::shared_ptr<const GitignoreNode> parent;
  std::string base_dir;  // normalized canonical directory path (no trailing '/' unless "/")
  std::vector<GitignoreRule> rules;
  bool has_anchored_rules = false;

  // Evaluates whether an entry `(entry_dir_canon, name, is_dir)` is ignored.
  // `entry_dir_canon` is the canonical path of the directory containing `name` (no trailing '/' unless "/").
  bool is_ignored(std::string_view entry_dir_canon,
                  std::string_view name,
                  bool is_dir) const noexcept;
};

// Parse gitignore text into a vector of rules (also exposed for unit testing).
std::vector<GitignoreRule> parse_gitignore_content(std::string_view content);

// Normalize canonical directory path (strips trailing '/', except "/").
std::string normalize_canon_dir(const std::string& path);

// Canonicalize/normalize multiple search paths and prune duplicates & descendants
// (e.g. ["src", "src/sub"] -> ["src"]) while preserving original relative order.
std::vector<std::string> deduplicate_paths(const std::vector<std::string>& paths);

// Walk UP parent directories from `canonical(start_dir)` until finding `.git`
// (also loading `.git/info/exclude` if present) or hitting filesystem root,
// chaining ancestor `.gitignore` files from outermost -> innermost, then loading
// `start_dir/.gitignore` if present. Returns nullptr if no rules are loaded.
std::shared_ptr<const GitignoreNode> load_root_gitignore(const std::string& start_dir,
                                                         std::string* start_canon_out = nullptr);

// Fast openat(dirfd, ".gitignore", O_RDONLY | O_CLOEXEC).
// Returns `parent` unchanged on ENOENT or if file has no active rules.
std::shared_ptr<const GitignoreNode> load_child_gitignore(
    const std::shared_ptr<const GitignoreNode>& parent,
    int dirfd,
    const std::string& canon_dir_path);

// Ordered glob filter for `-g` / `--glob` flags (ripgrep semantics: last matching rule wins;
// if any positive glob is present, unmatched files are excluded).
class GlobFilter {
 public:
  struct Rule {
    std::string pattern;
    bool negated = false;
    bool has_slash = false;
    bool dir_only = false;
  };

  GlobFilter() = default;
  explicit GlobFilter(const std::vector<std::string>& globs);

  void add(std::string_view glob);
  bool empty() const noexcept { return rules_.empty(); }
  bool has_positive() const noexcept { return has_positive_; }

  // Match a file given its relative path (from search root, no leading "./") and basename.
  bool match_file(std::string_view rel_path, std::string_view basename) const noexcept;

  // Returns true ONLY if an explicit negative glob excludes this directory
  // (positive file globs like `*.cpp` never skip directories).
  bool should_skip_dir(std::string_view rel_path, std::string_view basename) const noexcept;

  // Convenience helper: extract relative path and basename from a full/prefixed path.
  static std::string_view strip_root(std::string_view path, std::string_view root) noexcept;
  static std::string_view basename_of(std::string_view path) noexcept;

 private:
  std::vector<Rule> rules_;
  bool has_positive_ = false;
};

}  // namespace splm::fast
