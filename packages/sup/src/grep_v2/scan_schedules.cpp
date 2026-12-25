#include "scan_schedules.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <thread>
#include <vector>

#if defined(__ARM_NEON) || defined(__aarch64__)
#include <arm_neon.h>
#define SPLM_V2_HAS_NEON 1
#else
#define SPLM_V2_HAS_NEON 0
#endif

namespace splm::grep_v2 {

const char* scan_schedule_name(ScanSchedule s) noexcept {
  switch (s) {
    case ScanSchedule::Neon2Anchor64B: return "neon_2anchor_64b";
    case ScanSchedule::MemchrVerify: return "memchr_verify";
    case ScanSchedule::Neon3AnchorWord: return "neon_3anchor_word";
    case ScanSchedule::ShardedIntraFile: return "sharded_intra_file";
  }
  return "unknown_scan";
}

const char* index_schedule_name(IndexSchedule s) noexcept {
  switch (s) {
    case IndexSchedule::SparseVarintBitmap: return "sparse_varint_bitmap";
    case IndexSchedule::WordwiseBitmapAnd: return "wordwise_bitmap_and";
    case IndexSchedule::GallopingSkip: return "galloping_skip";
    case IndexSchedule::LineAccelJump: return "line_accel_jump";
  }
  return "unknown_index";
}

const char* thread_schedule_name(ThreadSchedule s) noexcept {
  switch (s) {
    case ThreadSchedule::Threads1: return "1T";
    case ThreadSchedule::Threads2: return "2T";
    case ThreadSchedule::Threads4: return "4T";
    case ThreadSchedule::Threads8: return "8T";
  }
  return "4T";
}

int thread_schedule_count(ThreadSchedule s) noexcept {
  switch (s) {
    case ThreadSchedule::Threads1: return 1;
    case ThreadSchedule::Threads2: return 2;
    case ThreadSchedule::Threads4: return 4;
    case ThreadSchedule::Threads8: return 8;
  }
  return 4;
}

uint8_t byte_rarity_score(uint8_t c) noexcept {
  if (c == ' ' || c == '\n' || c == '\t' || c == '\r') return 1;
  if (c == 'e' || c == 't' || c == 'a' || c == 'i' || c == 'n' || c == 'o' || c == 's' || c == 'r') return 5;
  if (c == '(' || c == ')' || c == '{' || c == '}' || c == ',' || c == '.' || c == '=' || c == '/') return 12;
  if (c == 'l' || c == 'c' || c == 'd' || c == 'u' || c == 'p' || c == 'm' || c == '_' || c == ';') return 15;
  if (c == 'h' || c == 'g' || c == 'b' || c == 'f' || c == 'v' || c == 'w' || c == 'y') return 35;
  if (c == 'k' || c == 'x' || c == 'j' || c == 'q' || c == 'z') return 65;
  if (c >= '0' && c <= '9') return 55;
  if (c == 'S' || c == 'T' || c == 'C' || c == 'I' || c == 'R' || c == 'D' || c == 'P' || c == 'A' || c == 'E') return 70;
  if (c >= 'A' && c <= 'Z') return 82;
  if (c == ':' || c == '<' || c == '>' || c == '*' || c == '&') return 50;
  return 92;  // rare punctuation (~, @, $, ^, %, #, ?, etc.) or non-ASCII
}

void pick_anchors_3(const uint8_t* needle, size_t len,
                    size_t& off1, size_t& off2, size_t& off3) noexcept {
  off1 = 0;
  off2 = (len >= 2) ? (len - 1) : 0;
  off3 = (len >= 3) ? (len / 2) : off2;
  if (len <= 1) return;

  uint8_t best1 = byte_rarity_score(needle[0]);
  for (size_t i = 1; i < len; ++i) {
    const uint8_t r = byte_rarity_score(needle[i]);
    if (r > best1) {
      best1 = r;
      off1 = i;
    }
  }

  uint16_t best2 = 0;
  for (size_t i = 0; i < len; ++i) {
    if (i == off1) continue;
    uint16_t r = byte_rarity_score(needle[i]);
    if (needle[i] != needle[off1]) r += 30;
    if (r > best2) {
      best2 = r;
      off2 = i;
    }
  }

  if (len < 3) {
    off3 = off2;
    return;
  }

  uint16_t best3 = 0;
  for (size_t i = 0; i < len; ++i) {
    if (i == off1 || i == off2) continue;
    uint16_t r = byte_rarity_score(needle[i]);
    if (needle[i] != needle[off1] && needle[i] != needle[off2]) r += 35;
    else if (needle[i] != needle[off1] || needle[i] != needle[off2]) r += 15;
    // Slight preference for spreading offsets across the needle to break bigram correlation
    const size_t d1 = (i > off1) ? (i - off1) : (off1 - i);
    const size_t d2 = (i > off2) ? (i - off2) : (off2 - i);
    r += static_cast<uint16_t>(std::min<size_t>(10, std::min(d1, d2)));
    if (r > best3) {
      best3 = r;
      off3 = i;
    }
  }
}

namespace {

inline uint8_t ascii_lower(uint8_t c) noexcept {
  return (c >= 'A' && c <= 'Z') ? static_cast<uint8_t>(c | 0x20u) : c;
}

inline bool ascii_eq_ci(const uint8_t* a, const uint8_t* b, size_t n) noexcept {
  for (size_t i = 0; i < n; ++i) {
    if (ascii_lower(a[i]) != ascii_lower(b[i])) return false;
  }
  return true;
}

inline uint32_t load_u32_unaligned(const uint8_t* p) noexcept {
  uint32_t v = 0;
  std::memcpy(&v, p, 4);
  return v;
}

#if SPLM_V2_HAS_NEON
inline uint64_t neon_movemask_nibble(uint8x16_t m) noexcept {
  return vget_lane_u64(vreinterpret_u64_u8(vshrn_n_u16(vreinterpretq_u16_u8(m), 4)), 0);
}

inline bool neon_any_nonzero(uint8x16_t v) noexcept {
  return vmaxvq_u32(vreinterpretq_u32_u8(v)) != 0;
}
#endif

// S0: 64-byte unrolled NEON 2-rare-anchor memmem
const uint8_t* scan_s0_2anchor_cs(const uint8_t* hay, size_t hay_len,
                                  const detail::PreparedAnchors& a) noexcept {
  if (a.len == 0) return hay;
  if (hay_len < a.len) return nullptr;
  if (a.len == 1) return static_cast<const uint8_t*>(std::memchr(hay, a.needle[0], hay_len));

  const size_t limit = hay_len - a.len + 1;
  const uint8_t b1 = a.needle[a.off1];
  const uint8_t b2 = a.needle[a.off2];
  size_t pos = 0;

#if SPLM_V2_HAS_NEON
  const uint8x16_t v1 = vdupq_n_u8(b1);
  const uint8x16_t v2 = vdupq_n_u8(b2);

  while (pos + 64 <= limit) {
    const uint8_t* p1 = hay + pos + a.off1;
    const uint8_t* p2 = hay + pos + a.off2;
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
          if (std::memcmp(hay + cand, a.needle, a.len) == 0) return hay + cand;
          mask &= ~(uint64_t{0xFULL} << (bit & ~3u));
        }
      }
    }
    pos += 64;
  }

  while (pos + 16 <= limit) {
    const uint8x16_t m = vandq_u8(
        vceqq_u8(vld1q_u8(hay + pos + a.off1), v1),
        vceqq_u8(vld1q_u8(hay + pos + a.off2), v2));
    if (neon_any_nonzero(m)) [[unlikely]] {
      uint64_t mask = neon_movemask_nibble(m);
      while (mask != 0) {
        const unsigned bit = static_cast<unsigned>(__builtin_ctzll(mask));
        const size_t cand = pos + (bit >> 2);
        if (std::memcmp(hay + cand, a.needle, a.len) == 0) return hay + cand;
        mask &= ~(uint64_t{0xFULL} << (bit & ~3u));
      }
    }
    pos += 16;
  }
