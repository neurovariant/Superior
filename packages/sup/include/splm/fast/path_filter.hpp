#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace splm::fast {

// 4-bit mask identifying per-directory ignore files encountered during directory scans:
//   bit 0: .gitignore
//   bit 1: .ignore
//   bit 2: .rgignore
//   bit 3: .supignore
inline uint8_t ignore_file_mask(std::string_view name) noexcept {
  if (name.empty() || name[0] != '.') return 0;
  if (name == ".gitignore") return 1u << 0;
  if (name == ".ignore") return 1u << 1;
  if (name == ".rgignore") return 1u << 2;
  if (name == ".supignore") return 1u << 3;
  return 0;
}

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

enum class IgnoreMatch : uint8_t {
  Unmatched = 0,
  Ignored = 1,
  Unignored = 2,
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
  IgnoreMatch match_entry(std::string_view entry_dir_canon,
                          std::string_view name,
                          bool is_dir) const noexcept;
  bool is_ignored(std::string_view entry_dir_canon,
                  std::string_view name,
                  bool is_dir) const noexcept;
};

// Expand a ripgrep-style language type name (e.g. "ts", "py", "cpp", "rust") into glob patterns.
// Returns false if `type_name` is unrecognized.
bool expand_type_to_globs(std::string_view type_name, std::vector<std::string>& globs_out);

inline bool should_skip_entry(const std::shared_ptr<const GitignoreNode>& gi,
                              std::string_view dir_canon,
                              std::string_view name,
                              bool is_dir,
                              bool skip_hidden) noexcept {
  const IgnoreMatch m = gi ? gi->match_entry(dir_canon, name, is_dir) : IgnoreMatch::Unmatched;
  if (m == IgnoreMatch::Ignored) return true;
  if (skip_hidden && !name.empty() && name[0] == '.') {
    return m != IgnoreMatch::Unignored;
  }
  return false;
}

// Parse gitignore text into a vector of rules (also exposed for unit testing).
std::vector<GitignoreRule> parse_gitignore_content(std::string_view content);

// Normalize canonical directory path (strips trailing '/', except "/").
std::string normalize_canon_dir(const std::string& path);

// Canonicalize/normalize multiple search paths and prune duplicates & descendants
// (e.g. ["src", "src/sub"] -> ["src"]) while preserving original relative order.
std::vector<std::string> deduplicate_paths(const std::vector<std::string>& paths);

// Walk UP parent directories from `canonical(start_dir)` until finding `.git`
// or hitting filesystem root, building one unified ignore hierarchy from outermost
// to innermost (later rule wins):
//   1. Global gitignore (only inside `.git`: `core.excludesFile` from
//      `$XDG_CONFIG_HOME/git/config` / `$HOME/.gitconfig`, else `$XDG_CONFIG_HOME/git/ignore`
//      or `$HOME/.config/git/ignore`, anchored to repo root)
//   2. Git `info/exclude` (supports both `.git/` dir and worktree/submodule `.git` regular
//      file with `gitdir:` + `commondir`, anchored to repo root)
//   3. Per-directory ignore files in precedence order:
//      `.gitignore` -> `.ignore` -> `.rgignore` -> `.supignore`
// Outside a `.git` repo, ancestor directories above `start_dir` are NOT consulted.
// If `loaded_files_out` is non-null, appends canonical/absolute paths of every existing
// regular ignore/config file inspected so callers (e.g. `sup-mcp`) can track freshness
// without duplicating discovery logic.
// If `watched_dirs_out` is non-null, appends ancestor directories from `git_dir_root` down
// to `start_dir`, `<gitdir>/info` / `<commondir>/info`, and `$XDG_CONFIG_HOME/git`
// (or `$HOME/.config/git`) so callers can detect newly created ignore files in those dirs.
// If `candidate_files_out` is non-null, appends every candidate global/git config or ignore
// file path consulted (even if currently absent on disk) so callers can detect creation.
std::shared_ptr<const GitignoreNode> load_root_gitignore(
    const std::string& start_dir,
    std::string* start_canon_out = nullptr,
    std::vector<std::string>* loaded_files_out = nullptr,
    std::vector<std::string>* watched_dirs_out = nullptr,
    std::vector<std::string>* candidate_files_out = nullptr);

// Fast openat(dirfd, ..., O_RDONLY | O_CLOEXEC | O_NOFOLLOW) for `.gitignore`, `.ignore`,
// `.rgignore`, and `.supignore`, merged in precedence order into ONE `GitignoreNode`.
// Only files whose bit is set in `present_mask` (see `ignore_file_mask()`) are opened.
// Returns `parent` unchanged if `present_mask == 0`, no files exist, or no active rules are parsed.
// If `loaded_files_out` is non-null, appends paths of every existing regular ignore file found.
std::shared_ptr<const GitignoreNode> load_child_gitignore(
    const std::shared_ptr<const GitignoreNode>& parent,
    int dirfd,
    const std::string& canon_dir_path,
    uint8_t present_mask = 0x0Fu,
    std::vector<std::string>* loaded_files_out = nullptr);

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
  explicit GlobFilter(const std::vector<std::string>& globs,
                      const std::vector<std::string>& type_globs = {});

  void add(std::string_view glob);
  void add_type_glob(std::string_view glob);
  bool empty() const noexcept { return rules_.empty() && type_rules_.empty(); }
  bool has_positive() const noexcept { return has_positive_ || !type_rules_.empty(); }

  // Match a file given its relative path (from search root, no leading "./") and basename.
  bool match_file(std::string_view rel_path, std::string_view basename) const noexcept;

  // Returns true ONLY if an explicit negative glob excludes this directory
  // (positive file globs like `*.cpp` never skip directories).
  bool should_skip_dir(std::string_view rel_path, std::string_view basename) const noexcept;

  // Convenience helper: extract relative path and basename from a full/prefixed path.
  static std::string_view strip_root(std::string_view path, std::string_view root) noexcept;
  static std::string_view basename_of(std::string_view path) noexcept;

 private:
  static bool parse_rule(std::string_view glob, Rule& out);
  static bool rule_matches_file(const Rule& r, std::string_view rel_path, std::string_view basename) noexcept;

  std::vector<Rule> rules_;
  std::vector<Rule> type_rules_;
  bool has_positive_ = false;
};

}  // namespace splm::fast
