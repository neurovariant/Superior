#if defined(__linux__) && !defined(_DEFAULT_SOURCE)
#define _DEFAULT_SOURCE 1
#endif

#include "splm/fast_grep.hpp"
#include "fast_regex.hpp"
#include "grep_index.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <dirent.h>
#include <exception>
#include <fcntl.h>
#include <functional>
#include <iterator>
#include <memory>
#include <mutex>
#include <semaphore>
#include <stdexcept>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/uio.h>
#if defined(__APPLE__)
#include <sys/attr.h>
#include <sys/vnode.h>
#endif
#include <thread>
#include <unistd.h>
#include <unordered_set>

#if defined(__ARM_NEON) || defined(__aarch64__)
#include <arm_neon.h>
#define SPLM_HAS_NEON 1
#else
#define SPLM_HAS_NEON 0
#endif

#if (defined(__x86_64__) || defined(_M_X64)) && (defined(__GNUC__) || defined(__clang__))
#include <immintrin.h>
#define SPLM_HAS_X86_AVX2_DISPATCH 1
#else
#define SPLM_HAS_X86_AVX2_DISPATCH 0
#endif

namespace splm::fast {

namespace {

using Clock = std::chrono::steady_clock;

struct DirId {
  dev_t dev;
  ino_t ino;
  bool operator==(const DirId&) const noexcept = default;
};

struct DirIdHash {
  size_t operator()(const DirId& id) const noexcept {
    const uint64_t a = static_cast<uint64_t>(id.dev);
    const uint64_t b = static_cast<uint64_t>(id.ino);
    return static_cast<size_t>((a * 0x9E3779B185EBCA87ULL) ^
                               (b + 0x9E3779B97F4A7C15ULL + (a << 6) + (a >> 2)));
  }
};

// Empirical byte rarity score for C/C++ source code (higher = rarer, better SIMD anchor).
constexpr uint8_t byte_rarity(uint8_t c) noexcept {
  if (c == ' ' || c == '\n' || c == '\t' || c == '\r') return 1;
  if (c == 'e' || c == 't' || c == 'a' || c == 'i' || c == 'n' || c == 'o' || c == 's' || c == 'r') return 5;
  if (c == 'l' || c == 'c' || c == 'd' || c == 'u' || c == 'p' || c == 'm' || c == '_' || c == ';') return 15;
  if (c == '(' || c == ')' || c == '{' || c == '}' || c == ',' || c == '.' || c == '=' || c == '/') return 12;
  if (c >= 'a' && c <= 'z') return 40;
  if (c >= '0' && c <= '9') return 55;
  if (c >= 'A' && c <= 'Z') return 75;
  return 90;  // punctuation like ':', '<', '>', '[', ']', non-ASCII, etc.
}

inline uint8_t ascii_lower(uint8_t c) noexcept {
  return (c >= 'A' && c <= 'Z') ? static_cast<uint8_t>(c | 0x20u) : c;
}

inline bool ascii_eq_ci(const uint8_t* a, const uint8_t* b, size_t n) noexcept {
  for (size_t i = 0; i < n; ++i) {
    if (ascii_lower(a[i]) != ascii_lower(b[i])) return false;
  }
  return true;
}

// Pick the two rarest distinct byte offsets (off1, off2) in `needle` (needle_len >= 2).
inline void pick_rare_anchors(const uint8_t* needle, size_t len, size_t& off1, size_t& off2) noexcept {
  off1 = 0;
  uint8_t best1 = byte_rarity(needle[0]);
  for (size_t i = 1; i < len; ++i) {
    const uint8_t r = byte_rarity(needle[i]);
    if (r > best1) {
      best1 = r;
      off1 = i;
    }
  }
  off2 = (off1 == 0) ? (len - 1) : 0;
  uint8_t best2 = 0;
  for (size_t i = 0; i < len; ++i) {
    if (i == off1) continue;
    uint8_t r = byte_rarity(needle[i]);
    if (needle[i] != needle[off1]) r = static_cast<uint8_t>(std::min<int>(255, r + 25));
    if (r > best2) {
      best2 = r;
      off2 = i;
    }
  }
}

#if SPLM_HAS_NEON
inline uint64_t neon_movemask_nibble(uint8x16_t m) noexcept {
  return vget_lane_u64(vreinterpret_u64_u8(vshrn_n_u16(vreinterpretq_u16_u8(m), 4)), 0);
}

inline bool neon_any_nonzero(uint8x16_t v) noexcept {
  return vmaxvq_u32(vreinterpretq_u32_u8(v)) != 0;
}
#endif

#if SPLM_HAS_X86_AVX2_DISPATCH
inline bool cpu_has_avx2() noexcept {
  static const bool supported = []() {
    __builtin_cpu_init();
    return __builtin_cpu_supports("avx2") != 0;
  }();
  return supported;
}

__attribute__((target("avx2")))
const uint8_t* avx2_memmem_impl(const uint8_t* hay, size_t hay_len,
                                const uint8_t* needle, size_t needle_len,
                                size_t off1, size_t off2) noexcept {
  const size_t limit = hay_len - needle_len + 1;
  const uint8_t b1 = needle[off1];
  const uint8_t b2 = needle[off2];
  const __m256i v1 = _mm256_set1_epi8(static_cast<char>(b1));
  const __m256i v2 = _mm256_set1_epi8(static_cast<char>(b2));
  size_t pos = 0;

  while (pos + 64 <= limit) {
    const uint8_t* p1 = hay + pos + off1;
    const uint8_t* p2 = hay + pos + off2;
    const __m256i m0 = _mm256_and_si256(
        _mm256_cmpeq_epi8(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(p1 + 0)), v1),
        _mm256_cmpeq_epi8(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(p2 + 0)), v2));
    const __m256i m1 = _mm256_and_si256(
        _mm256_cmpeq_epi8(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(p1 + 32)), v1),
        _mm256_cmpeq_epi8(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(p2 + 32)), v2));
    uint32_t mask0 = static_cast<uint32_t>(_mm256_movemask_epi8(m0));
    uint32_t mask1 = static_cast<uint32_t>(_mm256_movemask_epi8(m1));
    if ((mask0 | mask1) != 0) [[unlikely]] {
      while (mask0 != 0) {
        const unsigned bit = static_cast<unsigned>(__builtin_ctz(mask0));
        const size_t cand = pos + bit;
        if (std::memcmp(hay + cand, needle, needle_len) == 0) return hay + cand;
        mask0 &= (mask0 - 1u);
      }
      while (mask1 != 0) {
        const unsigned bit = static_cast<unsigned>(__builtin_ctz(mask1));
        const size_t cand = pos + 32u + bit;
        if (std::memcmp(hay + cand, needle, needle_len) == 0) return hay + cand;
        mask1 &= (mask1 - 1u);
      }
    }
    pos += 64;
  }

  while (pos + 32 <= limit) {
    const __m256i m = _mm256_and_si256(
        _mm256_cmpeq_epi8(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(hay + pos + off1)), v1),
        _mm256_cmpeq_epi8(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(hay + pos + off2)), v2));
    uint32_t mask = static_cast<uint32_t>(_mm256_movemask_epi8(m));
    while (mask != 0) {
      const unsigned bit = static_cast<unsigned>(__builtin_ctz(mask));
      const size_t cand = pos + bit;
      if (std::memcmp(hay + cand, needle, needle_len) == 0) return hay + cand;
      mask &= (mask - 1u);
    }
    pos += 32;
  }

  for (; pos < limit; ++pos) {
    if (hay[pos + off1] == b1 && hay[pos + off2] == b2) {
      if (std::memcmp(hay + pos, needle, needle_len) == 0) return hay + pos;
    }
  }
  return nullptr;
}

__attribute__((target("avx2")))
const uint8_t* avx2_memmem_ci_impl(const uint8_t* hay, size_t hay_len,
                                   const uint8_t* needle, size_t needle_len,
                                   size_t off1, size_t off2) noexcept {
  const size_t limit = hay_len - needle_len + 1;
  const uint8_t b1_lo = ascii_lower(needle[off1]);
  const uint8_t b2_lo = ascii_lower(needle[off2]);
  const uint8_t mask1 = (b1_lo >= 'a' && b1_lo <= 'z') ? 0x20u : 0x00u;
  const uint8_t mask2 = (b2_lo >= 'a' && b2_lo <= 'z') ? 0x20u : 0x00u;
  const __m256i v1 = _mm256_set1_epi8(static_cast<char>(b1_lo));
  const __m256i v2 = _mm256_set1_epi8(static_cast<char>(b2_lo));
  const __m256i vm1 = _mm256_set1_epi8(static_cast<char>(mask1));
  const __m256i vm2 = _mm256_set1_epi8(static_cast<char>(mask2));
  size_t pos = 0;

  while (pos + 64 <= limit) {
    const uint8_t* p1 = hay + pos + off1;
    const uint8_t* p2 = hay + pos + off2;
    const __m256i m0 = _mm256_and_si256(
        _mm256_cmpeq_epi8(_mm256_or_si256(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(p1 + 0)), vm1), v1),
        _mm256_cmpeq_epi8(_mm256_or_si256(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(p2 + 0)), vm2), v2));
    const __m256i m1 = _mm256_and_si256(
        _mm256_cmpeq_epi8(_mm256_or_si256(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(p1 + 32)), vm1), v1),
        _mm256_cmpeq_epi8(_mm256_or_si256(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(p2 + 32)), vm2), v2));
    uint32_t mask0 = static_cast<uint32_t>(_mm256_movemask_epi8(m0));
    uint32_t mask1 = static_cast<uint32_t>(_mm256_movemask_epi8(m1));
    if ((mask0 | mask1) != 0) [[unlikely]] {
      while (mask0 != 0) {
        const unsigned bit = static_cast<unsigned>(__builtin_ctz(mask0));
        const size_t cand = pos + bit;
        if (ascii_eq_ci(hay + cand, needle, needle_len)) return hay + cand;
        mask0 &= (mask0 - 1u);
      }
      while (mask1 != 0) {
        const unsigned bit = static_cast<unsigned>(__builtin_ctz(mask1));
        const size_t cand = pos + 32u + bit;
        if (ascii_eq_ci(hay + cand, needle, needle_len)) return hay + cand;
        mask1 &= (mask1 - 1u);
      }
    }
    pos += 64;
  }

  while (pos + 32 <= limit) {
    const __m256i m = _mm256_and_si256(
        _mm256_cmpeq_epi8(_mm256_or_si256(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(hay + pos + off1)), vm1), v1),
        _mm256_cmpeq_epi8(_mm256_or_si256(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(hay + pos + off2)), vm2), v2));
    uint32_t mask = static_cast<uint32_t>(_mm256_movemask_epi8(m));
    while (mask != 0) {
      const unsigned bit = static_cast<unsigned>(__builtin_ctz(mask));
      const size_t cand = pos + bit;
      if (ascii_eq_ci(hay + cand, needle, needle_len)) return hay + cand;
      mask &= (mask - 1u);
    }
    pos += 32;
  }

  for (; pos < limit; ++pos) {
    if (ascii_lower(hay[pos + off1]) == b1_lo && ascii_lower(hay[pos + off2]) == b2_lo) {
      if (ascii_eq_ci(hay + pos, needle, needle_len)) return hay + pos;
    }
  }
  return nullptr;
}

__attribute__((target("avx2")))
size_t avx2_count_newlines(const uint8_t* p, size_t len) noexcept {
  size_t count = 0;
  size_t i = 0;
  const __m256i nl = _mm256_set1_epi8('\n');
  while (i + 64 <= len) {
    const uint32_t m0 = static_cast<uint32_t>(_mm256_movemask_epi8(
        _mm256_cmpeq_epi8(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + i)), nl)));
    const uint32_t m1 = static_cast<uint32_t>(_mm256_movemask_epi8(
        _mm256_cmpeq_epi8(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + i + 32)), nl)));
    count += static_cast<size_t>(__builtin_popcount(m0) + __builtin_popcount(m1));
    i += 64;
  }
  while (i + 32 <= len) {
    const uint32_t m = static_cast<uint32_t>(_mm256_movemask_epi8(
        _mm256_cmpeq_epi8(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + i)), nl)));
    count += static_cast<size_t>(__builtin_popcount(m));
    i += 32;
  }
  for (; i < len; ++i) count += static_cast<size_t>(p[i] == '\n');
  return count;
}
#endif

const uint8_t* neon_memchr_fast(const uint8_t* hay, size_t len, uint8_t byte) noexcept {
  return static_cast<const uint8_t*>(std::memchr(hay, byte, len));
}

