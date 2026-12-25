#include "splm/server/query_engine.hpp"
#include "splm/server/search_json.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstring>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <re2/re2.h>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#if defined(__aarch64__)
#include <arm_neon.h>
#elif defined(__SSE2__)
#include <emmintrin.h>
#endif

namespace splm::server {
namespace {

constexpr size_t kMaxRegexBranches = 32u;

// ============================================================================
// Fast ASCII & SIMD Literal Search Helpers
// ============================================================================

inline char to_lower_char(char c) noexcept {
  return (c >= 'A' && c <= 'Z') ? static_cast<char>(c + 32) : c;
}

std::string to_ascii_lower_str(std::string_view s) {
  std::string out(s.size(), '\0');
  for (size_t i = 0; i < s.size(); ++i) {
    out[i] = to_lower_char(s[i]);
  }
  return out;
}

bool eq_ci_ascii(std::string_view a, std::string_view b) noexcept {
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); ++i) {
    if (to_lower_char(a[i]) != to_lower_char(b[i])) return false;
  }
  return true;
}

inline bool ascii_eq_ci_ptr(const char* a,
                            const char* b_lower,
                            size_t n) noexcept {
  for (size_t i = 0; i < n; ++i) {
    if (ascii_lower(static_cast<uint8_t>(a[i])) !=
        static_cast<uint8_t>(b_lower[i])) {
      return false;
    }
  }
  return true;
}

inline size_t find_literal_cs(std::string_view hay,
                              std::string_view needle,
                              size_t start) noexcept {
  const size_t nlen = needle.size();
  if (nlen == 0u) return start <= hay.size() ? start : std::string_view::npos;
  if (start > hay.size() || hay.size() - start < nlen) {
    return std::string_view::npos;
  }
  const char* base = hay.data();
  const size_t limit = hay.size() - nlen + 1u;
  const uint8_t first = static_cast<uint8_t>(needle[0]);
  if (nlen == 1u) {
    const void* hit = std::memchr(base + start, first, limit - start);
    return (hit == nullptr)
               ? std::string_view::npos
               : static_cast<size_t>(static_cast<const char*>(hit) - base);
  }
  const uint8_t last = static_cast<uint8_t>(needle[nlen - 1u]);
  size_t pos = start;

#if defined(__aarch64__)
  const uint8x16_t v_first = vdupq_n_u8(first);
  const uint8x16_t v_last = vdupq_n_u8(last);
  while (pos + 16u <= limit) {
    const uint8x16_t c0 =
        vld1q_u8(reinterpret_cast<const uint8_t*>(base + pos));
    const uint8x16_t c1 =
        vld1q_u8(reinterpret_cast<const uint8_t*>(base + pos + nlen - 1u));
    const uint8x16_t eq =
        vandq_u8(vceqq_u8(c0, v_first), vceqq_u8(c1, v_last));
    if (vmaxvq_u8(eq) != 0u) {
      for (size_t k = 0; k < 16u; ++k) {
        const size_t idx = pos + k;
        if (static_cast<uint8_t>(base[idx]) == first &&
            static_cast<uint8_t>(base[idx + nlen - 1u]) == last &&
            (nlen == 2u ||
             std::memcmp(base + idx + 1u, needle.data() + 1u, nlen - 2u) == 0)) {
          return idx;
        }
      }
    }
    pos += 16u;
  }
#elif defined(__SSE2__)
  const __m128i v_first = _mm_set1_epi8(static_cast<char>(first));
  const __m128i v_last = _mm_set1_epi8(static_cast<char>(last));
  while (pos + 16u <= limit) {
    const __m128i c0 =
        _mm_loadu_si128(reinterpret_cast<const __m128i*>(base + pos));
    const __m128i c1 = _mm_loadu_si128(
        reinterpret_cast<const __m128i*>(base + pos + nlen - 1u));
    uint32_t mask = static_cast<uint32_t>(_mm_movemask_epi8(
        _mm_and_si128(_mm_cmpeq_epi8(c0, v_first), _mm_cmpeq_epi8(c1, v_last))));
    while (mask != 0u) {
      const unsigned bit = static_cast<unsigned>(__builtin_ctz(mask));
      const size_t idx = pos + bit;
      if (nlen == 2u ||
          std::memcmp(base + idx + 1u, needle.data() + 1u, nlen - 2u) == 0) {
        return idx;
      }
      mask &= mask - 1u;
    }
    pos += 16u;
  }
#endif

  const char* cur = base + pos;
  const char* const end_ptr = base + limit;
  while (cur < end_ptr) {
    const void* hit =
        std::memchr(cur, first, static_cast<size_t>(end_ptr - cur));
    if (hit == nullptr) return std::string_view::npos;
    const auto* p = static_cast<const char*>(hit);
    if (static_cast<uint8_t>(p[nlen - 1u]) == last &&
        (nlen == 2u ||
         std::memcmp(p + 1u, needle.data() + 1u, nlen - 2u) == 0)) {
      return static_cast<size_t>(p - base);
    }
    cur = p + 1u;
  }
  return std::string_view::npos;
}

inline size_t find_literal_ci(std::string_view hay,
                              std::string_view needle_lower,
                              size_t start) noexcept {
  const size_t nlen = needle_lower.size();
  if (nlen == 0u) return start <= hay.size() ? start : std::string_view::npos;
  if (start > hay.size() || hay.size() - start < nlen) {
    return std::string_view::npos;
  }

  const uint8_t first_lo = static_cast<uint8_t>(needle_lower[0]);
  const uint8_t last_lo = static_cast<uint8_t>(needle_lower[nlen - 1u]);
  const bool first_is_alpha = (first_lo >= 'a' && first_lo <= 'z');
  const uint8_t first_hi =
      first_is_alpha ? static_cast<uint8_t>(first_lo - 32u) : first_lo;

  const char* base = hay.data();
  size_t pos = start;
  const size_t limit = hay.size() - nlen + 1u;

#if defined(__aarch64__) || defined(__SSE2__)
  // An OR mask is safe only for ASCII letter targets. In particular, '[' must
  // never match '{', and bytes above 127 must compare exactly.
  const uint8_t fold_first = first_is_alpha ? 0x20 : 0;
  const uint8_t fold_last = last_lo >= 'a' && last_lo <= 'z' ? 0x20 : 0;
  while (pos + 16u <= limit) {
    const auto* ptr = reinterpret_cast<const uint8_t*>(base + pos);
#if defined(__aarch64__)
    const auto first = vorrq_u8(vld1q_u8(ptr), vdupq_n_u8(fold_first));
    const auto last = vorrq_u8(vld1q_u8(ptr + nlen - 1u), vdupq_n_u8(fold_last));
    const auto eq = vandq_u8(vceqq_u8(first, vdupq_n_u8(first_lo)),
                             vceqq_u8(last, vdupq_n_u8(last_lo)));
    // Narrow each pair of match bytes into two nibbles (little-endian ARM64).
    uint64_t mask = vget_lane_u64(vreinterpret_u64_u8(
        vshrn_n_u16(vreinterpretq_u16_u8(eq), 4)), 0);
    while (mask != 0u) {
      const unsigned bit = __builtin_ctzll(mask) / 4u;
      mask &= ~(uint64_t{15} << (4u * bit));
#else
    const auto first = _mm_or_si128(
        _mm_loadu_si128(reinterpret_cast<const __m128i*>(ptr)),
        _mm_set1_epi8(fold_first));
    const auto last = _mm_or_si128(
        _mm_loadu_si128(reinterpret_cast<const __m128i*>(ptr + nlen - 1u)),
        _mm_set1_epi8(fold_last));
    const auto eq = _mm_and_si128(
        _mm_cmpeq_epi8(first, _mm_set1_epi8(static_cast<char>(first_lo))),
        _mm_cmpeq_epi8(last, _mm_set1_epi8(static_cast<char>(last_lo))));
    unsigned mask = static_cast<unsigned>(_mm_movemask_epi8(eq));
    while (mask != 0u) {
      const unsigned bit = __builtin_ctz(mask);
      mask &= mask - 1u;
#endif
      const size_t idx = pos + bit;
      if (nlen <= 2u || ascii_eq_ci_ptr(base + idx + 1u,
                                       needle_lower.data() + 1u, nlen - 2u)) {
        return idx;
      }
    }
    pos += 16u;
  }
#endif

  while (pos < limit) {
    const uint8_t c = static_cast<uint8_t>(base[pos]);
    if (c == first_lo || c == first_hi) {
      if (nlen == 1u ||
          (ascii_lower(static_cast<uint8_t>(base[pos + nlen - 1u])) == last_lo &&
           (nlen == 2u ||
            ascii_eq_ci_ptr(base + pos + 1u, needle_lower.data() + 1u,
                            nlen - 2u)))) {
        return pos;
      }
    }
    ++pos;
  }
  return std::string_view::npos;
}

inline uint32_t count_newlines(const char* data, size_t len) noexcept {
  uint32_t count = 0;
  size_t pos = 0;
#if defined(__aarch64__)
  const uint8x16_t v_nl = vdupq_n_u8(static_cast<uint8_t>('\n'));
  while (pos + 64u <= len) {
    uint8x16_t acc = vdupq_n_u8(0);
    const size_t batch_end = std::min(len - (len & 63u), pos + 64u * 60u);
    while (pos < batch_end) {
      const uint8x16_t c0 =
          vceqq_u8(vld1q_u8(reinterpret_cast<const uint8_t*>(data + pos)), v_nl);
      const uint8x16_t c1 = vceqq_u8(
          vld1q_u8(reinterpret_cast<const uint8_t*>(data + pos + 16u)), v_nl);
      const uint8x16_t c2 = vceqq_u8(
          vld1q_u8(reinterpret_cast<const uint8_t*>(data + pos + 32u)), v_nl);
      const uint8x16_t c3 = vceqq_u8(
          vld1q_u8(reinterpret_cast<const uint8_t*>(data + pos + 48u)), v_nl);
      acc = vsubq_u8(acc, c0);
      acc = vsubq_u8(acc, c1);
      acc = vsubq_u8(acc, c2);
      acc = vsubq_u8(acc, c3);
      pos += 64u;
    }
    count += static_cast<uint32_t>(vaddlvq_u8(acc));
  }
  while (pos + 16u <= len) {
    const uint8x16_t c =
        vceqq_u8(vld1q_u8(reinterpret_cast<const uint8_t*>(data + pos)), v_nl);
    count += static_cast<uint32_t>(vaddlvq_u8(vsubq_u8(vdupq_n_u8(0), c)));
    pos += 16u;
  }
#elif defined(__SSE2__)
  const __m128i v_nl = _mm_set1_epi8('\n');
  while (pos + 16u <= len) {
    const __m128i chunk =
        _mm_loadu_si128(reinterpret_cast<const __m128i*>(data + pos));
    const uint32_t mask =
        static_cast<uint32_t>(_mm_movemask_epi8(_mm_cmpeq_epi8(chunk, v_nl)));
    count += static_cast<uint32_t>(__builtin_popcount(mask));
    pos += 16u;
  }
#endif
  while (pos < len) {
    if (data[pos++] == '\n') ++count;
  }
  return count;
}

inline bool contains_literal(std::string_view hay,
                             std::string_view needle,
                             std::string_view needle_lower,
                             bool case_sensitive) noexcept {
  const size_t hit = case_sensitive
                         ? find_literal_cs(hay, needle, 0u)
                         : find_literal_ci(hay, needle_lower, 0u);
  return hit != std::string_view::npos;
}

bool has_unescaped_ascii_upper(std::string_view pattern) noexcept {
  bool in_class = false;
  for (size_t i = 0; i < pattern.size(); ++i) {
    const char c = pattern[i];
    if (c == '\\' && i + 1u < pattern.size()) {
      const char next = pattern[i + 1u];
      if (next == 'Q') {
        // Everything until \E is literal.
        i += 2u;
        while (i < pattern.size()) {
          if (pattern[i] == '\\' && i + 1u < pattern.size() &&
              pattern[i + 1u] == 'E') {
            ++i;
            break;
          }
          if (pattern[i] >= 'A' && pattern[i] <= 'Z') return true;
          ++i;
        }
        continue;
      }
      // Escape directives like \S, \D, \W, \B, \A, \Z, \P are regex classes,
      // not literal uppercase letters.
      ++i;
      continue;
    }
    if (!in_class && c == '[') {
      in_class = true;
      if (i + 1u < pattern.size() && pattern[i + 1u] == '^') ++i;
      if (i + 1u < pattern.size() && pattern[i + 1u] == ']') ++i;
      continue;
    }
    if (in_class && c == ']') {
      in_class = false;
      continue;
    }
    if (c >= 'A' && c <= 'Z') return true;
  }
  return false;
}

bool branch_has_regex_anchor(std::string_view s) noexcept {
  if (s.empty()) return false;
  if (s.front() == '^' || s.back() == '$') return true;
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] == '\\' && i + 1u < s.size()) {
      ++i;
      continue;
    }
    if (s[i] == '^' || s[i] == '$') return true;
  }
  return false;
}

// ============================================================================
// Sound Recursive-Descent RE2 Regex Literal & Trigram Analyzer
// ============================================================================
//
// Builds a bounded DNF of required literal runs from any valid RE2 regex:
// - `Concat` preserves BOTH prefix/suffix literals across wildcards
//   (e.g. `net_[a-z]+_create\(` -> required literals `["net_", "_create("]`,
//   intersecting ALL 8 trigrams AND checking both anchors before RE2!).
// - `Alt` distributes across surrounding literals
//   (e.g. `alloc_pool_(get|put|reserve)` -> 3 exact branches `alloc_pool_get`,
//   `alloc_pool_put`, `alloc_pool_reserve` + common anchor `alloc_pool_`).
// - Always 100% sound (zero false negatives).
// ============================================================================

struct ReBranchState {
  // True iff this branch matches zero gaps between `prefix` and `suffix`
  // (i.e. `prefix == suffix` and a following branch's `prefix` concatenates
  // directly onto `suffix`).
  bool contiguous = true;
  // True iff this branch matches ONLY the exact literal string `prefix` with
  // no regex anchors, wildcards, or inline flags.
  bool pure_literal = true;
  std::string prefix;
  std::string suffix;
  std::vector<std::string> literals;
};

