#include "fast_regex.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <utility>

namespace splm::fast::detail {
namespace {
using Bytes = std::bitset<128>;
constexpr unsigned unlimited = std::numeric_limits<unsigned>::max();
constexpr unsigned max_states = 65536;
constexpr size_t max_anchors = Regex::max_anchors;
constexpr unsigned max_lookbehind_scalars = 256;
constexpr uint32_t base_backtrack_steps = 200000;
constexpr size_t max_backtrack_stack = 65536;
constexpr unsigned max_lookaround_depth = 32;

struct Range {
  int lo, hi;
};
#include "grep_unicode.inc"

template <size_t N>
bool contains(const Range (&ranges)[N], int c) {
  auto it = std::lower_bound(ranges, ranges + N, c, [](Range r, int x) { return r.hi < x; });
  return it != ranges + N && it->lo <= c;
}

inline bool digit(int c) { return c >= '0' && c <= '9'; }
inline bool ascii_word(int c) {
  return digit(c) || c == '_' || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}
inline bool word(int c) {
  if (c < 0) return false;
  if (c >= 128) return contains(words, c);
  return ascii_word(c);
}

inline uint8_t ascii_lower_byte(uint8_t c) noexcept {
  return (c >= 'A' && c <= 'Z') ? static_cast<uint8_t>(c | 0x20u) : c;
}

inline bool bytes_eq_ci(const uint8_t* a, const uint8_t* b, size_t n) noexcept {
  for (size_t i = 0; i < n; ++i) {
    if (ascii_lower_byte(a[i]) != ascii_lower_byte(b[i])) return false;
  }
  return true;
}

// Advance by one UTF-8 scalar. Invalid bytes break consuming paths, but
// must not prevent a match in the rest of the line.
int decode(const uint8_t*& p, const uint8_t* end) {
  const int first = *p++;
  if (first < 128) return first;
  if (first < 0xc2 || first > 0xf4) return -1;
  const int n = first < 0xe0 ? 1 : first < 0xf0 ? 2 : 3;
  if (end - p < n) return -1;
  int c = first & (0x3f >> n);
  for (int i = 0; i < n; ++i) {
    if ((p[i] & 0xc0) != 0x80) return -1;
    c = (c << 6) | (p[i] & 0x3f);
  }
  if ((n == 2 && c < 0x800) || (n == 3 && c < 0x10000) || (c >= 0xd800 && c <= 0xdfff) || c > 0x10ffff)
    return -1;
  p += n;
  return c;
}

// Decode the UTF-8 scalar immediately preceding `pos` (in [begin, pos)), or -1 if none/invalid.
int decode_prev(const uint8_t* begin, const uint8_t* pos) {
  if (pos <= begin) return -1;
  if (pos[-1] < 128) return pos[-1];
  const uint8_t* p = pos - 1;
  int back = 0;
  while (p > begin && (*p & 0xc0) == 0x80 && back < 3) {
    --p;
    ++back;
  }
  const uint8_t* q = p;
  int c = decode(q, pos);
  return (q == pos) ? c : -1;
}

// Step back one UTF-8 scalar from `pos` within [begin, pos). Returns nullptr if at begin.
const uint8_t* step_back_scalar(const uint8_t* begin, const uint8_t* pos) {
  if (pos <= begin) return nullptr;
  if (pos[-1] < 128) return pos - 1;
  const uint8_t* p = pos - 1;
  int back = 0;
  while (p > begin && (*p & 0xc0) == 0x80 && back < 3) {
    --p;
    ++back;
  }
  const uint8_t* q = p;
  int c = decode(q, pos);
  if (c >= 0 && q == pos) return p;
  return pos - 1;
}

void fold(Bytes& set) {
  for (int c = 'A'; c <= 'Z'; ++c)
    if (set[c] || set[c + 32]) set[c] = set[c + 32] = true;
}

bool is_pure_ascii(std::string_view sv) {
  for (unsigned char c : sv) {
    if (c >= 128) return false;
  }
  return true;
}

unsigned count_utf8_scalars(std::string_view sv) {
  unsigned count = 0;
  for (unsigned char c : sv) {
    if ((c & 0xc0) != 0x80) ++count;
  }
  return count;
}

const uint8_t* find_lit_in_line(const uint8_t* cur, const uint8_t* end,
                                const uint8_t* lit, size_t lit_len,
                                bool insensitive) noexcept {
  if (lit_len == 0) return cur;
  const size_t rem = static_cast<size_t>(end - cur);
  if (rem < lit_len) return nullptr;
  if (!insensitive) {
    const uint8_t first = lit[0];
    const uint8_t* p = cur;
    const uint8_t* limit = end - lit_len + 1;
    while (p < limit) {
      p = static_cast<const uint8_t*>(std::memchr(p, first, static_cast<size_t>(limit - p)));
      if (!p) return nullptr;
      if (lit_len == 1 || std::memcmp(p, lit, lit_len) == 0) return p;
      ++p;
    }
    return nullptr;
  }
  const uint8_t f_lo = ascii_lower_byte(lit[0]);
  const uint8_t* limit = end - lit_len + 1;
  for (const uint8_t* p = cur; p < limit; ++p) {
    if (ascii_lower_byte(*p) == f_lo && (lit_len == 1 || bytes_eq_ci(p, lit, lit_len))) {
      return p;
    }
  }
  return nullptr;
}

struct Filter {
  TrigramQuery query;
  std::vector<std::string> anchors;
  bool exact = false;

  size_t strength() const {
    if (anchors.empty()) return 0;
    size_t shortest = anchors.front().size();
    for (const auto& s : anchors) shortest = std::min(shortest, s.size());
    return shortest * max_anchors / anchors.size();
  }
};
}  // namespace

struct Regex::WideClass {
  bool negated = false;
  std::vector<Range> ranges;
  std::string properties;

  bool matches(int c) const {
    for (auto r : ranges)
      if (r.lo <= c && c <= r.hi) return !negated;
    for (char code : properties) {
      const int lower = code | 32;
      bool member = lower == 'd' ? contains(digits, c) : lower == 's' ? contains(spaces, c) : word(c);
      if (member == (code == lower)) return !negated;
    }
    return negated;
  }
};

struct Regex::Node {
  enum Kind { Text, Class, Assertion, Concat, Alt, Repeat, Capture, Backref, Lookahead, Lookbehind } kind;
  std::string text;
  Bytes bytes;
  std::shared_ptr<WideClass> wide;
  WideClass& unicode() {
    if (!wide) wide = std::make_shared<WideClass>();
    return *wide;
  }
  Op assertion = Begin;
  unsigned min = 0, max = 0;
  bool lazy = false;
  bool positive = true;
  uint16_t group_id = 0;
  uint16_t lb_min = 0, lb_max = 0;
  std::vector<Node> children;

  explicit Node(Kind kind) : kind(kind) {}

  bool uses_pcre_features() const {
    if (kind == Backref || kind == Lookahead || kind == Lookbehind) return true;
    for (const auto& ch : children) {
      if (ch.uses_pcre_features()) return true;
    }
    return false;
  }