#endif

  for (; pos < limit; ++pos) {
    if (hay[pos + a.off1] == b1 && hay[pos + a.off2] == b2) {
      if (std::memcmp(hay + pos, a.needle, a.len) == 0) return hay + pos;
    }
  }
  return nullptr;
}

const uint8_t* scan_s0_2anchor_ci(const uint8_t* hay, size_t hay_len,
                                  const detail::PreparedAnchors& a) noexcept {
  if (a.len == 0) return hay;
  if (hay_len < a.len) return nullptr;
  if (a.len == 1) {
    const uint8_t lo = ascii_lower(a.needle[0]);
    for (size_t i = 0; i < hay_len; ++i) {
      if (ascii_lower(hay[i]) == lo) return hay + i;
    }
    return nullptr;
  }

  const size_t limit = hay_len - a.len + 1;
  const uint8_t b1_lo = ascii_lower(a.needle[a.off1]);
  const uint8_t b2_lo = ascii_lower(a.needle[a.off2]);
  const uint8_t mask1 = (b1_lo >= 'a' && b1_lo <= 'z') ? 0x20u : 0x00u;
  const uint8_t mask2 = (b2_lo >= 'a' && b2_lo <= 'z') ? 0x20u : 0x00u;
  size_t pos = 0;

#if SPLM_V2_HAS_NEON
  const uint8x16_t v1 = vdupq_n_u8(b1_lo);
  const uint8x16_t v2 = vdupq_n_u8(b2_lo);
  const uint8x16_t vm1 = vdupq_n_u8(mask1);
  const uint8x16_t vm2 = vdupq_n_u8(mask2);

  while (pos + 64 <= limit) {
    const uint8_t* p1 = hay + pos + a.off1;
    const uint8_t* p2 = hay + pos + a.off2;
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
          if (ascii_eq_ci(hay + cand, a.needle, a.len)) return hay + cand;
          mask &= ~(uint64_t{0xFULL} << (bit & ~3u));
        }
      }
    }
    pos += 64;
  }