// Case-sensitive 64-byte unrolled NEON / runtime-dispatched AVX2 2-byte rare-anchor search
const uint8_t* neon_memmem_impl(const uint8_t* hay, size_t hay_len,
                                const uint8_t* needle, size_t needle_len,
                                size_t off1, size_t off2) noexcept {
  if (needle_len == 0) return hay;
  if (hay_len < needle_len) return nullptr;
  if (needle_len == 1) return neon_memchr_fast(hay, hay_len, needle[0]);

#if SPLM_HAS_X86_AVX2_DISPATCH
  if (cpu_has_avx2()) {
    return avx2_memmem_impl(hay, hay_len, needle, needle_len, off1, off2);
  }
#endif

  const size_t limit = hay_len - needle_len + 1;
  const uint8_t b1 = needle[off1];
  const uint8_t b2 = needle[off2];
  size_t pos = 0;

#if SPLM_HAS_NEON
  const uint8x16_t v1 = vdupq_n_u8(b1);
  const uint8x16_t v2 = vdupq_n_u8(b2);

  while (pos + 64 <= limit) {
    const uint8_t* p1 = hay + pos + off1;
    const uint8_t* p2 = hay + pos + off2;
    const uint8x16_t m0 = vandq_u8(vceqq_u8(vld1q_u8(p1 + 0), v1), vceqq_u8(vld1q_u8(p2 + 0), v2));
    const uint8x16_t m1 = vandq_u8(vceqq_u8(vld1q_u8(p1 + 16), v1), vceqq_u8(vld1q_u8(p2 + 16), v2));
    const uint8x16_t m2 = vandq_u8(vceqq_u8(vld1q_u8(p1 + 32), v1), vceqq_u8(vld1q_u8(p2 + 32), v2));
    const uint8x16_t m3 = vandq_u8(vceqq_u8(vld1q_u8(p1 + 48), v1), vceqq_u8(vld1q_u8(p2 + 48), v2));
    const uint8x16_t any = vorrq_u8(vorrq_u8(m0, m1), vorrq_u8(m2, m3));
    if (neon_any_nonzero(any)) [[unlikely]] {
      const uint8x16_t ms[4] = {m0, m1, m2, m3};
      for (int lane = 0; lane < 4; ++lane) {
        uint64_t mask = neon_movemask_nibble(ms[lane]);
        while (mask != 0) {
          const unsigned bit = static_cast<unsigned>(__builtin_ctzll(mask));
          const size_t cand = pos + static_cast<size_t>(lane * 16) + (bit >> 2);
          if (std::memcmp(hay + cand, needle, needle_len) == 0) {
            return hay + cand;
          }
          mask &= ~(uint64_t{0xFULL} << (bit & ~3u));
        }
      }
    }
    pos += 64;
  }

  while (pos + 16 <= limit) {
    const uint8x16_t m = vandq_u8(
        vceqq_u8(vld1q_u8(hay + pos + off1), v1),
        vceqq_u8(vld1q_u8(hay + pos + off2), v2));
    if (neon_any_nonzero(m)) [[unlikely]] {
      uint64_t mask = neon_movemask_nibble(m);
      while (mask != 0) {
        const unsigned bit = static_cast<unsigned>(__builtin_ctzll(mask));
        const size_t cand = pos + (bit >> 2);
        if (std::memcmp(hay + cand, needle, needle_len) == 0) {
          return hay + cand;
        }
        mask &= ~(uint64_t{0xFULL} << (bit & ~3u));
      }
    }
    pos += 16;
  }
#endif

  for (; pos < limit; ++pos) {
    if (hay[pos + off1] == b1 && hay[pos + off2] == b2) {
      if (std::memcmp(hay + pos, needle, needle_len) == 0) return hay + pos;
    }
  }
  return nullptr;
}

// Case-insensitive 64-byte unrolled NEON / runtime-dispatched AVX2 2-byte rare-anchor search
const uint8_t* neon_memmem_ci_impl(const uint8_t* hay, size_t hay_len,
                                   const uint8_t* needle, size_t needle_len,
                                   size_t off1, size_t off2) noexcept {
  if (needle_len == 0) return hay;
  if (hay_len < needle_len) return nullptr;
  if (needle_len == 1) {
    const uint8_t lo = ascii_lower(needle[0]);
    for (size_t i = 0; i < hay_len; ++i) {
      if (ascii_lower(hay[i]) == lo) return hay + i;
    }
    return nullptr;
  }

#if SPLM_HAS_X86_AVX2_DISPATCH
  if (cpu_has_avx2()) {
    return avx2_memmem_ci_impl(hay, hay_len, needle, needle_len, off1, off2);
  }
#endif

  const size_t limit = hay_len - needle_len + 1;
  const uint8_t b1_lo = ascii_lower(needle[off1]);
  const uint8_t b2_lo = ascii_lower(needle[off2]);
  const uint8_t mask1 = (b1_lo >= 'a' && b1_lo <= 'z') ? 0x20u : 0x00u;
  const uint8_t mask2 = (b2_lo >= 'a' && b2_lo <= 'z') ? 0x20u : 0x00u;
  size_t pos = 0;

#if SPLM_HAS_NEON
  const uint8x16_t v1 = vdupq_n_u8(b1_lo);
  const uint8x16_t v2 = vdupq_n_u8(b2_lo);
  const uint8x16_t vm1 = vdupq_n_u8(mask1);
  const uint8x16_t vm2 = vdupq_n_u8(mask2);

  while (pos + 64 <= limit) {
    const uint8_t* p1 = hay + pos + off1;
    const uint8_t* p2 = hay + pos + off2;
    const uint8x16_t m0 = vandq_u8(vceqq_u8(vorrq_u8(vld1q_u8(p1 + 0), vm1), v1),
                                   vceqq_u8(vorrq_u8(vld1q_u8(p2 + 0), vm2), v2));
    const uint8x16_t m1 = vandq_u8(vceqq_u8(vorrq_u8(vld1q_u8(p1 + 16), vm1), v1),
                                   vceqq_u8(vorrq_u8(vld1q_u8(p2 + 16), vm2), v2));
    const uint8x16_t m2 = vandq_u8(vceqq_u8(vorrq_u8(vld1q_u8(p1 + 32), vm1), v1),
                                   vceqq_u8(vorrq_u8(vld1q_u8(p2 + 32), vm2), v2));
    const uint8x16_t m3 = vandq_u8(vceqq_u8(vorrq_u8(vld1q_u8(p1 + 48), vm1), v1),
                                   vceqq_u8(vorrq_u8(vld1q_u8(p2 + 48), vm2), v2));
    const uint8x16_t any = vorrq_u8(vorrq_u8(m0, m1), vorrq_u8(m2, m3));
    if (neon_any_nonzero(any)) [[unlikely]] {
      const uint8x16_t ms[4] = {m0, m1, m2, m3};
      for (int lane = 0; lane < 4; ++lane) {
        uint64_t mask = neon_movemask_nibble(ms[lane]);
        while (mask != 0) {
          const unsigned bit = static_cast<unsigned>(__builtin_ctzll(mask));
          const size_t cand = pos + static_cast<size_t>(lane * 16) + (bit >> 2);
          if (ascii_eq_ci(hay + cand, needle, needle_len)) return hay + cand;
          mask &= ~(uint64_t{0xFULL} << (bit & ~3u));
        }
      }
    }
    pos += 64;
  }
#endif

  for (; pos < limit; ++pos) {
    if (ascii_lower(hay[pos + off1]) == b1_lo && ascii_lower(hay[pos + off2]) == b2_lo) {
      if (ascii_eq_ci(hay + pos, needle, needle_len)) return hay + pos;
    }
  }
  return nullptr;
}

inline size_t count_newlines_fast(const uint8_t* p, size_t len) noexcept {
#if SPLM_HAS_X86_AVX2_DISPATCH
  if (cpu_has_avx2()) return avx2_count_newlines(p, len);
#endif
  size_t count = 0;
  size_t i = 0;
#if SPLM_HAS_NEON
  const uint8x16_t nl = vdupq_n_u8('\n');
  const uint8x16_t one = vdupq_n_u8(1);
  while (i + 64 <= len) {
    uint8x16_t c = vandq_u8(vceqq_u8(vld1q_u8(p + i + 0), nl), one);
    c = vaddq_u8(c, vandq_u8(vceqq_u8(vld1q_u8(p + i + 16), nl), one));
    c = vaddq_u8(c, vandq_u8(vceqq_u8(vld1q_u8(p + i + 32), nl), one));
    c = vaddq_u8(c, vandq_u8(vceqq_u8(vld1q_u8(p + i + 48), nl), one));
    count += static_cast<size_t>(vaddvq_u8(c));
    i += 64;
  }
#endif
  for (; i < len; ++i) count += static_cast<size_t>(p[i] == '\n');
  return count;
}

inline bool is_binary_prefix(const uint8_t* buf, size_t len) noexcept {
  const size_t check = std::min<size_t>(len, 4096);
  return std::memchr(buf, 0, check) != nullptr;
}

// ============================================================================
// Bounded Streaming Output Sink + Lazy Path Materialization
// ============================================================================
class FdSink {
 public:
  explicit FdSink(int fd) : fd_(fd) {}

  void flush_buffer(std::string& buf) {
    if (buf.empty()) return;
    std::lock_guard<std::mutex> lk(mtx_);
    write_all_locked(buf.data(), buf.size());
    buf.clear();
    if (buf.capacity() > 256 * 1024) {
      std::string shrink;
      shrink.reserve(64 * 1024);
      buf.swap(shrink);
    }
  }

  void flush_buffers(std::vector<std::string>& bufs) {
    std::vector<struct iovec> iovs;
    iovs.reserve(bufs.size());
    for (auto& b : bufs) {
      if (!b.empty()) iovs.push_back({const_cast<char*>(b.data()), b.size()});
    }
    if (iovs.empty()) return;
    std::lock_guard<std::mutex> lk(mtx_);
    size_t idx = 0;
    while (idx < iovs.size()) {
      const int cnt = static_cast<int>(std::min<size_t>(iovs.size() - idx, 512));
      ssize_t n = ::writev(fd_, iovs.data() + idx, cnt);
      if (n < 0) {
        if (errno == EINTR) continue;
        throw std::runtime_error("Output write failed");
      }
      if (n == 0) throw std::runtime_error("Short output write");
      size_t written = static_cast<size_t>(n);
      while (written > 0 && idx < iovs.size()) {
        if (written >= iovs[idx].iov_len) {
          written -= iovs[idx].iov_len;
          ++idx;
        } else {
          iovs[idx].iov_base = static_cast<char*>(iovs[idx].iov_base) + written;
          iovs[idx].iov_len -= written;
          written = 0;
        }
      }
    }
    for (auto& b : bufs) b.clear();
  }

 private:
  void write_all_locked(const char* p, size_t rem) {
    while (rem > 0) {
      ssize_t n = ::write(fd_, p, rem);
      if (n < 0) {
        if (errno == EINTR) continue;
        throw std::runtime_error("Output write failed");
      }
      if (n == 0) throw std::runtime_error("Short output write");
      p += n;
      rem -= static_cast<size_t>(n);
    }
  }

  int fd_;
  std::mutex mtx_;
};

struct LazyPath {
  std::string_view ready;
  const std::string* dir = nullptr;
  const char* name = nullptr;
  size_t name_len = 0;
  std::string* scratch = nullptr;

  static LazyPath from_view(std::string_view sv) noexcept {
    LazyPath p;
    p.ready = sv;
    return p;
  }

  static LazyPath from_parts(const std::string* d, const char* nm, size_t nlen, std::string* sc) noexcept {
    LazyPath p;
    p.dir = d;
    p.name = nm;
    p.name_len = nlen;
    p.scratch = sc;
    return p;
  }

  std::string_view resolve() const {
    if (!ready.empty()) return ready;
    if (!dir || !name || !scratch) return {};
    if (scratch->empty()) {
      scratch->reserve(dir->size() + 1 + name_len);
      scratch->append(*dir);
      if (!scratch->empty() && scratch->back() != '/') scratch->push_back('/');
      scratch->append(name, name_len);
    }
    return *scratch;
  }
};

struct FileScanResult {
  size_t bytes = 0;
  size_t matched_lines = 0;
};

struct RawMatch {
  uint32_t rel_line = 0;  // 0-based line offset within chunk
  uint64_t off = 0;       // byte offset from chunk base
  uint32_t len = 0;       // line length in bytes
};