  std::string_view leading_text() const {
    if (kind == Text) return text.find('\n') == text.npos ? std::string_view(text) : std::string_view{};
    if (kind == Capture && !children.empty()) return children.front().leading_text();
    if (kind == Concat && !children.empty()) return children.front().leading_text();
    return {};
  }

  std::string_view trailing_text() const {
    if (kind == Text) return text.find('\n') == text.npos ? std::string_view(text) : std::string_view{};
    if (kind == Capture && !children.empty()) return children.front().trailing_text();
    if (kind == Concat && !children.empty()) return children.back().trailing_text();
    return {};
  }

  // Both filters are necessary conditions. A nullable branch must disable
  // pruning for its whole disjunction, but not for adjacent required terms.
  Filter filter() const {
    if (kind == Text) {
      Filter f;
      if (text.size() >= 3) f.query = {TrigramQuery::Literal, text, {}};
      if (text.find('\n') == text.npos) {
        f.anchors.push_back(text);
        f.exact = true;
      }
      return f;
    }
    if (kind == Capture) {
      return children.empty() ? Filter{} : children.front().filter();
    }
    if (kind == Lookahead || kind == Lookbehind) {
      if (!positive || children.empty()) return {};
      auto f = children.front().filter();
      f.exact = false;
      return f;
    }
    if (kind == Backref) return {};
    if (kind == Repeat && min) {
      auto f = children.front().filter();
      f.exact &= min == 1;
      return f;
    }
    if (kind != Concat && kind != Alt) return {};
    Filter f;
    const bool either = kind == Alt;
    bool all_docs = false, unanchored = false;
    f.exact = either;
    f.query.kind = either ? TrigramQuery::Or : TrigramQuery::And;
    for (size_t i = 0; i < children.size(); ++i) {
      const Node& child = children[i];
      auto term = child.filter();
      if (term.query.kind != TrigramQuery::All)
        f.query.children.push_back(std::move(term.query));
      else if (either)
        all_docs = true;
      if (either) {
        f.exact &= term.exact;
        unanchored |= term.anchors.empty() || f.anchors.size() + term.anchors.size() > max_anchors;
        if (!unanchored)
          for (auto& s : term.anchors) f.anchors.push_back(std::move(s));
      } else if (term.strength() > f.strength()) {
        f.anchors = std::move(term.anchors);
      }

      // Contiguous literal fusion across positive lookahead/lookbehind boundaries in Concat
      if (!either && i + 1 < children.size()) {
        std::string fused;
        const Node& next_ch = children[i + 1];
        if (next_ch.kind == Lookahead && next_ch.positive && !next_ch.children.empty()) {
          auto a = child.trailing_text();
          auto b = next_ch.children.front().leading_text();
          if (!a.empty() && !b.empty()) {
            fused.reserve(a.size() + b.size());
            fused.append(a);
            fused.append(b);
          }
        } else if (child.kind == Lookbehind && child.positive && !child.children.empty()) {
          auto a = child.children.front().trailing_text();
          auto b = next_ch.leading_text();
          if (!a.empty() && !b.empty()) {
            fused.reserve(a.size() + b.size());
            fused.append(a);
            fused.append(b);
          }
        }
        if (!fused.empty()) {
          if (fused.size() >= 3) {
            f.query.children.push_back({TrigramQuery::Literal, fused, {}});
          }
          Filter ff;
          ff.anchors.push_back(std::move(fused));
          if (ff.strength() > f.strength()) f.anchors = std::move(ff.anchors);
        }
      }
    }
    if (unanchored) {
      f.anchors.clear();
      f.exact = false;
    }
    if (all_docs || f.query.children.empty())
      f.query = {};
    else if (f.query.children.size() == 1) {
      auto only = std::move(f.query.children.front());
      f.query = std::move(only);
    }
    return f;
  }
  struct LengthBounds {
    unsigned min_s = 0;
    unsigned max_s = 0;
  };

  LengthBounds measure_lookbehind() const {
    switch (kind) {
      case Text: {
        const unsigned cnt = count_utf8_scalars(text);
        if (cnt > max_lookbehind_scalars)
          throw std::invalid_argument("Invalid regex: lookbehind too long");
        return {cnt, cnt};
      }
      case Class:
        return {1, 1};
      case Assertion:
      case Lookahead:
      case Lookbehind:
        return {0, 0};
      case Capture:
        return children.empty() ? LengthBounds{0, 0} : children.front().measure_lookbehind();
      case Backref:
        throw std::invalid_argument("Invalid regex: backreference inside lookbehind not supported");
      case Concat: {
        unsigned lo = 0, hi = 0;
        for (const auto& ch : children) {
          auto b = ch.measure_lookbehind();
          lo += b.min_s;
          hi += b.max_s;
          if (hi > max_lookbehind_scalars)
            throw std::invalid_argument("Invalid regex: lookbehind too long");
        }
        return {lo, hi};
      }
      case Alt: {
        if (children.empty()) return {0, 0};
        auto b0 = children.front().measure_lookbehind();
        unsigned lo = b0.min_s, hi = b0.max_s;
        for (size_t i = 1; i < children.size(); ++i) {
          auto b = children[i].measure_lookbehind();
          lo = std::min(lo, b.min_s);
          hi = std::max(hi, b.max_s);
        }
        return {lo, hi};
      }
      case Repeat: {
        if (max == unlimited)
          throw std::invalid_argument("Invalid regex: unbounded lookbehind");
        auto b = children.front().measure_lookbehind();
        if (max > 0 && b.max_s > max_lookbehind_scalars / max)
          throw std::invalid_argument("Invalid regex: lookbehind too long");
        return {min * b.min_s, max * b.max_s};
      }
    }
    return {0, 0};
  }

  void validate_backrefs(uint16_t max_group) const {
    if (kind == Backref) {
      if (group_id == 0 || group_id > max_group || group_id >= Regex::max_captures) {
        throw std::invalid_argument("Invalid regex: backreference to non-existent group");
      }
    }
    for (const auto& ch : children) ch.validate_backrefs(max_group);
  }

  bool is_word_class() const {
    return kind == Class && wide && !wide->negated && wide->ranges.empty() && wide->properties == "w";
  }

  bool is_space_class() const {
    return kind == Class && wide && !wide->negated && wide->ranges.empty() && wide->properties == "s";
  }

  // Match `\w+`, `\w{m,}`, `[A-Za-z_]{4,}`, or any repetition of an ASCII subset of `\w`.
  bool match_word_repeat(uint32_t& out_min, uint32_t& out_max,
                         std::bitset<128>& out_bytes, bool& out_is_full_word) const {
    if (kind != Repeat || min < 1 || children.size() != 1) return false;
    const Node& ch = children.front();
    if (ch.is_word_class()) {
      out_min = min;
      out_max = (max == unlimited) ? UINT32_MAX : max;
      out_bytes.reset();
      for (int c = 0; c < 128; ++c) {
        if ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_') {
          out_bytes.set(static_cast<size_t>(c));
        }
      }
      out_is_full_word = true;
      return true;
    }
    if (ch.kind == Class && !ch.wide && ch.bytes.any()) {
      // Must be a strict/non-strict subset of ASCII word characters so \b aligns with word boundaries.
      for (int c = 0; c < 128; ++c) {
        if (ch.bytes[static_cast<size_t>(c)]) {
          const bool is_w = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
                            (c >= 'A' && c <= 'Z') || c == '_';
          if (!is_w) return false;
        }
      }
      out_min = min;
      out_max = (max == unlimited) ? UINT32_MAX : max;
      out_bytes = ch.bytes;
      out_is_full_word = false;
      return true;
    }
    return false;
  }

