#pragma once

#include "splm/server/blob_store.hpp"
#include "splm/server/layer_store.hpp"

#include <chrono>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace splm::server {

// Explicit parse error thrown on malformed search queries (invalid RE2 regex,
// unmatched parentheses, unterminated quotes, invalid operators/prefixes).
class QueryParseError : public std::invalid_argument {
 public:
  explicit QueryParseError(const std::string& msg) : std::invalid_argument(msg) {}
};

enum class CaseMode : uint8_t {
  Auto = 0,  // Case-sensitive iff pattern contains an ASCII uppercase letter
  Yes = 1,   // Always case-sensitive
  No = 2,    // Always case-insensitive
};

enum class QueryNodeKind : uint8_t {
  And = 0,
  Or = 1,
  Not = 2,
  Bare = 3,     // RE2 regex matched against content OR path (SIMD fast path if literal)
  Regex = 4,    // regex:<re>   -> RE2 regex on content only
  Content = 5,  // content:<re> -> RE2 regex on content only
  File = 6,     // file:<re> / f:<re> -> RE2 regex on file path
  Repo = 7,     // repo:<re>    -> RE2 regex on repository name
  Branch = 8,   // branch:<s>   -> substring by default, RE2 if anchored (^ or $)
  Sym = 9,      // sym:<name>   -> symbol definition match (exact or RE2 regex)
  Lang = 10,    // lang:<name>  -> case-insensitive language filter
  Const = 11,   // Internal boolean constant after repo/branch partial evaluation
};

struct QueryNode {
  QueryNodeKind kind = QueryNodeKind::And;
  std::string pattern;
  CaseMode case_mode = CaseMode::Auto;
  bool case_sensitive = true;
  bool branch_is_regex = false;
  bool const_value = false;
  std::vector<QueryNode> children;
};

struct ParsedQuery {
  QueryNode root;
  std::string raw_query;

  std::string debug_string() const;
};

// Parses and validates a search query string.
// Compiles all RE2 patterns up front and throws QueryParseError on any syntax
// or regex error — never silently misparses.
ParsedQuery parse_search_query(std::string_view query);

// Sound regex prefilter analysis (DNF literal branches + trigrams + multi-anchor).
struct RegexLiteralBranch {
  std::vector<std::string> required_literals;
  std::vector<uint32_t> trigrams;
  bool is_exact = false;
};

struct RegexAnalysis {
  // Non-empty iff every branch has >= 1 required trigram (sound for trigram pruning).
  std::vector<RegexLiteralBranch> branches;
  // Set iff the entire regex matches a single exact literal with no anchors/flags.
  std::optional<std::string> exact_literal;
  // Longest literal required by ALL branches (empty if none).
  std::string common_anchor;
  bool has_inline_flags = false;
};

RegexAnalysis analyze_regex_for_prefilter(std::string_view pattern);

// Native Scope Mode (Spec Section 2.4): resolves explicit [base, delta...] stack
// via LayerCatalog::resolve_stack (fails closed with LayerNotReadyError -> HTTP 409).
struct NativeScope {
  std::string repo;
  std::vector<std::string> layers;
};

inline constexpr uint32_t kDefaultMaxDocDisplayCount = 50u;
inline constexpr uint32_t kDefaultMaxTotalMatches = 100000u;

struct SearchOptions {
  uint32_t num_context_lines = 0;
  uint32_t max_doc_display_count = kDefaultMaxDocDisplayCount;  // 0 = unbounded
  bool whole = false;
  bool chunk_matches = false;
  bool populate_branches = true;
  bool explain = false;
  uint32_t max_total_matches = kDefaultMaxTotalMatches;
  uint32_t num_threads = 0;  // 0 = hardware_concurrency (1 = inline single-thread)
  std::optional<std::chrono::steady_clock::time_point> deadline;
};

struct QueryExplain {
  uint64_t duration_us = 0;         // Total execute_query wall duration (microseconds)
  uint64_t layers_consulted = 0;    // Unique physical layers searched
  uint64_t total_visible_docs = 0;  // Visible docs across consulted layers (post-tombstone)
  uint64_t candidate_docs = 0;      // Candidate docs surviving trigram prefilter
  double pruning_ratio = 0.0;       // 1.0 - (candidate_docs / total_visible_docs)
  uint64_t blobs_scanned = 0;       // Candidate docs whose blob bytes were inspected
  uint64_t bytes_scanned = 0;       // Total uncompressed blob bytes scanned
  uint64_t cache_hits = 0;          // BlobStore ReadCache + worker-local reuse hits
  uint64_t cache_misses = 0;        // BlobStore ReadCache misses (decompressed/copied)
  uint32_t threads_used = 1;        // Worker threads used in Stage 2
};

struct LineMatchResult {
  uint32_t line_number = 0;  // 1-based line number
  std::string line;          // Raw bytes of line (without trailing '\n')
  std::string before;        // Populated when num_context_lines > 0 && !chunk_matches
  std::string after;         // Populated when num_context_lines > 0 && !chunk_matches
  double score = 0.0;
  bool is_symbol_def = false;
  bool exact_case = false;
};

struct ChunkMatchResult {
  std::string content;              // Raw bytes of merged context span
  uint32_t content_start_line = 0;  // 1-based start line of span
  uint32_t best_line_match = 0;     // 1-based line number of highest-scoring line
  double score = 0.0;
};

struct FileMatchResult {
  std::string file_name;
  std::string repository;
  std::vector<std::string> branches;  // Unlimited sorted labels matching (file_name -> blob_sha)
  std::string language;
  BlobSha blob_sha{};
  double score = 0.0;
  bool file_name_match = false;
  bool has_symbol_def_match = false;
  uint32_t match_count = 0;
  std::vector<LineMatchResult> line_matches;
  std::vector<ChunkMatchResult> chunk_matches;
  std::string whole_content;  // Populated iff SearchOptions::whole == true
};

struct SearchResult {
  std::vector<FileMatchResult> files;  // Top-N display files (after deterministic ranking)
  uint64_t match_count = 0;            // True total matches across all matching files (up to hard cap)
  uint64_t file_count = 0;             // True total matching files across all matching files
  bool truncated = false;              // True iff hard total-match cap was reached
  bool timed_out = false;              // True iff SearchOptions::deadline was exceeded
  std::optional<QueryExplain> explain; // Populated iff SearchOptions::explain == true
};

// Executes a search query against `catalog`:
// - If `scope` is provided: Native Scope Mode, resolving `scope->layers`
//   and failing closed with LayerNotReadyError if any layer is missing/incomplete.
// - If `scope` is std::nullopt: Scoped-Query Mode, evaluating
//   `repo:` / `branch:` / `-repo:` across loaded layers in `catalog`.
SearchResult execute_query(
    const LayerCatalog& catalog,
    std::string_view query,
    const SearchOptions& opts = {},
    const std::optional<NativeScope>& scope = std::nullopt);

SearchResult execute_query(
    const LayerCatalog& catalog,
    const ParsedQuery& parsed,
    const SearchOptions& opts = {},
    const std::optional<NativeScope>& scope = std::nullopt);

}  // namespace splm::server
