#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace splm::fast {

struct GrepMatch {
  std::string path;
  uint32_t line_no = 0;
  std::string line;
  std::vector<std::string> before;
  std::vector<std::string> after;
};

struct GrepOptions {
  bool case_insensitive = false;
  bool count_only = false;       // -c: count matching lines (fast path, no line string copies)
  bool files_only = false;       // -l: print only filenames with >= 1 match
  bool skip_hidden = true;       // match ripgrep default (skip .git, hidden dirs/files)
  bool skip_binary = true;       // skip files with NUL byte in first 4KB (match ripgrep)
  bool no_ignore = false;        // if true, disable .gitignore and search hidden/dotfiles too (except .git)
  int threads = 0;               // 0 = auto-detect hardware_concurrency()
  std::string index_path;        // non-empty => use trigram inverted index (.splm_idx)
  bool snapshot = false;          // Embed text when building. Rebuild to reflect edits.
  bool compress_snapshot = false; // --compress: LZ4-block compress embedded snapshot files (requires snapshot)
  bool line_index = false;        // --line-index: embed line-level accelerator for dense trigrams (requires snapshot)
  bool regex = false;             // -E: line-oriented regular expression
  bool pcre = false;              // -P: PCRE2-style lookahead/lookbehind/backreferences (zero external deps)
  std::vector<std::string> globs;      // -g / --glob: repeatable include/exclude globs
  std::vector<std::string> type_globs; // -t / --type: expanded language-type globs (ANDed with globs)
  bool word_regexp = false;       // -w / --word-regexp: whole-word boundary matching
  uint32_t before_context = 0;    // -B / --before-context
  uint32_t after_context = 0;     // -A / --after-context
  size_t max_count = 0;           // -m / --max-count: max matching lines per file (0 = unlimited)
  size_t max_emitted_per_file = 0; // --max-per-file: cap emitted matches per file while still counting all matches (0 = unlimited)
  size_t max_matches = 0;         // --max-matches: max total matching lines returned globally (0 = unlimited)
  size_t max_retained_matches = 0; // bound retained GrepMatch structs to deterministic top-K while keeping exact counts (0 = unlimited)
  size_t max_line_chars = 0;      // --max-line-chars: truncate emitted line text at N bytes + "..." (0 = unlimited)
  bool collect_file_counts = false;  // populate GrepStats::file_counts for --per-file / --json
};

struct GrepStats {
  size_t files_scanned = 0;
  size_t files_matched = 0;
  size_t lines_matched = 0;
  size_t bytes_scanned = 0;
  double elapsed_ms = 0.0;
  std::vector<std::pair<std::string, size_t>> file_counts;
};

struct IndexStats {
  size_t files_indexed = 0;
  size_t bytes_indexed = 0;
  size_t unique_trigrams = 0;
  size_t total_postings = 0;
  size_t index_bytes = 0;
  double elapsed_ms = 0.0;
};

// ============================================================================
// Low-level ARM64 NEON SIMD Buffer Search Primitives (100% exact, 0 UB)
// ============================================================================

// Returns pointer to first occurrence of `needle[0..needle_len-1]` in `hay[0..hay_len-1]`, or nullptr.
const uint8_t* neon_memmem(const uint8_t* hay, size_t hay_len,
                           const uint8_t* needle, size_t needle_len) noexcept;

// Case-insensitive ASCII NEON search.
const uint8_t* neon_memmem_ci(const uint8_t* hay, size_t hay_len,
                              const uint8_t* needle, size_t needle_len) noexcept;

// Counts matching lines in buffer `buf[0..len-1]` using 64-byte unrolled NEON rare-anchor SIMD.
size_t neon_count_matching_lines(const uint8_t* buf, size_t len,
                                 const uint8_t* needle, size_t needle_len,
                                 bool case_insensitive = false) noexcept;

// Finds all matching lines (with 1-based line numbers) in `buf[0..len-1]`.
// Calls `emit(line_no, line_ptr, line_len)` for each matching line.
void neon_find_matching_lines(const uint8_t* buf, size_t len,
                              const uint8_t* needle, size_t needle_len,
                              bool case_insensitive,
                              std::vector<std::pair<uint32_t, std::string>>& out);

// ============================================================================
// High-Level Unindexed Streaming Search
// ============================================================================
// One live walk. Results are matching-line counts in input order, including duplicates.
std::vector<size_t> grep_counts_streaming(const std::string& root_dir,
                                          const std::vector<std::string>& patterns,
                                          GrepOptions opts = {});

GrepStats grep_directory_streaming(const std::string& root_dir,
                                   const std::string& pattern,
                                   const GrepOptions& opts,
                                   std::vector<GrepMatch>* matches_out = nullptr);

// Streaming CLI output path: formats matches into bounded worker buffers and writes to out_fd.
GrepStats grep_directory_streaming_to_fd(const std::string& root_dir,
                                         const std::string& pattern,
                                         const GrepOptions& opts,
                                         int out_fd);

// Fast path enumeration (--files): zero open()/read() on regular files.
size_t list_files_streaming(const std::string& root_dir,
                            const GrepOptions& opts,
                            std::vector<std::string>* paths_out = nullptr);

size_t list_files_streaming_to_fd(const std::string& root_dir,
                                  const GrepOptions& opts,
                                  int out_fd);

size_t list_files_indexed(const std::string& index_path,
                          std::vector<std::string>* paths_out = nullptr,
                          const GrepOptions& opts = {});

size_t list_files_indexed_to_fd(const std::string& index_path,
                                int out_fd,
                                const GrepOptions& opts = {});

// ============================================================================
// SPLMIDX2 trigram index and snapshot sessions
// ============================================================================
IndexStats build_trigram_index(const std::string& root_dir,
                               const std::string& index_path,
                               const GrepOptions& opts);

std::vector<size_t> grep_counts_indexed(const std::string& index_path,
                                        const std::vector<std::string>& patterns,
                                        GrepOptions opts = {});

// Pins one immutable snapshot across requests, even if its path is replaced.
class GrepSession {
  struct Impl;
  std::shared_ptr<const Impl> impl_;
public:
  explicit GrepSession(const std::string& index_path);
  GrepStats search(const std::string& pattern, const GrepOptions& opts,
                   std::vector<GrepMatch>* matches_out = nullptr) const;
  // Overwrites reusable worker buffers with the unframed CLI response.
  void search_formatted(const std::string& pattern, const GrepOptions& opts,
                        std::vector<std::string>& chunks) const;
};

GrepStats grep_directory_indexed(const std::string& index_path,
                                 const std::string& pattern,
                                 const GrepOptions& opts,
                                 std::vector<GrepMatch>* matches_out = nullptr);

// Streaming CLI output path for indexed search: avoids std::vector<GrepMatch> allocations.
GrepStats grep_directory_indexed_to_fd(const std::string& index_path,
                                       const std::string& pattern,
                                       const GrepOptions& opts,
                                       int out_fd);

}  // namespace splm::fast