  bool is_plus_word() const {
    return kind == Repeat && min == 1 && max == unlimited && children.size() == 1 &&
           children.front().is_word_class();
  }

  bool is_plus_space() const {
    return kind == Repeat && min == 1 && max == unlimited && children.size() == 1 &&
           children.front().is_space_class();
  }

  std::string extract_lead_literal(bool& anchored_start) const {
    if (kind == Text) {
      return (text.find('\n') == text.npos) ? text : std::string{};
    }
    if (kind == Capture && !children.empty()) {
      return children.front().extract_lead_literal(anchored_start);
    }
    if (kind == Repeat && min >= 1 && !children.empty()) {
      return children.front().extract_lead_literal(anchored_start);
    }
    if (kind == Concat) {
      for (const auto& ch : children) {
        if (ch.kind == Assertion) {
          if (ch.assertion == Begin) anchored_start = true;
          continue;
        }
        if (ch.kind == Lookahead || ch.kind == Lookbehind) continue;
        return ch.extract_lead_literal(anchored_start);
      }
    }
    return {};
  }
};

struct Regex::Parser {
  std::string_view pattern;
  bool insensitive;
  bool pcre;
  size_t pos = 0;
  uint16_t num_captures = 0;

  [[noreturn]] void error(const char* message) const {
    throw std::invalid_argument("Invalid regex at byte " + std::to_string(pos) + ": " + message);
  }
  int peek() const { return pos == pattern.size() ? -1 : uint8_t(pattern[pos]); }
  bool eat(char c) {
    if (peek() != c) return false;
    ++pos;
    return true;
  }
  unsigned number() {
    if (!digit(peek())) error("expected repetition count");
    unsigned n = 0;
    while (digit(peek())) {
      n = n * 10 + (pattern[pos++] - '0');
      if (n > Regex::max_repeat_count) error("repetition count exceeds maximum (256)");
    }
    return n;
  }

  // Return a scalar, or -1 for a class escape.
  int character(Node& node) {
    if (!eat('\\')) {
      if (peek() == -1) error("expected character");
      const auto* base = reinterpret_cast<const uint8_t*>(pattern.data());
      auto p = base + pos;
      int scalar = decode(p, base + pattern.size());
      if (scalar < 0) error("invalid UTF-8");
      pos = p - base;
      return scalar;
    }
    if (peek() == -1) error("trailing backslash");
    const int c = uint8_t(pattern[pos++]);
    switch (c) {
      case 'n':
        return '\n';
      case 't':
        return '\t';
      case 'r':
        return '\r';
      case 'd':
      case 'D':
      case 's':
      case 'S':
      case 'w':
      case 'W': {
        const int lower = c | 32;
        node.unicode().properties.push_back(static_cast<char>(c));
        for (int i = 0; i < 128; ++i) {
          const bool member = lower == 'd'   ? digit(i)
                              : lower == 'w' ? word(i)
                                             : (i == ' ' || (i >= 9 && i <= 13));
          if (member == (c == lower)) node.bytes.set(i);
        }
        return -1;
      }
      case 'p':
      case 'P':
        error("Unicode property escapes (\\p{...}/\\P{...}) are not supported");
      default:
        if (c < ' ' || c > '~' || (word(c) && c != '_')) error("unsupported escape");
        return c;
    }
  }
  Node bracket() {
    Node n(Node::Class);
    const bool negated = eat('^');
    bool first = true;
    while (first || !eat(']')) {
      if (peek() == -1) error("unclosed character class");
      first = false;
      int lo = character(n);
      int hi = lo;
      if (peek() == '-' && pos + 1 < pattern.size() && pattern[pos + 1] != ']') {
        ++pos;
        hi = character(n);
        if (lo < 0 || hi < lo) error("invalid character range");
      }
      if (lo >= 0) {
        for (int i = lo; i <= hi && i < 128; ++i) n.bytes.set(i);
        if (hi >= 128) n.unicode().ranges.push_back({lo, hi});
      }
    }
    if (insensitive) fold(n.bytes);
    if (negated) {
      n.bytes.flip();
      n.unicode().negated = true;
    }
    return n;
  }
  Node atom(unsigned depth) {
    if (eat('(')) {
      if (depth >= 100) error("group nesting too deep");
      if (eat('?')) {
        if (eat(':')) {
          auto n = expression(depth + 1);
          if (!eat(')')) error("unclosed group");
          return n;
        }
        if (pcre) {
          if (eat('=')) {
            Node la(Node::Lookahead);
            la.positive = true;
            la.children.push_back(expression(depth + 1));
            if (!eat(')')) error("unclosed group");
            return la;
          }
          if (eat('!')) {
            Node la(Node::Lookahead);
            la.positive = false;
            la.children.push_back(expression(depth + 1));
            if (!eat(')')) error("unclosed group");
            return la;
          }
          if (eat('<')) {
            bool pos_lb = false;
            if (eat('='))
              pos_lb = true;
            else if (eat('!'))
              pos_lb = false;
            else
              error("unsupported group");
            Node lb(Node::Lookbehind);
            lb.positive = pos_lb;
            lb.children.push_back(expression(depth + 1));
            if (!eat(')')) error("unclosed group");
            auto bounds = lb.children.front().measure_lookbehind();
            lb.lb_min = static_cast<uint16_t>(bounds.min_s);
            lb.lb_max = static_cast<uint16_t>(bounds.max_s);
            return lb;
          }
        }
        error("unsupported group");
      }
      if (pcre) {
        const uint16_t gid = ++num_captures;
        auto inner = expression(depth + 1);
        if (!eat(')')) error("unclosed group");
        if (gid < max_captures) {
          Node cap(Node::Capture);
          cap.group_id = gid;
          cap.children.push_back(std::move(inner));
          return cap;
        }
        return inner;
      }
      auto n = expression(depth + 1);
      if (!eat(')')) error("unclosed group");
      return n;
    }
    if (eat('[')) return bracket();
    Node n(Node::Assertion);
    if (eat('^')) return n;
    if (eat('$')) {
      n.assertion = End;
      return n;
    }
    if (peek() == '\\' && pos + 1 < pattern.size()) {
      const char nxt = pattern[pos + 1];
      if (nxt == 'b' || nxt == 'B') {
        n.assertion = nxt == 'b' ? Boundary : NonBoundary;
        pos += 2;
        return n;
      }
      if (nxt >= '1' && nxt <= '9') {
        if (!pcre) error("backreferences require -P (PCRE) mode");
        Node br(Node::Backref);
        br.group_id = static_cast<uint16_t>(nxt - '0');
        pos += 2;
        return br;
      }
    }
    n.kind = Node::Class;
    if (eat('.')) {
      n.bytes.set().reset('\n');
      n.unicode().negated = true;
      return n;
    }
    if (peek() == '*' || peek() == '+' || peek() == '?' || peek() == '{')
      error("quantifier without operand");
    const auto start = pos;
    const int c = character(n);
    if (c >= 0) {
      n.kind = Node::Text;
      if (c >= 128)
        n.text = pattern.substr(start, pos - start);
      else
        n.text.push_back(static_cast<char>(c));
    }
    return n;
  }
  Node term(unsigned depth) {
    auto n = atom(depth);
    Node repeat(Node::Repeat);
    if (eat('*'))
      repeat.max = unlimited;
    else if (eat('+')) {
      repeat.min = 1;
      repeat.max = unlimited;
    } else if (eat('?'))
      repeat.max = 1;
    else if (eat('{')) {
      repeat.min = repeat.max = number();
      if (eat(',')) repeat.max = peek() == '}' ? unlimited : number();
      if (!eat('}') || repeat.max < repeat.min) error("invalid repetition range");
    } else
      return n;
    repeat.lazy = eat('?');
    repeat.children.push_back(std::move(n));
    return repeat;
  }
  Node expression(unsigned depth) {
    Node alt(Node::Alt);
    do {
      Node seq(Node::Concat);
      while (peek() != -1 && peek() != ')' && peek() != '|') {
        auto n = term(depth);
        if (n.kind == Node::Text && !seq.children.empty() && seq.children.back().kind == Node::Text)
          seq.children.back().text += n.text;
        else
          seq.children.push_back(std::move(n));
      }
      if (seq.children.size() == 1)
        alt.children.push_back(std::move(seq.children.front()));
      else
        alt.children.push_back(std::move(seq));
    } while (eat('|'));
    if (alt.children.size() == 1) return std::move(alt.children.front());
    return alt;
  }
};