#endif

  for (; pos < limit; ++pos) {
    if (ascii_lower(hay[pos + a.off1]) == b1_lo && ascii_lower(hay[pos + a.off2]) == b2_lo) {
      if (ascii_eq_ci(hay + pos, a.needle, a.len)) return hay + pos;
    }
  }
  return nullptr;
}

// S1: Single rarest-byte scan (inlined NEON for short lines < 128B to avoid PLT call overhead, memchr for long buffers)
const uint8_t* scan_s1_memchr_cs(const uint8_t* hay, size_t hay_len,
                                 const detail::PreparedAnchors& a) noexcept {
  if (a.len == 0) return hay;
  if (hay_len < a.len) return nullptr;
  if (a.len == 1) return static_cast<const uint8_t*>(std::memchr(hay, a.needle[0], hay_len));

  const size_t off1 = a.off1;
  const size_t off2 = a.off2;
  const uint8_t b1 = a.needle[off1];
  const uint8_t b2 = a.needle[off2];
  const size_t limit = hay_len - a.len + 1;
  size_t pos = 0;

#if SPLM_V2_HAS_NEON
  if (limit < 128) {
    const uint8x16_t v1 = vdupq_n_u8(b1);
    while (pos + 16 <= limit) {
      const uint8x16_t m = vceqq_u8(vld1q_u8(hay + pos + off1), v1);
      if (neon_any_nonzero(m)) [[unlikely]] {
        uint64_t mask = neon_movemask_nibble(m);
        while (mask != 0) {
          const unsigned bit = static_cast<unsigned>(__builtin_ctzll(mask));
          const size_t cand = pos + (bit >> 2);
          if (hay[cand + off2] == b2) {
            if (a.len == 2 || std::memcmp(hay + cand, a.needle, a.len) == 0) {
              return hay + cand;
            }
          }
          mask &= ~(uint64_t{0xFULL} << (bit & ~3u));
        }
      }
      pos += 16;
    }
    for (; pos < limit; ++pos) {
      if (hay[pos + off1] == b1 && hay[pos + off2] == b2) {
        if (a.len == 2 || std::memcmp(hay + pos, a.needle, a.len) == 0) {
          return hay + pos;
        }
      }
    }
    return nullptr;
  }
#endif

  while (pos < limit) {
    const void* found = std::memchr(hay + pos + off1, b1, limit - pos);
    if (!found) return nullptr;
    const size_t cand = static_cast<size_t>(static_cast<const uint8_t*>(found) - hay) - off1;
    if (hay[cand + off2] == b2) {
      if (a.len == 2 || std::memcmp(hay + cand, a.needle, a.len) == 0) {
        return hay + cand;
      }
    }
    pos = cand + 1;
  }
  return nullptr;
}