struct ReExprState {
  std::vector<ReBranchState> branches;
};

void add_literal_unique(std::vector<std::string>& lits, std::string_view s) {
  if (s.empty()) return;
  for (const auto& existing : lits) {
    if (existing.find(s) != std::string::npos) return;
  }
  std::string owned(s);
  lits.erase(std::remove_if(lits.begin(), lits.end(),
                            [&](const std::string& e) {
                              return owned.find(e) != std::string::npos;
                            }),
             lits.end());
  lits.push_back(std::move(owned));
}

ReExprState make_any_state() {
  ReBranchState b;
  b.contiguous = false;
  b.pure_literal = false;
  return ReExprState{{std::move(b)}};
}

ReExprState make_empty_state(bool pure_literal) {
  ReBranchState b;
  b.contiguous = true;
  b.pure_literal = pure_literal;
  return ReExprState{{std::move(b)}};
}

ReExprState make_literal_state(std::string lit) {
  ReBranchState b;
  b.contiguous = true;
  b.pure_literal = true;
  b.prefix = lit;
  b.suffix = lit;
  if (!lit.empty()) b.literals.push_back(std::move(lit));
  return ReExprState{{std::move(b)}};
}

ReBranchState concat_branch(const ReBranchState& a, const ReBranchState& b) {
  ReBranchState out;
  out.contiguous = a.contiguous && b.contiguous;
  out.pure_literal = a.pure_literal && b.pure_literal;
  out.prefix = a.contiguous ? (a.prefix + b.prefix) : a.prefix;
  out.suffix = b.contiguous ? (a.suffix + b.suffix) : b.suffix;

  const std::string joined = a.suffix + b.prefix;
  for (const auto& l : a.literals) add_literal_unique(out.literals, l);
  for (const auto& l : b.literals) add_literal_unique(out.literals, l);
  add_literal_unique(out.literals, joined);
  add_literal_unique(out.literals, out.prefix);
  add_literal_unique(out.literals, out.suffix);
  return out;
}

ReExprState concat_expr(const ReExprState& a, const ReExprState& b) {
  if (a.branches.empty() || b.branches.empty()) return make_any_state();
  const size_t prod = a.branches.size() * b.branches.size();
  if (prod <= kMaxRegexBranches) {
    ReExprState out;
    out.branches.reserve(prod);
    for (const auto& ab : a.branches) {
      for (const auto& bb : b.branches) {
        out.branches.push_back(concat_branch(ab, bb));
      }
    }
    return out;
  }
  // Too many combinations: collapse the larger side to `any` while preserving
  // the smaller side's required literals (100% sound).
  if (a.branches.size() >= b.branches.size()) {
    return concat_expr(make_any_state(), b);
  }
  return concat_expr(a, make_any_state());
}

ReExprState alt_expr(ReExprState a, ReExprState b) {
  if (a.branches.size() + b.branches.size() > kMaxRegexBranches) {
    return make_any_state();
  }
  a.branches.insert(a.branches.end(),
                    std::make_move_iterator(b.branches.begin()),
                    std::make_move_iterator(b.branches.end()));
  return a;
}

ReExprState repeat_at_least_once(const ReExprState& e) {
  ReExprState out;
  out.branches.reserve(e.branches.size());
  for (const auto& br : e.branches) {
    ReBranchState nb = br;
    nb.contiguous = false;
    nb.pure_literal = false;
    out.branches.push_back(std::move(nb));
  }
  return out;
}

class RegexAnalyzerParser {
 public:
  explicit RegexAnalyzerParser(std::string_view p) : p_(p) {}

  ReExprState parse() { return parse_alt(); }
  bool has_inline_flags() const noexcept { return has_inline_flags_; }

 private:
  bool eof() const noexcept { return pos_ >= p_.size(); }
  char peek() const noexcept { return p_[pos_]; }

  ReExprState parse_alt() {
    ReExprState lhs = parse_concat();
    while (!eof() && peek() == '|') {
      ++pos_;
      ReExprState rhs = parse_concat();
      lhs = alt_expr(std::move(lhs), std::move(rhs));
    }
    return lhs;
  }

  ReExprState parse_concat() {
    ReExprState acc = make_empty_state(/*pure_literal=*/true);
    while (!eof() && peek() != '|' && peek() != ')') {
      ReExprState atom = parse_quantified();
      acc = concat_expr(acc, atom);
    }
    return acc;
  }

  ReExprState parse_quantified() {
    ReExprState atom = parse_atom();
    while (!eof()) {
      const char c = peek();
      if (c == '*' || c == '?') {
        ++pos_;
        if (!eof() && peek() == '?') ++pos_;
        atom = make_any_state();
      } else if (c == '+') {
        ++pos_;
        if (!eof() && peek() == '?') ++pos_;
        atom = repeat_at_least_once(atom);
      } else if (c == '{') {
        size_t j = pos_ + 1u;
        if (j < p_.size() && p_[j] >= '0' && p_[j] <= '9') {
          uint64_t min_rep = 0;
          while (j < p_.size() && p_[j] >= '0' && p_[j] <= '9') {
            min_rep = min_rep * 10ULL + static_cast<uint64_t>(p_[j] - '0');
            ++j;
          }
          bool has_comma = false;
          bool has_max = false;
          uint64_t max_rep = min_rep;
          if (j < p_.size() && p_[j] == ',') {
            has_comma = true;
            ++j;
            if (j < p_.size() && p_[j] >= '0' && p_[j] <= '9') {
              has_max = true;
              max_rep = 0;
              while (j < p_.size() && p_[j] >= '0' && p_[j] <= '9') {
                max_rep = max_rep * 10ULL + static_cast<uint64_t>(p_[j] - '0');
                ++j;
              }
            }
          }
          if (j < p_.size() && p_[j] == '}') {
            pos_ = j + 1u;
            if (!eof() && peek() == '?') ++pos_;
            if (min_rep == 0ULL) {
              atom = make_any_state();
            } else if (!has_comma && min_rep == 1ULL) {
              // `{1}` leaves atom unchanged.
            } else if (!has_comma && min_rep <= 8ULL) {
              ReExprState rep = atom;
              for (uint64_t r = 1; r < min_rep; ++r) {
                rep = concat_expr(rep, atom);
              }
              atom = std::move(rep);
            } else if (has_max && max_rep == min_rep && min_rep <= 8ULL) {
              ReExprState rep = atom;
              for (uint64_t r = 1; r < min_rep; ++r) {
                rep = concat_expr(rep, atom);
              }
              atom = std::move(rep);
            } else {
              atom = repeat_at_least_once(atom);
            }
            continue;
          }
        }
        break;
      } else {
        break;
      }
    }
    return atom;
  }

  ReExprState parse_atom() {
    const char c = peek();
    if (c == '(') {
      ++pos_;
      if (!eof() && peek() == '?') {
        ++pos_;
        if (!eof() && peek() == ':') {
          // Pure non-capturing group `(?:...)`
          ++pos_;
        } else if (!eof() && peek() == 'P') {
          // Named capture `(?P<name>...)`
          ++pos_;
          if (!eof() && peek() == '<') {
            const size_t gt = p_.find('>', pos_ + 1u);
            if (gt != std::string_view::npos) pos_ = gt + 1u;
          }
        } else {
          // Inline flags `(?i)` or `(?i:...)` or `(?-i:...)`
          has_inline_flags_ = true;
          while (!eof() && peek() != ':' && peek() != ')') {
            ++pos_;
          }
          if (!eof() && peek() == ')') {
            ++pos_;
            return make_empty_state(/*pure_literal=*/false);
          }
          if (!eof() && peek() == ':') {
            ++pos_;
          }
        }
      }
      ReExprState inner = parse_alt();
      if (!eof() && peek() == ')') ++pos_;
      if (has_inline_flags_) {
        for (auto& br : inner.branches) br.pure_literal = false;
      }
      return inner;
    }

    if (c == '[') {
      ++pos_;
      if (!eof() && peek() == '^') ++pos_;
      if (!eof() && peek() == ']') ++pos_;
      while (!eof()) {
        if (p_[pos_] == '\\' && pos_ + 1u < p_.size()) {
          pos_ += 2u;
        } else if (p_[pos_] == ']') {
          ++pos_;
          break;
        } else {
          ++pos_;
        }
      }
      return make_any_state();
    }

    if (c == '.') {
      ++pos_;
      return make_any_state();
    }

    if (c == '^' || c == '$') {
      ++pos_;
      return make_empty_state(/*pure_literal=*/false);
    }

    if (c == '\\') {
      ++pos_;
      if (eof()) return make_any_state();
      const char next = p_[pos_++];
      if (next == 'Q') {
        const size_t end_q = p_.find("\\E", pos_);
        const std::string_view lit =
            (end_q == std::string_view::npos)
                ? p_.substr(pos_)
                : p_.substr(pos_, end_q - pos_);
        pos_ = (end_q == std::string_view::npos) ? p_.size() : (end_q + 2u);
        if (lit.find('\n') != std::string_view::npos) {
          return make_any_state();
        }
        return make_literal_state(std::string(lit));
      }
      if (next == 't') return make_literal_state(std::string(1, '\t'));
      if (next == 'b' || next == 'B' || next == 'A' || next == 'z' ||
          next == 'Z') {
        return make_empty_state(/*pure_literal=*/false);
      }
      if ((next >= 'a' && next <= 'z') || (next >= 'A' && next <= 'Z') ||
          (next >= '0' && next <= '9')) {
        // Character class / hex / unicode / newline escape.
        if (next == 'x') {
          if (!eof() && peek() == '{') {
            const size_t cl = p_.find('}', pos_);
            if (cl != std::string_view::npos) pos_ = cl + 1u;
          } else {
            if (pos_ + 2u <= p_.size()) pos_ += 2u;
          }
        } else if (next == 'p' || next == 'P') {
          if (!eof() && peek() == '{') {
            const size_t cl = p_.find('}', pos_);
            if (cl != std::string_view::npos) pos_ = cl + 1u;
          } else if (!eof()) {
            ++pos_;
          }
        }
        return make_any_state();
      }
      // Punctuation escape (\., \(, \), \_, \\, etc.) -> exact literal char!
      return make_literal_state(std::string(1, next));
    }

    if (c == '\n') {
      ++pos_;
      return make_any_state();
    }

    ++pos_;
    return make_literal_state(std::string(1, c));
  }

  std::string_view p_;
  size_t pos_ = 0;
  bool has_inline_flags_ = false;
};

// Finds the longest literal (length >= 3) appearing in every branch's required
// literals (prefix/substring check, case-folded when needed).
std::string find_common_anchor(const std::vector<RegexLiteralBranch>& branches,
                               bool case_fold) {
  if (branches.empty()) return {};
  if (branches.size() == 1u) {
    return branches[0].required_literals.empty()
               ? std::string{}
               : branches[0].required_literals[0];
  }

  // Check longest common prefix across first required literal of all branches,
  // plus any literal in branch 0 that appears in every other branch.
  std::string best;
  const auto& b0 = branches[0].required_literals;
  for (const std::string& lit : b0) {
    if (lit.size() <= best.size() || lit.size() < 3u) continue;
    const std::string lit_lo = case_fold ? to_ascii_lower_str(lit) : std::string{};
    bool in_all = true;
    for (size_t i = 1; i < branches.size(); ++i) {
      bool found_in_br = false;
      for (const std::string& ol : branches[i].required_literals) {
        if (contains_literal(ol, lit, lit_lo, !case_fold)) {
          found_in_br = true;
          break;
        }
      }
      if (!found_in_br) {
        in_all = false;
        break;
      }
    }
    if (in_all) best = lit;
  }

  // Also check longest common prefix across all branches' longest literal
  // (catches `sds(new|free|dup)` -> `"sds"`, `alloc_pool_(get|put|reserve)` -> `"alloc_pool_"`!).
  if (!b0.empty()) {
    bool all_have_lit = true;
    for (const auto& br : branches) {
      if (br.required_literals.empty()) {
        all_have_lit = false;
        break;
      }
    }
    if (all_have_lit) {
      // Try every literal of branch 0 against best prefix match in each other branch.
      for (const std::string& base_lit : b0) {
        size_t lcp = base_lit.size();
        for (size_t i = 1; i < branches.size() && lcp >= 3u; ++i) {
          size_t max_br_lcp = 0;
          for (const std::string& ol : branches[i].required_literals) {
            const size_t lim = std::min(lcp, ol.size());
            size_t k = 0;
            while (k < lim) {
              const char c1 = case_fold ? to_lower_char(base_lit[k]) : base_lit[k];
              const char c2 = case_fold ? to_lower_char(ol[k]) : ol[k];
              if (c1 != c2) break;
              ++k;
            }
            if (k > max_br_lcp) max_br_lcp = k;
          }
          lcp = std::min(lcp, max_br_lcp);
        }
        if (lcp >= 3u && lcp > best.size()) {
          best = base_lit.substr(0u, lcp);
        }
      }
    }
  }

  return best;
}

}  // namespace

