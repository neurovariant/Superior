#include "splm/fast_kernels.hpp"

#include <algorithm>
#include <bit>
#include <cstring>
#include <functional>
#include <sstream>

namespace splm::fast {

const char* kernel_name(KernelId id) noexcept {
  static constexpr const char* kNames[kNumKernels] = {
      "distinct_count_u16",
      "sort_u32",
      "topk_sum_u32",
      "batch_lookup_u32",
      "filter_distinct_u16",
      "dedup_sorted_u32",
      "partition_u32",
      "merge_sorted_u32",
  };
  const int idx = static_cast<int>(id);
  return (idx >= 0 && idx < kNumKernels) ? kNames[idx] : "unknown";
}

const char* schedule_name(KernelId id, int sched_id) noexcept {
  static constexpr const char* kNames[kNumKernels][kNumSchedules] = {
      {"dc_linear_tiny", "dc_sorted_run", "dc_bitset_64k", "dc_open_hash_512"},
      {"sort_insertion_budget", "sort_monotone_check", "sort_radix_lsd", "sort_std_sort"},
      {"topk_linear_tiny", "topk_sorted_tail", "topk_min_heap_k", "topk_nth_element"},
      {"lu_linear_haystack", "lu_branchless_bsearch", "lu_two_ptr_merge", "lu_galloping_search"},
      {"fd_fused_sorted_win", "fd_fused_narrow_bits", "fd_fused_open_hash", "fd_fused_bitset_64k"},
      {"dedup_sorted_scan", "dedup_open_hash_512", "dedup_radix_unique", "dedup_std_sort_unique"},
      {"part_already_check", "part_branchless_lomuto", "part_hoare_two_ptr", "part_std_partition"},
      {"merge_disjoint_copy", "merge_branchless", "merge_galloping", "merge_std_merge"},
  };
  const int ki = static_cast<int>(id);
  if (ki < 0 || ki >= kNumKernels || sched_id < 0 || sched_id >= kNumSchedules) return "unknown";
  return kNames[ki][sched_id];
}

const char* baseline_name(KernelId id) noexcept {
  static constexpr const char* kBase[kNumKernels] = {
      "n<=32 ? linear : bitset64k",
      "std::sort",
      "copy + std::nth_element",
      "std::binary_search loop",
      "unfused filter |> distinct",
      "copy + std::sort + std::unique",
      "std::partition",
      "std::merge",
  };
  const int idx = static_cast<int>(id);
  return (idx >= 0 && idx < kNumKernels) ? kBase[idx] : "unknown";
}

// ============================================================================
// K0: distinct_count_u16
// ============================================================================
namespace {

size_t dc_s2_bitset_64k(const uint16_t* data, size_t n) noexcept {
  if (n == 0) return 0;
  uint64_t bits[1024];
  std::memset(bits, 0, sizeof(bits));
  for (size_t i = 0; i < n; ++i) {
    const uint32_t v = data[i];
    bits[v >> 6] |= (uint64_t{1} << (v & 63u));
  }
  size_t total = 0;
  for (size_t w = 0; w < 1024; ++w) {
    total += static_cast<size_t>(std::popcount(bits[w]));
  }
  return total;
}

size_t dc_s3_open_hash_512(const uint16_t* data, size_t n) noexcept {
  if (n == 0) return 0;
  constexpr uint32_t kMask = 511u;
  uint16_t keys[512];
  uint8_t used[512];
  std::memset(used, 0, sizeof(used));
  size_t unique = 0;
  for (size_t i = 0; i < n; ++i) {
    const uint16_t v = data[i];
    uint32_t slot = ((static_cast<uint32_t>(v) * 40503u) >> 7) & kMask;
    while (used[slot]) {
      if (keys[slot] == v) goto next_dc;
      slot = (slot + 1u) & kMask;
    }
    if (unique == 160) [[unlikely]] {
      return dc_s2_bitset_64k(data, n);
    }
    used[slot] = 1;
    keys[slot] = v;
    ++unique;
  next_dc:;
  }
  return unique;
}

size_t dc_s0_linear_tiny(const uint16_t* data, size_t n) noexcept {
  if (n == 0) return 0;
  uint16_t seen[64];
  size_t unique = 0;
  for (size_t i = 0; i < n; ++i) {
    const uint16_t v = data[i];
    bool found = false;
    for (size_t j = 0; j < unique; ++j) {
      if (seen[j] == v) {
        found = true;
        break;
      }
    }
    if (!found) {
      if (unique == 64) [[unlikely]] {
        return (n <= 256) ? dc_s3_open_hash_512(data, n) : dc_s2_bitset_64k(data, n);
      }
      seen[unique++] = v;
    }
  }
  return unique;
}

size_t dc_s1_sorted_run(const uint16_t* data, size_t n) noexcept {
  if (n == 0) return 0;
  uint16_t prev = data[0];
  size_t unique = 1;
  for (size_t i = 1; i < n; ++i) {
    const uint16_t v = data[i];
    if (v < prev) [[unlikely]] {
      return (n <= 256) ? dc_s3_open_hash_512(data, n) : dc_s2_bitset_64k(data, n);
    }
    unique += static_cast<size_t>(v != prev);
    prev = v;
  }
  return unique;
}

// ============================================================================
// K1: sort_u32
// ============================================================================
void sort_s3_std_sort(uint32_t* data, size_t n) noexcept {
  if (n <= 1) return;
  std::sort(data, data + n);
}

void sort_s0_insertion_budget(uint32_t* data, size_t n) noexcept {
  if (n <= 1) return;
  const size_t max_shifts = 8 * n + 1024;
  size_t shifts = 0;
  for (size_t i = 1; i < n; ++i) {
    const uint32_t key = data[i];
    size_t j = i;
    while (j > 0 && data[j - 1] > key) {
      data[j] = data[j - 1];
      --j;
      if (++shifts > max_shifts) [[unlikely]] {
        data[j] = key;
        std::sort(data, data + n);
        return;
      }
    }
    data[j] = key;
  }
}

void sort_s1_monotone_check(uint32_t* data, size_t n) noexcept {
  if (n <= 1) return;
  bool asc = true;
  for (size_t i = 1; i < n; ++i) {
    if (data[i] < data[i - 1]) {
      asc = false;
      break;
    }
  }
  if (asc) return;

  bool desc = true;
  for (size_t i = 1; i < n; ++i) {
    if (data[i] > data[i - 1]) {
      desc = false;
      break;
    }
  }
  if (desc) {
    std::reverse(data, data + n);
    return;
  }
  std::sort(data, data + n);
}

void sort_s2_radix_lsd(uint32_t* data, size_t n, uint32_t* scratch) noexcept {
  if (n <= 1) return;
  if (n <= 32) {
    sort_s0_insertion_budget(data, n);
    return;
  }
  uint32_t hist[4][256];
  std::memset(hist, 0, sizeof(hist));
  for (size_t i = 0; i < n; ++i) {
    const uint32_t v = data[i];
    ++hist[0][v & 0xFFu];
    ++hist[1][(v >> 8) & 0xFFu];
    ++hist[2][(v >> 16) & 0xFFu];
    ++hist[3][(v >> 24) & 0xFFu];
  }
  uint32_t* src = data;
  uint32_t* dst = scratch;
  int active_passes = 0;
  for (int pass = 0; pass < 4; ++pass) {
    bool skip = false;
    for (int b = 0; b < 256; ++b) {
      if (hist[pass][b] == n) {
        skip = true;
        break;
      }
    }
    if (skip) continue;
    uint32_t offset[256];
    uint32_t sum = 0;
    for (int b = 0; b < 256; ++b) {
      offset[b] = sum;
      sum += hist[pass][b];
    }
    const unsigned shift = static_cast<unsigned>(pass * 8);
    for (size_t i = 0; i < n; ++i) {
      const uint32_t v = src[i];
      dst[offset[(v >> shift) & 0xFFu]++] = v;
    }
    std::swap(src, dst);
    ++active_passes;
  }
  if ((active_passes & 1) != 0) {
    std::memcpy(data, scratch, n * sizeof(uint32_t));
  }
}

// ============================================================================
// K2: topk_sum_u32
// ============================================================================
uint64_t topk_s3_nth_element(const uint32_t* data, size_t n, size_t k, uint32_t* scratch) noexcept {
  if (n == 0 || k == 0) return 0;
  if (k >= n) {
    uint64_t sum = 0;
    for (size_t i = 0; i < n; ++i) sum += data[i];
    return sum;
  }
  std::memcpy(scratch, data, n * sizeof(uint32_t));
  std::nth_element(scratch, scratch + k, scratch + n, std::greater<uint32_t>{});
  uint64_t sum = 0;
  for (size_t i = 0; i < k; ++i) sum += scratch[i];
  return sum;
}

uint64_t topk_s0_linear_tiny(const uint32_t* data, size_t n, size_t k, uint32_t* scratch) noexcept {
  if (n == 0 || k == 0) return 0;
  if (k >= n) {
    uint64_t sum = 0;
    for (size_t i = 0; i < n; ++i) sum += data[i];
    return sum;
  }
  if (k > 8) [[unlikely]] {
    return topk_s3_nth_element(data, n, k, scratch);
  }
  uint32_t top[8];
  for (size_t i = 0; i < k; ++i) {
    const uint32_t v = data[i];
    size_t j = i;
    while (j > 0 && top[j - 1] < v) {
      top[j] = top[j - 1];
      --j;
    }
    top[j] = v;
  }
  uint32_t min_top = top[k - 1];
  for (size_t i = k; i < n; ++i) {
    const uint32_t v = data[i];
    if (v <= min_top) continue;
    size_t j = k - 1;
    while (j > 0 && top[j - 1] < v) {
      top[j] = top[j - 1];
      --j;
    }
    top[j] = v;
    min_top = top[k - 1];
  }
  uint64_t sum = 0;
  for (size_t i = 0; i < k; ++i) sum += top[i];
  return sum;
}

uint64_t topk_s1_sorted_tail(const uint32_t* data, size_t n, size_t k, uint32_t* scratch) noexcept {
  if (n == 0 || k == 0) return 0;
  if (k >= n) {
    uint64_t sum = 0;
    for (size_t i = 0; i < n; ++i) sum += data[i];
    return sum;
  }
  if (data[0] <= data[n - 1]) {
    for (size_t i = 1; i < n; ++i) {
      if (data[i] < data[i - 1]) [[unlikely]] {
        return topk_s3_nth_element(data, n, k, scratch);
      }
    }
    uint64_t sum = 0;
    for (size_t i = n - k; i < n; ++i) sum += data[i];
    return sum;
  } else {
    for (size_t i = 1; i < n; ++i) {
      if (data[i] > data[i - 1]) [[unlikely]] {
        return topk_s3_nth_element(data, n, k, scratch);
      }
    }
    uint64_t sum = 0;
    for (size_t i = 0; i < k; ++i) sum += data[i];
    return sum;
  }
}

uint64_t topk_s2_min_heap_k(const uint32_t* data, size_t n, size_t k, uint32_t* scratch) noexcept {
  if (n == 0 || k == 0) return 0;
  if (k >= n) {
    uint64_t sum = 0;
    for (size_t i = 0; i < n; ++i) sum += data[i];
    return sum;
  }
  if (k == 1) {
    uint32_t mx = data[0];
    for (size_t i = 1; i < n; ++i) {
      if (data[i] > mx) mx = data[i];
    }
    return mx;
  }
  std::memcpy(scratch, data, k * sizeof(uint32_t));
  for (size_t start = k / 2; start > 0; --start) {
    size_t idx = start - 1;
    const uint32_t val = scratch[idx];
    while (true) {
      size_t left = (idx << 1) + 1;
      if (left >= k) break;
      size_t right = left + 1;
      size_t smallest = (right < k && scratch[right] < scratch[left]) ? right : left;
      if (val <= scratch[smallest]) break;
      scratch[idx] = scratch[smallest];
      idx = smallest;
    }
    scratch[idx] = val;
  }
  uint32_t root = scratch[0];
  for (size_t i = k; i < n; ++i) {
    const uint32_t v = data[i];
    if (v <= root) continue;
    size_t idx = 0;
    while (true) {
      size_t left = (idx << 1) + 1;
      if (left >= k) break;
      size_t right = left + 1;
      size_t smallest = (right < k && scratch[right] < scratch[left]) ? right : left;
      if (v <= scratch[smallest]) break;
      scratch[idx] = scratch[smallest];
      idx = smallest;
    }
    scratch[idx] = v;
    root = scratch[0];
  }
  uint64_t sum = 0;
  for (size_t i = 0; i < k; ++i) sum += scratch[i];
  return sum;
}

// ============================================================================
// K3: batch_lookup_u32
// ============================================================================
inline bool branchless_contains(const uint32_t* h, size_t n, uint32_t key) noexcept {
  size_t base = 0;
  size_t len = n;
  while (len > 1) {
    const size_t half = len >> 1;
    base += (h[base + half] <= key) ? half : 0;
    len -= half;
  }
  return h[base] == key;
}

size_t lu_s1_branchless_bsearch(const uint32_t* haystack, size_t n,
                                const uint32_t* queries, size_t q) noexcept {
  if (n == 0 || q == 0) return 0;
  size_t hits = 0;
  for (size_t j = 0; j < q; ++j) {
    hits += static_cast<size_t>(branchless_contains(haystack, n, queries[j]));
  }
  return hits;
}

size_t lu_s0_linear_haystack(const uint32_t* haystack, size_t n,
                             const uint32_t* queries, size_t q) noexcept {
  if (n == 0 || q == 0) return 0;
  if (n > 64) [[unlikely]] {
    return lu_s1_branchless_bsearch(haystack, n, queries, q);
  }
  size_t hits = 0;
  for (size_t j = 0; j < q; ++j) {
    const uint32_t key = queries[j];
    for (size_t i = 0; i < n; ++i) {
      if (haystack[i] >= key) {
        hits += static_cast<size_t>(haystack[i] == key);
        break;
      }
    }
  }
  return hits;
}

size_t lu_s2_two_ptr_merge(const uint32_t* haystack, size_t n,
                           const uint32_t* queries, size_t q) noexcept {
  if (n == 0 || q == 0) return 0;
  size_t hits = 0;
  size_t hi = 0;
  uint32_t prev_q = queries[0];
  for (size_t j = 0; j < q; ++j) {
    const uint32_t key = queries[j];
    if (key < prev_q) [[unlikely]] {
      return hits + lu_s1_branchless_bsearch(haystack, n, queries + j, q - j);
    }
    prev_q = key;
    while (hi < n && haystack[hi] < key) ++hi;
    if (hi < n && haystack[hi] == key) ++hits;
  }
  return hits;
}

size_t lu_s3_galloping_search(const uint32_t* haystack, size_t n,
                              const uint32_t* queries, size_t q) noexcept {
  if (n == 0 || q == 0) return 0;
  size_t hits = 0;
  size_t pos = 0;
  uint32_t prev_q = queries[0];
  for (size_t j = 0; j < q; ++j) {
    const uint32_t key = queries[j];
    if (key < prev_q) [[unlikely]] {
      return hits + lu_s1_branchless_bsearch(haystack, n, queries + j, q - j);
    }
    prev_q = key;
    if (pos >= n) continue;
    if (haystack[pos] >= key) {
      hits += static_cast<size_t>(haystack[pos] == key);
      continue;
    }
    size_t step = 1;
    size_t lo = pos;
    while (pos + step < n && haystack[pos + step] < key) {
      lo = pos + step;
      step <<= 1;
    }
    const size_t hi = (pos + step < n) ? (pos + step + 1) : n;
    size_t base = lo;
    size_t len = hi - lo;
    while (len > 1) {
      const size_t half = len >> 1;
      base += (haystack[base + half] <= key) ? half : 0;
      len -= half;
    }
    if (haystack[base] == key) {
      ++hits;
      pos = base;
    } else if (haystack[base] < key) {
      pos = base + 1;
    } else {
      pos = base;
    }
  }
  return hits;
}

// ============================================================================
// K4: filter_distinct_u16
// ============================================================================
size_t fd_s3_fused_bitset_64k(const uint16_t* data, size_t n, uint16_t lo, uint16_t hi) noexcept {
  if (n == 0 || lo > hi) return 0;
  const uint32_t span = static_cast<uint32_t>(hi) - static_cast<uint32_t>(lo);
  const size_t w_lo = static_cast<size_t>(lo) >> 6;
  const size_t w_hi = static_cast<size_t>(hi) >> 6;
  uint64_t bits[1024];
  std::memset(bits + w_lo, 0, (w_hi - w_lo + 1) * sizeof(uint64_t));
  for (size_t i = 0; i < n; ++i) {
    const uint32_t v = data[i];
    if (v - static_cast<uint32_t>(lo) <= span) {
      bits[v >> 6] |= (uint64_t{1} << (v & 63u));
    }
  }
  size_t total = 0;
  for (size_t w = w_lo; w <= w_hi; ++w) {
    total += static_cast<size_t>(std::popcount(bits[w]));
  }
  return total;
}

size_t fd_s1_fused_narrow_bits(const uint16_t* data, size_t n, uint16_t lo, uint16_t hi) noexcept {
  if (n == 0 || lo > hi) return 0;
  const uint32_t span = static_cast<uint32_t>(hi) - static_cast<uint32_t>(lo);
  if (span >= 4096u) [[unlikely]] {
    return fd_s3_fused_bitset_64k(data, n, lo, hi);
  }
  const size_t n_words = (static_cast<size_t>(span) >> 6) + 1;
  uint64_t bits[64];
  std::memset(bits, 0, n_words * sizeof(uint64_t));
  for (size_t i = 0; i < n; ++i) {
    const uint32_t d = static_cast<uint32_t>(data[i]) - static_cast<uint32_t>(lo);
    if (d <= span) {
      bits[d >> 6] |= (uint64_t{1} << (d & 63u));
    }
  }
  size_t total = 0;
  for (size_t w = 0; w < n_words; ++w) {
    total += static_cast<size_t>(std::popcount(bits[w]));
  }
  return total;
}

size_t fd_s2_fused_open_hash(const uint16_t* data, size_t n, uint16_t lo, uint16_t hi) noexcept {
  if (n == 0 || lo > hi) return 0;
  const uint32_t span = static_cast<uint32_t>(hi) - static_cast<uint32_t>(lo);
  constexpr uint32_t kMask = 511u;
  uint16_t keys[512];
  uint8_t used[512];
  std::memset(used, 0, sizeof(used));
  size_t unique = 0;
  for (size_t i = 0; i < n; ++i) {
    const uint16_t v = data[i];
    if (static_cast<uint32_t>(v) - static_cast<uint32_t>(lo) > span) continue;
    uint32_t slot = ((static_cast<uint32_t>(v) * 40503u) >> 7) & kMask;
    while (used[slot]) {
      if (keys[slot] == v) goto next_fd;
      slot = (slot + 1u) & kMask;
    }
    if (unique == 160) [[unlikely]] {
      return (span < 4096u) ? fd_s1_fused_narrow_bits(data, n, lo, hi)
                            : fd_s3_fused_bitset_64k(data, n, lo, hi);
    }
    used[slot] = 1;
    keys[slot] = v;
    ++unique;
  next_fd:;
  }
  return unique;
}

size_t fd_s0_fused_sorted_win(const uint16_t* data, size_t n, uint16_t lo, uint16_t hi) noexcept {
  if (n == 0 || lo > hi) return 0;
  const uint32_t span = static_cast<uint32_t>(hi) - static_cast<uint32_t>(lo);
  uint16_t prev = data[0];
  bool have_match = false;
  uint16_t last_match = 0;
  size_t unique = 0;
  if (static_cast<uint32_t>(prev) - static_cast<uint32_t>(lo) <= span) {
    have_match = true;
    last_match = prev;
    unique = 1;
  }
  for (size_t i = 1; i < n; ++i) {
    const uint16_t v = data[i];
    if (v < prev) [[unlikely]] {
      if (span < 4096u) return fd_s1_fused_narrow_bits(data, n, lo, hi);
      return (n <= 256) ? fd_s2_fused_open_hash(data, n, lo, hi)
                        : fd_s3_fused_bitset_64k(data, n, lo, hi);
    }
    prev = v;
    if (static_cast<uint32_t>(v) - static_cast<uint32_t>(lo) <= span) {
      if (!have_match || v != last_match) {
        ++unique;
        last_match = v;
        have_match = true;
      }
    }
  }
  return unique;
}

// ============================================================================
// K5: dedup_sorted_u32 (returns exact sorted unique elements in out[0..ret-1])
// ============================================================================
size_t dedup_s3_std_sort_unique(const uint32_t* data, size_t n, uint32_t* out) noexcept {
  if (n == 0) return 0;
  std::memcpy(out, data, n * sizeof(uint32_t));
  std::sort(out, out + n);
  return static_cast<size_t>(std::unique(out, out + n) - out);
}

size_t dedup_s0_sorted_scan(const uint32_t* data, size_t n, uint32_t* out) noexcept {
  if (n == 0) return 0;
  uint32_t prev = data[0];
  out[0] = prev;
  size_t m = 1;
  for (size_t i = 1; i < n; ++i) {
    const uint32_t v = data[i];
    if (v < prev) [[unlikely]] {
      return dedup_s3_std_sort_unique(data, n, out);
    }
    if (v != prev) {
      out[m++] = v;
      prev = v;
    }
  }
  return m;
}

size_t dedup_s1_open_hash_512(const uint32_t* data, size_t n, uint32_t* out) noexcept {
  if (n == 0) return 0;
  constexpr uint32_t kMask = 511u;
  uint32_t keys[512];
  uint8_t used[512];
  std::memset(used, 0, sizeof(used));
  size_t m = 0;
  for (size_t i = 0; i < n; ++i) {
    const uint32_t v = data[i];
    uint32_t slot = ((v * 2654435761u) >> 23) & kMask;
    while (used[slot]) {
      if (keys[slot] == v) goto next_dd;
      slot = (slot + 1u) & kMask;
    }
    if (m == 160) [[unlikely]] {
      return dedup_s3_std_sort_unique(data, n, out);
    }
    used[slot] = 1;
    keys[slot] = v;
    out[m++] = v;
  next_dd:;
  }
  std::sort(out, out + m);
  return m;
}

size_t dedup_s2_radix_unique(const uint32_t* data, size_t n, uint32_t* out, uint32_t* scratch) noexcept {
  if (n == 0) return 0;
  std::memcpy(out, data, n * sizeof(uint32_t));
  sort_s2_radix_lsd(out, n, scratch);
  size_t m = 1;
  uint32_t prev = out[0];
  for (size_t i = 1; i < n; ++i) {
    const uint32_t v = out[i];
    if (v != prev) {
      out[m++] = v;
      prev = v;
    }
  }
  return m;
}

// ============================================================================
// K6: partition_u32 (in-place < pivot | >= pivot, exact permutation)
// ============================================================================
size_t part_s1_branchless_lomuto(uint32_t* data, size_t n, uint32_t pivot) noexcept {
  size_t w = 0;
  for (size_t i = 0; i < n; ++i) {
    const uint32_t v = data[i];
    const size_t lt = static_cast<size_t>(v < pivot);
    data[i] = data[w];
    data[w] = v;
    w += lt;
  }
  return w;
}

size_t part_s0_already_check(uint32_t* data, size_t n, uint32_t pivot) noexcept {
  size_t w = 0;
  while (w < n && data[w] < pivot) ++w;
  size_t i = w;
  while (i < n && data[i] >= pivot) ++i;
  if (i == n) return w;
  // Finish remaining tail [i..n-1] with branchless Lomuto starting at w
  for (; i < n; ++i) {
    const uint32_t v = data[i];
    const size_t lt = static_cast<size_t>(v < pivot);
    data[i] = data[w];
    data[w] = v;
    w += lt;
  }
  return w;
}

size_t part_s2_hoare_two_ptr(uint32_t* data, size_t n, uint32_t pivot) noexcept {
  size_t l = 0;
  size_t r = n;
  while (true) {
    while (l < r && data[l] < pivot) ++l;
    while (l < r && data[r - 1] >= pivot) --r;
    if (l >= r) return l;
    std::swap(data[l], data[r - 1]);
    ++l;
    --r;
  }
}

size_t part_s3_std_partition(uint32_t* data, size_t n, uint32_t pivot) noexcept {
  return static_cast<size_t>(
      std::partition(data, data + n, [pivot](uint32_t x) { return x < pivot; }) - data);
}

// ============================================================================
// K7: merge_sorted_u32 (byte-identical to std::merge)
// ============================================================================
void merge_s1_branchless(const uint32_t* a, size_t na,
                         const uint32_t* b, size_t nb, uint32_t* out) noexcept {
  size_t i = 0, j = 0;
  uint32_t* dst = out;
  while (i < na && j < nb) {
    const uint32_t va = a[i];
    const uint32_t vb = b[j];
    const bool take_a = (va <= vb);
    *dst++ = take_a ? va : vb;
    i += static_cast<size_t>(take_a);
    j += static_cast<size_t>(!take_a);
  }
  if (i < na) std::memcpy(dst, a + i, (na - i) * sizeof(uint32_t));
  if (j < nb) std::memcpy(dst, b + j, (nb - j) * sizeof(uint32_t));
}

void merge_s0_disjoint_copy(const uint32_t* a, size_t na,
                            const uint32_t* b, size_t nb, uint32_t* out) noexcept {
  if (na == 0) {
    if (nb) std::memcpy(out, b, nb * sizeof(uint32_t));
    return;
  }
  if (nb == 0) {
    std::memcpy(out, a, na * sizeof(uint32_t));
    return;
  }
  if (a[na - 1] <= b[0]) {
    std::memcpy(out, a, na * sizeof(uint32_t));
    std::memcpy(out + na, b, nb * sizeof(uint32_t));
    return;
  }
  if (b[nb - 1] <= a[0]) {
    std::memcpy(out, b, nb * sizeof(uint32_t));
    std::memcpy(out + nb, a, na * sizeof(uint32_t));
    return;
  }
  merge_s1_branchless(a, na, b, nb, out);
}

// Gallop count of elements in arr[0..len-1] that are <= key (if inclusive) or < key.
inline size_t gallop_count_le(const uint32_t* arr, size_t len, uint32_t key) noexcept {
  size_t step = 1;
  size_t lo = 0;
  while (step < len && arr[step] <= key) {
    lo = step;
    step <<= 1;
  }
  const size_t hi = (step < len) ? (step + 1) : len;
  // Upper bound of key in arr[lo..hi)
  size_t l = lo, r = hi;
  while (l < r) {
    const size_t mid = l + ((r - l) >> 1);
    if (arr[mid] <= key) l = mid + 1;
    else r = mid;
  }
  return l;
}

inline size_t gallop_count_lt(const uint32_t* arr, size_t len, uint32_t key) noexcept {
  size_t step = 1;
  size_t lo = 0;
  while (step < len && arr[step] < key) {
    lo = step;
    step <<= 1;
  }
  const size_t hi = (step < len) ? (step + 1) : len;
  size_t l = lo, r = hi;
  while (l < r) {
    const size_t mid = l + ((r - l) >> 1);
    if (arr[mid] < key) l = mid + 1;
    else r = mid;
  }
  return l;
}

void merge_s2_galloping(const uint32_t* a, size_t na,
                        const uint32_t* b, size_t nb, uint32_t* out) noexcept {
  size_t i = 0, j = 0;
  uint32_t* dst = out;
  int run_a = 0, run_b = 0;
  int short_gallops = 0;
  constexpr int kMinGallop = 4;
  while (i < na && j < nb) {
    if (a[i] <= b[j]) {
      *dst++ = a[i++];
      ++run_a;
      run_b = 0;
      if (run_a >= kMinGallop && i < na) {
        const size_t cnt = gallop_count_le(a + i, na - i, b[j]);
        if (cnt > 0) {
          std::memcpy(dst, a + i, cnt * sizeof(uint32_t));
          dst += cnt;
          i += cnt;
        }
        run_a = 0;
        if (cnt < 4) {
          if (++short_gallops >= 3) {
            merge_s1_branchless(a + i, na - i, b + j, nb - j, dst);
            return;
          }
        } else {
          short_gallops = 0;
        }
      }
    } else {
      *dst++ = b[j++];
      ++run_b;
      run_a = 0;
      if (run_b >= kMinGallop && j < nb) {
        const size_t cnt = gallop_count_lt(b + j, nb - j, a[i]);
        if (cnt > 0) {
          std::memcpy(dst, b + j, cnt * sizeof(uint32_t));
          dst += cnt;
          j += cnt;
        }
        run_b = 0;
        if (cnt < 4) {
          if (++short_gallops >= 3) {
            merge_s1_branchless(a + i, na - i, b + j, nb - j, dst);
            return;
          }
        } else {
          short_gallops = 0;
        }
      }
    }
  }
  if (i < na) std::memcpy(dst, a + i, (na - i) * sizeof(uint32_t));
  if (j < nb) std::memcpy(dst, b + j, (nb - j) * sizeof(uint32_t));
}

void merge_s3_std_merge(const uint32_t* a, size_t na,
                        const uint32_t* b, size_t nb, uint32_t* out) noexcept {
  std::merge(a, a + na, b, b + nb, out);
}

// ============================================================================
// Strictly O(1) Micro-Probe Helper
// ============================================================================
struct ProbeStats {
  uint32_t s_min = 0;
  uint32_t s_max = 0;
  int s_uniq = 0;
  int s_mono = 1;
  int s_rev = 1;
  int s_amo = 0;
  int s_aeq = 0;
  int s_inv = 0;
  int bspan = 0;
};

template <typename T>
ProbeStats probe_array_o1(const T* a, size_t n) noexcept {
  ProbeStats p;
  if (n == 0 || a == nullptr) return p;
  constexpr size_t kS = 32;
  uint32_t samp[kS];
  const size_t m = std::min(n, kS);
  for (size_t i = 0; i < m; ++i) {
    const size_t idx = (m == 1) ? 0 : (i * (n - 1)) / (m - 1);
    samp[i] = static_cast<uint32_t>(a[idx]);
  }
  p.s_min = samp[0];
  p.s_max = samp[0];
  uint32_t diff_bits = 0;
  for (size_t i = 0; i < m; ++i) {
    if (samp[i] < p.s_min) p.s_min = samp[i];
    if (samp[i] > p.s_max) p.s_max = samp[i];
    if (i > 0 && samp[i] < samp[i - 1]) p.s_mono = 0;
    if (i > 0 && samp[i] > samp[i - 1]) p.s_rev = 0;
    diff_bits |= (samp[i] ^ samp[0]);
  }
  p.bspan = ((diff_bits & 0xFFu) != 0) + (((diff_bits >> 8) & 0xFFu) != 0) +
            (((diff_bits >> 16) & 0xFFu) != 0) + (((diff_bits >> 24) & 0xFFu) != 0);
  for (size_t i = 0; i < m; ++i) {
    bool seen = false;
    for (size_t j = 0; j < i; ++j) {
      if (samp[j] == samp[i]) { seen = true; break; }
    }
    if (!seen) ++p.s_uniq;
  }
  constexpr size_t kPairs = 16;
  if (n >= 2) {
    const size_t max_idx = n - 2;
    for (size_t i = 0; i < kPairs; ++i) {
      const size_t idx = (i < 8) ? (i * max_idx) / 7
                                 : ((i * 2654435761ULL) % (max_idx + 1));
      if (a[idx] <= a[idx + 1]) ++p.s_amo;
      if (a[idx] == a[idx + 1]) ++p.s_aeq;
      if (a[idx] > a[idx + 1]) ++p.s_inv;
    }
  } else {
    p.s_amo = static_cast<int>(kPairs);
  }
  return p;
}

}  // namespace

// ============================================================================
// Public Dispatch & Baseline Entrypoints
// ============================================================================
[[gnu::noinline]] size_t distinct_count_dispatch(int sched_id, const uint16_t* data, size_t n) noexcept {
  switch (sched_id) {
    case 0: return dc_s0_linear_tiny(data, n);
    case 1: return dc_s1_sorted_run(data, n);
    case 2: return dc_s2_bitset_64k(data, n);
    case 3: return dc_s3_open_hash_512(data, n);
    default: return dc_s2_bitset_64k(data, n);
  }
}

[[gnu::noinline]] size_t distinct_count_baseline(const uint16_t* data, size_t n) noexcept {
  return (n <= 32) ? dc_s0_linear_tiny(data, n) : dc_s2_bitset_64k(data, n);
}

[[gnu::noinline]] void sort_dispatch(int sched_id, uint32_t* data, size_t n, uint32_t* scratch) noexcept {
  switch (sched_id) {
    case 0: sort_s0_insertion_budget(data, n); return;
    case 1: sort_s1_monotone_check(data, n); return;
    case 2: sort_s2_radix_lsd(data, n, scratch); return;
    case 3: sort_s3_std_sort(data, n); return;
    default: sort_s3_std_sort(data, n); return;
  }
}

[[gnu::noinline]] void sort_baseline(uint32_t* data, size_t n) noexcept {
  sort_s3_std_sort(data, n);
}

[[gnu::noinline]] uint64_t topk_sum_dispatch(int sched_id, const uint32_t* data, size_t n, size_t k, uint32_t* scratch) noexcept {
  switch (sched_id) {
    case 0: return topk_s0_linear_tiny(data, n, k, scratch);
    case 1: return topk_s1_sorted_tail(data, n, k, scratch);
    case 2: return topk_s2_min_heap_k(data, n, k, scratch);
    case 3: return topk_s3_nth_element(data, n, k, scratch);
    default: return topk_s3_nth_element(data, n, k, scratch);
  }
}

[[gnu::noinline]] uint64_t topk_sum_baseline(const uint32_t* data, size_t n, size_t k, uint32_t* scratch) noexcept {
  return topk_s3_nth_element(data, n, k, scratch);
}

[[gnu::noinline]] size_t batch_lookup_dispatch(int sched_id, const uint32_t* haystack, size_t n,
                                               const uint32_t* queries, size_t q) noexcept {
  switch (sched_id) {
    case 0: return lu_s0_linear_haystack(haystack, n, queries, q);
    case 1: return lu_s1_branchless_bsearch(haystack, n, queries, q);
    case 2: return lu_s2_two_ptr_merge(haystack, n, queries, q);
    case 3: return lu_s3_galloping_search(haystack, n, queries, q);
    default: return lu_s1_branchless_bsearch(haystack, n, queries, q);
  }
}

[[gnu::noinline]] size_t batch_lookup_baseline(const uint32_t* haystack, size_t n,
                                               const uint32_t* queries, size_t q) noexcept {
  if (n == 0 || q == 0) return 0;
  size_t hits = 0;
  for (size_t j = 0; j < q; ++j) {
    hits += static_cast<size_t>(std::binary_search(haystack, haystack + n, queries[j]));
  }
  return hits;
}

[[gnu::noinline]] size_t filter_distinct_dispatch(int sched_id, const uint16_t* data, size_t n,
                                                  uint16_t lo, uint16_t hi) noexcept {
  switch (sched_id) {
    case 0: return fd_s0_fused_sorted_win(data, n, lo, hi);
    case 1: return fd_s1_fused_narrow_bits(data, n, lo, hi);
    case 2: return fd_s2_fused_open_hash(data, n, lo, hi);
    case 3: return fd_s3_fused_bitset_64k(data, n, lo, hi);
    default: return fd_s3_fused_bitset_64k(data, n, lo, hi);
  }
}

[[gnu::noinline]] size_t filter_distinct_baseline(const uint16_t* data, size_t n,
                                                  uint16_t lo, uint16_t hi, uint16_t* scratch) noexcept {
  if (n == 0 || lo > hi) return 0;
  const uint32_t span = static_cast<uint32_t>(hi) - static_cast<uint32_t>(lo);
  size_t m = 0;
  for (size_t i = 0; i < n; ++i) {
    const uint16_t v = data[i];
    if (static_cast<uint32_t>(v) - static_cast<uint32_t>(lo) <= span) {
      scratch[m++] = v;
    }
  }
  return distinct_count_baseline(scratch, m);
}

[[gnu::noinline]] size_t dedup_sorted_dispatch(int sched_id, const uint32_t* data, size_t n,
                                               uint32_t* out, uint32_t* scratch) noexcept {
  switch (sched_id) {
    case 0: return dedup_s0_sorted_scan(data, n, out);
    case 1: return dedup_s1_open_hash_512(data, n, out);
    case 2: return dedup_s2_radix_unique(data, n, out, scratch);
    case 3: return dedup_s3_std_sort_unique(data, n, out);
    default: return dedup_s3_std_sort_unique(data, n, out);
  }
}

[[gnu::noinline]] size_t dedup_sorted_baseline(const uint32_t* data, size_t n, uint32_t* out) noexcept {
  return dedup_s3_std_sort_unique(data, n, out);
}

[[gnu::noinline]] size_t partition_dispatch(int sched_id, uint32_t* data, size_t n, uint32_t pivot) noexcept {
  switch (sched_id) {
    case 0: return part_s0_already_check(data, n, pivot);
    case 1: return part_s1_branchless_lomuto(data, n, pivot);
    case 2: return part_s2_hoare_two_ptr(data, n, pivot);
    case 3: return part_s3_std_partition(data, n, pivot);
    default: return part_s1_branchless_lomuto(data, n, pivot);
  }
}

[[gnu::noinline]] size_t partition_baseline(uint32_t* data, size_t n, uint32_t pivot) noexcept {
  return part_s3_std_partition(data, n, pivot);
}

[[gnu::noinline]] void merge_sorted_dispatch(int sched_id, const uint32_t* a, size_t na,
                                             const uint32_t* b, size_t nb, uint32_t* out) noexcept {
  switch (sched_id) {
    case 0: merge_s0_disjoint_copy(a, na, b, nb, out); return;
    case 1: merge_s1_branchless(a, na, b, nb, out); return;
    case 2: merge_s2_galloping(a, na, b, nb, out); return;
    case 3: merge_s3_std_merge(a, na, b, nb, out); return;
    default: merge_s1_branchless(a, na, b, nb, out); return;
  }
}

[[gnu::noinline]] void merge_sorted_baseline(const uint32_t* a, size_t na,
                                             const uint32_t* b, size_t nb, uint32_t* out) noexcept {
  merge_s3_std_merge(a, na, b, nb, out);
}

// ============================================================================
// Strictly O(1) Micro-Probe Prompt Builders
// ============================================================================
std::string probe_distinct_count_prompt(const uint16_t* data, size_t n) {
  const auto p = probe_array_o1(data, n);
  std::ostringstream os;
  os << "IR op=dc n=" << n << " sp=" << (p.s_max - p.s_min) << " uq=" << p.s_uniq
     << " mo=" << p.s_mono << " amo=" << p.s_amo << " aeq=" << p.s_aeq << " inv=" << p.s_inv << " -> s=";
  return os.str();
}

std::string probe_sort_prompt(const uint32_t* data, size_t n) {
  const auto p = probe_array_o1(data, n);
  std::ostringstream os;
  os << "IR op=sort n=" << n << " bs=" << p.bspan << " uq=" << p.s_uniq
     << " mo=" << p.s_mono << " rev=" << p.s_rev << " amo=" << p.s_amo << " inv=" << p.s_inv << " -> s=";
  return os.str();
}

std::string probe_topk_sum_prompt(const uint32_t* data, size_t n, size_t k) {
  const auto p = probe_array_o1(data, n);
  const int kp = static_cast<int>((std::min(k, n) * 1000ULL) / std::max<size_t>(1, n));
  std::ostringstream os;
  os << "IR op=topk n=" << n << " k=" << k << " kp=" << kp << " uq=" << p.s_uniq
     << " mo=" << p.s_mono << " rev=" << p.s_rev << " amo=" << p.s_amo << " inv=" << p.s_inv << " -> s=";
  return os.str();
}

std::string probe_batch_lookup_prompt(const uint32_t* haystack, size_t n, const uint32_t* queries, size_t q) {
  const auto qp = probe_array_o1(queries, q);
  const uint64_t h_span = (n > 0 && haystack) ? std::max<uint64_t>(1, haystack[n - 1] - haystack[0]) : 1;
  const int qsp = static_cast<int>(std::min<uint64_t>(100, ((qp.s_max - qp.s_min) * 100ULL) / h_span));
  const int ratio = static_cast<int>(std::min<uint64_t>(9999, (q * 1000ULL) / std::max<size_t>(1, n)));
  std::ostringstream os;
  os << "IR op=lu n=" << n << " q=" << q << " qp=" << ratio << " qmo=" << qp.s_mono
     << " qamo=" << qp.s_amo << " qinv=" << qp.s_inv << " qsp=" << qsp << " -> s=";
  return os.str();
}

std::string probe_filter_distinct_prompt(const uint16_t* data, size_t n, uint16_t lo, uint16_t hi) {
  const auto p = probe_array_o1(data, n);
  int sel = 0;
  if (n > 0 && data) {
    const size_t m = std::min<size_t>(n, 32);
    for (size_t i = 0; i < m; ++i) {
      const size_t idx = (m == 1) ? 0 : (i * (n - 1)) / (m - 1);
      if (data[idx] >= lo && data[idx] <= hi) ++sel;
    }
  }
  const uint32_t fsp = (hi >= lo) ? (static_cast<uint32_t>(hi) - static_cast<uint32_t>(lo)) : 0u;
  std::ostringstream os;
  os << "IR op=fd n=" << n << " fsp=" << fsp << " sel=" << sel << " uq=" << p.s_uniq
     << " mo=" << p.s_mono << " amo=" << p.s_amo << " inv=" << p.s_inv << " -> s=";
  return os.str();
}

std::string probe_dedup_sorted_prompt(const uint32_t* data, size_t n) {
  const auto p = probe_array_o1(data, n);
  std::ostringstream os;
  os << "IR op=dedup n=" << n << " bs=" << p.bspan << " uq=" << p.s_uniq
     << " mo=" << p.s_mono << " amo=" << p.s_amo << " aeq=" << p.s_aeq << " inv=" << p.s_inv << " -> s=";
  return os.str();
}

std::string probe_partition_prompt(const uint32_t* data, size_t n, uint32_t pivot) {
  int lt_cnt = 0;
  int transitions = 0;
  int already_ok = 1;
  bool seen_ge = false;
  if (n > 0 && data) {
    const size_t m = std::min<size_t>(n, 32);
    bool prev_lt = false;
    for (size_t i = 0; i < m; ++i) {
      const size_t idx = (m == 1) ? 0 : (i * (n - 1)) / (m - 1);
      const bool lt = (data[idx] < pivot);
      if (lt) {
        ++lt_cnt;
        if (seen_ge) already_ok = 0;
      } else {
        seen_ge = true;
      }
      if (i > 0 && lt != prev_lt) ++transitions;
      prev_lt = lt;
    }
  }
  const auto p = probe_array_o1(data, n);
  std::ostringstream os;
  os << "IR op=part n=" << n << " lt=" << lt_cnt << " tr=" << transitions
     << " ok=" << already_ok << " mo=" << p.s_mono << " inv=" << p.s_inv << " -> s=";
  return os.str();
}

std::string probe_merge_sorted_prompt(const uint32_t* a, size_t na, const uint32_t* b, size_t nb) {
  int disj = 0;
  int ovl = 0;
  if (na > 0 && nb > 0 && a && b) {
    if (a[na - 1] <= b[0] || b[nb - 1] <= a[0]) {
      disj = 1;
    } else {
      const uint64_t lo = std::max(a[0], b[0]);
      const uint64_t hi = std::min(a[na - 1], b[nb - 1]);
      const uint64_t span = std::max<uint64_t>(1, std::max(a[na - 1], b[nb - 1]) - std::min(a[0], b[0]));
      ovl = (hi >= lo) ? static_cast<int>(std::min<uint64_t>(100, ((hi - lo) * 100ULL) / span)) : 0;
    }
  } else {
    disj = 1;
  }
  const size_t mn = std::min(na, nb);
  const size_t mx = std::max<size_t>(1, std::max(na, nb));
  const int skew = static_cast<int>((mn * 1000ULL) / mx);
  std::ostringstream os;
  os << "IR op=merge na=" << na << " nb=" << nb << " sk=" << skew
     << " dj=" << disj << " ov=" << ovl << " -> s=";
  return os.str();
}

}  // namespace splm::fast