const uint8_t* scan_s1_memchr_ci(const uint8_t* hay, size_t hay_len,
                                 const detail::PreparedAnchors& a) noexcept {
  if (a.len == 0) return hay;
  if (hay_len < a.len) return nullptr;
  const uint8_t b1_lo = ascii_lower(a.needle[a.off1]);
  const bool is_alpha = (b1_lo >= 'a' && b1_lo <= 'z');
  if (!is_alpha) {
    // Non-alpha rarest byte (digit/punct): exact single-byte memchr works even in -i mode.
    const size_t limit = hay_len - a.len + 1;
    size_t pos = 0;
    while (pos < limit) {
      const void* found = std::memchr(hay + pos + a.off1, b1_lo, limit - pos);
      if (!found) return nullptr;
      const size_t cand = static_cast<size_t>(static_cast<const uint8_t*>(found) - hay) - a.off1;
      if (a.len == 1 || ascii_eq_ci(hay + cand, a.needle, a.len)) return hay + cand;
      pos = cand + 1;
    }
    return nullptr;
  }

  // Alpha single-anchor 64B NEON scan (1 load stream instead of 2)
  const size_t limit = hay_len - a.len + 1;
  size_t pos = 0;
#if SPLM_V2_HAS_NEON
  const uint8x16_t v1 = vdupq_n_u8(b1_lo);
  const uint8x16_t vm = vdupq_n_u8(0x20u);
  while (pos + 64 <= limit) {
    const uint8_t* p1 = hay + pos + a.off1;
    const uint8x16_t m0 = vceqq_u8(vorrq_u8(vld1q_u8(p1 + 0), vm), v1);
    const uint8x16_t m1 = vceqq_u8(vorrq_u8(vld1q_u8(p1 + 16), vm), v1);
    const uint8x16_t m2 = vceqq_u8(vorrq_u8(vld1q_u8(p1 + 32), vm), v1);
    const uint8x16_t m3 = vceqq_u8(vorrq_u8(vld1q_u8(p1 + 48), vm), v1);
    const uint8x16_t any = vorrq_u8(vorrq_u8(m0, m1), vorrq_u8(m2, m3));
    if (neon_any_nonzero(any)) [[unlikely]] {
      const uint8x16_t ms[4] = {m0, m1, m2, m3};
      for (int lane = 0; lane < 4; ++lane) {
        uint64_t mask = neon_movemask_nibble(ms[lane]);
        while (mask != 0) {
          const unsigned bit = static_cast<unsigned>(__builtin_ctzll(mask));
          const size_t cand = pos + static_cast<size_t>(lane * 16) + (bit >> 2);
          if (a.len == 1 || ascii_eq_ci(hay + cand, a.needle, a.len)) return hay + cand;
          mask &= ~(uint64_t{0xFULL} << (bit & ~3u));
        }
      }
    }
    pos += 64;
  }
#endif
  for (; pos < limit; ++pos) {
    if (ascii_lower(hay[pos + a.off1]) == b1_lo) {
      if (a.len == 1 || ascii_eq_ci(hay + pos, a.needle, a.len)) return hay + pos;
    }
  }
  return nullptr;
}

// S2: 64-byte unrolled NEON 3-anchor + 32-bit word filter
const uint8_t* scan_s2_3anchor_cs(const uint8_t* hay, size_t hay_len,
                                  const detail::PreparedAnchors& a) noexcept {
  if (a.len < 3) return scan_s0_2anchor_cs(hay, hay_len, a);
  if (hay_len < a.len) return nullptr;

  const size_t limit = hay_len - a.len + 1;
  const uint8_t b1 = a.needle[a.off1];
  const uint8_t b2 = a.needle[a.off2];
  const uint8_t b3 = a.needle[a.off3];
  const bool exact3 = (a.len == 3);
  const bool has_u32 = (a.len >= 4);
  const uint32_t head_u32 = a.head_u32;
  size_t pos = 0;

#if SPLM_V2_HAS_NEON
  const uint8x16_t v1 = vdupq_n_u8(b1);
  const uint8x16_t v2 = vdupq_n_u8(b2);
  const uint8x16_t v3 = vdupq_n_u8(b3);

  while (pos + 64 <= limit) {
    const uint8_t* p1 = hay + pos + a.off1;
    const uint8_t* p2 = hay + pos + a.off2;
    const uint8_t* p3 = hay + pos + a.off3;
    const uint8x16_t m0 = vandq_u8(
        vandq_u8(vceqq_u8(vld1q_u8(p1 + 0), v1), vceqq_u8(vld1q_u8(p2 + 0), v2)),
        vceqq_u8(vld1q_u8(p3 + 0), v3));
    const uint8x16_t m1 = vandq_u8(
        vandq_u8(vceqq_u8(vld1q_u8(p1 + 16), v1), vceqq_u8(vld1q_u8(p2 + 16), v2)),
        vceqq_u8(vld1q_u8(p3 + 16), v3));
    const uint8x16_t m2 = vandq_u8(
        vandq_u8(vceqq_u8(vld1q_u8(p1 + 32), v1), vceqq_u8(vld1q_u8(p2 + 32), v2)),
        vceqq_u8(vld1q_u8(p3 + 32), v3));
    const uint8x16_t m3 = vandq_u8(
        vandq_u8(vceqq_u8(vld1q_u8(p1 + 48), v1), vceqq_u8(vld1q_u8(p2 + 48), v2)),
        vceqq_u8(vld1q_u8(p3 + 48), v3));
    const uint8x16_t any = vorrq_u8(vorrq_u8(m0, m1), vorrq_u8(m2, m3));
    if (neon_any_nonzero(any)) [[unlikely]] {
      const uint8x16_t ms[4] = {m0, m1, m2, m3};
      for (int lane = 0; lane < 4; ++lane) {
        uint64_t mask = neon_movemask_nibble(ms[lane]);
        while (mask != 0) {
          const unsigned bit = static_cast<unsigned>(__builtin_ctzll(mask));
          const size_t cand = pos + static_cast<size_t>(lane * 16) + (bit >> 2);
          if (exact3) return hay + cand;
          if (!has_u32 || load_u32_unaligned(hay + cand) == head_u32) {
            if (a.len == 4 || std::memcmp(hay + cand + 4, a.needle + 4, a.len - 4) == 0) {
              return hay + cand;
            }
          }
          mask &= ~(uint64_t{0xFULL} << (bit & ~3u));
        }
      }
    }
    pos += 64;
  }

  while (pos + 16 <= limit) {
    const uint8x16_t m = vandq_u8(
        vandq_u8(vceqq_u8(vld1q_u8(hay + pos + a.off1), v1), vceqq_u8(vld1q_u8(hay + pos + a.off2), v2)),
        vceqq_u8(vld1q_u8(hay + pos + a.off3), v3));
    if (neon_any_nonzero(m)) [[unlikely]] {
      uint64_t mask = neon_movemask_nibble(m);
      while (mask != 0) {
        const unsigned bit = static_cast<unsigned>(__builtin_ctzll(mask));
        const size_t cand = pos + (bit >> 2);
        if (exact3) return hay + cand;
        if (!has_u32 || load_u32_unaligned(hay + cand) == head_u32) {
          if (a.len == 4 || std::memcmp(hay + cand + 4, a.needle + 4, a.len - 4) == 0) {
            return hay + cand;
          }
        }
        mask &= ~(uint64_t{0xFULL} << (bit & ~3u));
      }
    }
    pos += 16;
  }
#endif

  for (; pos < limit; ++pos) {
    if (hay[pos + a.off1] == b1 && hay[pos + a.off2] == b2 && hay[pos + a.off3] == b3) {
      if (exact3 || std::memcmp(hay + pos, a.needle, a.len) == 0) return hay + pos;
    }
  }
  return nullptr;
}