RegexAnalysis analyze_regex_for_prefilter(std::string_view pattern) {
  RegexAnalysis out;
  if (pattern.empty()) return out;

  RegexAnalyzerParser parser(pattern);
  ReExprState state = parser.parse();
  out.has_inline_flags = parser.has_inline_flags();

  if (state.branches.size() == 1u && state.branches[0].pure_literal &&
      !out.has_inline_flags && !state.branches[0].prefix.empty()) {
    out.exact_literal = state.branches[0].prefix;
  }

  bool all_branches_have_trigrams = !state.branches.empty();
  std::vector<RegexLiteralBranch> raw_branches;
  raw_branches.reserve(state.branches.size());

  for (auto& br : state.branches) {
    RegexLiteralBranch rlb;
    rlb.is_exact = br.pure_literal && !out.has_inline_flags;

    // Keep literals of length >= 1, sorted longest first, deduplicated.
    for (const auto& l : br.literals) {
      if (!l.empty()) add_literal_unique(rlb.required_literals, l);
    }
    std::sort(rlb.required_literals.begin(), rlb.required_literals.end(),
              [](const std::string& a, const std::string& b) {
                if (a.size() != b.size()) return a.size() > b.size();
                return a < b;
              });

    for (const std::string& lit : rlb.required_literals) {
      if (lit.size() >= 3u) {
        std::vector<uint32_t> trigs;
        extract_unique_trigrams(lit, trigs);
        rlb.trigrams.insert(rlb.trigrams.end(), trigs.begin(), trigs.end());
      }
    }
    std::sort(rlb.trigrams.begin(), rlb.trigrams.end());
    rlb.trigrams.erase(std::unique(rlb.trigrams.begin(), rlb.trigrams.end()),
                       rlb.trigrams.end());

    if (rlb.trigrams.empty()) {
      all_branches_have_trigrams = false;
    }
    raw_branches.push_back(std::move(rlb));
  }

  out.common_anchor = find_common_anchor(raw_branches, out.has_inline_flags);
  if (all_branches_have_trigrams) {
    out.branches = std::move(raw_branches);
  }
  return out;
}

// ============================================================================
// Search Query Lexer & Recursive-Descent Parser
// ============================================================================

namespace {

enum class TokenKind : uint8_t {
  End,
  LParen,
  RParen,
  Dash,
  Or,
  Term,
};

struct Token {
  TokenKind kind = TokenKind::End;
  std::string prefix;  // Empty if bare term; otherwise lowercased known prefix
  std::string value;   // Unescaped value
  bool was_quoted = false;
};

bool is_known_prefix(std::string_view p) noexcept {
  return p == "regex" || p == "content" || p == "file" || p == "f" ||
         p == "repo" || p == "branch" || p == "sym" || p == "case" ||
         p == "lang";
}

bool is_ws(char c) noexcept {
  return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

std::string read_quoted_string(std::string_view input, size_t& pos) {
  // Caller guarantees input[pos] == '"'.
  ++pos;
  std::string out;
  while (pos < input.size()) {
    const char c = input[pos++];
    if (c == '"') {
      return out;
    }
    if (c == '\\') {
      if (pos >= input.size()) {
        throw QueryParseError("unterminated escape inside quoted string");
      }
      const char next = input[pos++];
      if (next == '"' || next == '\\') {
        out.push_back(next);
      } else {
        // Preserve regex escapes like `\.`, `\(`, `\d` inside quoted strings.
        out.push_back('\\');
        out.push_back(next);
      }
      continue;
    }
    out.push_back(c);
  }
  throw QueryParseError("unterminated quoted string");
}

// Reads an unquoted term or prefix value, keeping balanced regex parens
// `( ... )` and escaped `\(` / `\)` / `[...]` intact, while stopping before an
// unmatched `)` that closes an enclosing query group!
std::string read_unquoted_value(std::string_view input, size_t& pos) {
  std::string out;
  int regex_paren_depth = 0;
  bool in_char_class = false;

  while (pos < input.size()) {
    const char c = input[pos];
    if (!in_char_class && is_ws(c)) break;

    if (c == '\\' && pos + 1u < input.size()) {
      out.push_back(c);
      out.push_back(input[pos + 1u]);
      pos += 2u;
      continue;
    }

    if (in_char_class) {
      out.push_back(c);
      ++pos;
      if (c == ']') in_char_class = false;
      continue;
    }

    if (c == '[') {
      in_char_class = true;
      out.push_back(c);
      ++pos;
      if (pos < input.size() && input[pos] == '^') {
        out.push_back(input[pos++]);
      }
      if (pos < input.size() && input[pos] == ']') {
        out.push_back(input[pos++]);
      }
      continue;
    }

    if (c == '(') {
      ++regex_paren_depth;
      out.push_back(c);
      ++pos;
      continue;
    }

    if (c == ')') {
      if (regex_paren_depth > 0) {
        --regex_paren_depth;
        out.push_back(c);
        ++pos;
        continue;
      }
      // Unmatched `)` closes the enclosing query group -> stop token!
      break;
    }

    if (c == '"') {
      throw QueryParseError("unexpected quote inside unquoted token");
    }

    out.push_back(c);
    ++pos;
  }
  return out;
}

std::vector<Token> tokenize_query(std::string_view input) {
  std::vector<Token> tokens;
  size_t pos = 0;
  const size_t n = input.size();

  while (pos < n) {
    while (pos < n && is_ws(input[pos])) ++pos;
    if (pos >= n) break;

    const char c = input[pos];
    if (c == '(') {
      tokens.push_back(Token{TokenKind::LParen, {}, {}, false});
      ++pos;
      continue;
    }
    if (c == ')') {
      tokens.push_back(Token{TokenKind::RParen, {}, {}, false});
      ++pos;
      continue;
    }
    if (c == '-') {
      tokens.push_back(Token{TokenKind::Dash, {}, {}, false});
      ++pos;
      if (pos >= n || is_ws(input[pos]) || input[pos] == ')') {
        throw QueryParseError("dangling '-' negation without target term");
      }
      continue;
    }
    if (c == '"') {
      Token tok;
      tok.kind = TokenKind::Term;
      tok.value = read_quoted_string(input, pos);
      tok.was_quoted = true;
      if (tok.value.empty()) {
        throw QueryParseError("empty quoted term");
      }
      tokens.push_back(std::move(tok));
      continue;
    }

    // Check if token starts with a known `prefix:`.
    size_t colon = pos;
    while (colon < n && ((input[colon] >= 'a' && input[colon] <= 'z') ||
                         (input[colon] >= 'A' && input[colon] <= 'Z'))) {
      ++colon;
    }
    if (colon > pos && colon < n && input[colon] == ':') {
      const std::string pfx = to_ascii_lower_str(input.substr(pos, colon - pos));
      if (is_known_prefix(pfx)) {
        pos = colon + 1u;
        Token tok;
        tok.kind = TokenKind::Term;
        tok.prefix = pfx;
        if (pos >= n || is_ws(input[pos]) || input[pos] == ')') {
          throw QueryParseError("empty value after prefix '" + pfx + ":'");
        }
        if (input[pos] == '"') {
          tok.value = read_quoted_string(input, pos);
          tok.was_quoted = true;
          if (tok.value.empty()) {
            throw QueryParseError("empty quoted value after prefix '" + pfx +
                                  ":'");
          }
        } else {
          tok.value = read_unquoted_value(input, pos);
          if (tok.value.empty()) {
            throw QueryParseError("empty value after prefix '" + pfx + ":'");
          }
        }
        tokens.push_back(std::move(tok));
        continue;
      }
    }

    // Bare unquoted term (may contain `:` like `std::vector`, or regex parens).
    std::string val = read_unquoted_value(input, pos);
    if (val.empty()) {
      throw QueryParseError("unexpected character in query");
    }
    if (eq_ci_ascii(val, "or")) {
      tokens.push_back(Token{TokenKind::Or, {}, {}, false});
    } else {
      Token tok;
      tok.kind = TokenKind::Term;
      tok.value = std::move(val);
      tok.was_quoted = false;
      tokens.push_back(std::move(tok));
    }
  }

  tokens.push_back(Token{TokenKind::End, {}, {}, false});
  return tokens;
}

// Temporary AST node during parsing so `case:` modifiers can scope over their
// enclosing `And` block before finalizing concrete `QueryNode`s.
struct RawNode {
  enum class Kind : uint8_t {
    And,
    Or,
    Not,
    CaseDirective,
    Leaf,
  };
  Kind kind = Kind::Leaf;
  QueryNodeKind leaf_kind = QueryNodeKind::Bare;
  std::string pattern;
  CaseMode case_directive = CaseMode::Auto;
  std::vector<RawNode> children;
};

class QueryParser {
 public:
  explicit QueryParser(std::vector<Token> tokens) : tokens_(std::move(tokens)) {}

  RawNode parse() {
    if (peek().kind == TokenKind::End) {
      throw QueryParseError("empty query");
    }
    RawNode root = parse_or();
    if (peek().kind != TokenKind::End) {
      if (peek().kind == TokenKind::RParen) {
        throw QueryParseError("unmatched closing parenthesis ')'");
      }
      throw QueryParseError("unexpected trailing token in query");
    }
    return root;
  }

 private:
  const Token& peek() const noexcept { return tokens_[pos_]; }
  const Token& advance() noexcept { return tokens_[pos_++]; }

  RawNode parse_or() {
    RawNode lhs = parse_and();
    std::vector<RawNode> branches;
    branches.push_back(std::move(lhs));

    while (peek().kind == TokenKind::Or) {
      advance();
      if (peek().kind == TokenKind::End || peek().kind == TokenKind::RParen ||
          peek().kind == TokenKind::Or) {
        throw QueryParseError("expected expression after 'or'");
      }
      branches.push_back(parse_and());
    }

    if (branches.size() == 1u) return std::move(branches[0]);
    RawNode node;
    node.kind = RawNode::Kind::Or;
    node.children = std::move(branches);
    return node;
  }

  RawNode parse_and() {
    std::vector<RawNode> terms;
    while (peek().kind != TokenKind::End && peek().kind != TokenKind::RParen &&
           peek().kind != TokenKind::Or) {
      terms.push_back(parse_unary());
    }
    if (terms.empty()) {
      throw QueryParseError("expected search term");
    }
    if (terms.size() == 1u) return std::move(terms[0]);
    RawNode node;
    node.kind = RawNode::Kind::And;
    node.children = std::move(terms);
    return node;
  }

  RawNode parse_unary() {
    if (peek().kind == TokenKind::Dash) {
      advance();
      RawNode child = parse_primary();
      if (child.kind == RawNode::Kind::CaseDirective) {
        throw QueryParseError("cannot negate 'case:' modifier");
      }
      RawNode node;
      node.kind = RawNode::Kind::Not;
      node.children.push_back(std::move(child));
      return node;
    }
    return parse_primary();
  }

  RawNode parse_primary() {
    if (peek().kind == TokenKind::LParen) {
      advance();
      if (peek().kind == TokenKind::RParen) {
        throw QueryParseError("empty parentheses '()' in query");
      }
      RawNode inner = parse_or();
      if (peek().kind != TokenKind::RParen) {
        throw QueryParseError("unmatched opening parenthesis '('");
      }
      advance();
      return inner;
    }
    if (peek().kind == TokenKind::Or) {
      throw QueryParseError("unexpected 'or' without left-hand expression");
    }
    if (peek().kind != TokenKind::Term) {
      throw QueryParseError("unexpected token in query");
    }

    const Token tok = advance();
    if (tok.prefix == "case") {
      RawNode node;
      node.kind = RawNode::Kind::CaseDirective;
      if (eq_ci_ascii(tok.value, "yes")) {
        node.case_directive = CaseMode::Yes;
      } else if (eq_ci_ascii(tok.value, "no")) {
        node.case_directive = CaseMode::No;
      } else if (eq_ci_ascii(tok.value, "auto")) {
        node.case_directive = CaseMode::Auto;
      } else {
        throw QueryParseError("invalid case mode 'case:" + tok.value +
                              "' (expected yes, no, or auto)");
      }
      return node;
    }

    RawNode leaf;
    leaf.kind = RawNode::Kind::Leaf;
    leaf.pattern = tok.value;

    if (tok.prefix.empty()) {
      leaf.leaf_kind = QueryNodeKind::Bare;
    } else if (tok.prefix == "regex") {
      leaf.leaf_kind = QueryNodeKind::Regex;
    } else if (tok.prefix == "content") {
      leaf.leaf_kind = QueryNodeKind::Content;
    } else if (tok.prefix == "file" || tok.prefix == "f") {
      leaf.leaf_kind = QueryNodeKind::File;
    } else if (tok.prefix == "repo") {
      leaf.leaf_kind = QueryNodeKind::Repo;
    } else if (tok.prefix == "branch") {
      leaf.leaf_kind = QueryNodeKind::Branch;
    } else if (tok.prefix == "sym") {
      leaf.leaf_kind = QueryNodeKind::Sym;
    } else if (tok.prefix == "lang") {
      leaf.leaf_kind = QueryNodeKind::Lang;
    } else {
      throw QueryParseError("unknown query prefix '" + tok.prefix + ":'");
    }
    return leaf;
  }

  std::vector<Token> tokens_;
  size_t pos_ = 0;
};

void validate_re2(std::string_view pattern,
                  bool case_sensitive,
                  const char* label) {
  re2::RE2::Options opts;
  opts.set_log_errors(false);
  opts.set_case_sensitive(case_sensitive);
  re2::RE2 re(re2::StringPiece(pattern.data(), pattern.size()), opts);
  if (!re.ok()) {
    throw QueryParseError(std::string("invalid RE2 regex in ") + label + " '" +
                          std::string(pattern) + "': " + re.error());
  }
}

bool resolve_case_sensitivity(CaseMode mode, std::string_view pattern) noexcept {
  switch (mode) {
    case CaseMode::Yes:
      return true;
    case CaseMode::No:
      return false;
    case CaseMode::Auto:
      return has_unescaped_ascii_upper(pattern);
  }
  return true;
}

std::optional<QueryNode> finalize_raw_node(const RawNode& raw,
                                           CaseMode inherited_case) {
  switch (raw.kind) {
    case RawNode::Kind::CaseDirective:
      return std::nullopt;

    case RawNode::Kind::And: {
      CaseMode scope_case = inherited_case;
      for (const auto& ch : raw.children) {
        if (ch.kind == RawNode::Kind::CaseDirective) {
          scope_case = ch.case_directive;
        }
      }
      std::vector<QueryNode> out_children;
      out_children.reserve(raw.children.size());
      for (const auto& ch : raw.children) {
        if (ch.kind == RawNode::Kind::CaseDirective) continue;
        auto finalized = finalize_raw_node(ch, scope_case);
        if (!finalized.has_value()) continue;
        if (finalized->kind == QueryNodeKind::And) {
          for (auto& grand : finalized->children) {
            out_children.push_back(std::move(grand));
          }
        } else {
          out_children.push_back(std::move(*finalized));
        }
      }
      if (out_children.empty()) return std::nullopt;
      if (out_children.size() == 1u) return std::move(out_children[0]);
      QueryNode node;
      node.kind = QueryNodeKind::And;
      node.children = std::move(out_children);
      return node;
    }

    case RawNode::Kind::Or: {
      std::vector<QueryNode> out_children;
      out_children.reserve(raw.children.size());
      for (const auto& ch : raw.children) {
        auto finalized = finalize_raw_node(ch, inherited_case);
        if (!finalized.has_value()) {
          throw QueryParseError("'or' branch contains no search terms");
        }
        if (finalized->kind == QueryNodeKind::Or) {
          for (auto& grand : finalized->children) {
            out_children.push_back(std::move(grand));
          }
        } else {
          out_children.push_back(std::move(*finalized));
        }
      }
      if (out_children.empty()) return std::nullopt;
      if (out_children.size() == 1u) return std::move(out_children[0]);
      QueryNode node;
      node.kind = QueryNodeKind::Or;
      node.children = std::move(out_children);
      return node;
    }

    case RawNode::Kind::Not: {
      auto inner = finalize_raw_node(raw.children[0], inherited_case);
      if (!inner.has_value()) {
        throw QueryParseError("negated expression contains no search terms");
      }
      QueryNode node;
      node.kind = QueryNodeKind::Not;
      node.children.push_back(std::move(*inner));
      return node;
    }

    case RawNode::Kind::Leaf: {
      QueryNode node;
      node.kind = raw.leaf_kind;
      node.pattern = raw.pattern;

      switch (node.kind) {
        case QueryNodeKind::Bare:
        case QueryNodeKind::Regex:
        case QueryNodeKind::Content:
        case QueryNodeKind::Sym: {
          node.case_mode = inherited_case;
          node.case_sensitive =
              resolve_case_sensitivity(inherited_case, node.pattern);
          const char* lbl = (node.kind == QueryNodeKind::Bare)
                                ? "bare term"
                                : (node.kind == QueryNodeKind::Sym
                                       ? "sym:"
                                       : (node.kind == QueryNodeKind::Regex
                                              ? "regex:"
                                              : "content:"));
          validate_re2(node.pattern, node.case_sensitive, lbl);
          break;
        }
        case QueryNodeKind::File:
          node.case_sensitive = true;
          validate_re2(node.pattern, /*case_sensitive=*/true, "file:");
          break;
        case QueryNodeKind::Repo:
          node.case_sensitive = true;
          validate_re2(node.pattern, /*case_sensitive=*/true, "repo:");
          break;
        case QueryNodeKind::Branch:
          node.branch_is_regex = branch_has_regex_anchor(node.pattern);
          node.case_sensitive = true;
          if (node.branch_is_regex) {
            validate_re2(node.pattern, /*case_sensitive=*/true, "branch:");
          }
          break;
        case QueryNodeKind::Lang: {
          auto canon = canonicalize_language(node.pattern);
          if (canon.has_value()) {
            node.pattern = std::string(*canon);
          } else {
            // Preserve lowercased unknown language so it simply matches 0 files
            // rather than falsely matching everything.
            node.pattern = to_ascii_lower_str(node.pattern);
          }
          break;
        }
        default:
          break;
      }
      return node;
    }
  }
  return std::nullopt;
}

void write_debug_node(const QueryNode& n, std::ostringstream& os) {
  switch (n.kind) {
    case QueryNodeKind::And:
      os << "And(";
      for (size_t i = 0; i < n.children.size(); ++i) {
        if (i > 0) os << ", ";
        write_debug_node(n.children[i], os);
      }
      os << ")";
      break;
    case QueryNodeKind::Or:
      os << "Or(";
      for (size_t i = 0; i < n.children.size(); ++i) {
        if (i > 0) os << ", ";
        write_debug_node(n.children[i], os);
      }
      os << ")";
      break;
    case QueryNodeKind::Not:
      os << "Not(";
      if (!n.children.empty()) write_debug_node(n.children[0], os);
      os << ")";
      break;
    case QueryNodeKind::Bare:
      os << "Bare(" << n.pattern << (n.case_sensitive ? ",cs" : ",ci") << ")";
      break;
    case QueryNodeKind::Regex:
      os << "Regex(" << n.pattern << (n.case_sensitive ? ",cs" : ",ci") << ")";
      break;
    case QueryNodeKind::Content:
      os << "Content(" << n.pattern << (n.case_sensitive ? ",cs" : ",ci") << ")";
      break;
    case QueryNodeKind::File:
      os << "File(" << n.pattern << ")";
      break;
    case QueryNodeKind::Repo:
      os << "Repo(" << n.pattern << ")";
      break;
    case QueryNodeKind::Branch:
      os << "Branch(" << n.pattern << (n.branch_is_regex ? ",re" : ",sub") << ")";
      break;
    case QueryNodeKind::Sym:
      os << "Sym(" << n.pattern << (n.case_sensitive ? ",cs" : ",ci") << ")";
      break;
    case QueryNodeKind::Lang:
      os << "Lang(" << n.pattern << ")";
      break;
    case QueryNodeKind::Const:
      os << (n.const_value ? "True" : "False");
      break;
  }
}

}  // namespace

std::string ParsedQuery::debug_string() const {
  std::ostringstream os;
  write_debug_node(root, os);
  return os.str();
}

ParsedQuery parse_search_query(std::string_view query) {
  auto tokens = tokenize_query(query);
  QueryParser parser(std::move(tokens));
  const RawNode raw = parser.parse();
  auto finalized = finalize_raw_node(raw, CaseMode::Auto);
  if (!finalized.has_value()) {
    throw QueryParseError("query contains no search terms");
  }
  ParsedQuery pq;
  pq.root = std::move(*finalized);
  pq.raw_query = std::string(query);
  return pq;
}

// ============================================================================
// Compiled Query Plan & Partial Evaluation by (Repo, Branch)
// ============================================================================

namespace {

struct CompiledNode {
  QueryNodeKind kind = QueryNodeKind::Const;
  std::string pattern;
  bool case_sensitive = true;
  bool branch_is_regex = false;
  bool const_value = false;