// Unified output sink:
// - `matches != nullptr`: owning C++ API (std::vector<GrepMatch>)
// - `buffer != nullptr && sink == nullptr`: framed session worker chunk accumulation
// - `buffer != nullptr && sink != nullptr`: bounded 64 KiB streaming CLI output
// - `raw != nullptr`: chunk-relative match collector for parallel single-file sharding
struct MatchOutput {
  std::vector<GrepMatch>* matches = nullptr;
  std::string* buffer = nullptr;
  FdSink* sink = nullptr;
  std::vector<RawMatch>* raw = nullptr;
  const uint8_t* raw_base = nullptr;
  static constexpr size_t kFlushThreshold = 64 * 1024;

  MatchOutput() = default;
  MatchOutput(std::vector<GrepMatch>* m, std::string* b = nullptr, FdSink* s = nullptr)
      : matches(m), buffer(b), sink(s) {}
  static MatchOutput for_raw(std::vector<RawMatch>* r, const uint8_t* base) noexcept {
    MatchOutput o;
    o.raw = r;
    o.raw_base = base;
    return o;
  }
  explicit operator bool() const noexcept { return matches != nullptr || buffer != nullptr || raw != nullptr; }

  void append(const LazyPath& lpath, uint32_t line, std::string_view text) {
    if (raw) {
      const uint64_t off = static_cast<uint64_t>(reinterpret_cast<const uint8_t*>(text.data()) - raw_base);
      raw->push_back({line > 0 ? line - 1 : 0, off, static_cast<uint32_t>(text.size())});
      return;
    }
    const std::string_view path = lpath.resolve();
    if (buffer) {
      buffer->append(path);
      if (line != 0) {
        char number[12];
        char* last = std::to_chars(number, number + sizeof(number), line).ptr;
        buffer->push_back(':');
        buffer->append(number, static_cast<size_t>(last - number));
        buffer->push_back(':');
        buffer->append(text);
      }
      buffer->push_back('\n');
      if (sink && buffer->size() >= kFlushThreshold) {
        sink->flush_buffer(*buffer);
      }
    } else if (matches) {
      matches->push_back({std::string(path), line, std::string(text)});
    }
  }
};

class PhaseBarrier {
 public:
  explicit PhaseBarrier(int count) : count_(count), waiting_(0), phase_(0), aborted_(false) {}

  template <class Fn>
  bool arrive_and_wait(Fn&& on_complete) {
    std::unique_lock<std::mutex> lk(mtx_);
    if (aborted_) return false;
    const size_t my_phase = phase_;
    if (++waiting_ == count_) {
      waiting_ = 0;
      on_complete();
      ++phase_;
      cv_.notify_all();
      return !aborted_;
    }
    cv_.wait(lk, [&] { return phase_ != my_phase || aborted_; });
    return !aborted_;
  }

  void abort() {
    std::lock_guard<std::mutex> lk(mtx_);
    aborted_ = true;
    cv_.notify_all();
  }

 private:
  int count_;
  int waiting_;
  size_t phase_;
  bool aborted_;
  std::mutex mtx_;
  std::condition_variable cv_;
};

void scan_buffer_region(const uint8_t* data, size_t len,
                        const uint8_t* needle, size_t needle_len,
                        size_t off1, size_t off2,
                        const GrepOptions& opts,
                        const LazyPath& lpath,
                        uint32_t base_line_no,
                        size_t& matched_lines_out,
                        MatchOutput matches_out) {
  if (len < needle_len) return;
  if (opts.files_only) {
    const uint8_t* hit = opts.case_insensitive
        ? neon_memmem_ci_impl(data, len, needle, needle_len, off1, off2)
        : neon_memmem_impl(data, len, needle, needle_len, off1, off2);
    if (hit != nullptr) {
      matched_lines_out = 1;
      if (matches_out) {
        matches_out.append(lpath, 0, {});
      }
    }
    return;
  }
  if (opts.count_only || !matches_out) {
    const uint8_t* cur = data;
    const uint8_t* end = data + len;
    while (cur < end) {
      const uint8_t* hit = opts.case_insensitive
          ? neon_memmem_ci_impl(cur, static_cast<size_t>(end - cur), needle, needle_len, off1, off2)
          : neon_memmem_impl(cur, static_cast<size_t>(end - cur), needle, needle_len, off1, off2);
      if (!hit) break;
      ++matched_lines_out;
      const uint8_t* nl = static_cast<const uint8_t*>(std::memchr(hit, '\n', static_cast<size_t>(end - hit)));
      if (!nl) break;
      cur = nl + 1;
    }
    return;
  }

  const uint8_t* cur = data;
  const uint8_t* end = data + len;
  const uint8_t* last_counted = data;
  uint32_t line_no = base_line_no;
  while (cur < end) {
    const uint8_t* hit = opts.case_insensitive
        ? neon_memmem_ci_impl(cur, static_cast<size_t>(end - cur), needle, needle_len, off1, off2)
        : neon_memmem_impl(cur, static_cast<size_t>(end - cur), needle, needle_len, off1, off2);
    if (!hit) break;
    const uint8_t* line_start = hit;
    while (line_start > data && line_start[-1] != '\n') --line_start;
    line_no += static_cast<uint32_t>(count_newlines_fast(last_counted, static_cast<size_t>(line_start - last_counted)));
    last_counted = line_start;
    const uint8_t* nl = static_cast<const uint8_t*>(std::memchr(hit, '\n', static_cast<size_t>(end - hit)));
    const uint8_t* line_end = nl ? nl : end;
    if (line_end > line_start && line_end[-1] == '\r') --line_end;
    ++matched_lines_out;
    matches_out.append(lpath, line_no,
                       {reinterpret_cast<const char*>(line_start), static_cast<size_t>(line_end - line_start)});
    if (!nl) break;
    cur = nl + 1;
  }
}

struct SearchPattern {
  const uint8_t* bytes;
  size_t length;
  size_t off1 = 0, off2 = 1, count = 0;
  std::shared_ptr<const detail::Regex> regex;
  detail::Regex::Scratch scratch;
  struct Anchor {
    const uint8_t* bytes;
    size_t length, first = 0, second = 1;
  };
  std::vector<Anchor> anchors;

  void check_complete() const {
    if (regex && regex->exceeded_limit())
      throw std::runtime_error("-P match limit exceeded, search results may be incomplete");
  }

  SearchPattern(const std::string& pattern, const GrepOptions& opts)
      : bytes(reinterpret_cast<const uint8_t*>(pattern.data())), length(pattern.size()) {
    if (opts.regex || opts.pcre) {
      regex = std::make_shared<detail::Regex>(pattern, opts.case_insensitive, opts.pcre);
      for (const auto& s : regex->anchors()) {
        Anchor a{reinterpret_cast<const uint8_t*>(s.data()), s.size()};
        if (a.length >= 2) pick_rare_anchors(a.bytes, a.length, a.first, a.second);
        anchors.push_back(a);
      }
    } else if (length >= 2) {
      pick_rare_anchors(bytes, length, off1, off2);
    }
  }

  void scan(const uint8_t* data, size_t len, const GrepOptions& opts,
            const LazyPath& lpath, uint32_t base_line, size_t& matched, MatchOutput out) {
    if (!regex) {
      scan_buffer_region(data, len, bytes, length, off1, off2, opts, lpath, base_line, matched, out);
      return;
    }
    const bool need_start = (out && !opts.files_only) || regex->needs_line_start();
    const uint8_t* end = data + len;
    const uint8_t* counted = data;
    uint32_t line = base_line;
    std::array<const uint8_t*, detail::Regex::max_anchors> hits{};
    for (auto cur = data; cur < end;) {
      auto hit = anchors.empty() ? cur : end;
      for (size_t i = 0; i < anchors.size(); ++i) {
        if (!hits[i] || hits[i] < cur) {
          const auto& a = anchors[i];
          auto find = opts.case_insensitive ? neon_memmem_ci_impl : neon_memmem_impl;
          hits[i] = find(cur, static_cast<size_t>(end - cur), a.bytes, a.length, a.first, a.second);
          if (!hits[i]) hits[i] = end;
        }
        hit = std::min(hit, hits[i]);
      }
      if (hit == end) break;
      auto start = hit;
      if (need_start) while (start > cur && start[-1] != '\n') --start;
      auto nl = static_cast<const uint8_t*>(std::memchr(hit, '\n', static_cast<size_t>(end - hit)));
      auto stop = nl ? nl : end;
      if (regex->matches(start, stop, hit, scratch)) {
        ++matched;
        if (opts.files_only) {
          if (out) out.append(lpath, 0, {});
          return;
        }
        if (out && !opts.count_only) {
          line += static_cast<uint32_t>(count_newlines_fast(counted, static_cast<size_t>(start - counted)));
          counted = start;
          out.append(lpath, line, {reinterpret_cast<const char*>(start), static_cast<size_t>(stop - start)});
        }
      }
      if (!nl) break;
      cur = nl + 1;
    }
  }

  // Exact single-line verifier for line-level accelerator (start..stop excludes '\n', keeps '\r')
  void scan_single_line(const uint8_t* start, const uint8_t* stop,
                        const GrepOptions& opts, const LazyPath& lpath,
                        uint32_t line_no, size_t& matched, MatchOutput out) {
    const size_t len = static_cast<size_t>(stop - start);
    if (!regex) {
      if (len < length) return;
      const uint8_t* hit = opts.case_insensitive
          ? neon_memmem_ci_impl(start, len, bytes, length, off1, off2)
          : neon_memmem_impl(start, len, bytes, length, off1, off2);
      if (!hit) return;
      ++matched;
      if (opts.files_only) {
        if (out) out.append(lpath, 0, {});
        return;
      }
      if (out && !opts.count_only) {
        const uint8_t* line_end = stop;
        if (line_end > start && line_end[-1] == '\r') --line_end;
        out.append(lpath, line_no, {reinterpret_cast<const char*>(start), static_cast<size_t>(line_end - start)});
      }
      return;
    }

    const uint8_t* hit = anchors.empty() ? start : stop;
    for (const auto& a : anchors) {
      const uint8_t* h = opts.case_insensitive
          ? neon_memmem_ci_impl(start, len, a.bytes, a.length, a.first, a.second)
          : neon_memmem_impl(start, len, a.bytes, a.length, a.first, a.second);
      if (h && h < hit) hit = h;
    }
    if (!anchors.empty() && hit == stop) return;
    if (regex->matches(start, stop, hit, scratch)) {
      ++matched;
      if (opts.files_only) {
        if (out) out.append(lpath, 0, {});
        return;
      }
      if (out && !opts.count_only) {
        out.append(lpath, line_no, {reinterpret_cast<const char*>(start), len});
      }
    }
  }
};