const uint8_t* scan_s2_3anchor_ci(const uint8_t* hay, size_t hay_len,
                                  const detail::PreparedAnchors& a) noexcept {
  if (a.len < 3) return scan_s0_2anchor_ci(hay, hay_len, a);
  if (hay_len < a.len) return nullptr;

  const size_t limit = hay_len - a.len + 1;
  const uint8_t b1_lo = ascii_lower(a.needle[a.off1]);
  const uint8_t b2_lo = ascii_lower(a.needle[a.off2]);
  const uint8_t b3_lo = ascii_lower(a.needle[a.off3]);
  const uint8_t mask1 = (b1_lo >= 'a' && b1_lo <= 'z') ? 0x20u : 0x00u;
  const uint8_t mask2 = (b2_lo >= 'a' && b2_lo <= 'z') ? 0x20u : 0x00u;
  const uint8_t mask3 = (b3_lo >= 'a' && b3_lo <= 'z') ? 0x20u : 0x00u;
  size_t pos = 0;

#if SPLM_V2_HAS_NEON
  const uint8x16_t v1 = vdupq_n_u8(b1_lo);
  const uint8x16_t v2 = vdupq_n_u8(b2_lo);
  const uint8x16_t v3 = vdupq_n_u8(b3_lo);
  const uint8x16_t vm1 = vdupq_n_u8(mask1);
  const uint8x16_t vm2 = vdupq_n_u8(mask2);
  const uint8x16_t vm3 = vdupq_n_u8(mask3);

  while (pos + 64 <= limit) {
    const uint8_t* p1 = hay + pos + a.off1;
    const uint8_t* p2 = hay + pos + a.off2;
    const uint8_t* p3 = hay + pos + a.off3;
    const uint8x16_t m0 = vandq_u8(
        vandq_u8(vceqq_u8(vorrq_u8(vld1q_u8(p1 + 0), vm1), v1),
                 vceqq_u8(vorrq_u8(vld1q_u8(p2 + 0), vm2), v2)),
        vceqq_u8(vorrq_u8(vld1q_u8(p3 + 0), vm3), v3));
    const uint8x16_t m1 = vandq_u8(
        vandq_u8(vceqq_u8(vorrq_u8(vld1q_u8(p1 + 16), vm1), v1),
                 vceqq_u8(vorrq_u8(vld1q_u8(p2 + 16), vm2), v2)),
        vceqq_u8(vorrq_u8(vld1q_u8(p3 + 16), vm3), v3));
    const uint8x16_t m2 = vandq_u8(
        vandq_u8(vceqq_u8(vorrq_u8(vld1q_u8(p1 + 32), vm1), v1),
                 vceqq_u8(vorrq_u8(vld1q_u8(p2 + 32), vm2), v2)),
        vceqq_u8(vorrq_u8(vld1q_u8(p3 + 32), vm3), v3));
    const uint8x16_t m3 = vandq_u8(
        vandq_u8(vceqq_u8(vorrq_u8(vld1q_u8(p1 + 48), vm1), v1),
                 vceqq_u8(vorrq_u8(vld1q_u8(p2 + 48), vm2), v2)),
        vceqq_u8(vorrq_u8(vld1q_u8(p3 + 48), vm3), v3));
    const uint8x16_t any = vorrq_u8(vorrq_u8(m0, m1), vorrq_u8(m2, m3));
    if (neon_any_nonzero(any)) [[unlikely]] {
      const uint8x16_t ms[4] = {m0, m1, m2, m3};
      for (int lane = 0; lane < 4; ++lane) {
        uint64_t mask = neon_movemask_nibble(ms[lane]);
        while (mask != 0) {
          const unsigned bit = static_cast<unsigned>(__builtin_ctzll(mask));
          const size_t cand = pos + static_cast<size_t>(lane * 16) + (bit >> 2);
          if (ascii_eq_ci(hay + cand, a.needle, a.len)) return hay + cand;
          mask &= ~(uint64_t{0xFULL} << (bit & ~3u));
        }
      }
    }
    pos += 64;
  }
#endif

  for (; pos < limit; ++pos) {
    if (ascii_lower(hay[pos + a.off1]) == b1_lo &&
        ascii_lower(hay[pos + a.off2]) == b2_lo &&
        ascii_lower(hay[pos + a.off3]) == b3_lo) {
      if (ascii_eq_ci(hay + pos, a.needle, a.len)) return hay + pos;
    }
  }
  return nullptr;
}

}  // namespace