  // Compiled RE2 matchers.
  std::unique_ptr<re2::RE2> re;
  // Exact-case RE2 used only when !case_sensitive to award +20.0 exact-case bonus.
  std::unique_ptr<re2::RE2> re_cs;

  // Prefilter analysis & SIMD anchors.
  RegexAnalysis analysis;
  bool is_exact_literal = false;
  std::string exact_literal;
  std::string exact_literal_lower;

  // For single-branch regexes: required literal anchors sorted longest-first.
  std::vector<std::string> single_branch_anchors;
  std::vector<std::string> single_branch_anchors_lower;
  bool anchors_cs = true;

  // For multi-branch regexes: common literal anchor across all branches (if >= 3 chars).
  std::string common_anchor;
  std::string common_anchor_lower;

  // True iff every branch in `analysis.branches` is an exact literal (e.g. `sds(new|free|dup)`).
  bool all_branches_exact = false;
  std::vector<std::string> exact_branch_literals;
  std::vector<std::string> exact_branch_literals_lower;
  // True iff every exact branch literal shares `common_anchor` as its prefix,
  // enabling a single-pass SIMD prefix scan + inline suffix match (zero RE2!).
  bool exact_branches_share_prefix = false;
  std::vector<std::string> exact_branch_suffixes;
  std::vector<std::string> exact_branch_suffixes_lower;

  // Cost tier for ordering `And` children (lower evaluated first).
  // 0 = Const/File/Lang, 1 = Sym, 2 = Bare/Content/Regex, 3 = Not
  uint8_t eval_cost = 2;