uint32_t Regex::emit(State state) {
  if (states_.size() >= max_states) throw std::invalid_argument("Invalid regex: program too large");
  states_.push_back(state);
  return static_cast<uint32_t>(states_.size() - 1);
}

// Emit backwards so every fragment already knows its continuation.
uint32_t Regex::compile(const Node& n, uint32_t next) {
  if (++work_ > max_states * 4) throw std::invalid_argument("Invalid regex: expansion too large");
  switch (n.kind) {
    case Node::Text: {
      auto base = reinterpret_cast<const uint8_t*>(n.text.data());
      auto end = base + n.text.size();
      while (end > base) {
        auto start = end - 1;
        while (start > base && (*start & 0xc0) == 0x80) --start;
        auto p = start;
        int c = decode(p, end);
        State s{Consume, next};
        if (c < 128) {
          s.bytes.set(c);
          if (insensitive_) fold(s.bytes);
        } else {
          auto wide = std::make_shared<WideClass>();
          wide->ranges.push_back({c, c});
          s.wide = std::move(wide);
        }
        next = emit(s);
        end = start;
      }
      break;
    }
    case Node::Class:
      return emit({Consume, next, 0, n.bytes, n.wide});
    case Node::Assertion:
      return emit({n.assertion, next});
    case Node::Capture:
      return n.children.empty() ? next : compile(n.children.front(), next);
    case Node::Concat:
      for (auto it = n.children.rbegin(); it != n.children.rend(); ++it) next = compile(*it, next);
      break;
    case Node::Alt: {
      auto head = compile(n.children.front(), next);
      for (size_t i = 1; i < n.children.size(); ++i)
        head = emit({Split, head, compile(n.children[i], next)});
      return head;
    }
    case Node::Repeat: {
      const auto& body = n.children.front();
      unsigned required = n.min;
      if (n.max == unlimited) {
        const auto loop = emit({Split, 0, next});
        const auto entry = compile(body, loop);
        states_[loop].next = entry;
        next = required ? entry : loop;
        if (required) --required;
      } else {
        for (unsigned i = n.min; i < n.max; ++i) next = emit({Split, compile(body, next), next});
      }
      for (unsigned i = 0; i < required; ++i) next = compile(body, next);
      break;
    }
    case Node::Backref:
    case Node::Lookahead:
    case Node::Lookbehind:
      throw std::invalid_argument("Invalid regex: PCRE feature requires -P");
  }
  return next;
}

uint32_t Regex::emit_pcre(PcreInst inst) {
  if (pcre_insts_.size() >= max_states) throw std::invalid_argument("Invalid regex: program too large");
  pcre_insts_.push_back(std::move(inst));
  return static_cast<uint32_t>(pcre_insts_.size() - 1);
}

uint32_t Regex::add_lit(std::string_view sv) {
  const uint32_t off = static_cast<uint32_t>(lit_pool_.size());
  lit_pool_.append(sv.data(), sv.size());
  return off;
}

