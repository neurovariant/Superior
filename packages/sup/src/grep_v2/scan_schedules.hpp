#pragma once

#include "splm/grep_v2.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string_view>

namespace splm::grep_v2::detail {

struct PreparedAnchors {
  const uint8_t* needle = nullptr;
  size_t len = 0;
  size_t off1 = 0;
  size_t off2 = 0;
  size_t off3 = 0;
  uint32_t head_u32 = 0;  // first 4 bytes for fast word filter (valid when len >= 4)
  bool ci = false;

  static PreparedAnchors make(const uint8_t* needle, size_t len, bool ci) noexcept;
};

// Fast single-buffer match finder using the exact chosen ScanSchedule (s0/s1/s2; s3 uses s0 per shard).
const uint8_t* find_first_with_anchors(ScanSchedule sched,
                                       const uint8_t* hay, size_t hay_len,
                                       const PreparedAnchors& a) noexcept;

// Callback invoked per matching line: (1-based line_no, line_start, line_len_no_cr_lf)
using LineEmitFn = void (*)(void* ctx, uint32_t line_no, const uint8_t* line_start, size_t line_len);

// Exact single-buffer line counter / emitter supporting all 4 ScanSchedules (including multi-core ShardedIntraFile!).
size_t scan_buffer_lines(ScanSchedule sched,
                         const uint8_t* data, size_t len,
                         const PreparedAnchors& a,
                         bool files_only,
                         bool count_only,
                         uint32_t base_line_no,
                         int threads,
                         LineEmitFn emit_fn,
                         void* emit_ctx);

}  // namespace splm::grep_v2::detail