  std::vector<std::shared_ptr<const CompiledNode>> children;
};

std::shared_ptr<CompiledNode> compile_node(const QueryNode& n) {
  auto c = std::make_shared<CompiledNode>();
  c->kind = n.kind;
  c->pattern = n.pattern;
  c->case_sensitive = n.case_sensitive;
  c->branch_is_regex = n.branch_is_regex;
  c->const_value = n.const_value;

  auto build_re = [](std::string_view pat, bool cs) {
    re2::RE2::Options opts;
    opts.set_log_errors(false);
    opts.set_case_sensitive(cs);
    auto r =
        std::make_unique<re2::RE2>(re2::StringPiece(pat.data(), pat.size()), opts);
    if (!r->ok()) {
      throw QueryParseError("invalid RE2 regex '" + std::string(pat) +
                            "': " + r->error());
    }
    return r;
  };

  switch (n.kind) {
    case QueryNodeKind::Const:
      c->eval_cost = 0;
      break;

    case QueryNodeKind::Lang:
      c->eval_cost = 0;
      break;

    case QueryNodeKind::Repo:
      c->eval_cost = 0;
      c->re = build_re(n.pattern, /*cs=*/true);
      break;

    case QueryNodeKind::Branch:
      c->eval_cost = 0;
      if (n.branch_is_regex) {
        c->re = build_re(n.pattern, /*cs=*/true);
      }
      break;

    case QueryNodeKind::File:
      c->eval_cost = 0;
      c->re = build_re(n.pattern, /*cs=*/true);
      c->analysis = analyze_regex_for_prefilter(n.pattern);
      if (c->analysis.exact_literal.has_value()) {
        c->is_exact_literal = true;
        c->exact_literal = *c->analysis.exact_literal;
        c->exact_literal_lower = to_ascii_lower_str(c->exact_literal);
      }
      break;

    case QueryNodeKind::Bare:
    case QueryNodeKind::Regex:
    case QueryNodeKind::Content:
    case QueryNodeKind::Sym:
      c->eval_cost = (n.kind == QueryNodeKind::Sym) ? 1 : 2;
      c->analysis = analyze_regex_for_prefilter(n.pattern);
      if (c->analysis.exact_literal.has_value()) {
        c->is_exact_literal = true;
        c->exact_literal = *c->analysis.exact_literal;
        c->exact_literal_lower = to_ascii_lower_str(c->exact_literal);
      } else {
        c->re = build_re(n.pattern, n.case_sensitive);
        if (!n.case_sensitive && !c->analysis.has_inline_flags) {
          c->re_cs = build_re(n.pattern, /*cs=*/true);
        }
        c->anchors_cs = n.case_sensitive && !c->analysis.has_inline_flags;
        if (c->analysis.branches.size() == 1u) {
          c->single_branch_anchors = c->analysis.branches[0].required_literals;
          c->single_branch_anchors_lower.reserve(c->single_branch_anchors.size());
          for (const auto& a : c->single_branch_anchors) {
            c->single_branch_anchors_lower.push_back(to_ascii_lower_str(a));
          }
        }
        if (c->analysis.common_anchor.size() >= 3u) {
          c->common_anchor = c->analysis.common_anchor;
          c->common_anchor_lower = to_ascii_lower_str(c->common_anchor);
        }
        if (c->analysis.branches.size() > 1u &&
            c->analysis.branches.size() <= 16u && !c->analysis.has_inline_flags) {
          bool all_ex = true;
          for (const auto& br : c->analysis.branches) {
            if (!br.is_exact || br.required_literals.size() != 1u ||
                br.required_literals[0].empty()) {
              all_ex = false;
              break;
            }
          }
          if (all_ex) {
            c->all_branches_exact = true;
            c->exact_branch_literals.reserve(c->analysis.branches.size());
            c->exact_branch_literals_lower.reserve(c->analysis.branches.size());
            for (const auto& br : c->analysis.branches) {
              c->exact_branch_literals.push_back(br.required_literals[0]);
              c->exact_branch_literals_lower.push_back(
                  to_ascii_lower_str(br.required_literals[0]));
            }
            if (c->common_anchor.size() >= 3u) {
              bool all_pfx = true;
              for (const auto& lit_lo : c->exact_branch_literals_lower) {
                if (lit_lo.size() < c->common_anchor_lower.size() ||
                    lit_lo.compare(0u, c->common_anchor_lower.size(),
                                   c->common_anchor_lower) != 0) {
                  all_pfx = false;
                  break;
                }
              }
              if (all_pfx) {
                c->exact_branches_share_prefix = true;
                const size_t plen = c->common_anchor.size();
                c->exact_branch_suffixes.reserve(c->exact_branch_literals.size());
                c->exact_branch_suffixes_lower.reserve(
                    c->exact_branch_literals.size());
                for (size_t i = 0; i < c->exact_branch_literals.size(); ++i) {
                  c->exact_branch_suffixes.push_back(
                      c->exact_branch_literals[i].substr(plen));
                  c->exact_branch_suffixes_lower.push_back(
                      c->exact_branch_literals_lower[i].substr(plen));
                }
              }
            }
          }
        }
      }
      break;

    case QueryNodeKind::Not: {
      auto ch = compile_node(n.children[0]);
      // Path/lang/sym negations are still cheap (no decompression).
      c->eval_cost = (ch->eval_cost == 0) ? 0 : (ch->eval_cost == 1 ? 1 : 3);
      c->children.push_back(std::move(ch));
      break;
    }

    case QueryNodeKind::And: {
      c->children.reserve(n.children.size());
      for (const auto& ch : n.children) {
        c->children.push_back(compile_node(ch));
      }
      std::stable_sort(c->children.begin(), c->children.end(),
                       [](const auto& a, const auto& b) {
                         return a->eval_cost < b->eval_cost;
                       });
      c->eval_cost = 2;
      break;
    }

    case QueryNodeKind::Or: {
      c->children.reserve(n.children.size());
      for (const auto& ch : n.children) {
        c->children.push_back(compile_node(ch));
      }
      c->eval_cost = 2;
      break;
    }
  }
  return c;
}

std::shared_ptr<const CompiledNode> make_const_node(bool value) {
  static const auto kTrue = [] {
    auto n = std::make_shared<CompiledNode>();
    n->kind = QueryNodeKind::Const;
    n->const_value = true;
    n->eval_cost = 0;
    return std::const_pointer_cast<const CompiledNode>(n);
  }();
  static const auto kFalse = [] {
    auto n = std::make_shared<CompiledNode>();
    n->kind = QueryNodeKind::Const;
    n->const_value = false;
    n->eval_cost = 0;
    return std::const_pointer_cast<const CompiledNode>(n);
  }();
  return value ? kTrue : kFalse;
}

std::shared_ptr<const CompiledNode> specialize_for_repo_branch(
    const std::shared_ptr<const CompiledNode>& node,
    std::string_view repo,
    std::string_view label) {
  switch (node->kind) {
    case QueryNodeKind::Repo: {
      const bool hit = re2::RE2::PartialMatch(
          re2::StringPiece(repo.data(), repo.size()), *node->re);
      return make_const_node(hit);
    }
    case QueryNodeKind::Branch: {
      bool hit = false;
      if (node->branch_is_regex) {
        hit = re2::RE2::PartialMatch(
            re2::StringPiece(label.data(), label.size()), *node->re);
      } else {
        hit = (label.find(node->pattern) != std::string_view::npos);
      }
      return make_const_node(hit);
    }
    case QueryNodeKind::Not: {
      auto inner = specialize_for_repo_branch(node->children[0], repo, label);
      if (inner->kind == QueryNodeKind::Const) {
        return make_const_node(!inner->const_value);
      }
      if (inner.get() == node->children[0].get()) return node;
      auto out = std::make_shared<CompiledNode>();
      out->kind = QueryNodeKind::Not;
      out->eval_cost = (inner->eval_cost == 0) ? 0 : (inner->eval_cost == 1 ? 1 : 3);
      out->children.push_back(std::move(inner));
      return out;
    }
    case QueryNodeKind::And: {
      std::vector<std::shared_ptr<const CompiledNode>> kept;
      kept.reserve(node->children.size());
      bool changed = false;
      for (const auto& ch : node->children) {
        auto sc = specialize_for_repo_branch(ch, repo, label);
        if (sc->kind == QueryNodeKind::Const) {
          changed = true;
          if (!sc->const_value) return make_const_node(false);
          continue;  // True is identity for And.
        }
        if (sc.get() != ch.get()) changed = true;
        kept.push_back(std::move(sc));
      }
      if (kept.empty()) return make_const_node(true);
      if (kept.size() == 1u) return std::move(kept[0]);
      if (!changed) return node;
      auto out = std::make_shared<CompiledNode>();
      out->kind = QueryNodeKind::And;
      out->eval_cost = 2;
      out->children = std::move(kept);
      std::stable_sort(out->children.begin(), out->children.end(),
                       [](const auto& a, const auto& b) {
                         return a->eval_cost < b->eval_cost;
                       });
      return out;
    }
    case QueryNodeKind::Or: {
      std::vector<std::shared_ptr<const CompiledNode>> kept;
      kept.reserve(node->children.size());
      bool changed = false;
      for (const auto& ch : node->children) {
        auto sc = specialize_for_repo_branch(ch, repo, label);
        if (sc->kind == QueryNodeKind::Const) {
          changed = true;
          if (sc->const_value) return make_const_node(true);
          continue;  // False is identity for Or.
        }
        if (sc.get() != ch.get()) changed = true;
        kept.push_back(std::move(sc));
      }
      if (kept.empty()) return make_const_node(false);
      if (kept.size() == 1u) return std::move(kept[0]);
      if (!changed) return node;
      auto out = std::make_shared<CompiledNode>();
      out->kind = QueryNodeKind::Or;
      out->eval_cost = 2;
      out->children = std::move(kept);
      return out;
    }
    default:
      return node;
  }
}

void write_compiled_sig(const CompiledNode& n, std::string& out) {
  out.push_back(static_cast<char>('A' + static_cast<int>(n.kind)));
  if (n.kind == QueryNodeKind::Const) {
    out.push_back(n.const_value ? '1' : '0');
    return;
  }
  if (!n.pattern.empty()) {
    out.push_back(':');
    out.append(n.pattern);
    out.push_back(n.case_sensitive ? 'S' : 'I');
  }
  if (!n.children.empty()) {
    out.push_back('(');
    for (size_t i = 0; i < n.children.size(); ++i) {
      if (i > 0u) out.push_back(',');
      write_compiled_sig(*n.children[i], out);
    }
    out.push_back(')');
  }
}

// ============================================================================
// Per-Layer Trigram Candidate Pruning (100% Sound)
// ============================================================================

struct CandidateSet {
  bool all_visible = false;
  std::vector<uint32_t> doc_ids;
};

CandidateSet intersect_cands(CandidateSet a, CandidateSet b) {
  if (a.all_visible) return b;
  if (b.all_visible) return a;
  CandidateSet out;
  out.all_visible = false;
  out.doc_ids.reserve(std::min(a.doc_ids.size(), b.doc_ids.size()));
  std::set_intersection(a.doc_ids.begin(), a.doc_ids.end(), b.doc_ids.begin(),
                        b.doc_ids.end(), std::back_inserter(out.doc_ids));
  return out;
}

CandidateSet union_cands(CandidateSet a, CandidateSet b) {
  if (a.all_visible || b.all_visible) {
    return CandidateSet{true, {}};
  }
  CandidateSet out;
  out.all_visible = false;
  out.doc_ids.reserve(a.doc_ids.size() + b.doc_ids.size());
  std::set_union(a.doc_ids.begin(), a.doc_ids.end(), b.doc_ids.begin(),
                 b.doc_ids.end(), std::back_inserter(out.doc_ids));
  return out;
}

CandidateSet query_layer_plan(const Layer& layer,
                              const RegexAnalysis& analysis,
                              bool use_path_index,
                              std::span<const uint64_t> hidden_bits) {
  if (analysis.branches.empty()) {
    return CandidateSet{true, {}};
  }
  if (analysis.branches.size() == 1u) {
    CandidateSet out;
    out.all_visible = false;
    out.doc_ids =
        use_path_index
            ? layer.query_path_trigrams_and(analysis.branches[0].trigrams,
                                            hidden_bits)
            : layer.query_content_trigrams_and(analysis.branches[0].trigrams,
                                               hidden_bits);
    return out;
  }

  CandidateSet out;
  out.all_visible = false;
  for (const auto& br : analysis.branches) {
    auto sub =
        use_path_index
            ? layer.query_path_trigrams_and(br.trigrams, hidden_bits)
            : layer.query_content_trigrams_and(br.trigrams, hidden_bits);
    out.doc_ids.insert(out.doc_ids.end(), sub.begin(), sub.end());
  }
  std::sort(out.doc_ids.begin(), out.doc_ids.end());
  out.doc_ids.erase(std::unique(out.doc_ids.begin(), out.doc_ids.end()),
                    out.doc_ids.end());
  return out;
}

CandidateSet prune_layer_candidates(const CompiledNode& node,
                                    const Layer& layer,
                                    std::span<const uint64_t> hidden_bits) {
  switch (node.kind) {
    case QueryNodeKind::Const:
      return node.const_value ? CandidateSet{true, {}}
                              : CandidateSet{false, {}};
    case QueryNodeKind::Not:
    case QueryNodeKind::Lang:
      return CandidateSet{true, {}};
    case QueryNodeKind::File:
      return query_layer_plan(layer, node.analysis, /*use_path_index=*/true,
                              hidden_bits);
    case QueryNodeKind::Regex:
    case QueryNodeKind::Content:
    case QueryNodeKind::Sym:
      return query_layer_plan(layer, node.analysis, /*use_path_index=*/false,
                              hidden_bits);
    case QueryNodeKind::Bare: {
      // Bare term matches content OR path -> union of content & path trigrams!
      CandidateSet c_cands = query_layer_plan(layer, node.analysis,
                                              /*use_path_index=*/false,
                                              hidden_bits);
      if (c_cands.all_visible) return c_cands;
      CandidateSet p_cands = query_layer_plan(layer, node.analysis,
                                              /*use_path_index=*/true,
                                              hidden_bits);
      return union_cands(std::move(c_cands), std::move(p_cands));
    }
    case QueryNodeKind::And: {
      CandidateSet acc{true, {}};
      for (const auto& ch : node.children) {
        acc = intersect_cands(std::move(acc),
                              prune_layer_candidates(*ch, layer, hidden_bits));
        if (!acc.all_visible && acc.doc_ids.empty()) return acc;
      }
      return acc;
    }
    case QueryNodeKind::Or: {
      CandidateSet acc{false, {}};
      for (const auto& ch : node.children) {
        acc = union_cands(std::move(acc),
                          prune_layer_candidates(*ch, layer, hidden_bits));
        if (acc.all_visible) return acc;
      }
      return acc;
    }
    case QueryNodeKind::Repo:
    case QueryNodeKind::Branch:
      return CandidateSet{true, {}};
  }
  return CandidateSet{true, {}};
}

// ============================================================================
// Per-Blob Line Matching (SIMD Fast Path + Multi-Anchor Prefilter + RE2)
// ============================================================================

struct RawLineHit {
  uint32_t line_number = 0;
  bool is_symbol_def = false;
  bool exact_case = false;
  bool has_line_text = false;
  std::string line_text;
};

bool matches_string_pred(std::string_view text, const CompiledNode& pred) {
  if (pred.is_exact_literal) {
    return contains_literal(text, pred.exact_literal, pred.exact_literal_lower,
                            pred.case_sensitive);
  }
  return re2::RE2::PartialMatch(re2::StringPiece(text.data(), text.size()),
                                *pred.re);
}

bool matches_string_exact_case(std::string_view text, const CompiledNode& pred) {
  if (pred.case_sensitive) return true;
  if (pred.is_exact_literal) {
    return find_literal_cs(text, pred.exact_literal, 0u) !=
           std::string_view::npos;
  }
  if (pred.re_cs) {
    return re2::RE2::PartialMatch(re2::StringPiece(text.data(), text.size()),
                                  *pred.re_cs);
  }
  return false;
}

void scan_content_lines_single_literal(std::string_view content,
                                       std::string_view needle,
                                       std::string_view needle_lo,
                                       bool cs,
                                       bool stop_at_first,
                                       std::vector<RawLineHit>& out) {
  out.clear();
  if (content.empty()) return;

  size_t search_pos = 0;
  size_t last_counted_pos = 0;
  uint32_t current_line = 1;

  while (search_pos < content.size()) {
    const size_t hit = cs ? find_literal_cs(content, needle, search_pos)
                          : find_literal_ci(content, needle_lo, search_pos);
    if (hit == std::string_view::npos) break;

    if (stop_at_first) {
      out.push_back(RawLineHit{1u, false, cs});
      return;
    }

    current_line +=
        count_newlines(content.data() + last_counted_pos, hit - last_counted_pos);

    size_t line_start = hit;
    while (line_start > last_counted_pos && content[line_start - 1u] != '\n') {
      --line_start;
    }
    const void* next_nl =
        std::memchr(content.data() + hit, '\n', content.size() - hit);
    const size_t line_end =
        (next_nl == nullptr)
            ? content.size()
            : static_cast<size_t>(static_cast<const char*>(next_nl) -
                                  content.data());

    const std::string_view line_sv(content.data() + line_start,
                                   line_end - line_start);
    const bool exact_c =
        cs || (find_literal_cs(line_sv, needle, 0u) != std::string_view::npos);
    out.push_back(RawLineHit{current_line, false, exact_c, true,
                             std::string(line_sv)});

    if (line_end >= content.size()) break;
    search_pos = line_end + 1u;
    last_counted_pos = search_pos;
    ++current_line;
  }
}

void scan_content_lines_literal(std::string_view content,
                                const CompiledNode& pred,
                                bool stop_at_first,
                                std::vector<RawLineHit>& out) {
  scan_content_lines_single_literal(content, pred.exact_literal,
                                    pred.exact_literal_lower,
                                    pred.case_sensitive, stop_at_first, out);
}

void scan_content_lines_regex(std::string_view content,
                              const CompiledNode& pred,
                              bool stop_at_first,
                              std::vector<RawLineHit>& out) {
  out.clear();
  if (content.empty()) return;

  // 0. Exact literal alternation fast path (e.g., `sds(new|free|dup)`,
  //    `alloc_pool_(get|put|reserve)`): single-pass SIMD prefix scan + inline
  //    suffix compare (zero RE2 calls, single pass over blob!).
  if (pred.all_branches_exact && pred.exact_branches_share_prefix) {
    const bool cs = pred.case_sensitive;
    const std::string_view pfx = pred.common_anchor;
    const std::string_view pfx_lo = pred.common_anchor_lower;
    const size_t plen = pfx.size();

    size_t search_pos = 0;
    size_t last_counted_pos = 0;
    uint32_t current_line = 1;

    while (search_pos < content.size()) {
      const size_t hit = cs ? find_literal_cs(content, pfx, search_pos)
                            : find_literal_ci(content, pfx_lo, search_pos);
      if (hit == std::string_view::npos) break;

      const size_t rem = content.size() - (hit + plen);
      const char* tail = content.data() + hit + plen;
      bool matched_here = false;
      for (size_t b = 0; b < pred.exact_branch_suffixes.size(); ++b) {
        const std::string& suf = pred.exact_branch_suffixes[b];
        if (rem < suf.size()) continue;
        if (suf.empty() ||
            (cs ? (std::memcmp(tail, suf.data(), suf.size()) == 0)
                : ascii_eq_ci_ptr(tail, pred.exact_branch_suffixes_lower[b].data(),
                                  suf.size()))) {
          matched_here = true;
          break;
        }
      }

      if (!matched_here) {
        search_pos = hit + 1u;
        continue;
      }

      if (stop_at_first) {
        out.push_back(RawLineHit{1u, false, cs});
        return;
      }

      current_line += count_newlines(content.data() + last_counted_pos,
                                     hit - last_counted_pos);

      size_t line_start = hit;
      while (line_start > last_counted_pos && content[line_start - 1u] != '\n') {
        --line_start;
      }
      const void* next_nl =
          std::memchr(content.data() + hit, '\n', content.size() - hit);
      const size_t line_end =
          (next_nl == nullptr)
              ? content.size()
              : static_cast<size_t>(static_cast<const char*>(next_nl) -
                                    content.data());

      const std::string_view line_sv(content.data() + line_start,
                                     line_end - line_start);
      bool exact_c = cs;
      if (!exact_c) {
        for (const auto& lit : pred.exact_branch_literals) {
          if (find_literal_cs(line_sv, lit, 0u) != std::string_view::npos) {
            exact_c = true;
            break;
          }
        }
      }
      out.push_back(RawLineHit{current_line, false, exact_c, true,
                               std::string(line_sv)});

      if (line_end >= content.size()) break;
      search_pos = line_end + 1u;
      last_counted_pos = search_pos;
      ++current_line;
    }
    return;
  }

  if (pred.all_branches_exact) {
    std::vector<RawLineHit> sub;
    for (size_t b = 0; b < pred.exact_branch_literals.size(); ++b) {
      scan_content_lines_single_literal(
          content, pred.exact_branch_literals[b],
          pred.exact_branch_literals_lower[b], pred.case_sensitive,
          stop_at_first, sub);
      if (sub.empty()) continue;
      if (stop_at_first) {
        out = std::move(sub);
        return;
      }
      if (out.empty()) {
        out = std::move(sub);
      } else {
        out.insert(out.end(), std::make_move_iterator(sub.begin()),
                   std::make_move_iterator(sub.end()));
      }
    }
    if (out.size() > 1u) {
      std::sort(out.begin(), out.end(),
                [](const RawLineHit& a, const RawLineHit& b) {
                  return a.line_number < b.line_number;
                });
      size_t w = 0;
      for (size_t i = 0; i < out.size(); ++i) {
        if (w > 0u && out[w - 1u].line_number == out[i].line_number) {
          out[w - 1u].exact_case = out[w - 1u].exact_case || out[i].exact_case;
          if (!out[w - 1u].has_line_text && out[i].has_line_text) {
            out[w - 1u].has_line_text = true;
            out[w - 1u].line_text = std::move(out[i].line_text);
          }
        } else {
          if (w != i) out[w] = std::move(out[i]);
          ++w;
        }
      }
      out.resize(w);
    }
    return;
  }

  // 1. Single-branch multi-anchor prefilter!
  //    Check ALL required literal anchors on the whole blob via SIMD FIRST.
  //    Then jump directly to lines containing the longest anchor, verify all
  //    other required anchors on the line via SIMD, and only then invoke RE2!
  if (!pred.single_branch_anchors.empty() &&
      pred.single_branch_anchors[0].size() >= 2u) {
    const bool acs = pred.anchors_cs;
    // Whole-blob rejection: every required literal must appear in the blob!
    for (size_t a = 0; a < pred.single_branch_anchors.size(); ++a) {
      if (!contains_literal(content, pred.single_branch_anchors[a],
                            pred.single_branch_anchors_lower[a], acs)) {
        return;
      }
    }

    const std::string_view primary = pred.single_branch_anchors[0];
    const std::string_view primary_lo = pred.single_branch_anchors_lower[0];

    size_t search_pos = 0;
    size_t last_counted_pos = 0;
    uint32_t current_line = 1;

    while (search_pos < content.size()) {
      const size_t hit = acs ? find_literal_cs(content, primary, search_pos)
                             : find_literal_ci(content, primary_lo, search_pos);
      if (hit == std::string_view::npos) break;

      current_line += count_newlines(content.data() + last_counted_pos,
                                     hit - last_counted_pos);

      size_t line_start = hit;
      while (line_start > last_counted_pos && content[line_start - 1u] != '\n') {
        --line_start;
      }
      const void* next_nl =
          std::memchr(content.data() + hit, '\n', content.size() - hit);
      const size_t line_end =
          (next_nl == nullptr)
              ? content.size()
              : static_cast<size_t>(static_cast<const char*>(next_nl) -
                                    content.data());

      const std::string_view line_sv(content.data() + line_start,
                                     line_end - line_start);
      bool all_anchors_on_line = true;
      for (size_t a = 1; a < pred.single_branch_anchors.size(); ++a) {
        if (!contains_literal(line_sv, pred.single_branch_anchors[a],
                              pred.single_branch_anchors_lower[a], acs)) {
          all_anchors_on_line = false;
          break;
        }
      }

      if (all_anchors_on_line) {
        const re2::StringPiece line_sp(line_sv.data(), line_sv.size());
        if (re2::RE2::PartialMatch(line_sp, *pred.re)) {
          if (stop_at_first) {
            out.push_back(RawLineHit{current_line, false, pred.case_sensitive});
            return;
          }
          const bool exact_c = matches_string_exact_case(line_sv, pred);
          out.push_back(RawLineHit{current_line, false, exact_c, true,
                                   std::string(line_sv)});
        }
      }

      if (line_end >= content.size()) break;
      search_pos = line_end + 1u;
      last_counted_pos = search_pos;
      ++current_line;
    }
    return;
  }

  // 2. Multi-branch common-anchor fast path (e.g., `sds(new|free|dup)` -> `"sds"`,
  //    `alloc_pool_(get|put|reserve)` -> `"alloc_pool_"`).
  if (!pred.common_anchor.empty()) {
    const bool acs = pred.anchors_cs;
    size_t search_pos = 0;
    size_t last_counted_pos = 0;
    uint32_t current_line = 1;

    while (search_pos < content.size()) {
      const size_t hit =
          acs ? find_literal_cs(content, pred.common_anchor, search_pos)
              : find_literal_ci(content, pred.common_anchor_lower, search_pos);
      if (hit == std::string_view::npos) break;

      current_line += count_newlines(content.data() + last_counted_pos,
                                     hit - last_counted_pos);

      size_t line_start = hit;
      while (line_start > last_counted_pos && content[line_start - 1u] != '\n') {
        --line_start;
      }
      const void* next_nl =
          std::memchr(content.data() + hit, '\n', content.size() - hit);
      const size_t line_end =
          (next_nl == nullptr)
              ? content.size()
              : static_cast<size_t>(static_cast<const char*>(next_nl) -
                                    content.data());

      const std::string_view line_sv(content.data() + line_start,
                                     line_end - line_start);
      if (re2::RE2::PartialMatch(re2::StringPiece(line_sv.data(), line_sv.size()),
                                 *pred.re)) {
        if (stop_at_first) {
          out.push_back(RawLineHit{current_line, false, pred.case_sensitive});
          return;
        }
        const bool exact_c = matches_string_exact_case(line_sv, pred);
        out.push_back(RawLineHit{current_line, false, exact_c, true,
                                 std::string(line_sv)});
      }

      if (line_end >= content.size()) break;
      search_pos = line_end + 1u;
      last_counted_pos = search_pos;
      ++current_line;
    }
    return;
  }

  // 3. Multi-branch whole-blob prefilter (if every branch has required literals,
  //    at least one branch must have all of its literals present in the blob).
  if (!pred.analysis.branches.empty()) {
    const bool acs = pred.anchors_cs;
    bool any_branch_possible = false;
    for (const auto& br : pred.analysis.branches) {
      bool br_ok = true;
      for (const std::string& lit : br.required_literals) {
        const std::string lit_lo = acs ? std::string{} : to_ascii_lower_str(lit);
        if (!contains_literal(content, lit, lit_lo, acs)) {
          br_ok = false;
          break;
        }
      }
      if (br_ok) {
        any_branch_possible = true;
        break;
      }
    }
    if (!any_branch_possible) return;
  }

  // 4. General line-by-line RE2 fallback.
  uint32_t line_no = 1;
  size_t pos = 0;
  while (pos < content.size()) {
    const void* nl = std::memchr(content.data() + pos, '\n', content.size() - pos);
    const size_t line_end =
        (nl == nullptr)
            ? content.size()
            : static_cast<size_t>(static_cast<const char*>(nl) - content.data());
    const std::string_view line_sv(content.data() + pos, line_end - pos);
    if (re2::RE2::PartialMatch(re2::StringPiece(line_sv.data(), line_sv.size()),
                               *pred.re)) {
      if (stop_at_first) {
        out.push_back(RawLineHit{line_no, false, pred.case_sensitive});
        return;
      }
      const bool exact_c = matches_string_exact_case(line_sv, pred);
      out.push_back(RawLineHit{line_no, false, exact_c, true,
                               std::string(line_sv)});
    }
    if (nl == nullptr) break;
    pos = line_end + 1u;
    ++line_no;
  }
}

void scan_content_lines(std::string_view content,
                        const CompiledNode& pred,
                        bool stop_at_first,
                        std::vector<RawLineHit>& out) {
  if (pred.is_exact_literal) {
    scan_content_lines_literal(content, pred, stop_at_first, out);
  } else {
    scan_content_lines_regex(content, pred, stop_at_first, out);
  }
}

// ============================================================================
// Per-Document Boolean AST Evaluator (Lazy Decompression & Lazy Symbols)
// ============================================================================

struct ExplainCounters {
  uint64_t blobs_scanned = 0;
  uint64_t bytes_scanned = 0;
  uint64_t cache_hits = 0;
  uint64_t cache_misses = 0;
};

struct DocEvalContext {
  const BlobStore& store;
  std::string_view path;
  BlobId blob_id = kInvalidBlobId;