uint32_t Regex::compile_pcre(const Node& n, uint32_t next) {
  if (++work_ > max_states * 4) throw std::invalid_argument("Invalid regex: expansion too large");
  switch (n.kind) {
    case Node::Text: {
      if (n.text.empty()) return next;
      if (!insensitive_ || is_pure_ascii(n.text)) {
        PcreInst inst;
        inst.op = PcreLiteral;
        inst.next = next;
        inst.lit_off = add_lit(n.text);
        inst.lit_len = static_cast<uint32_t>(n.text.size());
        return emit_pcre(std::move(inst));
      }
      auto base = reinterpret_cast<const uint8_t*>(n.text.data());
      auto end = base + n.text.size();
      while (end > base) {
        auto start = end - 1;
        while (start > base && (*start & 0xc0) == 0x80) --start;
        auto p = start;
        int c = decode(p, end);
        PcreInst inst;
        inst.op = PcreConsume;
        inst.next = next;
        if (c < 128) {
          inst.bytes.set(c);
          if (insensitive_) fold(inst.bytes);
        } else {
          auto wide = std::make_shared<WideClass>();
          wide->ranges.push_back({c, c});
          inst.wide = std::move(wide);
        }
        next = emit_pcre(std::move(inst));
        end = start;
      }
      return next;
    }
    case Node::Class: {
      PcreInst inst;
      inst.op = PcreConsume;
      inst.next = next;
      inst.bytes = n.bytes;
      inst.wide = n.wide;
      return emit_pcre(std::move(inst));
    }
    case Node::Assertion: {
      PcreInst inst;
      inst.next = next;
      switch (n.assertion) {
        case Begin:
          inst.op = PcreBegin;
          break;
        case End:
          inst.op = PcreEnd;
          break;
        case Boundary:
          inst.op = PcreBoundary;
          break;
        case NonBoundary:
          inst.op = PcreNonBoundary;
          break;
        default:
          inst.op = PcreBegin;
          break;
      }
      return emit_pcre(std::move(inst));
    }
    case Node::Capture: {
      if (n.children.empty()) return next;
      PcreInst end_cap;
      end_cap.op = PcreSaveEnd;
      end_cap.next = next;
      end_cap.aux = n.group_id;
      uint32_t after = emit_pcre(std::move(end_cap));
      uint32_t body = compile_pcre(n.children.front(), after);
      PcreInst start_cap;
      start_cap.op = PcreSaveStart;
      start_cap.next = body;
      start_cap.aux = n.group_id;
      return emit_pcre(std::move(start_cap));
    }
    case Node::Backref: {
      PcreInst inst;
      inst.op = PcreBackref;
      inst.next = next;
      inst.aux = n.group_id;
      return emit_pcre(std::move(inst));
    }
    case Node::Lookahead: {
      PcreInst inst;
      inst.op = n.positive ? PcreLookaheadPos : PcreLookaheadNeg;
      inst.next = next;
      const auto& sub = n.children.front();
      if (sub.kind == Node::Text && !sub.text.empty() && (!insensitive_ || is_pure_ascii(sub.text))) {
        inst.lit_off = add_lit(sub.text);
        inst.lit_len = static_cast<uint32_t>(sub.text.size());
      } else {
        uint32_t sub_match = emit_pcre({PcreMatch});
        inst.other = compile_pcre(sub, sub_match);
      }
      return emit_pcre(std::move(inst));
    }
    case Node::Lookbehind: {
      PcreInst inst;
      inst.op = n.positive ? PcreLookbehindPos : PcreLookbehindNeg;
      inst.next = next;
      inst.aux = n.lb_min;
      inst.aux2 = n.lb_max;
      const auto& sub = n.children.front();
      if (sub.kind == Node::Text && !sub.text.empty() && (!insensitive_ || is_pure_ascii(sub.text))) {
        inst.lit_off = add_lit(sub.text);
        inst.lit_len = static_cast<uint32_t>(sub.text.size());
      } else {
        uint32_t sub_match = emit_pcre({PcreMatch});
        inst.other = compile_pcre(sub, sub_match);
      }
      return emit_pcre(std::move(inst));
    }
    case Node::Concat:
      for (auto it = n.children.rbegin(); it != n.children.rend(); ++it) next = compile_pcre(*it, next);
      return next;
    case Node::Alt: {
      // Preserve left-to-right PCRE2 branch priority!
      uint32_t head = compile_pcre(n.children.back(), next);
      for (size_t i = n.children.size() - 1; i > 0; --i) {
        uint32_t lhs = compile_pcre(n.children[i - 1], next);
        PcreInst sp;
        sp.op = PcreSplit;
        sp.next = lhs;
        sp.other = head;
        head = emit_pcre(std::move(sp));
      }
      return head;
    }
    case Node::Repeat: {
      const auto& body = n.children.front();
      unsigned required = n.min;
      if (n.max == unlimited) {
        if (loop_slots_ >= 4096) throw std::invalid_argument("Invalid regex: too many loops");
        const uint16_t slot = loop_slots_++;
        PcreInst sp;
        sp.op = PcreSplit;
        sp.next = 0;
        sp.other = next;
        const uint32_t loop = emit_pcre(std::move(sp));
        const uint32_t body_pc = compile_pcre(body, loop);
        PcreInst chk;
        chk.op = PcreLoopCheck;
        chk.next = body_pc;
        chk.aux = slot;
        const uint32_t guarded = emit_pcre(std::move(chk));
        if (n.lazy) {
          pcre_insts_[loop].next = next;
          pcre_insts_[loop].other = guarded;
        } else {
          pcre_insts_[loop].next = guarded;
          pcre_insts_[loop].other = next;
        }
        next = required ? compile_pcre(body, loop) : loop;
        if (required) --required;
      } else {
        for (unsigned i = n.min; i < n.max; ++i) {
          uint32_t b = compile_pcre(body, next);
          PcreInst sp;
          sp.op = PcreSplit;
          if (n.lazy) {
            sp.next = next;
            sp.other = b;
          } else {
            sp.next = b;
            sp.other = next;
          }
          next = emit_pcre(std::move(sp));
        }
      }
      for (unsigned i = 0; i < required; ++i) next = compile_pcre(body, next);
      return next;
    }
  }
  return next;
}

Regex::Regex(std::string_view pattern, bool insensitive, bool pcre)
    : insensitive_(insensitive) {
  Parser parser{pattern, insensitive, pcre};
  if (pattern.size() > max_states) parser.error("pattern too long");
  if (pattern.find('\n') != pattern.npos) parser.error("expected a single-line pattern");
  auto root = parser.expression(0);
  if (parser.peek() != -1) parser.error("unmatched ')'");
  if (pcre) root.validate_backrefs(parser.num_captures);

  use_backtrack_ = pcre && root.uses_pcre_features();

  auto filter = root.filter();
  query_ = std::move(filter.query);
  anchors_ = std::move(filter.anchors);
  exact_ = filter.exact;

  if (!use_backtrack_) {
    start_ = compile(root, emit({Accept}));
    if (anchors_.size() == 1 && root.kind == Node::Concat && !root.children.empty() &&
        root.children.front().kind == Node::Text && root.children.front().text == anchors_.front()) {
      prefix_ = anchors_.front().size();
      after_prefix_ = start_;
      for (uint8_t c : anchors_.front())
        if ((c & 0xc0) != 0x80) after_prefix_ = states_[after_prefix_].next;
      // A loop over every byte except its single exit delimiter can scan
      // directly to that delimiter (e.g. quoted strings and template names).
      const State& body = states_[after_prefix_];
      const State& loop = states_[body.next];
      const State& exit = states_[loop.other];
      if (body.op == Consume && loop.op == Split && loop.next == after_prefix_ && exit.op == Consume &&
          !exit.wide && exit.next == 0 && exit.bytes.count() == 1 && body.bytes == ~exit.bytes &&
          body.wide && body.wide->negated && body.wide->ranges.empty() && body.wide->properties.empty()) {
        for (int i = 0; i < 128; ++i)
          if (exit.bytes[i]) delimiter_ = i;
      }
    }
    return;
  }

  // Exact contiguous literal optimization for pure `Literal(?=Literal)` and `(?<=Literal)Literal`:
  if (root.kind == Node::Concat && root.children.size() == 2) {
    const Node& c0 = root.children[0];
    const Node& c1 = root.children[1];
    std::string combined;
    if (c0.kind == Node::Text && c1.kind == Node::Lookahead && c1.positive &&
        c1.children.size() == 1 && c1.children[0].kind == Node::Text &&
        c0.text.find('\n') == c0.text.npos && c1.children[0].text.find('\n') == c1.children[0].text.npos) {
      combined = c0.text + c1.children[0].text;
    } else if (c0.kind == Node::Lookbehind && c0.positive && c0.children.size() == 1 &&
               c0.children[0].kind == Node::Text && c1.kind == Node::Text &&
               c0.children[0].text.find('\n') == c0.children[0].text.npos && c1.text.find('\n') == c1.text.npos) {
      combined = c0.children[0].text + c1.text;
    }
    if (!combined.empty() && (!insensitive_ || is_pure_ascii(combined))) {
      anchors_.assign(1, combined);
      if (combined.size() >= 3) query_ = {TrigramQuery::Literal, combined, {}};
      exact_ = true;
      return;
    }
  }

  // Detect specialized ASCII-fast-path for `(W{m,n})\s+\1` and `\b(W{m,n})\s+\1\b`
  // where W is `\w` or any ASCII word-character subset like `[A-Za-z_]{4,}`.
  if (root.kind == Node::Concat) {
    uint32_t wmin = 1, wmax = UINT32_MAX;
    std::bitset<128> wbytes{};
    bool wfull = true;
    if (root.children.size() == 3 &&
        root.children[0].kind == Node::Capture && root.children[0].group_id == 1 &&
        root.children[0].children.size() == 1 &&
        root.children[0].children[0].match_word_repeat(wmin, wmax, wbytes, wfull) &&
        root.children[1].is_plus_space() &&
        root.children[2].kind == Node::Backref && root.children[2].group_id == 1) {
      fast_pcre_ = FastWordSpaceBackref;
      fast_word_bounded_ = false;
      fast_word_all_ascii_word_ = wfull;
      fast_word_min_ = wmin;
      fast_word_max_ = wmax;
      fast_word_bytes_ = wbytes;
    } else if (root.children.size() == 5 &&
               root.children[0].kind == Node::Assertion && root.children[0].assertion == Boundary &&
               root.children[1].kind == Node::Capture && root.children[1].group_id == 1 &&
               root.children[1].children.size() == 1 &&
               root.children[1].children[0].match_word_repeat(wmin, wmax, wbytes, wfull) &&
               root.children[2].is_plus_space() &&
               root.children[3].kind == Node::Backref && root.children[3].group_id == 1 &&
               root.children[4].kind == Node::Assertion && root.children[4].assertion == Boundary) {
      fast_pcre_ = FastWordSpaceBackref;
      fast_word_bounded_ = true;
      fast_word_all_ascii_word_ = wfull;
      fast_word_min_ = wmin;
      fast_word_max_ = wmax;
      fast_word_bytes_ = wbytes;
    }
  }

  // Compile general bounded backtracking VM
  uint32_t match_pc = emit_pcre({PcreMatch});
  pcre_start_ = compile_pcre(root, match_pc);
  lead_lit_ = root.extract_lead_literal(anchored_start_);
  if (insensitive_ && !is_pure_ascii(lead_lit_)) lead_lit_.clear();
}