// Bounded 128 KiB chunked file scanner with newline-aligned continuation and rare long-line fallback.
// Shared across macOS live walker, POSIX live walker, and compact indexed search!
FileScanResult scan_fd_bounded(int fd, SearchPattern& query, const GrepOptions& opts,
                               std::vector<uint8_t>& rbuf,
                               const LazyPath& lpath,
                               MatchOutput out,
                               bool allow_parallel_chunks = false,
                               std::vector<SearchPattern>* batch = nullptr) {
  FileScanResult res;
  constexpr size_t kChunkSize = 128 * 1024;

  // Single-file parallel fast path for >= 2 MiB files (both count/stat AND full-line output, literal & regex!)
  if (allow_parallel_chunks && !batch && !opts.files_only) {
    struct stat st{};
    if (::fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size >= 2 * 1024 * 1024) {
      const size_t fsz = static_cast<size_t>(st.st_size);
      void* mapped = ::mmap(nullptr, fsz, PROT_READ, MAP_PRIVATE, fd, 0);
      if (mapped != MAP_FAILED) {
        const auto* data = static_cast<const uint8_t*>(mapped);
        if (opts.skip_binary && is_binary_prefix(data, fsz)) {
          res.bytes = std::min<size_t>(fsz, kChunkSize);
          ::munmap(mapped, fsz);
          return res;
        }
#if defined(MADV_SEQUENTIAL)
        ::madvise(mapped, fsz, MADV_SEQUENTIAL);
#elif defined(POSIX_MADV_SEQUENTIAL)
        ::posix_madvise(mapped, fsz, POSIX_MADV_SEQUENTIAL);
#endif
        res.bytes = fsz;

        const int hw = std::max(1, static_cast<int>(std::thread::hardware_concurrency()));
        const int n_threads = (opts.threads > 0) ? opts.threads : std::min<int>(8, hw);

        std::vector<size_t> bounds(static_cast<size_t>(n_threads + 1), 0);
        bounds[0] = 0;
        bounds[static_cast<size_t>(n_threads)] = fsz;
        for (int t = 1; t < n_threads; ++t) {
          size_t p = (fsz * static_cast<size_t>(t)) / static_cast<size_t>(n_threads);
          if (p < bounds[static_cast<size_t>(t - 1)]) p = bounds[static_cast<size_t>(t - 1)];
          if (p < fsz) {
            const uint8_t* nl = static_cast<const uint8_t*>(std::memchr(data + p, '\n', fsz - p));
            p = nl ? static_cast<size_t>((nl + 1) - data) : fsz;
          }
          bounds[static_cast<size_t>(t)] = p;
        }

        if (opts.count_only || !out) {
          std::vector<size_t> counts(static_cast<size_t>(n_threads), 0);
          std::vector<std::exception_ptr> errors(static_cast<size_t>(n_threads));
          {
            std::vector<std::jthread> ths;
            ths.reserve(static_cast<size_t>(n_threads > 0 ? n_threads - 1 : 0));
            auto chunk_fn = [&](int t) {
              try {
                const size_t s = bounds[static_cast<size_t>(t)];
                const size_t e = bounds[static_cast<size_t>(t + 1)];
                if (e > s) {
                  auto local = query;
                  local.scan(data + s, e - s, opts, lpath, 1, counts[static_cast<size_t>(t)], {});
                }
              } catch (...) {
                errors[static_cast<size_t>(t)] = std::current_exception();
              }
            };
            for (int t = 1; t < n_threads; ++t) ths.emplace_back(chunk_fn, t);
            chunk_fn(0);
          }
          ::munmap(mapped, fsz);
          for (auto& err : errors) if (err) std::rethrow_exception(err);
          for (size_t c : counts) res.matched_lines += c;
          return res;
        }

        // Full-line output path: 3-phase parallel scan -> parallel newline prefix -> parallel format -> ordered flush
        const std::string_view path_sv = lpath.resolve();
        const bool want_buf = (out.buffer != nullptr || out.sink != nullptr);
        std::vector<std::vector<RawMatch>> raw_chunks(static_cast<size_t>(n_threads));
        std::vector<size_t> chunk_nls(static_cast<size_t>(n_threads), 0);
        std::vector<uint32_t> base_lines(static_cast<size_t>(n_threads), 1);
        std::vector<std::string> fmt_chunks(static_cast<size_t>(n_threads));
        std::vector<std::vector<GrepMatch>> match_chunks(static_cast<size_t>(n_threads));
        std::vector<std::exception_ptr> errors(static_cast<size_t>(n_threads));
        int last_matching_chunk = -1;
        PhaseBarrier barrier(n_threads);

        {
          std::vector<std::jthread> ths;
          ths.reserve(static_cast<size_t>(n_threads > 0 ? n_threads - 1 : 0));
          auto chunk_fn = [&](int t) {
            try {
              const size_t ut = static_cast<size_t>(t);
              const size_t s = bounds[ut];
              const size_t e = bounds[ut + 1];
              if (e > s) {
                auto local = query;
                size_t dummy = 0;
                local.scan(data + s, e - s, opts, lpath, 1, dummy,
                           MatchOutput::for_raw(&raw_chunks[ut], data + s));
              }

              if (!barrier.arrive_and_wait([&] {
                    for (int k = n_threads - 1; k >= 0; --k) {
                      if (!raw_chunks[static_cast<size_t>(k)].empty()) {
                        last_matching_chunk = k;
                        break;
                      }
                    }
                  })) {
                return;
              }

              if (last_matching_chunk < 0) return;

              if (t < last_matching_chunk && e > s) {
                const auto& rm = raw_chunks[ut];
                if (rm.empty()) {
                  chunk_nls[ut] = count_newlines_fast(data + s, e - s);
                } else {
                  const auto& last = rm.back();
                  chunk_nls[ut] = static_cast<size_t>(last.rel_line) +
                                  count_newlines_fast(data + s + last.off, (e - s) - last.off);
                }
              }

              if (!barrier.arrive_and_wait([&] {
                    uint64_t acc = 1;
                    for (int k = 0; k <= last_matching_chunk; ++k) {
                      base_lines[static_cast<size_t>(k)] = static_cast<uint32_t>(acc);
                      acc += chunk_nls[static_cast<size_t>(k)];
                    }
                  })) {
                return;
              }

              const auto& rm = raw_chunks[ut];
              if (rm.empty()) return;
              const uint32_t base = base_lines[ut];

              if (want_buf) {
                size_t est = 0;
                for (const auto& m : rm) est += path_sv.size() + 12 + m.len;
                auto& dst = fmt_chunks[ut];
                dst.reserve(est);
                for (const auto& m : rm) {
                  dst.append(path_sv);
                  dst.push_back(':');
                  char number[12];
                  char* last = std::to_chars(number, number + sizeof(number), base + m.rel_line).ptr;
                  dst.append(number, static_cast<size_t>(last - number));
                  dst.push_back(':');
                  dst.append(reinterpret_cast<const char*>(data + s + m.off), m.len);
                  dst.push_back('\n');
                }
              } else if (out.matches) {
                auto& dst = match_chunks[ut];
                dst.reserve(rm.size());
                for (const auto& m : rm) {
                  dst.push_back({std::string(path_sv), base + m.rel_line,
                                 std::string(reinterpret_cast<const char*>(data + s + m.off), m.len)});
                }
              }
            } catch (...) {
              errors[static_cast<size_t>(t)] = std::current_exception();
              barrier.abort();
            }
          };
          for (int t = 1; t < n_threads; ++t) ths.emplace_back(chunk_fn, t);
          chunk_fn(0);
        }

        ::munmap(mapped, fsz);
        for (auto& err : errors) if (err) std::rethrow_exception(err);

        for (int t = 0; t < n_threads; ++t) {
          res.matched_lines += raw_chunks[static_cast<size_t>(t)].size();
        }
        if (last_matching_chunk >= 0) {
          if (out.sink) {
            if (out.buffer && !out.buffer->empty()) out.sink->flush_buffer(*out.buffer);
            out.sink->flush_buffers(fmt_chunks);
          } else if (out.buffer) {
            for (const auto& b : fmt_chunks) out.buffer->append(b);
          } else if (out.matches) {
            for (auto& mc : match_chunks) {
              out.matches->insert(out.matches->end(),
                                  std::make_move_iterator(mc.begin()),
                                  std::make_move_iterator(mc.end()));
            }
          }
        }
        return res;
      }
    }
  }

  if (rbuf.size() != kChunkSize) rbuf.resize(kChunkSize);

  ssize_t r0 = 0;
  do {
    r0 = ::read(fd, rbuf.data(), kChunkSize);
  } while (r0 < 0 && errno == EINTR);
  if (r0 <= 0) return res;

  size_t have = static_cast<size_t>(r0);
  res.bytes = have;

  if (opts.skip_binary && is_binary_prefix(rbuf.data(), have)) {
    return res;
  }

  auto scan_piece = [&](const uint8_t* ptr, size_t plen, uint32_t base_line) {
    if (plen == 0) return;
    if (batch) {
      for (auto& q : *batch) q.scan(ptr, plen, opts, lpath, 1, q.count, {});
    } else {
      query.scan(ptr, plen, opts, lpath, base_line, res.matched_lines, out);
    }
  };

  // Fast path (~98.5% of source files): entire file read in ONE read() call!
  if (have < kChunkSize) {
    scan_piece(rbuf.data(), have, 1);
    return res;
  }

  // Continuation path (>128 KiB files): strictly bounded 128 KiB buffer + newline-aligned carry.
  uint32_t base_line = 1;
  const bool need_line_no = (out && !opts.files_only && !opts.count_only && !batch);

  auto fill_until_full_or_eof = [&](size_t offset, bool& eof_out) -> size_t {
    size_t cur = offset;
    eof_out = false;
    while (cur < kChunkSize) {
      ssize_t r = ::read(fd, rbuf.data() + cur, kChunkSize - cur);
      if (r < 0) {
        if (errno == EINTR) continue;
        eof_out = true;
        break;
      }
      if (r == 0) {
        eof_out = true;
        break;
      }
      cur += static_cast<size_t>(r);
      res.bytes += static_cast<size_t>(r);
    }
    return cur;
  };

  for (;;) {
    // Find last '\n' in rbuf[0..have)
    size_t complete_len = 0;
    for (size_t i = have; i > 0; --i) {
      if (rbuf[i - 1] == '\n') {
        complete_len = i;
        break;
      }
    }

    if (complete_len > 0) {
      scan_piece(rbuf.data(), complete_len, base_line);
      if (!batch && opts.files_only && res.matched_lines > 0) return res;
      if (need_line_no) {
        base_line += static_cast<uint32_t>(count_newlines_fast(rbuf.data(), complete_len));
      }
      const size_t carry = have - complete_len;
      if (carry > 0) {
        std::memmove(rbuf.data(), rbuf.data() + complete_len, carry);
      }
      bool eof = false;
      have = fill_until_full_or_eof(carry, eof);
      if (eof) {
        if (have > 0) scan_piece(rbuf.data(), have, base_line);
        break;
      }
    } else {
      // Exceptional single line > 128 KiB without '\n': accumulate into temporary long_line buffer
      std::vector<uint8_t> long_line(rbuf.data(), rbuf.data() + have);
      bool eof = false;
      size_t nl_pos = std::string::npos;
      while (nl_pos == std::string::npos) {
        const size_t old_sz = long_line.size();
        long_line.resize(old_sz + kChunkSize);
        ssize_t r = 0;
        do {
          r = ::read(fd, long_line.data() + old_sz, kChunkSize);
        } while (r < 0 && errno == EINTR);
        if (r <= 0) {
          long_line.resize(old_sz);
          eof = true;
          break;
        }
        const size_t got = static_cast<size_t>(r);
        long_line.resize(old_sz + got);
        res.bytes += got;
        if (const void* nl = std::memchr(long_line.data() + old_sz, '\n', got)) {
          nl_pos = static_cast<size_t>(static_cast<const uint8_t*>(nl) - long_line.data());
        }
      }

      if (nl_pos == std::string::npos) {
        scan_piece(long_line.data(), long_line.size(), base_line);
        break;
      }

      const size_t line_end_incl = nl_pos + 1;
      scan_piece(long_line.data(), line_end_incl, base_line);
      if (!batch && opts.files_only && res.matched_lines > 0) return res;
      if (need_line_no) ++base_line;

      const size_t tail = long_line.size() - line_end_incl;
      if (tail > 0) {
        std::memcpy(rbuf.data(), long_line.data() + line_end_incl, tail);
      }
      std::vector<uint8_t>().swap(long_line);  // release immediately

      if (eof) {
        if (tail > 0) scan_piece(rbuf.data(), tail, base_line);
        break;
      }
      have = fill_until_full_or_eof(tail, eof);
      if (eof) {
        if (have > 0) scan_piece(rbuf.data(), have, base_line);
        break;
      }
    }
  }
  return res;
}

}  // namespace

// ============================================================================
// Public SIMD Buffer API
// ============================================================================
const uint8_t* neon_memmem(const uint8_t* hay, size_t hay_len,
                           const uint8_t* needle, size_t needle_len) noexcept {
  if (needle_len == 0) return hay;
  if (hay_len < needle_len) return nullptr;
  if (needle_len == 1) return neon_memchr_fast(hay, hay_len, needle[0]);
  size_t o1 = 0, o2 = 1;
  pick_rare_anchors(needle, needle_len, o1, o2);
  return neon_memmem_impl(hay, hay_len, needle, needle_len, o1, o2);
}

const uint8_t* neon_memmem_ci(const uint8_t* hay, size_t hay_len,
                              const uint8_t* needle, size_t needle_len) noexcept {
  if (needle_len == 0) return hay;
  if (hay_len < needle_len) return nullptr;
  size_t o1 = 0, o2 = 1;
  if (needle_len >= 2) pick_rare_anchors(needle, needle_len, o1, o2);
  return neon_memmem_ci_impl(hay, hay_len, needle, needle_len, o1, o2);
}

size_t neon_count_matching_lines(const uint8_t* buf, size_t len,
                                 const uint8_t* needle, size_t needle_len,
                                 bool case_insensitive) noexcept {
  if (len == 0 || needle_len == 0 || len < needle_len) return 0;
  size_t o1 = 0, o2 = 1;
  if (needle_len >= 2) pick_rare_anchors(needle, needle_len, o1, o2);
  size_t count = 0;
  const uint8_t* cur = buf;
  const uint8_t* end = buf + len;
  while (cur < end) {
    const uint8_t* hit = case_insensitive
        ? neon_memmem_ci_impl(cur, static_cast<size_t>(end - cur), needle, needle_len, o1, o2)
        : neon_memmem_impl(cur, static_cast<size_t>(end - cur), needle, needle_len, o1, o2);
    if (!hit) break;
    ++count;
    const uint8_t* nl = static_cast<const uint8_t*>(std::memchr(hit, '\n', static_cast<size_t>(end - hit)));
    if (!nl) break;
    cur = nl + 1;
  }
  return count;
}