  std::shared_ptr<const std::string> cached_blob;
  bool blob_loaded = false;
  bool blob_ok = false;

  std::vector<SymbolDef> symbols;
  bool symbols_loaded = false;

  std::string_view lang_cache;
  bool lang_loaded = false;

  ExplainCounters* explain = nullptr;
  bool content_counted = false;

  std::string_view language() noexcept {
    if (!lang_loaded) {
      lang_cache = detect_language(path);
      lang_loaded = true;
    }
    return lang_cache;
  }

  std::string_view content() {
    if (!blob_loaded) {
      bool hit = false;
      cached_blob =
          store.read_blob_cached(blob_id, explain != nullptr ? &hit : nullptr);
      blob_ok = (cached_blob != nullptr);
      blob_loaded = true;
      if (explain != nullptr) {
        if (hit) {
          ++explain->cache_hits;
        } else {
          ++explain->cache_misses;
        }
      }
    } else if (explain != nullptr && !content_counted) {
      ++explain->cache_hits;
    }
    if (explain != nullptr && !content_counted) {
      content_counted = true;
      if (blob_ok) {
        ++explain->blobs_scanned;
        explain->bytes_scanned += cached_blob->size();
      }
    }
    return blob_ok ? std::string_view(*cached_blob) : std::string_view{};
  }