bool Regex::matches(const uint8_t* begin, const uint8_t* end, const uint8_t* hit, Scratch& s) const {
  if (exact_) return true;
  if (use_backtrack_) {
    if (fast_pcre_ == FastWordSpaceBackref) {
      return match_word_space_backref(begin, end, s);
    }
    return simulate_pcre(begin, end, hit, s);
  }
  if (prefix_) {
    // NEON already consumed the first literal. Follow deterministic byte
    // transitions directly. On ambiguity or failure, simulate the suffix
    // once, including overlapping starts, never rescan per occurrence.
    auto pc = after_prefix_;
    auto p = hit + prefix_;
    if (delimiter_ >= 0 && p < end && *p != delimiter_)
      return std::memchr(p + 1, delimiter_, end - (p + 1)) != nullptr;
    for (;;) {
      const auto& state = states_[pc];
      if (state.op == Accept) return true;
      if (p < end && *p >= 128) break;
      if (state.op == Consume && p < end && state.bytes[*p]) {
        pc = state.next;
      } else if (state.op == Split) {
        auto& a = states_[state.next];
        auto& b = states_[state.other];
        if (a.op == Accept || b.op == Accept) return true;
        if (a.op != Consume || b.op != Consume || p == end || a.bytes[*p] == b.bytes[*p]) break;
        pc = a.bytes[*p] ? a.next : b.next;
      } else
        break;
      ++p;
    }
    return simulate(begin, end, hit, s);
  }
  return simulate(begin, end, begin, s);
}

bool Regex::match_word_space_backref(const uint8_t* begin, const uint8_t* end, Scratch& s) const {
  // Bit 0: ASCII word, Bit 1: ASCII space, Bit 2: non-ASCII (>= 128)
  static constexpr std::array<uint8_t, 256> kCls = []() {
    std::array<uint8_t, 256> t{};
    for (int i = 0; i < 128; ++i) {
      if ((i >= '0' && i <= '9') || (i >= 'a' && i <= 'z') || (i >= 'A' && i <= 'Z') || i == '_')
        t[static_cast<size_t>(i)] = 1;
      else if (i == ' ' || (i >= 9 && i <= 13))
        t[static_cast<size_t>(i)] = 2;
    }
    for (int i = 128; i < 256; ++i) t[static_cast<size_t>(i)] = 4;
    return t;
  }();

  bool saw_non_ascii = false;
  const uint8_t* p = begin;
  auto eq_byte = [ci = insensitive_](uint8_t a, uint8_t b) noexcept {
    return ci ? (ascii_lower_byte(a) == ascii_lower_byte(b)) : (a == b);
  };
  auto eq_mem = [ci = insensitive_](const uint8_t* a, const uint8_t* b, size_t n) noexcept {
    return ci ? bytes_eq_ci(a, b, n) : (std::memcmp(a, b, n) == 0);
  };

  while (p < end) {
    // Fast scan to next space (bit 1) or non-ASCII (bit 2)
    while (p < end && (kCls[*p] & 6u) == 0) ++p;
    if (p == end) break;
    if (kCls[*p] == 4u) {
      saw_non_ascii = true;
      ++p;
      continue;
    }
    const uint8_t* ws_start = p;
    const uint8_t* ws_end = p + 1;
    while (ws_end < end && kCls[*ws_end] == 2u) ++ws_end;
    if (ws_end < end && kCls[*ws_end] == 4u) {
      saw_non_ascii = true;
      p = ws_end;
      continue;
    }
    if (ws_start > begin && ws_end < end) {
      const uint8_t lc = kCls[ws_start[-1]];
      const uint8_t rc = kCls[*ws_end];
      if (lc == 4u) {
        saw_non_ascii = true;
      } else if ((lc & rc & 1u) != 0) {
        if (!fast_word_bounded_ && fast_word_min_ == 1 && fast_word_all_ascii_word_ &&
            eq_byte(ws_start[-1], ws_end[0])) return true;
        const uint8_t* l_start = ws_start - 1;
        while (l_start > begin && kCls[l_start[-1]] == 1u) --l_start;
        const uint8_t* r_end = ws_end + 1;
        while (r_end < end && kCls[*r_end] == 1u) ++r_end;

        if (fast_word_bounded_) {
          if ((l_start > begin && kCls[l_start[-1]] == 4u) || (r_end < end && kCls[*r_end] == 4u)) {
            saw_non_ascii = true;
          } else {
            const size_t llen = static_cast<size_t>(ws_start - l_start);
            const size_t rlen = static_cast<size_t>(r_end - ws_end);
            if (llen == rlen && llen >= fast_word_min_ && llen <= fast_word_max_ &&
                eq_mem(l_start, ws_end, llen)) {
              if (fast_word_all_ascii_word_) return true;
              bool ok_cls = true;
              for (const uint8_t* q = l_start; q < ws_start; ++q) {
                if (!fast_word_bytes_[*q]) { ok_cls = false; break; }
              }
              if (ok_cls) return true;
            }
          }
        } else {
          // For unbounded `(W{m,n})\s+\1`, restrict left/right spans to matching class bytes.
          const uint8_t* ls = ws_start;
          const uint8_t* re = ws_end;
          if (fast_word_all_ascii_word_) {
            ls = l_start;
            re = r_end;
          } else {
            while (ls > l_start && fast_word_bytes_[ls[-1]]) --ls;
            while (re < r_end && fast_word_bytes_[*re]) ++re;
          }
          const size_t max_k = std::min<size_t>(
              fast_word_max_,
              std::min<size_t>(static_cast<size_t>(ws_start - ls), static_cast<size_t>(re - ws_end)));
          if (max_k >= fast_word_min_) {
            const uint8_t first_r = ws_end[0];
            const size_t k0 = std::max<size_t>(1u, fast_word_min_);
            for (size_t k = k0; k <= max_k; ++k) {
              if (eq_byte(ws_start[-static_cast<ptrdiff_t>(k)], first_r) &&
                  eq_mem(ws_start - k, ws_end, k)) {
                return true;
              }
            }
          }
        }
      }
    }
    p = ws_end;
  }

  if (saw_non_ascii) {
    return simulate_pcre(begin, end, begin, s);
  }
  return false;
}

