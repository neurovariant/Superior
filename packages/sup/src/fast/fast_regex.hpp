#pragma once

#include <array>
#include <atomic>
#include <bitset>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace splm::fast::detail {

// A literal stands for the intersection of all its folded trigrams.
// ALL means the index cannot safely exclude any document.
struct TrigramQuery {
  enum Kind { All, Literal, And, Or } kind = All;
  std::string literal;
  std::vector<TrigramQuery> children;
};

// Workers share one program and report resource exhaustion on that search.
// Each worker owns its own scratch buffers.
class Regex {
 public:
  static constexpr size_t max_anchors = 8;
  static constexpr size_t max_captures = 10;  // 0 unused; 1..9 numbered capturing groups
  static constexpr unsigned max_repeat_count = 256;

  struct Capture {
    const uint8_t* start = nullptr;
    const uint8_t* end = nullptr;
    bool matched = false;
  };
  struct UndoEntry {
    uint16_t kind = 0;  // 0 = capture restore, 1 = loop pos restore
    uint16_t slot = 0;
    Capture prev_cap{};
    const uint8_t* prev_pos = nullptr;
  };
  struct Frame {
    uint32_t pc = 0;
    const uint8_t* pos = nullptr;
    uint32_t undo_mark = 0;
  };
  struct Scratch {
    std::vector<uint32_t> active, next, stack, seen;
    uint32_t generation = 0;
    // Reusable scratch for -P bounded backtracking VM (zero per-line heap allocs)
    std::vector<Frame> bt_stack;
    std::vector<UndoEntry> bt_undo;
    std::vector<const uint8_t*> bt_loop_pos;
    std::vector<const uint8_t*> lb_starts;
  };

  Regex(std::string_view pattern, bool insensitive, bool pcre = false);
  const TrigramQuery& query() const { return query_; }
  const std::vector<std::string>& anchors() const { return anchors_; }
  const std::vector<std::string>& required_literals() const { return required_literals_; }
  bool is_case_insensitive() const { return insensitive_; }
  bool needs_line_start() const {
    return !exact_ && !(prefix_ && anchors_.size() == 1 && anchors_.front() == prefix_lit_ &&
                        required_literals_.size() <= 1 && !anchored_begin_);
  }
  bool exceeded_limit() const { return exhausted_.load(std::memory_order_relaxed); }
  bool matches(const uint8_t* begin, const uint8_t* end, const uint8_t* hit, Scratch& scratch) const;

 private:
  struct Node;
  struct WideClass;
  struct Parser;
  enum Op { Consume, Split, Begin, End, Boundary, NonBoundary, Accept };
  struct State {
    Op op;
    uint32_t next = 0, other = 0;
    std::bitset<128> bytes{};
    std::shared_ptr<const WideClass> wide{};
  };

  enum PcreOp : uint8_t {
    PcreMatch,
    PcreConsume,
    PcreLiteral,
    PcreSplit,
    PcreJump,
    PcreSaveStart,
    PcreSaveEnd,
    PcreBackref,
    PcreBegin,
    PcreEnd,
    PcreBoundary,
    PcreNonBoundary,
    PcreLookaheadPos,
    PcreLookaheadNeg,
    PcreLookbehindPos,
    PcreLookbehindNeg,
    PcreLoopCheck,
  };
  struct PcreInst {
    PcreOp op = PcreMatch;
    uint32_t next = 0;
    uint32_t other = 0;
    uint32_t lit_off = 0;
    uint32_t lit_len = 0;
    uint16_t aux = 0;
    uint16_t aux2 = 0;
    std::bitset<128> bytes{};
    std::shared_ptr<const WideClass> wide{};
  };

  enum FastPcreKind : uint8_t {
    FastNone = 0,
    FastWordSpaceBackref = 1,
  };

  uint32_t emit(State state);
  uint32_t compile(const Node& node, uint32_t next);
  bool simulate(const uint8_t* begin, const uint8_t* end, const uint8_t* pos, Scratch& scratch) const;
  bool simulate_anchored(const uint8_t* begin, const uint8_t* end, const uint8_t* pos,
                         uint32_t entry_pc, Scratch& scratch) const;

  uint32_t emit_pcre(PcreInst inst);
  uint32_t add_lit(std::string_view sv);
  uint32_t compile_pcre(const Node& node, uint32_t next);
  bool run_pcre_vm(uint32_t entry_pc,
                   const uint8_t* begin, const uint8_t* end,
                   const uint8_t* start_pos, const uint8_t* required_end,
                   std::array<Capture, max_captures>& caps,
                   uint32_t& steps_left, unsigned nest_depth,
                   Scratch& s) const;
  bool simulate_pcre(const uint8_t* begin, const uint8_t* end, const uint8_t* hit, Scratch& scratch) const;
  bool match_word_space_backref(const uint8_t* begin, const uint8_t* end, Scratch& scratch) const;

  // Thompson NFA state (used for all -E patterns and -P patterns without lookarounds/backrefs)
  std::vector<State> states_;
  uint32_t start_ = 0;
  unsigned work_ = 0;
  bool insensitive_;
  TrigramQuery query_;
  std::vector<std::string> anchors_;
  std::vector<std::string> required_literals_;
  bool exact_ = false;
  bool anchored_begin_ = false;
  std::string prefix_lit_;
  size_t prefix_ = 0;
  uint32_t after_prefix_ = 0;
  int delimiter_ = -1;

  // Bounded -P VM state (only populated when the pattern uses lookarounds or backrefs).
  mutable std::atomic<bool> exhausted_{false};
  bool use_backtrack_ = false;
  std::vector<PcreInst> pcre_insts_;
  std::string lit_pool_;
  uint32_t pcre_start_ = 0;
  uint16_t loop_slots_ = 0;
  bool anchored_start_ = false;
  std::string lead_lit_;
  FastPcreKind fast_pcre_ = FastNone;
  bool fast_word_bounded_ = false;
  bool fast_word_all_ascii_word_ = true;
  uint32_t fast_word_min_ = 1;
  uint32_t fast_word_max_ = UINT32_MAX;
  std::bitset<128> fast_word_bytes_{};
};

// Smart-case helper: returns true if `pattern` contains an uppercase ASCII or Unicode letter,
// ignoring regex escape sequences (\D, \S, \W, \B, \A, \Z, \p{...}, \P{...}, \xHH, \u{...})
// and group introducers ((?P<name>, (?<name>, (?ims)) when `fixed_strings` is false.
bool pattern_has_uppercase(std::string_view pattern, bool fixed_strings) noexcept;

}  // namespace splm::fast::detail
