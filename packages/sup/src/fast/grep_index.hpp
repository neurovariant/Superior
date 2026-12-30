#pragma once

#include "fast_regex.hpp"
#include "splm/fast_grep.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace splm::fast::detail {

// Flags stored in SPLMIDX2 header.
inline constexpr uint32_t kIndexFlagSnapshot = 1u << 0;
inline constexpr uint32_t kIndexFlagLz4Snapshot = 1u << 1;
inline constexpr uint32_t kIndexFlagLineAccel = 1u << 2;
inline constexpr uint32_t kIndexFlagChecksum = 1u << 4;

// Maximum single-file payload size permitted in SPLMIDX2 snapshots (64 MiB).
inline constexpr uint64_t kMaxIndexFileBytes = 64ULL * 1024ULL * 1024ULL;

// Fast zero-dependency 64-bit integrity checksum over index bytes.
uint64_t compute_index_checksum64(const uint8_t* data, size_t len) noexcept;

struct ByteView {
  const uint8_t* data = nullptr;
  size_t size = 0;
};

struct ByteSpan {
  uint32_t start = 0;
  uint32_t end = 0;
};

// Reusable per-worker decompression buffer for LZ4-compressed snapshots.
struct DecodeScratch {
  std::vector<uint8_t> buf;
};

// Prepared plan for the optional line-level accelerator.
// When `active()` is true, `IndexReader::collect_candidate_lines` returns a
// guaranteed superset of matching 1-based line numbers for a given doc.
struct LineQueryPlan {
  std::vector<uint32_t> accel_indices;  // indices into the line-accel dictionary (sorted by ascending postings)
  bool is_and = true;                   // true => intersect/pick shortest; false => union of all accel_indices

  bool active() const noexcept { return !accel_indices.empty(); }
};

// The managed CLI cache must check the exact same ignore-aware file set as the builder.
std::vector<std::string> index_inputs(const std::string& root_dir, const GrepOptions& opts);

// Build an SPLMIDX2 index (compact, raw snapshot, LZ4 snapshot, or line-accelerated snapshot)
// and atomically publish it to `index_path` via a private temporary file and rename.
IndexStats build_index_v2(const std::string& root_dir,
                          const std::string& index_path,
                          const GrepOptions& opts, bool require_complete = false);

// Thread-safe immutable reader supporting both legacy V1 (SPLMIDX1 / SPLMSNP1)
// and V2 (SPLMIDX2) indexes with strict corruption validation.
class IndexReader {
 public:
  explicit IndexReader(const std::string& index_path);
  ~IndexReader();

  IndexReader(const IndexReader&) = delete;
  IndexReader& operator=(const IndexReader&) = delete;
  IndexReader(IndexReader&&) noexcept;
  IndexReader& operator=(IndexReader&&) noexcept;

  bool is_v2() const noexcept;
  bool snapshot() const noexcept;
  bool compressed_snapshot() const noexcept;
  bool has_line_accel() const noexcept;
  uint32_t num_files() const noexcept;
  uint32_t num_trigrams() const noexcept;
  uint64_t total_postings() const noexcept;

  // Returns the NUL-terminated path view for `doc` (`doc < num_files()`).
  // The underlying bytes remain valid for the lifetime of this IndexReader,
  // and `path(doc).data()[path(doc).size()] == '\0'` is guaranteed for V2.
  // For V1, paths are NOT NUL-terminated in the mmap blob, so use `path_cstr`
  // or copy into a reusable std::string when passing to open(2).
  std::string_view path(uint32_t doc) const noexcept;
  bool paths_nul_terminated() const noexcept;

  // Returns embedded raw text for `doc` (requires `snapshot() == true`).
  // For uncompressed snapshots (or incompressible files), returns a zero-copy view
  // into the mmap. For LZ4-compressed files, decompresses into `scratch.buf`.
  ByteView text(uint32_t doc, DecodeScratch& scratch) const;

  // Document-level candidate evaluation (sorted, deduplicated doc IDs).
  std::vector<uint32_t> literal_candidates(std::string_view pattern) const;
  std::vector<uint32_t> evaluate(const TrigramQuery& q) const;

  // Document frequency of a raw (case-folded) 24-bit trigram, or 0 if absent.
  uint32_t doc_freq(uint32_t raw_trigram) const noexcept;

  // Optional line-level accelerator (only active when `has_line_accel() == true`).
  LineQueryPlan prepare_line_plan(std::string_view literal) const;
  LineQueryPlan prepare_line_plan(const TrigramQuery& q) const;

  // Populates `line_nos_out` with sorted, deduplicated 1-based line numbers in `doc`
  // that are a guaranteed superset of all lines matching `plan`.
  // Returns false if the accelerator cannot safely prune this doc/plan (caller must
  // fall back to scanning the full document).
  bool collect_candidate_lines(const LineQueryPlan& plan,
                               uint32_t doc,
                               std::vector<uint32_t>& line_nos_out) const;

  // Returns byte span [start, end) within `doc`'s raw text for 1-based `line_no`,
  // excluding any trailing '\n' (preserving '\r' if present so callers match full-doc
  // literal and regex semantics identically). Requires `has_line_accel() == true`.
  ByteSpan line_bounds(uint32_t doc, uint32_t line_no_1based) const noexcept;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace splm::fast::detail