bool Regex::run_pcre_vm(uint32_t entry_pc,
                        const uint8_t* begin, const uint8_t* end,
                        const uint8_t* start_pos, const uint8_t* required_end,
                        std::array<Capture, max_captures>& caps,
                        uint32_t& steps_left, unsigned nest_depth,
                        Scratch& s) const {
  if (nest_depth > max_lookaround_depth || steps_left == 0) {
    exhausted_.store(true, std::memory_order_relaxed);
    return false;
  }
  const size_t base_sp = s.bt_stack.size();
  const size_t base_undo = s.bt_undo.size();
  if (s.bt_loop_pos.size() < loop_slots_) s.bt_loop_pos.resize(loop_slots_, nullptr);

  auto unwind_to = [&](size_t mark) {
    while (s.bt_undo.size() > mark) {
      const auto& u = s.bt_undo.back();
      if (u.kind == 0) {
        caps[u.slot] = u.prev_cap;
      } else {
        s.bt_loop_pos[u.slot] = u.prev_pos;
      }
      s.bt_undo.pop_back();
    }
  };

  uint32_t pc = entry_pc;
  const uint8_t* pos = start_pos;

  for (;;) {
    bool failed = false;
    while (!failed) {
      if (steps_left == 0) {
        exhausted_.store(true, std::memory_order_relaxed);
        unwind_to(base_undo);
        s.bt_stack.resize(base_sp);
        return false;
      }
      --steps_left;

      const PcreInst& inst = pcre_insts_[pc];
      switch (inst.op) {
        case PcreMatch:
          if (!required_end || pos == required_end) {
            // Keep caps as updated on success, but restore loop_pos entries cleanly
            for (size_t i = s.bt_undo.size(); i > base_undo; --i) {
              const auto& u = s.bt_undo[i - 1];
              if (u.kind == 1) s.bt_loop_pos[u.slot] = u.prev_pos;
            }
            s.bt_undo.resize(base_undo);
            s.bt_stack.resize(base_sp);
            return true;
          }
          failed = true;
          break;

        case PcreConsume: {
          if (pos == end) {
            failed = true;
            break;
          }
          const uint8_t* next_pos = pos;
          const int c = decode(next_pos, end);
          if (c >= 0 && (c < 128 ? inst.bytes[c] : inst.wide && inst.wide->matches(c))) {
            pos = next_pos;
            pc = inst.next;
          } else {
            failed = true;
          }
          break;
        }

        case PcreLiteral: {
          const size_t n = inst.lit_len;
          if (static_cast<size_t>(end - pos) < n) {
            failed = true;
            break;
          }
          const auto* lit = reinterpret_cast<const uint8_t*>(lit_pool_.data() + inst.lit_off);
          const bool ok = insensitive_ ? bytes_eq_ci(pos, lit, n) : (std::memcmp(pos, lit, n) == 0);
          if (ok) {
            pos += n;
            pc = inst.next;
          } else {
            failed = true;
          }
          break;
        }

        case PcreSplit:
          if (s.bt_stack.size() < max_backtrack_stack) {
            s.bt_stack.push_back({inst.other, pos, static_cast<uint32_t>(s.bt_undo.size())});
          } else {
            exhausted_.store(true, std::memory_order_relaxed);
            steps_left = 0;
          }
          pc = inst.next;
          break;

        case PcreJump:
          pc = inst.next;
          break;

        case PcreSaveStart:
          s.bt_undo.push_back({0, inst.aux, caps[inst.aux], nullptr});
          caps[inst.aux].start = pos;
          pc = inst.next;
          break;

        case PcreSaveEnd:
          s.bt_undo.push_back({0, inst.aux, caps[inst.aux], nullptr});
          caps[inst.aux].end = pos;
          caps[inst.aux].matched = true;
          pc = inst.next;
          break;

        case PcreBackref: {
          const Capture& cap = caps[inst.aux];
          if (!cap.matched) {
            failed = true;
            break;
          }
          const size_t clen = static_cast<size_t>(cap.end - cap.start);
          if (static_cast<size_t>(end - pos) < clen) {
            failed = true;
            break;
          }
          const bool ok = (clen == 0) ||
                          (insensitive_ ? bytes_eq_ci(pos, cap.start, clen)
                                        : (std::memcmp(pos, cap.start, clen) == 0));
          if (ok) {
            pos += clen;
            pc = inst.next;
          } else {
            failed = true;
          }
          break;
        }

        case PcreBegin:
          if (pos == begin) pc = inst.next;
          else failed = true;
          break;

        case PcreEnd:
          if (pos == end) pc = inst.next;
          else failed = true;
          break;

        case PcreBoundary:
        case PcreNonBoundary: {
          const int prev_c = decode_prev(begin, pos);
          const uint8_t* tmp = pos;
          const int next_c = (pos == end) ? -1 : decode(tmp, end);
          const bool boundary = word(prev_c) != word(next_c);
          if (boundary == (inst.op == PcreBoundary)) pc = inst.next;
          else failed = true;
          break;
        }

        case PcreLookaheadPos:
        case PcreLookaheadNeg: {
          const bool want = (inst.op == PcreLookaheadPos);
          bool ok = false;
          if (inst.lit_len > 0) {
            const size_t n = inst.lit_len;
            if (static_cast<size_t>(end - pos) >= n) {
              const auto* lit = reinterpret_cast<const uint8_t*>(lit_pool_.data() + inst.lit_off);
              ok = insensitive_ ? bytes_eq_ci(pos, lit, n) : (std::memcmp(pos, lit, n) == 0);
            }
          } else {
            auto sub_caps = caps;
            ok = run_pcre_vm(inst.other, begin, end, pos, nullptr, sub_caps, steps_left, nest_depth + 1, s);
            if (ok && want) {
              for (uint16_t g = 1; g < max_captures; ++g) {
                if (sub_caps[g].start != caps[g].start || sub_caps[g].end != caps[g].end ||
                    sub_caps[g].matched != caps[g].matched) {
                  s.bt_undo.push_back({0, g, caps[g], nullptr});
                  caps[g] = sub_caps[g];
                }
              }
            }
          }
          if (ok == want) pc = inst.next;
          else failed = true;
          break;
        }

        case PcreLookbehindPos:
        case PcreLookbehindNeg: {
          const bool want = (inst.op == PcreLookbehindPos);
          bool ok = false;
          if (inst.lit_len > 0) {
            const size_t n = inst.lit_len;
            if (static_cast<size_t>(pos - begin) >= n) {
              const auto* lit = reinterpret_cast<const uint8_t*>(lit_pool_.data() + inst.lit_off);
              ok = insensitive_ ? bytes_eq_ci(pos - n, lit, n) : (std::memcmp(pos - n, lit, n) == 0);
            }
          } else {
            const size_t lb_base = s.lb_starts.size();
            const uint8_t* cur = pos;
            s.lb_starts.push_back(cur);
            for (unsigned k = 1; k <= inst.aux2; ++k) {
              cur = step_back_scalar(begin, cur);
              if (!cur) break;
              s.lb_starts.push_back(cur);
            }
            const size_t avail = s.lb_starts.size() - lb_base - 1;
            for (unsigned k = inst.aux; k <= inst.aux2 && k <= avail; ++k) {
              auto sub_caps = caps;
              const uint8_t* cand_start = s.lb_starts[lb_base + k];
              if (run_pcre_vm(inst.other, begin, end, cand_start, pos, sub_caps, steps_left, nest_depth + 1, s)) {
                ok = true;
                if (want) {
                  for (uint16_t g = 1; g < max_captures; ++g) {
                    if (sub_caps[g].start != caps[g].start || sub_caps[g].end != caps[g].end ||
                        sub_caps[g].matched != caps[g].matched) {
                      s.bt_undo.push_back({0, g, caps[g], nullptr});
                      caps[g] = sub_caps[g];
                    }
                  }
                }
                break;
              }
            }
            s.lb_starts.resize(lb_base);
          }
          if (ok == want) pc = inst.next;
          else failed = true;
          break;
        }

        case PcreLoopCheck:
          if (s.bt_loop_pos[inst.aux] == pos) {
            failed = true;
          } else {
            s.bt_undo.push_back({1, inst.aux, {}, s.bt_loop_pos[inst.aux]});
            s.bt_loop_pos[inst.aux] = pos;
            pc = inst.next;
          }
          break;
      }
    }

    if (s.bt_stack.size() <= base_sp) {
      unwind_to(base_undo);
      return false;
    }
    const Frame f = s.bt_stack.back();
    s.bt_stack.pop_back();
    unwind_to(f.undo_mark);
    pc = f.pc;
    pos = f.pos;
  }
}