  const std::vector<SymbolDef>& get_symbols() {
    if (!symbols_loaded) {
      symbols = store.blob_symbols(blob_id);
      symbols_loaded = true;
    }
    return symbols;
  }
};

struct DocEvalResult {
  bool matched = false;
  bool file_name_match = false;
  bool symbol_match = false;
  std::vector<RawLineHit> lines;
};

// Scanners emit unique lines in source order. Keep that invariant for nested
// AND/OR nodes, transferring ownership of the (potentially large) line text.
void merge_line_hits(std::vector<RawLineHit>& dst, std::vector<RawLineHit>&& src) {
  if (src.empty()) return;
  if (dst.empty()) {
    dst = std::move(src);
    return;
  }
  std::vector<RawLineHit> merged;
  merged.reserve(dst.size() + src.size());
  auto left = dst.begin();
  auto right = src.begin();
  while (left != dst.end() && right != src.end()) {
    if (right->line_number < left->line_number) {
      merged.push_back(std::move(*right++));
      continue;
    }
    if (left->line_number == right->line_number) {
      left->is_symbol_def |= right->is_symbol_def;
      left->exact_case |= right->exact_case;
      if (!left->has_line_text && right->has_line_text) {
        left->has_line_text = true;
        left->line_text = std::move(right->line_text);
      }
      ++right;
    }
    merged.push_back(std::move(*left++));
  }
  std::move(left, dst.end(), std::back_inserter(merged));
  std::move(right, src.end(), std::back_inserter(merged));
  dst = std::move(merged);
}

DocEvalResult eval_doc_node(const CompiledNode& node,
                            DocEvalContext& ctx,
                            bool collect_matches) {
  DocEvalResult res;
  switch (node.kind) {
    case QueryNodeKind::Const:
      res.matched = node.const_value;
      return res;

    case QueryNodeKind::Lang:
      res.matched = (!node.pattern.empty() && ctx.language() == node.pattern);
      return res;

    case QueryNodeKind::File:
      res.matched = matches_string_pred(ctx.path, node);
      res.file_name_match = res.matched;
      return res;

    case QueryNodeKind::Sym: {
      const auto& syms = ctx.get_symbols();
      for (const SymbolDef& sym : syms) {
        if (matches_string_pred(sym.name, node)) {
          res.matched = true;
          res.symbol_match = true;
          if (!collect_matches) return res;
          const bool exact_c = matches_string_exact_case(sym.name, node);
          if (!res.lines.empty() && res.lines.back().line_number == sym.line) {
            res.lines.back().exact_case |= exact_c;
          } else {
            res.lines.push_back(RawLineHit{sym.line, true, exact_c});
          }
        }
      }

      return res;
    }

    case QueryNodeKind::Bare: {
      const bool path_hit = matches_string_pred(ctx.path, node);
      if (path_hit && !collect_matches) {
        res.matched = true;
        res.file_name_match = true;
        return res;
      }
      std::vector<RawLineHit> hits;
      scan_content_lines(ctx.content(), node, /*stop_at_first=*/!collect_matches,
                         hits);
      res.file_name_match = path_hit;
      res.matched = path_hit || !hits.empty();
      if (collect_matches) res.lines = std::move(hits);
      return res;
    }

    case QueryNodeKind::Regex:
    case QueryNodeKind::Content: {
      std::vector<RawLineHit> hits;
      scan_content_lines(ctx.content(), node, /*stop_at_first=*/!collect_matches,
                         hits);
      res.matched = !hits.empty();
      if (collect_matches) res.lines = std::move(hits);
      return res;
    }

    case QueryNodeKind::Not: {
      // Negations NEVER contribute lines, filename bonus, symbol bonus, or
      // any score bonus.
      const DocEvalResult inner =
          eval_doc_node(*node.children[0], ctx, /*collect_matches=*/false);
      res.matched = !inner.matched;
      return res;
    }

    case QueryNodeKind::And: {
      res.matched = true;
      for (const auto& ch : node.children) {
        DocEvalResult sub = eval_doc_node(*ch, ctx, collect_matches);
        if (!sub.matched) {
          return DocEvalResult{};
        }
        if (collect_matches) {
          res.file_name_match = res.file_name_match || sub.file_name_match;
          res.symbol_match = res.symbol_match || sub.symbol_match;
          merge_line_hits(res.lines, std::move(sub.lines));
        }
      }
      return res;
    }

    case QueryNodeKind::Or: {
      for (const auto& ch : node.children) {
        DocEvalResult sub = eval_doc_node(*ch, ctx, collect_matches);
        if (sub.matched) {
          res.matched = true;
          if (!collect_matches) return res;
          res.file_name_match = res.file_name_match || sub.file_name_match;
          res.symbol_match = res.symbol_match || sub.symbol_match;
          merge_line_hits(res.lines, std::move(sub.lines));
        }
      }
      return res;
    }

    case QueryNodeKind::Repo:
    case QueryNodeKind::Branch:
      res.matched = true;
      return res;
  }
  return res;
}

// ============================================================================
// Line/Chunk/Whole Materialization (Run ONLY for Top-N Display Files)
// ============================================================================

struct LineSpan {
  size_t start = 0;
  size_t end = 0;
};

void build_line_index(std::string_view content, std::vector<LineSpan>& lines_out) {
  lines_out.clear();
  if (content.empty()) return;
  size_t pos = 0;
  while (pos < content.size()) {
    const void* nl = std::memchr(content.data() + pos, '\n', content.size() - pos);
    const size_t end =
        (nl == nullptr)
            ? content.size()
            : static_cast<size_t>(static_cast<const char*>(nl) - content.data());
    lines_out.push_back(LineSpan{pos, end});
    if (nl == nullptr) break;
    pos = end + 1u;
  }
}

std::string slice_line_range(std::string_view content,
                             const std::vector<LineSpan>& spans,
                             uint32_t first_1based,
                             uint32_t last_1based) {
  if (spans.empty() || first_1based == 0u || first_1based > last_1based ||
      first_1based > spans.size()) {
    return {};
  }
  const uint32_t clamped_last =
      std::min<uint32_t>(last_1based, static_cast<uint32_t>(spans.size()));
  const size_t byte_start = spans[first_1based - 1u].start;
  const size_t byte_end = spans[clamped_last - 1u].end;
  return std::string(content.data() + byte_start, byte_end - byte_start);
}

void materialize_file_matches(const BlobStore& store,
                              BlobId blob_id,
                              const std::vector<RawLineHit>& raw_lines,
                              const SearchOptions& opts,
                              FileMatchResult& out) {
  // Zero-decompression fast path when line text was already captured in Stage 2
  // and neither Whole nor ChunkMatches nor context lines are requested!
  if (!opts.whole && !opts.chunk_matches && opts.num_context_lines == 0u) {
    if (raw_lines.empty()) return;
    bool all_have_text = true;
    for (const RawLineHit& hit : raw_lines) {
      if (!hit.has_line_text) {
        all_have_text = false;
        break;
      }
    }
    if (all_have_text) {
      out.line_matches.reserve(raw_lines.size());
      for (const RawLineHit& hit : raw_lines) {
        LineMatchResult lm;
        lm.line_number = hit.line_number;
        lm.line = hit.line_text;
        lm.is_symbol_def = hit.is_symbol_def;
        lm.exact_case = hit.exact_case;
        lm.score = compute_line_score(hit.is_symbol_def, hit.exact_case);
        out.line_matches.push_back(std::move(lm));
      }
      return;
    }
  }

  std::shared_ptr<const std::string> content_ptr;
  std::string_view content;
  const bool need_blob = opts.whole || !raw_lines.empty();
  if (need_blob) {
    content_ptr = store.read_blob_cached(blob_id);
    if (content_ptr) {
      content = *content_ptr;
    }
  }

  if (opts.whole) {
    out.whole_content.assign(content.data(), content.size());
  }

  if (raw_lines.empty()) {
    return;
  }

  std::vector<LineSpan> spans;
  build_line_index(content, spans);
  const uint32_t total_lines = static_cast<uint32_t>(spans.size());
  if (total_lines == 0u) return;

  if (opts.chunk_matches) {
    struct Window {
      uint32_t start_line = 0;
      uint32_t end_line = 0;
      uint32_t best_line = 0;
      double best_score = -1.0;
    };
    std::vector<Window> windows;
    windows.reserve(raw_lines.size());

    for (const RawLineHit& hit : raw_lines) {
      if (hit.line_number == 0u || hit.line_number > total_lines) continue;
      const double sc = compute_line_score(hit.is_symbol_def, hit.exact_case);
      const uint32_t w_start = (hit.line_number > opts.num_context_lines)
                                   ? (hit.line_number - opts.num_context_lines)
                                   : 1u;
      const uint32_t w_end =
          std::min<uint32_t>(total_lines, hit.line_number + opts.num_context_lines);

      if (!windows.empty() && w_start <= windows.back().end_line + 1u) {
        Window& cur = windows.back();
        cur.end_line = std::max(cur.end_line, w_end);
        if (sc > cur.best_score) {
          cur.best_score = sc;
          cur.best_line = hit.line_number;
        }
      } else {
        windows.push_back(Window{w_start, w_end, hit.line_number, sc});
      }
    }

    out.chunk_matches.reserve(windows.size());
    for (const Window& w : windows) {
      ChunkMatchResult cm;
      cm.content = slice_line_range(content, spans, w.start_line, w.end_line);
      cm.content_start_line = w.start_line;
      cm.best_line_match = w.best_line;
      cm.score = w.best_score;
      out.chunk_matches.push_back(std::move(cm));
    }
  } else {
    out.line_matches.reserve(raw_lines.size());
    for (const RawLineHit& hit : raw_lines) {
      if (hit.line_number == 0u || hit.line_number > total_lines) continue;
      LineMatchResult lm;
      lm.line_number = hit.line_number;
      const LineSpan sp = spans[hit.line_number - 1u];
      lm.line.assign(content.data() + sp.start, sp.end - sp.start);
      lm.is_symbol_def = hit.is_symbol_def;
      lm.exact_case = hit.exact_case;
      lm.score = compute_line_score(hit.is_symbol_def, hit.exact_case);

      if (opts.num_context_lines > 0u) {
        if (hit.line_number > 1u) {
          const uint32_t b_start =
              (hit.line_number > opts.num_context_lines)
                  ? (hit.line_number - opts.num_context_lines)
                  : 1u;
          lm.before =
              slice_line_range(content, spans, b_start, hit.line_number - 1u);
        }
        if (hit.line_number < total_lines) {
          const uint32_t a_end = std::min<uint32_t>(
              total_lines, hit.line_number + opts.num_context_lines);
          lm.after =
              slice_line_range(content, spans, hit.line_number + 1u, a_end);
        }
      }
      out.line_matches.push_back(std::move(lm));
    }
  }
}

// ============================================================================
// Multi-Stack Execution Plan (Shared-Base Deduplication + Deadline Support)
// ============================================================================

struct LayerPlanEntry {
  std::shared_ptr<const Layer> layer;
  std::string repo;
  // A local doc is hidden iff hidden in EVERY matched stack using this layer.
  // Empty means 0 docs are hidden.
  std::vector<uint64_t> effective_hidden;
  bool has_zero_hidden = false;
};

struct AstExecutionGroup {
  std::shared_ptr<const CompiledNode> ast;
  // Keyed by Layer* so each physical Layer is searched AT MOST ONCE per AST!
  std::unordered_map<const Layer*, LayerPlanEntry> layers;
};

void add_stack_to_group(AstExecutionGroup& grp, const ResolvedStack& stack) {
  for (size_t i = 0; i < stack.layers.size(); ++i) {
    const auto& layer = stack.layers[i];
    if (layer->num_changed() == 0u) continue;
    const auto& stack_hidden =
        (i < stack.hidden_local_docs.size()) ? stack.hidden_local_docs[i]
                                             : std::vector<uint64_t>{};

    auto it = grp.layers.find(layer.get());
    if (it == grp.layers.end()) {
      LayerPlanEntry entry;
      entry.layer = layer;
      entry.repo = stack.repo;
      if (stack_hidden.empty()) {
        entry.has_zero_hidden = true;
      } else {
        entry.effective_hidden = stack_hidden;
      }
      grp.layers.emplace(layer.get(), std::move(entry));
    } else {
      LayerPlanEntry& entry = it->second;
      if (entry.has_zero_hidden) continue;
      if (stack_hidden.empty()) {
        entry.has_zero_hidden = true;
        entry.effective_hidden.clear();
      } else {
        // Doc is hidden iff hidden in ALL matched stacks -> bitwise AND!
        const size_t nwords =
            std::min(entry.effective_hidden.size(), stack_hidden.size());
        entry.effective_hidden.resize(nwords);
        bool any_nonzero = false;
        for (size_t w = 0; w < nwords; ++w) {
          entry.effective_hidden[w] &= stack_hidden[w];
          if (entry.effective_hidden[w] != 0ULL) any_nonzero = true;
        }
        if (!any_nonzero) {
          entry.has_zero_hidden = true;
          entry.effective_hidden.clear();
        }
      }
    }
  }
}

struct PendingCandidate {
  const CompiledNode* ast = nullptr;
  const Layer* layer = nullptr;
  const std::string* repo = nullptr;
  uint32_t local_doc_id = 0;
  BlobId blob_id = kInvalidBlobId;
};

struct MatchedDocSummary {
  std::string repository;
  std::string file_name;
  BlobId blob_id = kInvalidBlobId;
  BlobSha blob_sha{};
  std::string language;
  bool file_name_match = false;
  bool has_symbol_def_match = false;
  uint32_t match_count = 0;
  double score = 0.0;
  std::vector<RawLineHit> lines;
};

struct DocDedupKey {
  std::string repo;
  std::string path;
  BlobSha sha{};