void neon_find_matching_lines(const uint8_t* buf, size_t len,
                              const uint8_t* needle, size_t needle_len,
                              bool case_insensitive,
                              std::vector<std::pair<uint32_t, std::string>>& out) {
  if (len == 0 || needle_len == 0 || len < needle_len) return;
  size_t o1 = 0, o2 = 1;
  if (needle_len >= 2) pick_rare_anchors(needle, needle_len, o1, o2);
  const uint8_t* cur = buf;
  const uint8_t* end = buf + len;
  const uint8_t* last_counted = buf;
  uint32_t line_no = 1;
  while (cur < end) {
    const uint8_t* hit = case_insensitive
        ? neon_memmem_ci_impl(cur, static_cast<size_t>(end - cur), needle, needle_len, o1, o2)
        : neon_memmem_impl(cur, static_cast<size_t>(end - cur), needle, needle_len, o1, o2);
    if (!hit) break;
    const uint8_t* line_start = hit;
    while (line_start > buf && line_start[-1] != '\n') --line_start;
    line_no += static_cast<uint32_t>(count_newlines_fast(last_counted, static_cast<size_t>(line_start - last_counted)));
    last_counted = line_start;
    const uint8_t* nl = static_cast<const uint8_t*>(std::memchr(hit, '\n', static_cast<size_t>(end - hit)));
    const uint8_t* line_end = nl ? nl : end;
    if (line_end > line_start && line_end[-1] == '\r') --line_end;
    out.emplace_back(line_no, std::string(reinterpret_cast<const char*>(line_start),
                                          static_cast<size_t>(line_end - line_start)));
    if (!nl) break;
    cur = nl + 1;
  }
}

