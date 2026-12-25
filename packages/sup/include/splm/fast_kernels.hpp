#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace splm::fast {

constexpr int kNumKernels = 8;
constexpr int kNumSchedules = 4;

enum class KernelId : int {
  DistinctCountU16 = 0,
  SortU32 = 1,
  TopKSumU32 = 2,
  BatchLookupU32 = 3,
  FilterDistinctU16 = 4,
  DedupSortedU32 = 5,
  PartitionU32 = 6,
  MergeSortedU32 = 7,
};

struct Plan {
  KernelId kernel = KernelId::SortU32;
  int schedule_id = 0;
  const char* kernel_name = "";
  const char* schedule_name = "";
  double plan_ms = 0.0;
};

// Reusable caller-owned workspace so hot loops perform zero heap allocations.
struct Scratch {
  std::vector<uint32_t> u32;
  std::vector<uint16_t> u16;

  void ensure_u32(size_t n) {
    if (u32.size() < n) u32.resize(n);
  }
  void ensure_u16(size_t n) {
    if (u16.size() < n) u16.resize(n);
  }
};

const char* kernel_name(KernelId id) noexcept;
const char* schedule_name(KernelId id, int sched_id) noexcept;
const char* baseline_name(KernelId id) noexcept;

// ============================================================================
// 8 Verified, Allocation-Free/Bounded, Exact C++23 Kernels (32 Schedules Total)
// Every schedule is 100% mathematically exact for ALL valid inputs.
// ============================================================================

// K0: distinct_count_u16
[[gnu::noinline]] size_t distinct_count_dispatch(int sched_id, const uint16_t* data, size_t n) noexcept;
[[gnu::noinline]] size_t distinct_count_baseline(const uint16_t* data, size_t n) noexcept;

// K1: sort_u32 (in-place ascending; scratch >= n)
[[gnu::noinline]] void sort_dispatch(int sched_id, uint32_t* data, size_t n, uint32_t* scratch) noexcept;
[[gnu::noinline]] void sort_baseline(uint32_t* data, size_t n) noexcept;

// K2: topk_sum_u32 (exact sum of k largest elements; scratch >= n)
[[gnu::noinline]] uint64_t topk_sum_dispatch(int sched_id, const uint32_t* data, size_t n, size_t k, uint32_t* scratch) noexcept;
[[gnu::noinline]] uint64_t topk_sum_baseline(const uint32_t* data, size_t n, size_t k, uint32_t* scratch) noexcept;

// K3: batch_lookup_u32 (haystack[0..n-1] sorted ascending; returns hit count)
[[gnu::noinline]] size_t batch_lookup_dispatch(int sched_id, const uint32_t* haystack, size_t n,
                                               const uint32_t* queries, size_t q) noexcept;
[[gnu::noinline]] size_t batch_lookup_baseline(const uint32_t* haystack, size_t n,
                                               const uint32_t* queries, size_t q) noexcept;

// K4: filter_distinct_u16 (composed pipeline: filter[lo, hi] |> distinct_count<u16>)
[[gnu::noinline]] size_t filter_distinct_dispatch(int sched_id, const uint16_t* data, size_t n,
                                                  uint16_t lo, uint16_t hi) noexcept;
[[gnu::noinline]] size_t filter_distinct_baseline(const uint16_t* data, size_t n,
                                                  uint16_t lo, uint16_t hi, uint16_t* scratch) noexcept;

// K5: dedup_sorted_u32 (writes exact sorted unique elements into out[0..ret-1]; out & scratch >= n)
[[gnu::noinline]] size_t dedup_sorted_dispatch(int sched_id, const uint32_t* data, size_t n,
                                               uint32_t* out, uint32_t* scratch) noexcept;
[[gnu::noinline]] size_t dedup_sorted_baseline(const uint32_t* data, size_t n, uint32_t* out) noexcept;

// K6: partition_u32 (in-place partition into < pivot | >= pivot; returns split index)
[[gnu::noinline]] size_t partition_dispatch(int sched_id, uint32_t* data, size_t n, uint32_t pivot) noexcept;
[[gnu::noinline]] size_t partition_baseline(uint32_t* data, size_t n, uint32_t pivot) noexcept;

// K7: merge_sorted_u32 (merges sorted a[0..na-1] and b[0..nb-1] into out[0..na+nb-1])
[[gnu::noinline]] void merge_sorted_dispatch(int sched_id, const uint32_t* a, size_t na,
                                             const uint32_t* b, size_t nb, uint32_t* out) noexcept;
[[gnu::noinline]] void merge_sorted_baseline(const uint32_t* a, size_t na,
                                             const uint32_t* b, size_t nb, uint32_t* out) noexcept;

// ============================================================================
// High-Level Plan Execution Helpers (0 ns AI overhead per call)
// ============================================================================
inline size_t run_distinct_count(const Plan& plan, const uint16_t* data, size_t n) noexcept {
  return distinct_count_dispatch(plan.schedule_id, data, n);
}
inline void run_sort(const Plan& plan, uint32_t* data, size_t n, Scratch& scratch) {
  scratch.ensure_u32(n);
  sort_dispatch(plan.schedule_id, data, n, scratch.u32.data());
}
inline uint64_t run_topk_sum(const Plan& plan, const uint32_t* data, size_t n, size_t k, Scratch& scratch) {
  scratch.ensure_u32(n);
  return topk_sum_dispatch(plan.schedule_id, data, n, k, scratch.u32.data());
}
inline size_t run_batch_lookup(const Plan& plan, const uint32_t* haystack, size_t n,
                               const uint32_t* queries, size_t q) noexcept {
  return batch_lookup_dispatch(plan.schedule_id, haystack, n, queries, q);
}
inline size_t run_filter_distinct(const Plan& plan, const uint16_t* data, size_t n,
                                  uint16_t lo, uint16_t hi) noexcept {
  return filter_distinct_dispatch(plan.schedule_id, data, n, lo, hi);
}
inline size_t run_dedup_sorted(const Plan& plan, const uint32_t* data, size_t n,
                               uint32_t* out, Scratch& scratch) {
  scratch.ensure_u32(n);
  return dedup_sorted_dispatch(plan.schedule_id, data, n, out, scratch.u32.data());
}
inline size_t run_partition(const Plan& plan, uint32_t* data, size_t n, uint32_t pivot) noexcept {
  return partition_dispatch(plan.schedule_id, data, n, pivot);
}
inline void run_merge_sorted(const Plan& plan, const uint32_t* a, size_t na,
                             const uint32_t* b, size_t nb, uint32_t* out) noexcept {
  merge_sorted_dispatch(plan.schedule_id, a, na, b, nb, out);
}

// ============================================================================
// Strictly O(1) Micro-Probe IR Prompt Builders (<= 32 reads, zero full scan)
// ============================================================================
std::string probe_distinct_count_prompt(const uint16_t* data, size_t n);
std::string probe_sort_prompt(const uint32_t* data, size_t n);
std::string probe_topk_sum_prompt(const uint32_t* data, size_t n, size_t k);
std::string probe_batch_lookup_prompt(const uint32_t* haystack, size_t n, const uint32_t* queries, size_t q);
std::string probe_filter_distinct_prompt(const uint16_t* data, size_t n, uint16_t lo, uint16_t hi);
std::string probe_dedup_sorted_prompt(const uint32_t* data, size_t n);
std::string probe_partition_prompt(const uint32_t* data, size_t n, uint32_t pivot);
std::string probe_merge_sorted_prompt(const uint32_t* a, size_t na, const uint32_t* b, size_t nb);

}  // namespace splm::fast