  bool operator==(const DocDedupKey&) const = default;
};

struct DocDedupKeyHash {
  size_t operator()(const DocDedupKey& k) const noexcept {
    size_t h = std::hash<std::string>{}(k.repo);
    h ^= std::hash<std::string>{}(k.path) + 0x9e3779b97f4a7c15ULL + (h << 6u) +
         (h >> 2u);
    h ^= BlobShaHash{}(k.sha) + 0x9e3779b97f4a7c15ULL + (h << 6u) + (h >> 2u);
    return h;
  }
};

bool symbol_matches_positive_query(const CompiledNode& node,
                                   std::string_view sym_name) {
  switch (node.kind) {
    case QueryNodeKind::Bare:
    case QueryNodeKind::Content:
    case QueryNodeKind::Regex:
    case QueryNodeKind::Sym:
      return matches_string_pred(sym_name, node);
    case QueryNodeKind::And:
    case QueryNodeKind::Or:
      for (const auto& ch : node.children) {
        if (symbol_matches_positive_query(*ch, sym_name)) return true;
      }
      return false;
    case QueryNodeKind::Not:
    case QueryNodeKind::File:
    case QueryNodeKind::Repo:
    case QueryNodeKind::Branch:
    case QueryNodeKind::Lang:
    case QueryNodeKind::Const:
      return false;
  }
  return false;
}

inline bool is_past_deadline(const SearchOptions& opts) noexcept {
  return opts.deadline.has_value() &&
         std::chrono::steady_clock::now() >= *opts.deadline;
}

}  // namespace

SearchResult execute_query(const LayerCatalog& catalog,
                           std::string_view query,
                           const SearchOptions& opts,
                           const std::optional<NativeScope>& scope) {
  const ParsedQuery parsed = parse_search_query(query);
  return execute_query(catalog, parsed, opts, scope);
}

SearchResult execute_query(const LayerCatalog& catalog,
                           const ParsedQuery& parsed,
                           const SearchOptions& opts,
                           const std::optional<NativeScope>& scope) {
  SearchResult result;
  const auto explain_t0 = opts.explain ? std::chrono::steady_clock::now()
                                       : std::chrono::steady_clock::time_point{};
  QueryExplain explain_data;
  auto finish_explain = [&]() {
    if (!opts.explain) return;
    const auto dt = std::chrono::duration_cast<std::chrono::microseconds>(
                        std::chrono::steady_clock::now() - explain_t0)
                        .count();
    explain_data.duration_us = (dt > 0) ? static_cast<uint64_t>(dt) : 0u;
    if (explain_data.total_visible_docs > 0u) {
      const double ratio =
          1.0 - std::min(1.0,
                         static_cast<double>(explain_data.candidate_docs) /
                             static_cast<double>(explain_data.total_visible_docs));
      explain_data.pruning_ratio = std::max(0.0, ratio);
    } else {
      explain_data.pruning_ratio = 0.0;
    }
    result.explain = explain_data;
  };

  if (is_past_deadline(opts)) {
    result.timed_out = true;
    finish_explain();
    return result;
  }

  const auto root_compiled = compile_node(parsed.root);

  // Build AST execution groups (either 1 explicit NativeScope stack or all
  // matched stacks in Scoped-Query Mode).
  std::unordered_map<std::string, AstExecutionGroup> groups_by_sig;
  // Keep shared_ptrs to all layers alive for the duration of this query.
  std::vector<std::shared_ptr<const Layer>> keep_alive;

  if (scope.has_value()) {
    // Native Scope Mode (Spec 2.4): fails closed with LayerNotReadyError if
    // any layer in scope->layers is missing or not complete.
    const ResolvedStack stack =
        catalog.resolve_stack(scope->repo, scope->layers);
    if (stack.layers.empty()) {
      finish_explain();
      return result;
    }
    const std::string& top_label = stack.layers.back()->label();
    auto specialized =
        specialize_for_repo_branch(root_compiled, stack.repo, top_label);
    if (specialized->kind == QueryNodeKind::Const && !specialized->const_value) {
      finish_explain();
      return result;
    }
    std::string sig;
    write_compiled_sig(*specialized, sig);
    auto& grp = groups_by_sig[sig];
    grp.ast = std::move(specialized);
    add_stack_to_group(grp, stack);
  } else {
    // Scoped-Query Mode: evaluate repo:/branch:/-repo: across
    // all loaded layers in LayerCatalog.
    const auto all_layers = catalog.list_layers();
    for (const auto& layer : all_layers) {
      if (is_past_deadline(opts)) {
        result.timed_out = true;
        finish_explain();
        return result;
      }
      auto specialized = specialize_for_repo_branch(
          root_compiled, layer->repo(), layer->label());
      if (specialized->kind == QueryNodeKind::Const &&
          !specialized->const_value) {
        continue;
      }
      ResolvedStack stack;
      try {
        stack = catalog.resolve_stack_for_layer(layer->layer_id());
      } catch (const LayerNotReadyError&) {
        continue;
      }
      std::string sig;
      write_compiled_sig(*specialized, sig);
      auto& grp = groups_by_sig[sig];
      if (!grp.ast) grp.ast = std::move(specialized);
      add_stack_to_group(grp, stack);
    }
  }

  if (groups_by_sig.empty()) {
    finish_explain();
    return result;
  }

  // Stage 1: Per-layer trigram pruning across all execution groups.
  std::vector<PendingCandidate> candidates;
  std::unordered_set<const Layer*> explain_seen_layers;
  for (auto& [sig, grp] : groups_by_sig) {
    if (is_past_deadline(opts)) {
      result.timed_out = true;
      finish_explain();
      return result;
    }
    for (auto& [layer_ptr, lpe] : grp.layers) {
      keep_alive.push_back(lpe.layer);
      const std::span<const uint64_t> hidden =
          lpe.has_zero_hidden
              ? std::span<const uint64_t>{}
              : std::span<const uint64_t>(lpe.effective_hidden);

      if (opts.explain) {
        explain_seen_layers.insert(layer_ptr);
        const uint32_t nc = lpe.layer->num_changed();
        uint64_t hidden_count = 0;
        for (size_t w = 0; w < hidden.size(); ++w) {
          const uint32_t base_doc = static_cast<uint32_t>(w << 6u);
          if (base_doc >= nc) break;
          uint64_t word = hidden[w];
          if (base_doc + 64u > nc) {
            const uint32_t rem = nc - base_doc;
            word &= (rem == 64u) ? ~0ULL : ((1ULL << rem) - 1ULL);
          }
          hidden_count += static_cast<uint64_t>(std::popcount(word));
        }
        explain_data.total_visible_docs +=
            (nc > hidden_count) ? (static_cast<uint64_t>(nc) - hidden_count) : 0u;
      }

      const CandidateSet cset =
          prune_layer_candidates(*grp.ast, *lpe.layer, hidden);
      if (cset.all_visible) {
        const uint32_t nc = lpe.layer->num_changed();
        candidates.reserve(candidates.size() + nc);
        for (uint32_t d = 0; d < nc; ++d) {
          const size_t w = static_cast<size_t>(d >> 6u);
          if (w < hidden.size() &&
              (hidden[w] & (1ULL << (d & 63u))) != 0ULL) {
            continue;
          }
          candidates.push_back(PendingCandidate{
              grp.ast.get(), lpe.layer.get(), &lpe.repo, d,
              lpe.layer->changed_blob_id(d)});
        }
      } else {
        candidates.reserve(candidates.size() + cset.doc_ids.size());
        for (const uint32_t d : cset.doc_ids) {
          candidates.push_back(PendingCandidate{
              grp.ast.get(), lpe.layer.get(), &lpe.repo, d,
              lpe.layer->changed_blob_id(d)});
        }
      }
    }
  }

  if (opts.explain) {
    explain_data.layers_consulted = explain_seen_layers.size();
    explain_data.candidate_docs = candidates.size();
  }

  if (candidates.empty()) {
    finish_explain();
    return result;
  }

  // Sort candidates by BlobId so sequential reads hit warm OS page cache and
  // identical blobs are evaluated back-to-back.
  std::sort(candidates.begin(), candidates.end(),
            [](const PendingCandidate& a, const PendingCandidate& b) {
              if (a.blob_id != b.blob_id) return a.blob_id < b.blob_id;
              if (a.layer != b.layer) return a.layer < b.layer;
              return a.local_doc_id < b.local_doc_id;
            });

  // Stage 2: Parallel (or inline single-threaded on 1-CPU pods!) candidate verification.
  const BlobStore& store = catalog.blob_store();
  const unsigned hw = std::thread::hardware_concurrency();
  const size_t requested_threads =
      (opts.num_threads > 0u) ? static_cast<size_t>(opts.num_threads)
                              : static_cast<size_t>(hw == 0u ? 1u : hw);
  const size_t num_threads =
      (requested_threads <= 1u || candidates.size() < 64u)
          ? 1u
          : std::min<size_t>(requested_threads, candidates.size() / 32u);
  if (opts.explain) {
    explain_data.threads_used = static_cast<uint32_t>(num_threads);
  }

  const uint64_t hard_cap = (opts.max_total_matches == 0u)
                                ? std::numeric_limits<uint64_t>::max()
                                : static_cast<uint64_t>(opts.max_total_matches);

  std::vector<std::vector<MatchedDocSummary>> per_thread(num_threads);
  std::vector<ExplainCounters> per_thread_explain(opts.explain ? num_threads : 0u);
  std::atomic<size_t> cursor{0};
  std::atomic<uint64_t> approx_matches{0};
  std::atomic<bool> hit_deadline{false};
  std::atomic<bool> hit_cap{false};

  auto worker = [&](size_t tid) {
    auto& local_out = per_thread[tid];
    ExplainCounters* local_explain =
        opts.explain ? &per_thread_explain[tid] : nullptr;
    std::shared_ptr<const std::string> cached_blob;
    BlobId cached_blob_id = kInvalidBlobId;
    bool cached_blob_ok = false;

    size_t processed = 0;

    while (true) {
      if ((processed & 31u) == 0u) {
        if (is_past_deadline(opts)) {
          hit_deadline.store(true, std::memory_order_relaxed);
          break;
        }
        if (hit_deadline.load(std::memory_order_relaxed)) break;
        if (approx_matches.load(std::memory_order_relaxed) >= hard_cap) {
          hit_cap.store(true, std::memory_order_relaxed);
          break;
        }
      }
      ++processed;

      const size_t idx = cursor.fetch_add(1, std::memory_order_relaxed);
      if (idx >= candidates.size()) break;
      const PendingCandidate& pc = candidates[idx];
      const std::string_view path = pc.layer->changed_path(pc.local_doc_id);

      // Reuse already-fetched blob handle if same BlobId as previous candidate.
      const bool reuse_cached = (pc.blob_id == cached_blob_id);

      DocEvalContext ctx{store, path, pc.blob_id,
                         reuse_cached ? cached_blob : nullptr,
                         reuse_cached, reuse_cached ? cached_blob_ok : false,
                         {}, false, {}, false, local_explain, false};

      DocEvalResult er = eval_doc_node(*pc.ast, ctx, /*collect_matches=*/true);

      if (!reuse_cached && ctx.blob_loaded) {
        cached_blob = std::move(ctx.cached_blob);
        cached_blob_id = pc.blob_id;
        cached_blob_ok = ctx.blob_ok;
      }

      if (!er.matched) continue;

      // Annotate matched lines with matching symbol definitions from BlobStore
      // metadata (zero decompression!) so bare/content matches on a symbol
      // definition whose name matches the query receive the +5000 file bonus
      // and +100 line bonus (without falsely boosting unrelated one-line
      // functions that merely call the target!).
      bool has_sym_def = er.symbol_match;
      if (!er.lines.empty()) {
        const auto& syms = ctx.get_symbols();
        if (!syms.empty()) {
          std::vector<uint32_t> matched_sym_lines;
          for (const auto& s : syms) {
            if (symbol_matches_positive_query(*pc.ast, s.name)) {
              matched_sym_lines.push_back(s.line);
            }
          }
          if (!matched_sym_lines.empty()) {
            std::sort(matched_sym_lines.begin(), matched_sym_lines.end());
            for (RawLineHit& lh : er.lines) {
              if (std::binary_search(matched_sym_lines.begin(),
                                     matched_sym_lines.end(),
                                     lh.line_number)) {
                lh.is_symbol_def = true;
                has_sym_def = true;
              }
            }
          }
        }
      }

      const uint32_t doc_matches =
          er.lines.empty() ? 1u : static_cast<uint32_t>(er.lines.size());

      MatchedDocSummary sum;
      sum.repository = *pc.repo;
      sum.file_name.assign(path.data(), path.size());
      sum.blob_id = pc.blob_id;
      sum.blob_sha = pc.layer->changed_blob_sha(pc.local_doc_id);
      const std::string_view lang = ctx.language();
      sum.language.assign(lang.data(), lang.size());
      sum.file_name_match = er.file_name_match;
      sum.has_symbol_def_match = has_sym_def;
      sum.match_count = doc_matches;
      sum.score =
          compute_file_score(has_sym_def, er.file_name_match, doc_matches, path);
      sum.lines = std::move(er.lines);
      local_out.push_back(std::move(sum));

      const uint64_t new_total =
          approx_matches.fetch_add(doc_matches, std::memory_order_relaxed) +
          doc_matches;
      if (new_total >= hard_cap) {
        hit_cap.store(true, std::memory_order_relaxed);
        break;
      }
    }
  };

  if (num_threads <= 1u) {
    worker(0);
  } else {
    std::vector<std::thread> threads;
    threads.reserve(num_threads);
    for (size_t t = 0; t < num_threads; ++t) {
      threads.emplace_back(worker, t);
    }
    for (auto& th : threads) th.join();
  }

  result.timed_out = hit_deadline.load(std::memory_order_relaxed);
  if (opts.explain) {
    for (const ExplainCounters& ec : per_thread_explain) {
      explain_data.blobs_scanned += ec.blobs_scanned;
      explain_data.bytes_scanned += ec.bytes_scanned;
      explain_data.cache_hits += ec.cache_hits;
      explain_data.cache_misses += ec.cache_misses;
    }
  }

  // Stage 3: Merge & deduplicate by (Repository, FileName, BlobSha) across
  // AST groups, compute exact true totals, and rank deterministically!
  std::vector<MatchedDocSummary> all_matches;
  if (groups_by_sig.size() == 1u &&
      groups_by_sig.begin()->second.layers.size() == 1u) {
    size_t total_docs = 0;
    for (const auto& v : per_thread) total_docs += v.size();
    all_matches.reserve(total_docs);
    for (auto& v : per_thread) {
      for (auto& m : v) all_matches.push_back(std::move(m));
    }
  } else {
    std::unordered_map<DocDedupKey, size_t, DocDedupKeyHash> dedup;
    for (auto& v : per_thread) {
      for (auto& m : v) {
        DocDedupKey key{m.repository, m.file_name, m.blob_sha};
        auto [it, inserted] = dedup.emplace(std::move(key), all_matches.size());
        if (inserted) {
          all_matches.push_back(std::move(m));
        } else {
          auto& existing = all_matches[it->second];
          existing.file_name_match =
              existing.file_name_match || m.file_name_match;
          existing.has_symbol_def_match =
              existing.has_symbol_def_match || m.has_symbol_def_match;
          merge_line_hits(existing.lines, std::move(m.lines));
          existing.match_count =
              existing.lines.empty()
                  ? 1u
                  : static_cast<uint32_t>(existing.lines.size());
          existing.score = compute_file_score(
              existing.has_symbol_def_match, existing.file_name_match,
              existing.match_count, existing.file_name);
        }
      }
    }
  }

  // Deterministic ranking: score DESC, then (Repository, FileName, BlobSha) ASC.
  std::sort(all_matches.begin(), all_matches.end(),
            [](const MatchedDocSummary& a, const MatchedDocSummary& b) {
              if (a.score != b.score) return a.score > b.score;
              if (a.repository != b.repository) return a.repository < b.repository;
              if (a.file_name != b.file_name) return a.file_name < b.file_name;
              return a.blob_sha < b.blob_sha;
            });

  // Compute true totals (clamped to hard_cap with `truncated = true` if hit).
  uint64_t total_matches = 0;
  for (const auto& m : all_matches) {
    total_matches += m.match_count;
  }
  result.file_count = static_cast<uint64_t>(all_matches.size());
  if (total_matches > hard_cap || hit_cap.load(std::memory_order_relaxed)) {
    result.truncated = true;
    result.match_count = std::min(total_matches, hard_cap);
  } else {
    result.match_count = total_matches;
  }

  // Stage 4: Deterministic top-N selection & materialization (ONLY for display files!).
  const size_t display_count =
      (opts.max_doc_display_count == 0u)
          ? all_matches.size()
          : std::min<size_t>(all_matches.size(), opts.max_doc_display_count);

  result.files.reserve(display_count);
  for (size_t i = 0; i < display_count; ++i) {
    if (is_past_deadline(opts)) {
      result.timed_out = true;
      break;
    }
    const MatchedDocSummary& m = all_matches[i];
    FileMatchResult fm;
    fm.file_name = m.file_name;
    fm.repository = m.repository;
    fm.language = m.language;
    fm.blob_sha = m.blob_sha;
    fm.score = m.score;
    fm.file_name_match = m.file_name_match;
    fm.has_symbol_def_match = m.has_symbol_def_match;
    fm.match_count = m.match_count;

    if (opts.populate_branches) {
      fm.branches =
          catalog.labels_for_path_blob(m.repository, m.file_name, m.blob_sha);
    }

    materialize_file_matches(store, m.blob_id, m.lines, opts, fm);
    result.files.push_back(std::move(fm));
  }

  finish_explain();
  return result;
}

}  // namespace splm::server