// ============================================================================
// Parallel Work-Stealing Unindexed Streaming Search (openat + bounded 128 KiB)
// ============================================================================
static GrepStats scan_tree(const std::string& root_dir,
                           const std::string& pattern,
                           const GrepOptions& opts,
                           std::vector<GrepMatch>* matches_out,
                           FdSink* fd_sink,
                           std::vector<SearchPattern>* batch) {
  const auto t0 = Clock::now();
  GrepStats total;
  if (pattern.empty() && !opts.regex && !opts.pcre) return total;
  SearchPattern query = batch ? batch->front() : SearchPattern(pattern, opts);
  // Check after workers join and file descriptors close. Batch workers share
  // the compiled program of each individual pattern.
  auto check_complete = [&] {
    if (batch) {
      for (const auto& q : *batch) q.check_complete();
    } else {
      query.check_complete();
    }
  };

  const bool want_output = (!opts.count_only && !batch && (matches_out != nullptr || fd_sink != nullptr));

  // Single regular file fast path
  struct stat root_st{};
  if (::stat(root_dir.c_str(), &root_st) == 0 && S_ISREG(root_st.st_mode)) {
    int fd = ::open(root_dir.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd >= 0) {
      std::vector<uint8_t> buf;
      std::string out_buf;
      if (fd_sink && want_output) out_buf.reserve(MatchOutput::kFlushThreshold);
      MatchOutput out(want_output ? matches_out : nullptr,
                      (want_output && fd_sink) ? &out_buf : nullptr,
                      want_output ? fd_sink : nullptr);
      auto r = scan_fd_bounded(fd, query, opts, buf, LazyPath::from_view(root_dir), out,
                               /*allow_parallel_chunks=*/true, batch);
      ::close(fd);
      if (fd_sink && !out_buf.empty()) fd_sink->flush_buffer(out_buf);
      total.files_scanned = 1;
      total.bytes_scanned = r.bytes;
      total.lines_matched = r.matched_lines;
      total.files_matched = (r.matched_lines > 0) ? 1 : 0;
    }
    check_complete();
    total.elapsed_ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
    return total;
  }

#if defined(__APPLE__)
  const int default_dir_threads = std::min<int>(4, std::max(1, static_cast<int>(std::thread::hardware_concurrency())));
#else
  const int default_dir_threads = std::max(1, static_cast<int>(std::thread::hardware_concurrency()));
#endif
  const bool skip_hidden = opts.skip_hidden && !opts.no_ignore;
  const int n_threads = (opts.threads > 0) ? opts.threads : default_dir_threads;

  struct alignas(64) WorkerOut {
    size_t files_scanned = 0;
    size_t files_matched = 0;
    size_t lines_matched = 0;
    size_t bytes_scanned = 0;
    std::vector<GrepMatch> matches;
    std::vector<SearchPattern> counts;
    std::exception_ptr error;
  };
  std::vector<WorkerOut> wouts(static_cast<size_t>(n_threads));

  auto join_path = [](const std::string& base, const char* nm, size_t nlen) {
    std::string out;
    out.reserve(base.size() + 1 + nlen);
    out.append(base);
    if (!out.empty() && out.back() != '/') out.push_back('/');
    out.append(nm, nlen);
    return out;
  };

#if defined(__APPLE__)
  int root_fd = ::open(root_dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (root_fd < 0) {
    total.elapsed_ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
    return total;
  }

  struct DirWork {
    int dirfd = -1;
    std::string path;
  };

  std::mutex q_mtx;
  std::condition_variable q_cv;
  std::deque<DirWork> dir_q;
  dir_q.push_back({root_fd, root_dir});
  std::mutex vis_mtx;
  std::unordered_set<DirId, DirIdHash> visited_dirs;
  int active_workers = 0;
  int waiting_workers = 0;
  bool done = false;
  std::atomic<int> open_q_fds{1};
  constexpr int kMaxQueuedDirFds = 128;
  constexpr size_t kAttrBufSize = 64 * 1024;

  struct attrlist al{};
  al.bitmapcount = ATTR_BIT_MAP_COUNT;
  al.commonattr = ATTR_CMN_RETURNED_ATTRS | ATTR_CMN_NAME | ATTR_CMN_OBJTYPE;

  auto worker = [&](int tid) {
    auto& wo = wouts[static_cast<size_t>(tid)];
    try {
      if (batch) wo.counts = *batch;
      auto local = query;
      std::unique_ptr<uint8_t[]> abuf(new uint8_t[kAttrBufSize]);
      std::vector<uint8_t> rbuf(128 * 1024);
      std::string path_scratch;
      std::string out_buf;
      if (fd_sink && want_output) out_buf.reserve(MatchOutput::kFlushThreshold);
      MatchOutput out(want_output && matches_out ? &wo.matches : nullptr,
                      want_output && fd_sink ? &out_buf : nullptr,
                      want_output ? fd_sink : nullptr);

      std::vector<DirWork> local_subdirs;
      local_subdirs.reserve(64);
      struct FileEntry {
        uint32_t name_off;
        uint32_t name_len;
      };
      std::vector<char> name_pool;
      name_pool.reserve(4096);
      std::vector<FileEntry> local_files;
      local_files.reserve(128);

      while (true) {
        DirWork dw;
        {
          std::unique_lock<std::mutex> lk(q_mtx);
          if (dir_q.empty() && !done) {
            ++waiting_workers;
            q_cv.wait(lk, [&] { return !dir_q.empty() || done; });
            --waiting_workers;
          }
          if (dir_q.empty()) break;
          dw = std::move(dir_q.back());
          dir_q.pop_back();
          ++active_workers;
        }

        int dirfd = dw.dirfd;
        if (dirfd >= 0) {
          open_q_fds.fetch_sub(1, std::memory_order_relaxed);
        } else {
          dirfd = ::open(dw.path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        }

        local_subdirs.clear();
        if (dirfd >= 0) {
          struct stat dst{};
          if (::fstat(dirfd, &dst) == 0) {
            std::lock_guard<std::mutex> vlk(vis_mtx);
            if (!visited_dirs.insert({dst.st_dev, dst.st_ino}).second) {
              ::close(dirfd);
              dirfd = -1;
            }
          }
        }

        if (dirfd >= 0) {
          local_files.clear();
          name_pool.clear();

          bool bulk_failed = false;
          bool any_bulk = false;
          while (true) {
            int cnt = ::getattrlistbulk(dirfd, &al, abuf.get(), kAttrBufSize, 0);
            if (cnt < 0) {
              if (!any_bulk) bulk_failed = true;
              break;
            }
            if (cnt == 0) break;
            any_bulk = true;

            const uint8_t* p = abuf.get();
            for (int i = 0; i < cnt; ++i) {
              uint32_t rec_len = 0;
              std::memcpy(&rec_len, p, sizeof(rec_len));
              const uint8_t* f = p + sizeof(uint32_t);
              attribute_set_t ret{};
              std::memcpy(&ret, f, sizeof(ret));
              f += sizeof(attribute_set_t);

              const char* nm = nullptr;
              uint32_t attr_nlen = 0;
              if (ret.commonattr & ATTR_CMN_NAME) {
                attrreference_t nr{};
                std::memcpy(&nr, f, sizeof(nr));
                nm = reinterpret_cast<const char*>(f + nr.attr_dataoffset);
                attr_nlen = nr.attr_length;
                f += sizeof(attrreference_t);
              }
              fsobj_type_t otype = VNON;
              if (ret.commonattr & ATTR_CMN_OBJTYPE) {
                std::memcpy(&otype, f, sizeof(otype));
                f += sizeof(fsobj_type_t);
              }
              p += rec_len;

              if (!nm || nm[0] == '\0') continue;
              if (nm[0] == '.') {
                if (nm[1] == '\0' || (nm[1] == '.' && nm[2] == '\0')) continue;
                if (std::strcmp(nm, ".git") == 0) continue;
                if (skip_hidden) continue;
              }

              if (otype == VNON) {
                struct stat st{};
                if (::fstatat(dirfd, nm, &st, AT_SYMLINK_NOFOLLOW) == 0) {
                  if (S_ISDIR(st.st_mode)) otype = VDIR;
                  else if (S_ISREG(st.st_mode)) otype = VREG;
                }
              }

              const size_t slen = (attr_nlen > 0 && nm[attr_nlen - 1] == '\0')
                  ? static_cast<size_t>(attr_nlen - 1)
                  : std::strlen(nm);

              if (otype == VDIR) {
                int sfd = -1;
                if (open_q_fds.load(std::memory_order_relaxed) < kMaxQueuedDirFds) {
                  sfd = ::openat(dirfd, nm, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
                  if (sfd >= 0) open_q_fds.fetch_add(1, std::memory_order_relaxed);
                }
                local_subdirs.push_back({sfd, join_path(dw.path, nm, slen)});
              } else if (otype == VREG) {
                const uint32_t off = static_cast<uint32_t>(name_pool.size());
                name_pool.insert(name_pool.end(), nm, nm + slen);
                name_pool.push_back('\0');
                local_files.push_back({off, static_cast<uint32_t>(slen)});
              }
            }
          }

          if (bulk_failed) {
            DIR* d = ::fdopendir(dirfd);
            if (d) {
              dirfd = -1;
              const int dfd = ::dirfd(d);
              struct dirent* ent = nullptr;
              while ((ent = ::readdir(d)) != nullptr) {
                const char* nm = ent->d_name;
                if (nm[0] == '.') {
                  if (nm[1] == '\0' || (nm[1] == '.' && nm[2] == '\0')) continue;
                  if (std::strcmp(nm, ".git") == 0) continue;
                  if (skip_hidden) continue;
                }
                unsigned char dtype = ent->d_type;
                if (dtype == DT_UNKNOWN) {
                  struct stat st{};
                  if (::fstatat(dfd, nm, &st, AT_SYMLINK_NOFOLLOW) == 0) {
                    if (S_ISDIR(st.st_mode)) dtype = DT_DIR;
                    else if (S_ISREG(st.st_mode)) dtype = DT_REG;
                  }
                }
                const size_t slen = std::strlen(nm);
                if (dtype == DT_DIR) {
                  local_subdirs.push_back({-1, join_path(dw.path, nm, slen)});
                } else if (dtype == DT_REG) {
                  int fd = ::openat(dfd, nm, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
                  if (fd < 0) continue;
                  path_scratch.clear();
                  auto r = scan_fd_bounded(fd, local, opts, rbuf,
                                           LazyPath::from_parts(&dw.path, nm, slen, &path_scratch),
                                           out, false, batch ? &wo.counts : nullptr);
                  ::close(fd);
                  ++wo.files_scanned;
                  wo.bytes_scanned += r.bytes;
                  if (r.matched_lines > 0) {
                    ++wo.files_matched;
                    wo.lines_matched += r.matched_lines;
                  }
                }
              }
              ::closedir(d);
            }
          } else {
            if (!local_subdirs.empty()) {
              std::lock_guard<std::mutex> lk(q_mtx);
              for (auto& s : local_subdirs) dir_q.push_back(std::move(s));
              local_subdirs.clear();
              q_cv.notify_all();
            }

            for (const auto& fe : local_files) {
              const char* nm = name_pool.data() + fe.name_off;
              int fd = ::openat(dirfd, nm, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
              if (fd < 0) continue;
              path_scratch.clear();
              auto r = scan_fd_bounded(fd, local, opts, rbuf,
                                       LazyPath::from_parts(&dw.path, nm, fe.name_len, &path_scratch),
                                       out, false, batch ? &wo.counts : nullptr);
              ::close(fd);
              ++wo.files_scanned;
              wo.bytes_scanned += r.bytes;
              if (r.matched_lines > 0) {
                ++wo.files_matched;
                wo.lines_matched += r.matched_lines;
              }
            }
          }

          if (dirfd >= 0) ::close(dirfd);
        }

        {
          std::lock_guard<std::mutex> lk(q_mtx);
          const bool pushed = !local_subdirs.empty();
          for (auto& s : local_subdirs) dir_q.push_back(std::move(s));
          --active_workers;
          if (dir_q.empty() && active_workers == 0) {
            done = true;
            q_cv.notify_all();
          } else if (pushed && waiting_workers > 0) {
            if (local_subdirs.size() == 1) q_cv.notify_one();
            else q_cv.notify_all();
          }
        }
      }

      if (fd_sink && !out_buf.empty()) fd_sink->flush_buffer(out_buf);
    } catch (...) {
      wo.error = std::current_exception();
      std::lock_guard<std::mutex> lk(q_mtx);
      done = true;
      q_cv.notify_all();
    }
  };

  {
    std::vector<std::jthread> threads;
    threads.reserve(static_cast<size_t>(n_threads > 0 ? n_threads - 1 : 0));
    for (int t = 1; t < n_threads; ++t) threads.emplace_back(worker, t);
    worker(0);
  }
  for (auto& dw : dir_q) {
    if (dw.dirfd >= 0) ::close(dw.dirfd);
  }
#else
  struct PosixDirWork {
    std::string path;
    bool is_root = false;
  };
  std::mutex q_mtx;
  std::condition_variable q_cv;
  std::deque<PosixDirWork> dir_q;
  dir_q.push_back({root_dir, true});
  std::mutex vis_mtx;
  std::unordered_set<DirId, DirIdHash> visited_dirs;
  int active_workers = 0;
  int waiting_workers = 0;
  bool done = false;

  auto worker = [&](int tid) {
    auto& wo = wouts[static_cast<size_t>(tid)];
    try {
      if (batch) wo.counts = *batch;
      auto local = query;
      std::vector<uint8_t> rbuf(128 * 1024);
      std::string path_scratch;
      std::string out_buf;
      if (fd_sink && want_output) out_buf.reserve(MatchOutput::kFlushThreshold);
      MatchOutput out(want_output && matches_out ? &wo.matches : nullptr,
                      want_output && fd_sink ? &out_buf : nullptr,
                      want_output ? fd_sink : nullptr);
      std::vector<PosixDirWork> local_subdirs;
      local_subdirs.reserve(64);

      while (true) {
        PosixDirWork dw;
        {
          std::unique_lock<std::mutex> lk(q_mtx);
          if (dir_q.empty() && !done) {
            ++waiting_workers;
            q_cv.wait(lk, [&] { return !dir_q.empty() || done; });
            --waiting_workers;
          }
          if (dir_q.empty()) break;
          dw = std::move(dir_q.back());
          dir_q.pop_back();
          ++active_workers;
        }

        const std::string& dir_path = dw.path;
        local_subdirs.clear();
        int raw_dirfd = ::open(dir_path.c_str(),
                               O_RDONLY | O_DIRECTORY | O_CLOEXEC | (dw.is_root ? 0 : O_NOFOLLOW));
        if (raw_dirfd >= 0) {
          struct stat dst{};
          if (::fstat(raw_dirfd, &dst) == 0) {
            std::lock_guard<std::mutex> vlk(vis_mtx);
            if (!visited_dirs.insert({dst.st_dev, dst.st_ino}).second) {
              ::close(raw_dirfd);
              raw_dirfd = -1;
            }
          }
        }
        DIR* d = (raw_dirfd >= 0) ? ::fdopendir(raw_dirfd) : nullptr;
        if (!d && raw_dirfd >= 0) ::close(raw_dirfd);
        if (d) {
          const int dirfd = ::dirfd(d);
          struct dirent* ent = nullptr;
          while ((ent = ::readdir(d)) != nullptr) {
            const char* nm = ent->d_name;
            if (nm[0] == '.') {
              if (nm[1] == '\0' || (nm[1] == '.' && nm[2] == '\0')) continue;
              if (std::strcmp(nm, ".git") == 0) continue;
              if (skip_hidden) continue;
            }
            unsigned char dtype = ent->d_type;
            if (dtype == DT_UNKNOWN) {
              struct stat st{};
              if (::fstatat(dirfd, nm, &st, AT_SYMLINK_NOFOLLOW) == 0) {
                if (S_ISDIR(st.st_mode)) dtype = DT_DIR;
                else if (S_ISREG(st.st_mode)) dtype = DT_REG;
              }
            }
            const size_t slen = std::strlen(nm);
            if (dtype == DT_DIR) {
              local_subdirs.push_back({join_path(dir_path, nm, slen), false});
            } else if (dtype == DT_REG) {
              int fd = ::openat(dirfd, nm, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
              if (fd < 0) continue;
              path_scratch.clear();
              auto r = scan_fd_bounded(fd, local, opts, rbuf,
                                       LazyPath::from_parts(&dir_path, nm, slen, &path_scratch),
                                       out, false, batch ? &wo.counts : nullptr);
              ::close(fd);
              ++wo.files_scanned;
              wo.bytes_scanned += r.bytes;
              if (r.matched_lines > 0) {
                ++wo.files_matched;
                wo.lines_matched += r.matched_lines;
              }
            }
          }
          ::closedir(d);
        }

        {
          std::lock_guard<std::mutex> lk(q_mtx);
          const bool pushed = !local_subdirs.empty();
          for (auto& s : local_subdirs) dir_q.push_back(std::move(s));
          --active_workers;
          if (dir_q.empty() && active_workers == 0) {
            done = true;
            q_cv.notify_all();
          } else if (pushed && waiting_workers > 0) {
            if (local_subdirs.size() == 1) q_cv.notify_one();
            else q_cv.notify_all();
          }
        }
      }

      if (fd_sink && !out_buf.empty()) fd_sink->flush_buffer(out_buf);
    } catch (...) {
      wo.error = std::current_exception();
      std::lock_guard<std::mutex> lk(q_mtx);
      done = true;
      q_cv.notify_all();
    }
  };

  {
    std::vector<std::jthread> threads;
    threads.reserve(static_cast<size_t>(n_threads > 0 ? n_threads - 1 : 0));
    for (int t = 1; t < n_threads; ++t) threads.emplace_back(worker, t);
    worker(0);
  }
#endif

  for (auto& wo : wouts) {
    if (wo.error) std::rethrow_exception(wo.error);
    for (size_t i = 0; i < wo.counts.size(); ++i) (*batch)[i].count += wo.counts[i].count;
    total.files_scanned += wo.files_scanned;
    total.files_matched += wo.files_matched;
    total.lines_matched += wo.lines_matched;
    total.bytes_scanned += wo.bytes_scanned;
    if (matches_out && !wo.matches.empty()) {
      matches_out->insert(matches_out->end(),
                          std::make_move_iterator(wo.matches.begin()),
                          std::make_move_iterator(wo.matches.end()));
    }
  }
  check_complete();
  total.elapsed_ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
  return total;
}

GrepStats grep_directory_streaming(const std::string& root_dir, const std::string& pattern,
                                   const GrepOptions& opts, std::vector<GrepMatch>* matches_out) {
  return scan_tree(root_dir, pattern, opts, matches_out, nullptr, nullptr);
}

GrepStats grep_directory_streaming_to_fd(const std::string& root_dir, const std::string& pattern,
                                         const GrepOptions& opts, int out_fd) {
  FdSink sink(out_fd);
  return scan_tree(root_dir, pattern, opts, nullptr, &sink, nullptr);
}

// ============================================================================
// Fast Path Enumeration (--files): Zero open()/read() on Regular Files
// ============================================================================
static size_t list_tree(const std::string& root_dir,
                        const GrepOptions& opts,
                        std::vector<std::string>* paths_out,
                        FdSink* fd_sink) {
  struct stat root_st{};
  if (::stat(root_dir.c_str(), &root_st) == 0 && S_ISREG(root_st.st_mode)) {
    if (fd_sink) {
      std::string line = root_dir;
      line.push_back('\n');
      fd_sink->flush_buffer(line);
    } else if (paths_out) {
      paths_out->push_back(root_dir);
    }
    return 1;
  }

  const bool skip_hidden = opts.skip_hidden && !opts.no_ignore;
#if defined(__APPLE__)
  const int default_list_threads = std::min<int>(6, std::max(1, static_cast<int>(std::thread::hardware_concurrency())));
#else
  const int default_list_threads = std::max(1, static_cast<int>(std::thread::hardware_concurrency()));
#endif
  const int n_threads = (opts.threads > 0) ? opts.threads : default_list_threads;

  struct alignas(64) ListWorkerOut {
    size_t files_listed = 0;
    std::vector<std::string> paths;
    std::exception_ptr error;
  };
  std::vector<ListWorkerOut> wouts(static_cast<size_t>(n_threads));

  auto make_prefix = [](const std::string& base) {
    std::string p = base;
    if (!p.empty() && p.back() != '/') p.push_back('/');
    return p;
  };

#if defined(__APPLE__)
  int root_fd = ::open(root_dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (root_fd < 0) return 0;

  struct DirWork {
    int dirfd = -1;
    std::string prefix;  // always ends with '/' unless empty
  };

  std::mutex q_mtx;
  std::condition_variable q_cv;
  std::deque<DirWork> dir_q;
  dir_q.push_back({root_fd, make_prefix(root_dir)});
  std::mutex vis_mtx;
  std::unordered_set<DirId, DirIdHash> visited_dirs;
  int active_workers = 0;
  int waiting_workers = 0;
  bool done = false;
  constexpr size_t kAttrBufSize = 32 * 1024;

  struct attrlist al{};
  al.bitmapcount = ATTR_BIT_MAP_COUNT;
  al.commonattr = ATTR_CMN_RETURNED_ATTRS | ATTR_CMN_NAME | ATTR_CMN_OBJTYPE;

  auto worker = [&](int tid) {
    auto& wo = wouts[static_cast<size_t>(tid)];
    bool has_local = false;
    DirWork dw;
    try {
      std::unique_ptr<uint8_t[]> abuf(new uint8_t[kAttrBufSize]);
      std::string out_buf;
      if (fd_sink) out_buf.reserve(MatchOutput::kFlushThreshold);
      std::vector<DirWork> local_subdirs;
      local_subdirs.reserve(64);

      while (true) {
        if (!has_local) {
          std::unique_lock<std::mutex> lk(q_mtx);
          if (dir_q.empty() && !done) {
            ++waiting_workers;
            q_cv.wait(lk, [&] { return !dir_q.empty() || done; });
            --waiting_workers;
          }
          if (dir_q.empty()) break;
          dw = std::move(dir_q.back());
          dir_q.pop_back();
          ++active_workers;
        }
        has_local = false;

        int dirfd = dw.dirfd;
        if (dirfd < 0) {
          std::string dpath = dw.prefix;
          if (dpath.size() > 1 && dpath.back() == '/') dpath.pop_back();
          dirfd = ::open(dpath.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        }

        local_subdirs.clear();
        if (dirfd >= 0) {
          struct stat dst{};
          if (::fstat(dirfd, &dst) == 0) {
            std::lock_guard<std::mutex> vlk(vis_mtx);
            if (!visited_dirs.insert({dst.st_dev, dst.st_ino}).second) {
              ::close(dirfd);
              dirfd = -1;
            }
          }
        }

        if (dirfd >= 0) {
          bool bulk_failed = false;
          bool any_bulk = false;

          while (true) {
            int cnt = ::getattrlistbulk(dirfd, &al, abuf.get(), kAttrBufSize, 0);
            if (cnt < 0) {
              if (!any_bulk) bulk_failed = true;
              break;
            }
            if (cnt == 0) break;
            any_bulk = true;

            const uint8_t* p = abuf.get();
            for (int i = 0; i < cnt; ++i) {
              uint32_t rec_len = 0;
              std::memcpy(&rec_len, p, sizeof(rec_len));
              const uint8_t* f = p + sizeof(uint32_t);
              attribute_set_t ret{};
              std::memcpy(&ret, f, sizeof(ret));
              f += sizeof(attribute_set_t);

              const char* nm = nullptr;
              uint32_t attr_nlen = 0;
              if (ret.commonattr & ATTR_CMN_NAME) {
                attrreference_t nr{};
                std::memcpy(&nr, f, sizeof(nr));
                nm = reinterpret_cast<const char*>(f + nr.attr_dataoffset);
                attr_nlen = nr.attr_length;
                f += sizeof(attrreference_t);
              }
              fsobj_type_t otype = VNON;
              if (ret.commonattr & ATTR_CMN_OBJTYPE) {
                std::memcpy(&otype, f, sizeof(otype));
                f += sizeof(fsobj_type_t);
              }
              p += rec_len;

              if (!nm || nm[0] == '\0') continue;
              if (nm[0] == '.') {
                if (nm[1] == '\0' || (nm[1] == '.' && nm[2] == '\0')) continue;
                if (std::strcmp(nm, ".git") == 0) continue;
                if (skip_hidden) continue;
              }

              if (otype == VNON) {
                struct stat st{};
                if (::fstatat(dirfd, nm, &st, AT_SYMLINK_NOFOLLOW) == 0) {
                  if (S_ISDIR(st.st_mode)) otype = VDIR;
                  else if (S_ISREG(st.st_mode)) otype = VREG;
                }
              }

              const size_t slen = (attr_nlen > 0 && nm[attr_nlen - 1] == '\0')
                  ? static_cast<size_t>(attr_nlen - 1)
                  : std::strlen(nm);

              if (otype == VDIR) {
                int sfd = -1;
                if (local_subdirs.empty()) {
                  sfd = ::openat(dirfd, nm, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
                }
                std::string sub;
                sub.reserve(dw.prefix.size() + slen + 1);
                sub.append(dw.prefix);
                sub.append(nm, slen);
                sub.push_back('/');
                local_subdirs.push_back({sfd, std::move(sub)});
              } else if (otype == VREG) {
                ++wo.files_listed;
                if (fd_sink) {
                  out_buf.append(dw.prefix);
                  out_buf.append(nm, slen);
                  out_buf.push_back('\n');
                  if (out_buf.size() >= MatchOutput::kFlushThreshold) {
                    fd_sink->flush_buffer(out_buf);
                  }
                } else if (paths_out) {
                  std::string full;
                  full.reserve(dw.prefix.size() + slen);
                  full.append(dw.prefix);
                  full.append(nm, slen);
                  wo.paths.push_back(std::move(full));
                }
              }
            }
          }

          if (bulk_failed) {
            DIR* d = ::fdopendir(dirfd);
            if (d) {
              dirfd = -1;
              const int dfd = ::dirfd(d);
              struct dirent* ent = nullptr;
              while ((ent = ::readdir(d)) != nullptr) {
                const char* nm = ent->d_name;
                if (nm[0] == '.') {
                  if (nm[1] == '\0' || (nm[1] == '.' && nm[2] == '\0')) continue;
                  if (std::strcmp(nm, ".git") == 0) continue;
                  if (skip_hidden) continue;
                }
                unsigned char dtype = ent->d_type;
                if (dtype == DT_UNKNOWN) {
                  struct stat st{};
                  if (::fstatat(dfd, nm, &st, AT_SYMLINK_NOFOLLOW) == 0) {
                    if (S_ISDIR(st.st_mode)) dtype = DT_DIR;
                    else if (S_ISREG(st.st_mode)) dtype = DT_REG;
                  }
                }
                const size_t slen = std::strlen(nm);
                if (dtype == DT_DIR) {
                  std::string sub;
                  sub.reserve(dw.prefix.size() + slen + 1);
                  sub.append(dw.prefix);
                  sub.append(nm, slen);
                  sub.push_back('/');
                  local_subdirs.push_back({-1, std::move(sub)});
                } else if (dtype == DT_REG) {
                  ++wo.files_listed;
                  if (fd_sink) {
                    out_buf.append(dw.prefix);
                    out_buf.append(nm, slen);
                    out_buf.push_back('\n');
                    if (out_buf.size() >= MatchOutput::kFlushThreshold) {
                      fd_sink->flush_buffer(out_buf);
                    }
                  } else if (paths_out) {
                    std::string full;
                    full.reserve(dw.prefix.size() + slen);
                    full.append(dw.prefix);
                    full.append(nm, slen);
                    wo.paths.push_back(std::move(full));
                  }
                }
              }
              ::closedir(d);
            }
          }

          if (dirfd >= 0) ::close(dirfd);
        }

        if (!local_subdirs.empty()) {
          // Stay hot on first subdir (already openat'd!), push siblings for parallel fan-out!
          dw = std::move(local_subdirs.front());
          has_local = true;
          if (local_subdirs.size() > 1) {
            std::lock_guard<std::mutex> lk(q_mtx);
            for (size_t i = 1; i < local_subdirs.size(); ++i) {
              dir_q.push_back(std::move(local_subdirs[i]));
            }
            if (waiting_workers > 0) {
              if (local_subdirs.size() == 2) q_cv.notify_one();
              else q_cv.notify_all();
            }
          }
          local_subdirs.clear();
          continue;
        }

        {
          std::lock_guard<std::mutex> lk(q_mtx);
          --active_workers;
          if (dir_q.empty() && active_workers == 0) {
            done = true;
            q_cv.notify_all();
          }
        }
      }

      if (fd_sink && !out_buf.empty()) fd_sink->flush_buffer(out_buf);
    } catch (...) {
      if (has_local && dw.dirfd >= 0) ::close(dw.dirfd);
      wo.error = std::current_exception();
      std::lock_guard<std::mutex> lk(q_mtx);
      done = true;
      q_cv.notify_all();
    }
  };

  {
    std::vector<std::jthread> threads;
    threads.reserve(static_cast<size_t>(n_threads > 0 ? n_threads - 1 : 0));
    for (int t = 1; t < n_threads; ++t) threads.emplace_back(worker, t);
    worker(0);
  }
  for (auto& dw : dir_q) {
    if (dw.dirfd >= 0) ::close(dw.dirfd);
  }
#else
  struct PosixListWork {
    std::string prefix;
    bool is_root = false;
  };
  std::mutex q_mtx;
  std::condition_variable q_cv;
  std::deque<PosixListWork> dir_q;
  dir_q.push_back({make_prefix(root_dir), true});
  std::mutex vis_mtx;
  std::unordered_set<DirId, DirIdHash> visited_dirs;
  int active_workers = 0;
  int waiting_workers = 0;
  bool done = false;

  auto worker = [&](int tid) {
    auto& wo = wouts[static_cast<size_t>(tid)];
    try {
      std::string out_buf;
      if (fd_sink) out_buf.reserve(MatchOutput::kFlushThreshold);
      std::vector<PosixListWork> local_subdirs;
      local_subdirs.reserve(64);

      while (true) {
        PosixListWork dw;
        {
          std::unique_lock<std::mutex> lk(q_mtx);
          if (dir_q.empty() && !done) {
            ++waiting_workers;
            q_cv.wait(lk, [&] { return !dir_q.empty() || done; });
            --waiting_workers;
          }
          if (dir_q.empty()) break;
          dw = std::move(dir_q.back());
          dir_q.pop_back();
          ++active_workers;
        }

        const std::string& prefix = dw.prefix;
        std::string dpath = prefix;
        if (dpath.size() > 1 && dpath.back() == '/') dpath.pop_back();
        local_subdirs.clear();
        int raw_dirfd = ::open(dpath.c_str(),
                               O_RDONLY | O_DIRECTORY | O_CLOEXEC | (dw.is_root ? 0 : O_NOFOLLOW));
        if (raw_dirfd >= 0) {
          struct stat dst{};
          if (::fstat(raw_dirfd, &dst) == 0) {
            std::lock_guard<std::mutex> vlk(vis_mtx);
            if (!visited_dirs.insert({dst.st_dev, dst.st_ino}).second) {
              ::close(raw_dirfd);
              raw_dirfd = -1;
            }
          }
        }
        DIR* d = (raw_dirfd >= 0) ? ::fdopendir(raw_dirfd) : nullptr;
        if (!d && raw_dirfd >= 0) ::close(raw_dirfd);
        if (d) {
          const int dirfd = ::dirfd(d);
          struct dirent* ent = nullptr;
          while ((ent = ::readdir(d)) != nullptr) {
            const char* nm = ent->d_name;
            if (nm[0] == '.') {
              if (nm[1] == '\0' || (nm[1] == '.' && nm[2] == '\0')) continue;
              if (std::strcmp(nm, ".git") == 0) continue;
              if (skip_hidden) continue;
            }
            unsigned char dtype = ent->d_type;
            if (dtype == DT_UNKNOWN) {
              struct stat st{};
              if (::fstatat(dirfd, nm, &st, AT_SYMLINK_NOFOLLOW) == 0) {
                if (S_ISDIR(st.st_mode)) dtype = DT_DIR;
                else if (S_ISREG(st.st_mode)) dtype = DT_REG;
              }
            }
            const size_t slen = std::strlen(nm);
            if (dtype == DT_DIR) {
              std::string sub;
              sub.reserve(prefix.size() + slen + 1);
              sub.append(prefix);
              sub.append(nm, slen);
              sub.push_back('/');
              local_subdirs.push_back({std::move(sub), false});
            } else if (dtype == DT_REG) {
              ++wo.files_listed;
              if (fd_sink) {
                out_buf.append(prefix);
                out_buf.append(nm, slen);
                out_buf.push_back('\n');
                if (out_buf.size() >= MatchOutput::kFlushThreshold) {
                  fd_sink->flush_buffer(out_buf);
                }
              } else if (paths_out) {
                std::string full;
                full.reserve(prefix.size() + slen);
                full.append(prefix);
                full.append(nm, slen);
                wo.paths.push_back(std::move(full));
              }
            }
          }
          ::closedir(d);
        }

        {
          std::lock_guard<std::mutex> lk(q_mtx);
          const bool pushed = !local_subdirs.empty();
          for (auto& s : local_subdirs) dir_q.push_back(std::move(s));
          --active_workers;
          if (dir_q.empty() && active_workers == 0) {
            done = true;
            q_cv.notify_all();
          } else if (pushed && waiting_workers > 0) {
            if (local_subdirs.size() == 1) q_cv.notify_one();
            else q_cv.notify_all();
          }
        }
      }

      if (fd_sink && !out_buf.empty()) fd_sink->flush_buffer(out_buf);
    } catch (...) {
      wo.error = std::current_exception();
      std::lock_guard<std::mutex> lk(q_mtx);
      done = true;
      q_cv.notify_all();
    }
  };

  {
    std::vector<std::jthread> threads;
    threads.reserve(static_cast<size_t>(n_threads > 0 ? n_threads - 1 : 0));
    for (int t = 1; t < n_threads; ++t) threads.emplace_back(worker, t);
    worker(0);
  }
#endif

  size_t total = 0;
  for (auto& wo : wouts) {
    if (wo.error) std::rethrow_exception(wo.error);
    total += wo.files_listed;
    if (paths_out && !wo.paths.empty()) {
      paths_out->insert(paths_out->end(),
                        std::make_move_iterator(wo.paths.begin()),
                        std::make_move_iterator(wo.paths.end()));
    }
  }
  return total;
}

size_t list_files_streaming(const std::string& root_dir,
                            const GrepOptions& opts,
                            std::vector<std::string>* paths_out) {
  return list_tree(root_dir, opts, paths_out, nullptr);
}

size_t list_files_streaming_to_fd(const std::string& root_dir,
                                  const GrepOptions& opts,
                                  int out_fd) {
  FdSink sink(out_fd);
  return list_tree(root_dir, opts, nullptr, &sink);
}

size_t list_files_indexed(const std::string& index_path,
                          std::vector<std::string>* paths_out) {
  detail::IndexReader reader(index_path);
  const uint32_t n = reader.num_files();
  if (paths_out) {
    paths_out->reserve(paths_out->size() + n);
    for (uint32_t doc = 0; doc < n; ++doc) {
      const std::string_view sv = reader.path(doc);
      paths_out->emplace_back(sv.data(), sv.size());
    }
  }
  return n;
}

size_t list_files_indexed_to_fd(const std::string& index_path,
                                int out_fd) {
  detail::IndexReader reader(index_path);
  const uint32_t n = reader.num_files();
  FdSink sink(out_fd);
  std::string out_buf;
  out_buf.reserve(MatchOutput::kFlushThreshold);
  for (uint32_t doc = 0; doc < n; ++doc) {
    const std::string_view sv = reader.path(doc);
    out_buf.append(sv.data(), sv.size());
    out_buf.push_back('\n');
    if (out_buf.size() >= MatchOutput::kFlushThreshold) {
      sink.flush_buffer(out_buf);
    }
  }
  if (!out_buf.empty()) sink.flush_buffer(out_buf);
  return n;
}

std::vector<size_t> grep_counts_streaming(const std::string& root_dir,
                                          const std::vector<std::string>& patterns,
                                          GrepOptions opts) {
  if (patterns.empty()) return {};
  opts.count_only = true;
  opts.files_only = false;
  std::vector<SearchPattern> batch;
  for (auto& pattern : patterns) {
    if (!opts.regex && !opts.pcre && (pattern.empty() || pattern.find('\n') != pattern.npos))
      throw std::invalid_argument("Batch patterns must be nonempty single-line literals");
    batch.emplace_back(pattern, opts);
  }
  scan_tree(root_dir, patterns.front(), opts, nullptr, nullptr, &batch);
  std::vector<size_t> counts;
  for (const auto& q : batch) counts.push_back(q.count);
  return counts;
}

// ============================================================================
// Trigram Inverted Index Builder (delegates to SPLMIDX2 parallel builder)
// ============================================================================
IndexStats build_trigram_index(const std::string& root_dir,
                               const std::string& index_path,
                               const GrepOptions& opts) {
  return detail::build_index_v2(root_dir, index_path, opts);
}

// ============================================================================
// Indexed Search & Resident Session (V1 + V2 + Line Accelerator + Streaming)
// ============================================================================
namespace {

class SessionWorkers {
  using Task = std::function<void(size_t)>;
  struct Worker {
    std::binary_semaphore ready{0}, done{0};
    const Task* task = nullptr;
    std::jthread thread;
    explicit Worker(size_t id) : thread([this, id] {
      for (;;) {
        ready.acquire();
        if (!task) return;
        (*task)(id);
        done.release();
      }
    }) {}
    ~Worker() {
      task = nullptr;
      ready.release();
    }
  };
  std::mutex mutex_;
  std::deque<Worker> pool_;

 public:
  void run(size_t count, const Task& task) {
    std::lock_guard guard(mutex_);
    while (pool_.size() < count - 1) pool_.emplace_back(pool_.size() + 1);
    std::vector<std::exception_ptr> errors(count);
    const Task run_one = [&](size_t id) {
      try {
        task(id);
      } catch (...) {
        errors[id] = std::current_exception();
      }
    };
    for (size_t i = 0; i < count - 1; ++i) {
      pool_[i].task = &run_one;
      pool_[i].ready.release();
    }
    run_one(0);
    for (size_t i = 0; i < count - 1; ++i) {
      pool_[i].done.acquire();
      pool_[i].task = nullptr;
    }
    for (auto& error : errors) if (error) std::rethrow_exception(error);
  }
};

GrepStats run_indexed_search(const detail::IndexReader& reader,
                             const std::string& pattern,
                             const GrepOptions& opts,
                             std::vector<GrepMatch>* matches_out,
                             std::vector<std::string>* buffers,
                             FdSink* fd_sink,
                             SessionWorkers* pool) {
  GrepStats total;
  if (buffers) {
    for (auto& chunk : *buffers) chunk.clear();
  }
  if (pattern.empty() && !opts.regex && !opts.pcre) return total;
  SearchPattern query(pattern, opts);

  auto candidates = query.regex
      ? reader.evaluate(query.regex->query())
      : reader.literal_candidates(pattern);
  if (candidates.empty()) return total;

  const bool is_snapshot = reader.snapshot();
  const detail::LineQueryPlan line_plan = (is_snapshot && reader.has_line_accel())
      ? (query.regex ? reader.prepare_line_plan(query.regex->query()) : reader.prepare_line_plan(pattern))
      : detail::LineQueryPlan{};

  const size_t default_workers = (is_snapshot && (opts.regex || opts.pcre || line_plan.active()))
      ? std::min(8u, std::max(1u, std::thread::hardware_concurrency()))
      : 4u;
  const size_t limit = opts.threads > 0 ? static_cast<size_t>(opts.threads) : default_workers;
  const size_t workers = candidates.size() <= 32 ? 1 : std::min(limit, candidates.size() / 8);
  const size_t chunk_sz = (workers == 1) ? candidates.size()
                                         : std::clamp<size_t>(candidates.size() / (workers * 8), 1, 16);

  std::atomic<size_t> cursor{0};
  struct alignas(64) Output {
    GrepStats stats;
    std::vector<GrepMatch> matches;
    std::exception_ptr error;
  };
  std::vector<Output> outputs(workers);
  if (buffers) {
    buffers->resize(workers);
    for (auto& chunk : *buffers) chunk.clear();
  }

  const bool want_output = (!opts.count_only && (matches_out != nullptr || buffers != nullptr || fd_sink != nullptr));

  auto worker = [&](size_t tid) {
    auto& out_slot = outputs[tid];
    try {
      std::string stream_buf;
      if (fd_sink && want_output) stream_buf.reserve(MatchOutput::kFlushThreshold);
      MatchOutput out(
          (want_output && matches_out) ? &out_slot.matches : nullptr,
          (want_output && buffers) ? &(*buffers)[tid] : ((want_output && fd_sink) ? &stream_buf : nullptr),
          (want_output && fd_sink) ? fd_sink : nullptr);

      auto local = query;
      std::vector<uint8_t> rbuf;
      detail::DecodeScratch decode_scratch;
      std::vector<uint32_t> cand_lines;
      std::string path_cstr_buf;

      for (;;) {
        const size_t start_i = cursor.fetch_add(chunk_sz, std::memory_order_relaxed);
        if (start_i >= candidates.size()) break;
        const size_t end_i = std::min(candidates.size(), start_i + chunk_sz);

        for (size_t i = start_i; i < end_i; ++i) {
          const uint32_t doc = candidates[i];
          const std::string_view pv = reader.path(doc);
          const LazyPath lpath = LazyPath::from_view(pv);
          FileScanResult r;

          if (is_snapshot) {
            if (line_plan.active() && reader.collect_candidate_lines(line_plan, doc, cand_lines)) {
              if (!cand_lines.empty()) {
                const auto doc_bytes = reader.text(doc, decode_scratch);
                for (uint32_t line_no : cand_lines) {
                  const auto span = reader.line_bounds(doc, line_no);
                  if (span.start > span.end || span.end > doc_bytes.size) {
                    throw std::runtime_error("Corrupt grep index: line span out of bounds");
                  }
                  r.bytes += (span.end - span.start);
                  local.scan_single_line(doc_bytes.data + span.start, doc_bytes.data + span.end,
                                         opts, lpath, line_no, r.matched_lines, out);
                  if (opts.files_only && r.matched_lines > 0) break;
                }
              }
            } else {
              const auto doc_bytes = reader.text(doc, decode_scratch);
              r.bytes = doc_bytes.size;
              if (r.bytes == 0) continue;
              local.scan(doc_bytes.data, r.bytes, opts, lpath, 1, r.matched_lines, out);
            }
          } else {
            const char* cpath = nullptr;
            if (reader.paths_nul_terminated()) {
              cpath = pv.data();
            } else {
              path_cstr_buf.assign(pv.data(), pv.size());
              cpath = path_cstr_buf.c_str();
            }
            int fd = ::open(cpath, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
            if (fd < 0) continue;
            r = scan_fd_bounded(fd, local, opts, rbuf, lpath, out);
            ::close(fd);
          }

          ++out_slot.stats.files_scanned;
          out_slot.stats.bytes_scanned += r.bytes;
          out_slot.stats.files_matched += (r.matched_lines != 0);
          out_slot.stats.lines_matched += r.matched_lines;
        }
      }

      if (fd_sink && !stream_buf.empty()) fd_sink->flush_buffer(stream_buf);
    } catch (...) {
      out_slot.error = std::current_exception();
    }
  };

  if (workers == 1) {
    worker(0);
  } else if (pool) {
    pool->run(workers, worker);
  } else {
    std::vector<std::jthread> threads;
    threads.reserve(workers - 1);
    for (size_t i = 1; i < workers; ++i) threads.emplace_back(worker, i);
    worker(0);
  }

  query.check_complete();
  for (auto& out_slot : outputs) {
    if (out_slot.error) std::rethrow_exception(out_slot.error);
    total.files_scanned += out_slot.stats.files_scanned;
    total.bytes_scanned += out_slot.stats.bytes_scanned;
    total.files_matched += out_slot.stats.files_matched;
    total.lines_matched += out_slot.stats.lines_matched;
    if (matches_out && !out_slot.matches.empty()) {
      matches_out->insert(matches_out->end(),
                          std::make_move_iterator(out_slot.matches.begin()),
                          std::make_move_iterator(out_slot.matches.end()));
    }
  }
  return total;
}

}  // namespace

struct GrepSession::Impl {
  detail::IndexReader index;
  mutable SessionWorkers workers;
  explicit Impl(const std::string& path) : index(path) {
    if (!index.snapshot()) throw std::invalid_argument("Session requires an index built with --snapshot");
  }
};

GrepSession::GrepSession(const std::string& path) : impl_(std::make_shared<Impl>(path)) {}

GrepStats GrepSession::search(const std::string& pattern, const GrepOptions& opts,
                              std::vector<GrepMatch>* matches_out) const {
  if (!opts.regex && !opts.pcre && (pattern.empty() || pattern.find('\n') != pattern.npos))
    throw std::invalid_argument("Expected a nonempty single-line literal");
  const auto start = Clock::now();
  auto stats = run_indexed_search(impl_->index, pattern, opts, matches_out, nullptr, nullptr, &impl_->workers);
  stats.elapsed_ms = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
  return stats;
}

void GrepSession::search_formatted(const std::string& pattern, const GrepOptions& opts,
                                   std::vector<std::string>& chunks) const {
  if (opts.count_only) {
    auto stats = search(pattern, opts);
    chunks.assign(1, std::to_string(stats.lines_matched) + "\n");
    return;
  }
  if (!opts.regex && !opts.pcre && (pattern.empty() || pattern.find('\n') != pattern.npos))
    throw std::invalid_argument("Expected a nonempty single-line literal");
  run_indexed_search(impl_->index, pattern, opts, nullptr, &chunks, nullptr, &impl_->workers);
}

GrepStats grep_directory_indexed(const std::string& index_path, const std::string& pattern,
                                 const GrepOptions& opts, std::vector<GrepMatch>* matches_out) {
  const auto t0 = Clock::now();
  detail::IndexReader reader(index_path);
  auto total = run_indexed_search(reader, pattern, opts, matches_out, nullptr, nullptr, nullptr);
  total.elapsed_ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
  return total;
}

GrepStats grep_directory_indexed_to_fd(const std::string& index_path, const std::string& pattern,
                                       const GrepOptions& opts, int out_fd) {
  const auto t0 = Clock::now();
  detail::IndexReader reader(index_path);
  FdSink sink(out_fd);
  auto total = run_indexed_search(reader, pattern, opts, nullptr, nullptr, &sink, nullptr);
  total.elapsed_ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
  return total;
}

std::vector<size_t> grep_counts_indexed(const std::string& index_path,
                                        const std::vector<std::string>& patterns, GrepOptions opts) {
  detail::IndexReader reader(index_path);
  opts.count_only = true;
  opts.files_only = false;
  std::vector<size_t> counts;
  counts.reserve(patterns.size());
  for (const auto& pattern : patterns) {
    if (!opts.regex && !opts.pcre && (pattern.empty() || pattern.find('\n') != pattern.npos))
      throw std::invalid_argument("Batch patterns must be nonempty single-line literals");
    counts.push_back(run_indexed_search(reader, pattern, opts, nullptr, nullptr, nullptr, nullptr).lines_matched);
  }
  return counts;
}

}  // namespace splm::fast
