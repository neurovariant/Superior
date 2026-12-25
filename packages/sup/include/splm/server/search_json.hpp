#pragma once

#include "splm/server/layer_store.hpp"
#include "splm/server/query_engine.hpp"

#include <cstdint>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <string_view>

namespace splm::server {

// ============================================================================
// Deterministic Ranking & Scoring Formula (Spec Phase P4)
// ============================================================================
//
// Per-line score:
//   base           = +10.0
//   exact_case     = +20.0   (if the line matches with exact case)
//   symbol_def     = +100.0  (if the matched line defines a symbol)
//
// Per-chunk score (ChunkMatches):
//   max(score of matched lines inside the merged context span)
//
// Per-file score (higher = better, 100% deterministic):
//   symbol_bonus   = has_symbol_def_match ? +5000.0 : 0.0
//   filename_bonus = file_name_match      ? +1000.0 : 0.0
//   count_bonus    = std::min<uint32_t>(match_count, 500u) * 10.0
//   path_bonus     = 500.0 / (1.0 + 0.05 * static_cast<double>(path.size()))
//   file_score     = symbol_bonus + filename_bonus + count_bonus + path_bonus
//
// Negated terms (`-test`, `-file:...`) add 0.0 score bonus.
//
// Strict deterministic tie-breaker (on equal file_score):
//   lexicographical (Repository ascending, FileName ascending, BlobSha ascending).
// ============================================================================

inline constexpr double kScoreSymbolDefFile = 5000.0;
inline constexpr double kScoreFilenameMatch = 1000.0;
inline constexpr uint32_t kScoreMaxCountContribution = 500u;
inline constexpr double kScorePerMatchCount = 10.0;
inline constexpr double kScoreShortPathNumerator = 500.0;
inline constexpr double kScoreShortPathSlope = 0.05;

inline constexpr double kScoreLineBase = 10.0;
inline constexpr double kScoreLineExactCase = 20.0;
inline constexpr double kScoreLineSymbolDef = 100.0;

inline constexpr double compute_line_score(bool is_symbol_def,
                                           bool exact_case) noexcept {
  return kScoreLineBase + (exact_case ? kScoreLineExactCase : 0.0) +
         (is_symbol_def ? kScoreLineSymbolDef : 0.0);
}

inline double compute_file_score(bool has_symbol_def_match,
                                 bool file_name_match,
                                 uint32_t match_count,
                                 std::string_view path) noexcept {
  const double sym_bonus = has_symbol_def_match ? kScoreSymbolDefFile : 0.0;
  const double name_bonus = file_name_match ? kScoreFilenameMatch : 0.0;
  const uint32_t capped =
      (match_count > kScoreMaxCountContribution) ? kScoreMaxCountContribution
                                                 : match_count;
  const double count_bonus = static_cast<double>(capped) * kScorePerMatchCount;
  const double path_bonus =
      kScoreShortPathNumerator /
      (1.0 + kScoreShortPathSlope * static_cast<double>(path.size()));
  return sym_bonus + name_bonus + count_bonus + path_bonus;
}

// ============================================================================
// Language Detection & Canonicalization
// ============================================================================

// Maps a repository-relative file path to its canonical language name
// (e.g. "C", "C++", "Python", "Go", "Rust", "JavaScript", "TypeScript", "Java",
// "Shell", "Makefile", "CMake", "Markdown", "JSON", "YAML", "HTML", "CSS", ...).
// Returns "" if unrecognized.
std::string_view detect_language(std::string_view path) noexcept;

// Case-insensitively maps a `lang:<name>` query value (including common aliases
// like "c++", "cpp", "py", "js", "ts", "sh") to its canonical language name.
// Returns std::nullopt if unknown.
std::optional<std::string_view> canonicalize_language(
    std::string_view lang_query) noexcept;

// ============================================================================
// Base64 Codec (RFC 4648 Standard)
// ============================================================================

std::string base64_encode(std::string_view raw);
std::optional<std::string> base64_decode(std::string_view b64);

// ============================================================================
// JSON Search API Contract (POST /api/search & POST /api/list)
// ============================================================================

struct SearchRequest {
  std::string query;
  SearchOptions options;
  std::optional<NativeScope> scope;
};

// Parses a /api/search JSON request body (supports `Q`, `Opts`, and
// optional native `Scope`). Throws std::invalid_argument on malformed fields.
SearchRequest parse_search_request(const nlohmann::json& req_json);

// Serializes SearchResult into the `/api/search` JSON schema.
// On 0 results (even with Whole=true), ALWAYS emits:
//   {"Result":{"Files":[],"MatchCount":0,"FileCount":0}}
nlohmann::json format_search_response_json(const SearchResult& result,
                                           const SearchOptions& opts = {});
std::string format_search_response(const SearchResult& result,
                                   const SearchOptions& opts = {});

// Serializes LayerCatalog into the `/api/list` JSON schema:
//   {"List":{"Repos":[{"Repository":{"Name":...,"Branches":[...]},"Stats":{"Documents":...}}]}}
// Optional `query` filters repositories/branches via `repo:` / `branch:` predicates.
nlohmann::json format_list_response_json(const LayerCatalog& catalog,
                                         std::string_view query = {});
std::string format_list_response(const LayerCatalog& catalog,
                                 std::string_view query = {});

}  // namespace splm::server