bool Regex::simulate_pcre(const uint8_t* begin, const uint8_t* end, const uint8_t* hit, Scratch& s) const {
  s.bt_stack.clear();
  s.bt_undo.clear();
  s.lb_starts.clear();
  if (s.bt_loop_pos.size() < loop_slots_) s.bt_loop_pos.resize(loop_slots_, nullptr);
  std::fill(s.bt_loop_pos.begin(), s.bt_loop_pos.begin() + loop_slots_, nullptr);

  // Unanchored lookaround can require several instructions at every byte,
  // even on an ordinary linear scan. Share one budget across all starts.
  constexpr uint32_t max_bytes = (UINT32_MAX - base_backtrack_steps) / 8;
  uint32_t steps_left = base_backtrack_steps +
      8 * static_cast<uint32_t>(std::min<size_t>(end - begin, max_bytes));
  std::array<Capture, max_captures> caps{};

  if (anchored_start_) {
    return run_pcre_vm(pcre_start_, begin, end, begin, nullptr, caps, steps_left, 0, s);
  }

  if (!lead_lit_.empty()) {
    const auto* lit = reinterpret_cast<const uint8_t*>(lead_lit_.data());
    const size_t lit_len = lead_lit_.size();
    const uint8_t* p = nullptr;
    if (anchors_.size() == 1 && anchors_.front() == lead_lit_ && hit >= begin && hit <= end) {
      p = hit;
    } else {
      p = find_lit_in_line(begin, end, lit, lit_len, insensitive_);
    }
    while (p != nullptr) {
      if (steps_left == 0) {
        exhausted_.store(true, std::memory_order_relaxed);
        return false;
      }
      caps = {};
      if (run_pcre_vm(pcre_start_, begin, end, p, nullptr, caps, steps_left, 0, s)) {
        return true;
      }
      if (p + 1 >= end) break;
      p = find_lit_in_line(p + 1, end, lit, lit_len, insensitive_);
    }
    return false;
  }

  const uint8_t* pos = begin;
  for (;;) {
    if (steps_left == 0) {
      exhausted_.store(true, std::memory_order_relaxed);
      return false;
    }
    caps = {};
    if (run_pcre_vm(pcre_start_, begin, end, pos, nullptr, caps, steps_left, 0, s)) {
      return true;
    }
    if (pos == end) return false;
    const uint8_t* next_pos = pos;
    (void)decode(next_pos, end);
    pos = next_pos;
  }
}

bool Regex::simulate(const uint8_t* begin, const uint8_t* end, const uint8_t* pos, Scratch& s) const {
  if (s.seen.size() < states_.size()) {
    s.seen.resize(states_.size());
    s.active.reserve(states_.size());
    s.next.reserve(states_.size());
    s.stack.reserve(states_.size());
  }
  s.active.clear();
  s.stack.clear();
  int previous = -1;
  for (;;) {
    auto following = pos;
    const int c = pos == end ? -1 : decode(following, end);
    if (++s.generation == 0) {
      std::fill(s.seen.begin(), s.seen.end(), 0);
      ++s.generation;
    }
    // Deduplicate before expanding epsilon edges, including nullable loops.
    auto enqueue = [&](uint32_t pc) {
      if (s.seen[pc] != s.generation) {
        s.seen[pc] = s.generation;
        s.stack.push_back(pc);
      }
    };
    enqueue(start_);
    for (auto pc : s.active) enqueue(pc);
    s.next.clear();
    while (!s.stack.empty()) {
      auto pc = s.stack.back();
      s.stack.pop_back();
      const auto& state = states_[pc];
      switch (state.op) {
        case Accept:
          return true;
        case Consume:
          if (c >= 0 && (c < 128 ? state.bytes[c] : state.wide && state.wide->matches(c)))
            s.next.push_back(state.next);
          break;
        case Split:
          enqueue(state.next);
          enqueue(state.other);
          break;
        case Begin:
          if (pos == begin) enqueue(state.next);
          break;
        case End:
          if (pos == end) enqueue(state.next);
          break;
        case Boundary:
        case NonBoundary: {
          const bool boundary = word(previous) != word(c);
          if (boundary == (state.op == Boundary)) enqueue(state.next);
          break;
        }
      }
    }
    if (pos == end) return false;
    previous = c;
    pos = following;
    s.active.swap(s.next);
  }
}
}  // namespace splm::fast::detail
