#pragma once

#include "splm/grep_v2.hpp"
#include "../fast/fast_regex.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace splm::grep_v2::detail {

struct ByteView {
  const uint8_t* data = nullptr;
  size_t size = 0;
};

struct ByteSpan {
  uint32_t start = 0;
  uint32_t end = 0;
};

struct DecodeScratch {
  std::vector<uint8_t> buf;
};

struct LineAccelPlan {
  std::vector<uint32_t> accel_indices;
  bool is_and = true;
  bool active() const noexcept { return !accel_indices.empty(); }
};

// Single-pass stack-resident probe cache: eliminates 3x redundant dictionary/line-accel
// binary searches and enables < 1 us short-circuit on missing trigrams.
struct ProbedLiteral {
  static constexpr size_t kMaxTrigs = 64;
  std::array<uint32_t, kMaxTrigs> dict_idxs{};
  uint32_t num_dict = 0;
  std::array<uint32_t, kMaxTrigs> la_idxs{};
  uint32_t num_la = 0;
  bool short_literal = false;
  bool missing_trigram = false;
  bool is_v2 = false;
  bool truncated = false;  // true if literal had > 64 unique trigrams (fall back to full scan)
};

// The immutable reader supports SPLMIDX2 and legacy SPLMIDX1 indexes.
class IndexV2Reader {
 public:
  explicit IndexV2Reader(const std::string& index_path);
  ~IndexV2Reader();

  IndexV2Reader(const IndexV2Reader&) = delete;
  IndexV2Reader& operator=(const IndexV2Reader&) = delete;
  IndexV2Reader(IndexV2Reader&&) noexcept;
  IndexV2Reader& operator=(IndexV2Reader&&) noexcept;

  bool is_v2() const noexcept;
  bool snapshot() const noexcept;
  bool compressed_snapshot() const noexcept;
  bool has_line_accel() const noexcept;
  uint32_t num_files() const noexcept;
  uint32_t num_trigrams() const noexcept;
  uint64_t total_postings() const noexcept;
  uint64_t avg_doc_bytes() const noexcept;
  uint64_t max_doc_bytes() const noexcept;
  uint32_t total_lines() const noexcept;

  std::string_view path(uint32_t doc) const;
  bool paths_nul_terminated() const noexcept;
  std::string_view paths_blob_view() const noexcept;
  ByteView text(uint32_t doc, DecodeScratch& scratch) const;

  // Probe dictionary entries without decoding posting lists (optionally caching indices for zero-re-lookup).
  GrepTelemetry probe_literal_telemetry(std::string_view pattern,
                                        const GrepV2Options& opts,
                                        ProbedLiteral* probed_out = nullptr) const;
  GrepTelemetry probe_regex_telemetry(const splm::fast::detail::Regex& rx,
                                      std::string_view raw_pattern,
                                      const GrepV2Options& opts) const;

  // Candidate evaluation dispatched by exact IndexSchedule (s0, s1, s2, or s3).
  std::vector<uint32_t> literal_candidates(std::string_view pattern, IndexSchedule sched) const;
  void literal_candidates_probed(const ProbedLiteral& probed,
                                 std::string_view pattern,
                                 IndexSchedule sched,
                                 std::vector<uint32_t>& out) const;
  std::vector<uint32_t> evaluate(const splm::fast::detail::TrigramQuery& q, IndexSchedule sched) const;

  // Line-level accelerator (used when IndexSchedule::LineAccelJump is chosen and has_line_accel() is true).
  LineAccelPlan prepare_line_plan(std::string_view literal) const;
  void prepare_line_plan_probed(const ProbedLiteral& probed, LineAccelPlan& out) const;
  LineAccelPlan prepare_line_plan(const splm::fast::detail::TrigramQuery& q) const;

  bool collect_candidate_lines(const LineAccelPlan& plan,
                               uint32_t doc,
                               std::vector<uint32_t>& line_nos_out,
                               std::vector<uint32_t>* scratch_out = nullptr) const;

  ByteSpan line_bounds(uint32_t doc, uint32_t line_no_1based) const;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace splm::grep_v2::detail