size_t count_newlines_simd(const uint8_t* p, size_t len) noexcept {
  size_t count = 0;
  size_t i = 0;
#if SPLM_V2_HAS_NEON
  const uint8x16_t nl = vdupq_n_u8('\n');
  const uint8x16_t one = vdupq_n_u8(1);
  // Each horizontal reduction sums at most 64 ones.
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

namespace detail {

PreparedAnchors PreparedAnchors::make(const uint8_t* needle, size_t len, bool ci) noexcept {
  PreparedAnchors a;
  a.needle = needle;
  a.len = len;
  a.ci = ci;
  if (len >= 2) {
    pick_anchors_3(needle, len, a.off1, a.off2, a.off3);
  }
  if (len >= 4) {
    a.head_u32 = load_u32_unaligned(needle);
  }
  return a;
}

const uint8_t* find_first_with_anchors(ScanSchedule sched,
                                       const uint8_t* hay, size_t hay_len,
                                       const PreparedAnchors& a) noexcept {
  switch (sched) {
    case ScanSchedule::MemchrVerify:
      return a.ci ? scan_s1_memchr_ci(hay, hay_len, a) : scan_s1_memchr_cs(hay, hay_len, a);
    case ScanSchedule::Neon3AnchorWord:
      return a.ci ? scan_s2_3anchor_ci(hay, hay_len, a) : scan_s2_3anchor_cs(hay, hay_len, a);
    case ScanSchedule::Neon2Anchor64B:
    case ScanSchedule::ShardedIntraFile:
    default:
      return a.ci ? scan_s0_2anchor_ci(hay, hay_len, a) : scan_s0_2anchor_cs(hay, hay_len, a);
  }
}

size_t scan_buffer_lines(ScanSchedule sched,
                         const uint8_t* data, size_t len,
                         const PreparedAnchors& a,
                         bool files_only,
                         bool count_only,
                         uint32_t base_line_no,
                         int threads,
                         LineEmitFn emit_fn,
                         void* emit_ctx) {
  if (len == 0 || a.len == 0 || len < a.len) return 0;

  // S3: Multi-core intra-file sharded scan (works for count, files_only, AND full lines output!)
  if (sched == ScanSchedule::ShardedIntraFile && threads > 1 && len >= 256 * 1024) {
    const int n_shards = std::min<int>(threads, std::max<int>(1, static_cast<int>(len / (128 * 1024))));
    if (n_shards > 1) {
      std::vector<size_t> bounds(static_cast<size_t>(n_shards + 1), 0);
      bounds[0] = 0;
      bounds[static_cast<size_t>(n_shards)] = len;
      for (int s = 1; s < n_shards; ++s) {
        size_t p = (len * static_cast<size_t>(s)) / static_cast<size_t>(n_shards);
        if (p < bounds[static_cast<size_t>(s - 1)]) p = bounds[static_cast<size_t>(s - 1)];
        if (p < len) {
          const uint8_t* nl = static_cast<const uint8_t*>(std::memchr(data + p, '\n', len - p));
          p = nl ? static_cast<size_t>((nl + 1) - data) : len;
        }
        bounds[static_cast<size_t>(s)] = p;
      }

      // Inner per-shard SIMD kernel: pick best non-sharded filter based on needle shape
      const ScanSchedule inner_sched =
          (a.len >= 3 && byte_rarity_score(a.needle[a.off1]) <= 15)
              ? ScanSchedule::Neon3AnchorWord
              : ((byte_rarity_score(a.needle[a.off1]) >= 82 && !a.ci)
                     ? ScanSchedule::MemchrVerify
                     : ScanSchedule::Neon2Anchor64B);

      if (files_only) {
        std::vector<uint8_t> found_flags(static_cast<size_t>(n_shards), 0);
        auto fn = [&](int s) {
          const size_t beg = bounds[static_cast<size_t>(s)];
          const size_t end = bounds[static_cast<size_t>(s + 1)];
          if (end > beg && find_first_with_anchors(inner_sched, data + beg, end - beg, a) != nullptr) {
            found_flags[static_cast<size_t>(s)] = 1;
          }
        };
        {
          std::vector<std::jthread> ths;
          ths.reserve(static_cast<size_t>(n_shards - 1));
          for (int s = 1; s < n_shards; ++s) ths.emplace_back(fn, s);
          fn(0);
        }
        for (uint8_t f : found_flags) {
          if (f) {
            if (emit_fn) emit_fn(emit_ctx, 0, nullptr, 0);
            return 1;
          }
        }
        return 0;
      }

      if (count_only || !emit_fn) {
        std::vector<size_t> counts(static_cast<size_t>(n_shards), 0);
        auto fn = [&](int s) {
          const size_t beg = bounds[static_cast<size_t>(s)];
          const size_t end = bounds[static_cast<size_t>(s + 1)];
          if (end <= beg) return;
          const uint8_t* cur = data + beg;
          const uint8_t* stop = data + end;
          size_t local = 0;
          while (cur < stop) {
            const uint8_t* hit = find_first_with_anchors(inner_sched, cur, static_cast<size_t>(stop - cur), a);
            if (!hit) break;
            ++local;
            const uint8_t* nl = static_cast<const uint8_t*>(std::memchr(hit, '\n', static_cast<size_t>(stop - hit)));
            if (!nl) break;
            cur = nl + 1;
          }
          counts[static_cast<size_t>(s)] = local;
        };
        {
          std::vector<std::jthread> ths;
          ths.reserve(static_cast<size_t>(n_shards - 1));
          for (int s = 1; s < n_shards; ++s) ths.emplace_back(fn, s);
          fn(0);
        }
        size_t total = 0;
        for (size_t c : counts) total += c;
        return total;
      }

      // Full lines mode with exact 1-based line numbers across parallel shards.
      struct LocalHit {
        uint32_t rel_line;  // 0-based line offset within this shard
        size_t start_off;   // byte offset relative to data
        size_t line_len;
      };
      struct ShardOut {
        std::vector<LocalHit> hits;
        size_t total_nl = 0;
      };
      std::vector<ShardOut> souts(static_cast<size_t>(n_shards));

      // Pass 1 (parallel): scan each shard and find matching line byte spans (0 newline counting on 0-hit shards!).
      auto pass1 = [&](int s) {
        const size_t beg = bounds[static_cast<size_t>(s)];
        const size_t end = bounds[static_cast<size_t>(s + 1)];
        if (end <= beg) return;
        const uint8_t* shard_ptr = data + beg;
        const uint8_t* cur = shard_ptr;
        const uint8_t* stop = data + end;
        const uint8_t* last_counted = shard_ptr;
        uint32_t rel_line = 0;
        auto& hits = souts[static_cast<size_t>(s)].hits;
        while (cur < stop) {
          const uint8_t* hit = find_first_with_anchors(inner_sched, cur, static_cast<size_t>(stop - cur), a);
          if (!hit) break;
          const uint8_t* line_start = hit;
          while (line_start > shard_ptr && line_start[-1] != '\n') --line_start;
          rel_line += static_cast<uint32_t>(count_newlines_simd(last_counted, static_cast<size_t>(line_start - last_counted)));
          last_counted = line_start;
          const uint8_t* nl = static_cast<const uint8_t*>(std::memchr(hit, '\n', static_cast<size_t>(stop - hit)));
          const uint8_t* line_end = nl ? nl : stop;
          if (line_end > line_start && line_end[-1] == '\r') --line_end;
          hits.push_back({rel_line, static_cast<size_t>(line_start - data), static_cast<size_t>(line_end - line_start)});
          if (!nl) break;
          cur = nl + 1;
        }
      };
      {
        std::vector<std::jthread> ths;
        ths.reserve(static_cast<size_t>(n_shards - 1));
        for (int s = 1; s < n_shards; ++s) ths.emplace_back(pass1, s);
        pass1(0);
      }

      int last_nonempty = -1;
      for (int s = 0; s < n_shards; ++s) {
        if (!souts[static_cast<size_t>(s)].hits.empty()) last_nonempty = s;
      }
      if (last_nonempty < 0) return 0;

      // Pass 2 (parallel): count newlines ONLY for shards strictly before `last_nonempty`.
      if (last_nonempty > 0) {
        auto pass2 = [&](int s) {
          const size_t beg = bounds[static_cast<size_t>(s)];
          const size_t end = bounds[static_cast<size_t>(s + 1)];
          if (end > beg) {
            souts[static_cast<size_t>(s)].total_nl = count_newlines_simd(data + beg, end - beg);
          }
        };
        std::vector<std::jthread> ths;
        ths.reserve(static_cast<size_t>(last_nonempty - 1));
        for (int s = 1; s < last_nonempty; ++s) ths.emplace_back(pass2, s);
        pass2(0);
      }

      // Prefix-sum base line numbers and emit in exact ascending line order
      uint32_t cur_base = base_line_no;
      size_t total_matches = 0;
      for (int s = 0; s <= last_nonempty; ++s) {
        for (const auto& h : souts[static_cast<size_t>(s)].hits) {
          emit_fn(emit_ctx, cur_base + h.rel_line, data + h.start_off, h.line_len);
          ++total_matches;
        }
        cur_base += static_cast<uint32_t>(souts[static_cast<size_t>(s)].total_nl);
      }
      return total_matches;
    }
  }

  // Single-thread scan using exact chosen schedule (s0, s1, or s2)
  if (files_only) {
    if (find_first_with_anchors(sched, data, len, a) != nullptr) {
      if (emit_fn) emit_fn(emit_ctx, 0, nullptr, 0);
      return 1;
    }
    return 0;
  }

  const uint8_t* cur = data;
  const uint8_t* end = data + len;

  if (count_only || !emit_fn) {
    size_t matched = 0;
    while (cur < end) {
      const uint8_t* hit = find_first_with_anchors(sched, cur, static_cast<size_t>(end - cur), a);
      if (!hit) break;
      ++matched;
      const uint8_t* nl = static_cast<const uint8_t*>(std::memchr(hit, '\n', static_cast<size_t>(end - hit)));
      if (!nl) break;
      cur = nl + 1;
    }
    return matched;
  }

  const uint8_t* last_counted = data;
  uint32_t line_no = base_line_no;
  size_t matched = 0;
  while (cur < end) {
    const uint8_t* hit = find_first_with_anchors(sched, cur, static_cast<size_t>(end - cur), a);
    if (!hit) break;
    const uint8_t* line_start = hit;
    while (line_start > data && line_start[-1] != '\n') --line_start;
    line_no += static_cast<uint32_t>(count_newlines_simd(last_counted, static_cast<size_t>(line_start - last_counted)));
    last_counted = line_start;
    const uint8_t* nl = static_cast<const uint8_t*>(std::memchr(hit, '\n', static_cast<size_t>(end - hit)));
    const uint8_t* line_end = nl ? nl : end;
    if (line_end > line_start && line_end[-1] == '\r') --line_end;
    ++matched;
    emit_fn(emit_ctx, line_no, line_start, static_cast<size_t>(line_end - line_start));
    if (!nl) break;
    cur = nl + 1;
  }
  return matched;
}

}  // namespace detail

const uint8_t* scan_memmem_dispatch(ScanSchedule sched,
                                    const uint8_t* hay, size_t hay_len,
                                    const uint8_t* needle, size_t needle_len,
                                    bool case_insensitive) noexcept {
  auto a = detail::PreparedAnchors::make(needle, needle_len, case_insensitive);
  return detail::find_first_with_anchors(sched, hay, hay_len, a);
}

size_t scan_count_lines_dispatch(ScanSchedule sched,
                                 const uint8_t* buf, size_t len,
                                 const uint8_t* needle, size_t needle_len,
                                 bool case_insensitive,
                                 int threads) noexcept {
  auto a = detail::PreparedAnchors::make(needle, needle_len, case_insensitive);
  return detail::scan_buffer_lines(sched, buf, len, a, false, true, 1, threads, nullptr, nullptr);
}

void scan_find_lines_dispatch(ScanSchedule sched,
                              const uint8_t* buf, size_t len,
                              const uint8_t* needle, size_t needle_len,
                              bool case_insensitive,
                              int threads,
                              std::vector<std::pair<uint32_t, std::string>>& out) {
  auto a = detail::PreparedAnchors::make(needle, needle_len, case_insensitive);
  auto emit = [](void* ctx, uint32_t line_no, const uint8_t* ptr, size_t n) {
    auto* vec = static_cast<std::vector<std::pair<uint32_t, std::string>>*>(ctx);
    vec->emplace_back(line_no, std::string(reinterpret_cast<const char*>(ptr), n));
  };
  detail::scan_buffer_lines(sched, buf, len, a, false, false, 1, threads, emit, &out);
}

}  // namespace splm::grep_v2
