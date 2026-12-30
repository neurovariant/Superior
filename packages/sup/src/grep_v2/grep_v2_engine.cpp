#include "splm/grep_v2.hpp"
#include "splm/fast/path_filter.hpp"
#include "aot_policy.hpp"
#include "index_v2.hpp"
#include "scan_schedules.hpp"
#include "../fast/fast_regex.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <dirent.h>
#include <exception>
#include <fcntl.h>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <semaphore>
#include <stdexcept>
#include <sys/mman.h>
#include <sys/stat.h>
#if defined(__APPLE__)
#include <sys/attr.h>
#include <sys/vnode.h>
#endif
#include <thread>
#include <unistd.h>

namespace splm::grep_v2 {

namespace {

using Clock = std::chrono::steady_clock;

uint32_t bucket_log2(uint64_t v) noexcept {
  if (v == 0) return 0;
  uint32_t b = 1;
  while (v > 1 && b < 30) {
    v >>= 1;
    ++b;
  }
  return b;
}

uint32_t bucket_rarity(uint32_t r) noexcept {
  if (r <= 5) return 0;   // whitespace / etaoin
  if (r <= 15) return 1;  // common C++ punct/letters
  if (r <= 40) return 2;  // medium lowercase
  if (r <= 60) return 3;  // digits / operators
  if (r <= 75) return 4;  // rare lowercase / common uppercase
  return 5;               // rare uppercase / rare symbols
}

uint32_t bucket_len(uint32_t len) noexcept {
  if (len <= 1) return 1;
  if (len == 2) return 2;
  if (len == 3) return 3;
  if (len <= 6) return 4;
  if (len <= 12) return 8;
  if (len <= 24) return 16;
  return 32;
}

const char* mode_code(SearchMode m) noexcept {
  switch (m) {
    case SearchMode::LiveFile: return "lf";
    case SearchMode::LiveDir: return "ld";
    case SearchMode::IdxCompact: return "ic";
    case SearchMode::IdxSnapshot: return "is";
    case SearchMode::IdxSnapshotLz4: return "il";
    case SearchMode::IdxSnapshotLine: return "ia";
  }
  return "ld";
}

const char* out_code(OutputMode o) noexcept {
  switch (o) {
    case OutputMode::Lines: return "l";
    case OutputMode::Count: return "c";
    case OutputMode::Files: return "f";
  }
  return "l";
}

inline bool is_binary_prefix(const uint8_t* buf, size_t len) noexcept {
  return std::memchr(buf, 0, std::min<size_t>(len, 65536)) != nullptr;
}

inline bool has_non_ascii_byte(std::string_view s) noexcept {
  for (unsigned char c : s) {
    if (c >= 128) return true;
  }
  return false;
}

inline std::string escape_literal_as_regex(std::string_view s) {
  std::string out;
  out.reserve(s.size() + 8);
  for (char ch : s) {
    switch (ch) {
      case '\\': case '.': case '^': case '$': case '*': case '+': case '?':
      case '(': case ')': case '[': case ']': case '{': case '}': case '|':
        out.push_back('\\');
        break;
      default:
        break;
    }
    out.push_back(ch);
  }
  return out;
}

inline bool is_word_byte(uint8_t c) noexcept {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
         (c >= '0' && c <= '9') || c == '_';
}

inline std::string_view truncate_line_utf8(std::string_view text,
                                           size_t max_chars,
                                           std::string& scratch,
                                           bool* was_truncated = nullptr) {
  if (max_chars == 0 || text.size() <= max_chars) return text;
  if (was_truncated) *was_truncated = true;
  size_t cut = max_chars;
  size_t back = 0;
  while (cut > 0 && back < 3 && (static_cast<uint8_t>(text[cut]) & 0xC0u) == 0x80u) {
    --cut;
    ++back;
  }
  scratch.clear();
  scratch.reserve(cut + 3);
  scratch.append(text.data(), cut);
  scratch.append("...");
  return scratch;
}

void compact_retained_matches(std::vector<GrepMatch>& vec,
                              size_t cap,
                              std::string& max_path,
                              bool& at_cap,
                              bool force = false) {
  if (cap == 0) return;
  if (!force) {
    if (!at_cap && vec.size() < cap) return;
    if (at_cap && vec.size() < cap * 2) return;
  } else if (vec.size() <= cap) {
    if (vec.size() == cap && !at_cap) {
      std::sort(vec.begin(), vec.end(), [](const GrepMatch& a, const GrepMatch& b) {
        if (a.path != b.path) return a.path < b.path;
        return a.line_no < b.line_no;
      });
      max_path = vec.back().path;
      at_cap = true;
    }
    return;
  }
  std::sort(vec.begin(), vec.end(), [](const GrepMatch& a, const GrepMatch& b) {
    if (a.path != b.path) return a.path < b.path;
    return a.line_no < b.line_no;
  });
  if (vec.size() > cap) vec.resize(cap);
  if (vec.size() == cap) {
    max_path = vec.back().path;
    at_cap = true;
  }
}

inline bool matches_any_prefix(std::string_view rel_path,
                               const std::vector<std::string>& prefixes) noexcept {
  if (prefixes.empty()) return true;
  for (const auto& pref : prefixes) {
    if (pref.empty()) return true;
    if (rel_path == pref) return true;
    if (rel_path.size() > pref.size() && rel_path[pref.size()] == '/' &&
        rel_path.substr(0, pref.size()) == pref) {
      return true;
    }
  }
  return false;
}

// Bounded Output Sink & Reusable Thread Pool
class FdSink {
 public:
  explicit FdSink(int fd) : fd_(fd) {}

  void flush_buffer(std::string& buf) {
    if (buf.empty()) return;
    std::lock_guard<std::mutex> lk(mtx_);
    write_all_locked(buf.data(), buf.size());
    has_written_ = true;
    buf.clear();
    if (buf.capacity() > 256 * 1024) {
      std::string shrink;
      shrink.reserve(64 * 1024);
      buf.swap(shrink);
    }
  }

  void flush_hunk_buffer(std::string& buf) {
    if (buf.empty()) return;
    std::lock_guard<std::mutex> lk(mtx_);
    if (has_written_) {
      write_all_locked("--\n", 3);
    }
    write_all_locked(buf.data(), buf.size());
    has_written_ = true;
    buf.clear();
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
  bool has_written_ = false;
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

struct MatchOutput {
  std::vector<GrepMatch>* matches = nullptr;
  std::string* buffer = nullptr;
  FdSink* sink = nullptr;
  std::atomic<size_t>* global_emitted = nullptr;
  size_t global_cap = 0;
  size_t max_line_chars = 0;
  std::string trunc_scratch;
  static constexpr size_t kFlushThreshold = 64 * 1024;

  MatchOutput() = default;
  MatchOutput(std::vector<GrepMatch>* m, std::string* b = nullptr, FdSink* s = nullptr,
              std::atomic<size_t>* ge = nullptr, size_t gcap = 0, size_t max_lc = 0)
      : matches(m), buffer(b), sink(s), global_emitted(ge), global_cap(gcap), max_line_chars(max_lc) {}
  explicit operator bool() const noexcept { return matches != nullptr || buffer != nullptr; }

  bool global_capped() const noexcept {
    return global_emitted != nullptr && global_cap > 0 &&
           global_emitted->load(std::memory_order_relaxed) >= global_cap;
  }

  bool try_claim_emit() const noexcept {
    if (!global_emitted || global_cap == 0) return true;
    size_t cur = global_emitted->load(std::memory_order_relaxed);
    while (cur < global_cap) {
      if (global_emitted->compare_exchange_weak(cur, cur + 1, std::memory_order_relaxed)) {
        return true;
      }
    }
    return false;
  }

  void append(const LazyPath& lpath, uint32_t line, std::string_view text) {
    const std::string_view path = lpath.resolve();
    bool truncated = false;
    const std::string_view emitted_text =
        (line != 0 && max_line_chars > 0)
            ? truncate_line_utf8(text, max_line_chars, trunc_scratch, &truncated)
            : text;
    if (buffer) {
      buffer->append(path);
      if (line != 0) {
        char number[12];
        char* last = std::to_chars(number, number + sizeof(number), line).ptr;
        buffer->push_back(':');
        buffer->append(number, static_cast<size_t>(last - number));
        buffer->push_back(':');
        buffer->append(emitted_text);
      }
      buffer->push_back('\n');
      if (sink && buffer->size() >= kFlushThreshold) {
        sink->flush_buffer(*buffer);
      }
    } else if (matches) {
      matches->push_back({std::string(path), line, std::string(emitted_text), {}, {}, truncated});
    }
  }
};

struct EmitBridge {
  const LazyPath* lpath;
  MatchOutput* out;
};

void emit_line_cb(void* ctx, uint32_t line_no, const uint8_t* ptr, size_t len) {
  auto* b = static_cast<EmitBridge*>(ctx);
  if (line_no == 0) {
    b->out->append(*b->lpath, 0, {});
  } else {
    b->out->append(*b->lpath, line_no, {reinterpret_cast<const char*>(ptr), len});
  }
}

inline void cpu_relax() noexcept {
#if defined(__aarch64__)
  asm volatile("yield" ::: "memory");
#elif defined(__x86_64__)
  asm volatile("pause" ::: "memory");
#else
  std::this_thread::yield();
#endif
}

struct WorkerScratch {
  std::vector<uint8_t> rbuf;
  detail::DecodeScratch decode_scratch;
  std::vector<uint32_t> cand_lines;
  std::vector<uint32_t> cand_lines_scratch;
  std::string path_cstr_buf;
  splm::fast::detail::Regex::Scratch rx_scratch;
};

// Zero-alloc hybrid-spin resident thread pool:
// Workers spin briefly (~40 us of CPU yield) between back-to-back session queries so dispatch
// takes ~0.4 us (zero ulock_wake syscalls), then sleep at 0% CPU on atomic::wait when idle.
class SessionWorkers {
  using Thunk = void (*)(void*, size_t, WorkerScratch&);

  struct alignas(64) Worker {
    std::atomic<uint64_t> start_gen{0};
    std::atomic<uint64_t> done_gen{0};
    std::atomic<uint32_t> sleeping{0};
    std::atomic<bool> stop{false};
    Thunk thunk = nullptr;
    void* ctx = nullptr;
    WorkerScratch scratch;
    std::jthread thread;

    explicit Worker(size_t id) : thread([this, id] {
      uint64_t seen = 0;
      for (;;) {
        uint64_t cur = start_gen.load(std::memory_order_acquire);
        if (cur == seen) {
          // Brief spin to absorb microsecond inter-query gaps without kernel sleep/wake overhead
          for (int spin = 0; spin < 4000; ++spin) {
            cpu_relax();
            cur = start_gen.load(std::memory_order_acquire);
            if (cur != seen) break;
          }
          if (cur == seen) {
            sleeping.store(1, std::memory_order_release);
            // Re-check after publishing sleeping=1 to prevent missed wakeups
            cur = start_gen.load(std::memory_order_acquire);
            if (cur == seen) {
              start_gen.wait(seen, std::memory_order_acquire);
              cur = start_gen.load(std::memory_order_acquire);
            }
            sleeping.store(0, std::memory_order_relaxed);
          }
        }
        seen = cur;
        if (stop.load(std::memory_order_acquire)) return;
        thunk(ctx, id, scratch);
        done_gen.store(seen, std::memory_order_release);
      }
    }) {}

    ~Worker() {
      stop.store(true, std::memory_order_release);
      const uint64_t next = start_gen.load(std::memory_order_relaxed) + 1;
      start_gen.store(next, std::memory_order_release);
      start_gen.notify_one();
    }
  };

  std::mutex mutex_;
  std::deque<Worker> pool_;
  WorkerScratch main_scratch_;

 public:
  // Persistent reusable query-level buffers (zero per-query malloc/free in sessions)
  std::vector<uint32_t> cand_buf;
  detail::LineAccelPlan line_plan_buf;

  WorkerScratch& main_scratch() noexcept { return main_scratch_; }

  template <typename Fn>
  void run(size_t count, Fn&& fn) {
    if (count <= 1) {
      fn(0, main_scratch_);
      return;
    }
    std::lock_guard<std::mutex> guard(mutex_);
    while (pool_.size() < count - 1) pool_.emplace_back(pool_.size() + 1);

    struct Ctx {
      std::remove_reference_t<Fn>* fn_ptr = nullptr;
      std::array<std::exception_ptr, 16> stack_errs{};
      std::vector<std::exception_ptr> heap_errs{};
      std::exception_ptr* errs = nullptr;
    } ctx{};
    ctx.fn_ptr = &fn;
    if (count <= ctx.stack_errs.size()) {
      ctx.errs = ctx.stack_errs.data();
    } else {
      ctx.heap_errs.resize(count);
      ctx.errs = ctx.heap_errs.data();
    }

    auto thunk = [](void* raw, size_t id, WorkerScratch& sc) {
      auto* c = static_cast<Ctx*>(raw);
      try {
        (*c->fn_ptr)(id, sc);
      } catch (...) {
        c->errs[id] = std::current_exception();
      }
    };

    std::array<uint64_t, 16> stack_gens{};
    std::vector<uint64_t> heap_gens;
    uint64_t* target_gens = (count <= 16) ? stack_gens.data() : (heap_gens.resize(count), heap_gens.data());

    for (size_t i = 0; i < count - 1; ++i) {
      auto& w = pool_[i];
      w.thunk = thunk;
      w.ctx = &ctx;
      const uint64_t next = w.start_gen.load(std::memory_order_relaxed) + 1;
      target_gens[i] = next;
      w.start_gen.store(next, std::memory_order_release);
      if (w.sleeping.load(std::memory_order_acquire) != 0) {
        w.start_gen.notify_one();
      }
    }

    thunk(&ctx, 0, main_scratch_);

    for (size_t i = 0; i < count - 1; ++i) {
      auto& w = pool_[i];
      const uint64_t want = target_gens[i];
      while (w.done_gen.load(std::memory_order_acquire) != want) {
        cpu_relax();
      }
    }

    for (size_t i = 0; i < count; ++i) {
      if (ctx.errs[i]) std::rethrow_exception(ctx.errs[i]);
    }
  }
};

struct PreparedQuery {
  std::string raw_pattern;
  detail::PreparedAnchors literal_anchors;
  std::shared_ptr<const splm::fast::detail::Regex> regex;
  splm::fast::detail::Regex::Scratch rx_scratch;
  std::vector<detail::PreparedAnchors> rx_anchors;
  ScanSchedule scan_sched = ScanSchedule::Neon2Anchor64B;

  PreparedQuery(const std::string& pattern, const GrepV2Options& opts, ScanSchedule sched,
                std::shared_ptr<const splm::fast::detail::Regex> existing_rx = nullptr)
      : raw_pattern(pattern), scan_sched(sched) {
    const bool unicode_ci_literal = !opts.regex && !opts.pcre && opts.case_insensitive && has_non_ascii_byte(pattern);
    if (opts.regex || unicode_ci_literal) {
      const std::string base_pat = unicode_ci_literal ? escape_literal_as_regex(pattern) : pattern;
      const std::string rx_pat = opts.word_regexp
          ? ("(?:^|[^A-Za-z0-9_])(?:" + base_pat + ")(?:$|[^A-Za-z0-9_])")
          : base_pat;
      regex = existing_rx
          ? std::move(existing_rx)
          : std::make_shared<splm::fast::detail::Regex>(rx_pat, opts.case_insensitive, opts.pcre);
      rx_anchors.reserve(regex->anchors().size());
      const bool rx_ci = opts.case_insensitive || regex->is_case_insensitive();
      for (const auto& s : regex->anchors()) {
        rx_anchors.push_back(detail::PreparedAnchors::make(
            reinterpret_cast<const uint8_t*>(s.data()), s.size(), rx_ci));
      }
    } else {
      literal_anchors = detail::PreparedAnchors::make(
          reinterpret_cast<const uint8_t*>(raw_pattern.data()), raw_pattern.size(), opts.case_insensitive);
    }
  }

  const uint8_t* find_literal_hit(ScanSchedule sched, const uint8_t* cur,
                                  const uint8_t* data_begin, const uint8_t* end,
                                  const GrepV2Options& opts) const noexcept {
    while (cur < end && static_cast<size_t>(end - cur) >= literal_anchors.len) {
      const uint8_t* hit = detail::find_first_with_anchors(
          sched, cur, static_cast<size_t>(end - cur), literal_anchors);
      if (!hit) return nullptr;
      if (!opts.word_regexp) return hit;
      const bool left_ok = (hit == data_begin) || !is_word_byte(hit[-1]);
      const bool right_ok = (hit + literal_anchors.len == end) || !is_word_byte(hit[literal_anchors.len]);
      if (left_ok && right_ok) return hit;
      cur = hit + 1;
    }
    return nullptr;
  }

  bool match_line_bytes_const(const uint8_t* start, const uint8_t* stop,
                              const GrepV2Options& opts,
                              splm::fast::detail::Regex::Scratch& scratch) const {
    const size_t len = static_cast<size_t>(stop - start);
    const ScanSchedule line_sched =
        (scan_sched == ScanSchedule::ShardedIntraFile) ? ScanSchedule::Neon2Anchor64B : scan_sched;
    if (!regex) {
      return find_literal_hit(line_sched, start, start, stop, opts) != nullptr;
    }
    const uint8_t* hit = rx_anchors.empty() ? start : stop;
    for (const auto& a : rx_anchors) {
      const uint8_t* h = detail::find_first_with_anchors(line_sched, start, len, a);
      if (h && h < hit) hit = h;
    }
    if (!rx_anchors.empty() && hit == stop) return false;
    return regex->matches(start, stop, hit, scratch);
  }

  void scan_with_context_const(const uint8_t* data, size_t len, const GrepV2Options& opts,
                               const LazyPath& lpath, uint32_t base_line,
                               size_t& matched, MatchOutput& out,
                               splm::fast::detail::Regex::Scratch& scratch) const {
    const ScanSchedule sched =
        (scan_sched == ScanSchedule::ShardedIntraFile) ? ScanSchedule::Neon2Anchor64B : scan_sched;
    if (!regex) {
      if (!find_literal_hit(sched, data, data, data + len, opts)) return;
    } else if (!rx_anchors.empty()) {
      bool any_anchor = false;
      for (const auto& a : rx_anchors) {
        if (detail::find_first_with_anchors(sched, data, len, a)) { any_anchor = true; break; }
      }
      if (!any_anchor) return;
    }

    struct Span { uint32_t s, e; };
    std::vector<Span> lines;
    lines.reserve(256);
    size_t pos = 0;
    while (pos < len) {
      const uint8_t* nl = static_cast<const uint8_t*>(std::memchr(data + pos, '\n', len - pos));
      const size_t e = nl ? static_cast<size_t>(nl - data) : len;
      lines.push_back({static_cast<uint32_t>(pos), static_cast<uint32_t>(e)});
      if (!nl) break;
      pos = e + 1;
    }
    if (lines.empty()) return;

    std::vector<size_t> match_idxs;
    for (size_t i = 0; i < lines.size(); ++i) {
      if (match_line_bytes_const(data + lines[i].s, data + lines[i].e, opts, scratch)) {
        match_idxs.push_back(i);
        ++matched;
        if (opts.max_count > 0 && matched >= opts.max_count) break;
      }
    }
    if (match_idxs.empty()) return;

    auto line_sv = [&](size_t idx) noexcept -> std::string_view {
      const uint8_t* ls = data + lines[idx].s;
      const uint8_t* le = data + lines[idx].e;
      if (le > ls && le[-1] == '\r') --le;
      return {reinterpret_cast<const char*>(ls), static_cast<size_t>(le - ls)};
    };

    const std::string_view path = lpath.resolve();
    const size_t B = opts.before_context;
    const size_t A = opts.after_context;

    if (out.matches) {
      std::string tscratch;
      size_t emitted_this_file = 0;
      for (size_t idx : match_idxs) {
        if (opts.max_emitted_per_file > 0 && emitted_this_file >= opts.max_emitted_per_file) break;
        if (!out.try_claim_emit()) break;
        ++emitted_this_file;
        GrepMatch gm;
        gm.path.assign(path.data(), path.size());
        gm.line_no = base_line + static_cast<uint32_t>(idx);
        gm.line = std::string(truncate_line_utf8(line_sv(idx), out.max_line_chars, tscratch, &gm.line_truncated));
        const size_t b_start = (idx > B) ? (idx - B) : 0;
        for (size_t k = b_start; k < idx; ++k) {
          gm.before.emplace_back(truncate_line_utf8(line_sv(k), out.max_line_chars, tscratch, &gm.line_truncated));
        }
        const size_t a_end = std::min(lines.size(), idx + 1 + A);
        for (size_t k = idx + 1; k < a_end; ++k) {
          gm.after.emplace_back(truncate_line_utf8(line_sv(k), out.max_line_chars, tscratch, &gm.line_truncated));
        }
        out.matches->push_back(std::move(gm));
      }
      return;
    }

    if (out.buffer) {
      std::vector<size_t> emit_idxs;
      emit_idxs.reserve(match_idxs.size());
      for (size_t idx : match_idxs) {
        if (opts.max_emitted_per_file > 0 && emit_idxs.size() >= opts.max_emitted_per_file) break;
        if (!out.try_claim_emit()) break;
        emit_idxs.push_back(idx);
      }
      if (emit_idxs.empty()) return;

      struct Hunk { size_t start, end; };
      std::vector<Hunk> hunks;
      for (size_t idx : emit_idxs) {
        const size_t hs = (idx > B) ? (idx - B) : 0;
        const size_t he = std::min(lines.size() - 1, idx + A);
        if (!hunks.empty() && hs <= hunks.back().end + 1) {
          hunks.back().end = std::max(hunks.back().end, he);
        } else {
          hunks.push_back({hs, he});
        }
      }

      std::string file_buf;
      file_buf.reserve(4096);
      std::string tscratch;
      size_t mi = 0;
      for (size_t hi = 0; hi < hunks.size(); ++hi) {
        if (hi > 0) file_buf.append("--\n");
        for (size_t ln = hunks[hi].start; ln <= hunks[hi].end; ++ln) {
          while (mi < emit_idxs.size() && emit_idxs[mi] < ln) ++mi;
          const bool is_m = (mi < emit_idxs.size() && emit_idxs[mi] == ln);
          const char sep = is_m ? ':' : '-';
          file_buf.append(path);
          file_buf.push_back(sep);
          char num[12];
          char* last = std::to_chars(num, num + sizeof(num), base_line + static_cast<uint32_t>(ln)).ptr;
          file_buf.append(num, static_cast<size_t>(last - num));
          file_buf.push_back(sep);
          file_buf.append(truncate_line_utf8(line_sv(ln), out.max_line_chars, tscratch));
          file_buf.push_back('\n');
        }
      }

      if (out.sink) {
        if (!out.buffer->empty()) out.sink->flush_buffer(*out.buffer);
        out.sink->flush_hunk_buffer(file_buf);
      } else {
        if (!out.buffer->empty()) out.buffer->append("--\n");
        out.buffer->append(file_buf);
      }
    }
  }

  void scan_buffer_const(const uint8_t* data, size_t len, const GrepV2Options& opts,
                         const LazyPath& lpath, uint32_t base_line, int intra_threads,
                         size_t& matched, MatchOutput out,
                         splm::fast::detail::Regex::Scratch& scratch,
                         size_t* emitted_this_file_ptr = nullptr) const {
    size_t local_emitted = 0;
    size_t& emitted_this_file = emitted_this_file_ptr ? *emitted_this_file_ptr : local_emitted;
    const bool has_context = (opts.before_context > 0 || opts.after_context > 0) &&
                             out && !opts.files_only && !opts.count_only;
    if (has_context) {
      scan_with_context_const(data, len, opts, lpath, base_line, matched, out, scratch);
      return;
    }

    if (!regex) {
      if (!opts.word_regexp && opts.max_count == 0 && opts.max_emitted_per_file == 0 &&
          !out.global_emitted && opts.max_line_chars == 0) {
        EmitBridge bridge{&lpath, &out};
        const detail::LineEmitFn fn = out ? emit_line_cb : nullptr;
        matched += detail::scan_buffer_lines(
            scan_sched, data, len, literal_anchors,
            opts.files_only, opts.count_only, base_line, intra_threads, fn, &bridge);
        return;
      }
      if (len < literal_anchors.len) return;
      const ScanSchedule sched =
          (scan_sched == ScanSchedule::ShardedIntraFile) ? ScanSchedule::Neon2Anchor64B : scan_sched;
      const uint8_t* end = data + len;
      if (opts.files_only) {
        if (find_literal_hit(sched, data, data, end, opts)) {
          matched = 1;
          if (out && out.try_claim_emit()) out.append(lpath, 0, {});
        }
        return;
      }
      const uint8_t* cur = data;
      const uint8_t* last_counted = data;
      uint32_t line_no = base_line;
      const bool need_emit = (out && !opts.count_only);
      while (cur < end) {
        if (opts.max_count > 0 && matched >= opts.max_count) break;
        if (!opts.collect_file_counts && need_emit && out.global_capped()) break;
        const uint8_t* hit = find_literal_hit(sched, cur, data, end, opts);
        if (!hit) break;
        const uint8_t* nl = static_cast<const uint8_t*>(std::memchr(hit, '\n', static_cast<size_t>(end - hit)));
        ++matched;
        const bool can_emit_file = (opts.max_emitted_per_file == 0 || emitted_this_file < opts.max_emitted_per_file);
        if (need_emit && can_emit_file && out.try_claim_emit()) {
          ++emitted_this_file;
          const uint8_t* line_start = hit;
          while (line_start > data && line_start[-1] != '\n') --line_start;
          line_no += static_cast<uint32_t>(count_newlines_simd(last_counted, static_cast<size_t>(line_start - last_counted)));
          last_counted = line_start;
          const uint8_t* line_end = nl ? nl : end;
          if (line_end > line_start && line_end[-1] == '\r') --line_end;
          out.append(lpath, line_no,
                     {reinterpret_cast<const char*>(line_start), static_cast<size_t>(line_end - line_start)});
        }
        if (!nl) break;
        cur = nl + 1;
      }
      return;
    }

    const ScanSchedule anchor_sched =
        (scan_sched == ScanSchedule::ShardedIntraFile) ? ScanSchedule::Neon2Anchor64B : scan_sched;
    const bool need_start = (out && !opts.files_only) || regex->needs_line_start();
    const uint8_t* end = data + len;
    const uint8_t* counted = data;
    uint32_t line = base_line;
    std::array<const uint8_t*, splm::fast::detail::Regex::max_anchors> hits{};
    const bool need_emit = (out && !opts.count_only);
    for (auto cur = data; cur < end;) {
      if (opts.max_count > 0 && matched >= opts.max_count) break;
      if (!opts.collect_file_counts && need_emit && out.global_capped()) break;
      auto hit = rx_anchors.empty() ? cur : end;
      for (size_t i = 0; i < rx_anchors.size(); ++i) {
        if (!hits[i] || hits[i] < cur) {
          hits[i] = detail::find_first_with_anchors(
              anchor_sched, cur, static_cast<size_t>(end - cur), rx_anchors[i]);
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
          if (out && out.try_claim_emit()) out.append(lpath, 0, {});
          return;
        }
        const bool can_emit_file = (opts.max_emitted_per_file == 0 || emitted_this_file < opts.max_emitted_per_file);
        if (need_emit && can_emit_file && out.try_claim_emit()) {
          ++emitted_this_file;
          line += static_cast<uint32_t>(count_newlines_simd(counted, static_cast<size_t>(start - counted)));
          counted = start;
          const uint8_t* line_end = stop;
          if (line_end > start && line_end[-1] == '\r') --line_end;
          out.append(lpath, line, {reinterpret_cast<const char*>(start), static_cast<size_t>(line_end - start)});
        }
      }
      if (!nl) break;
      cur = nl + 1;
    }
  }

  void scan_buffer(const uint8_t* data, size_t len, const GrepV2Options& opts,
                   const LazyPath& lpath, uint32_t base_line, int intra_threads,
                   size_t& matched, MatchOutput out,
                   size_t* emitted_this_file_ptr = nullptr) {
    scan_buffer_const(data, len, opts, lpath, base_line, intra_threads, matched, out,
                      rx_scratch, emitted_this_file_ptr);
  }

  void scan_single_line_const(const uint8_t* start, const uint8_t* stop,
                              const GrepV2Options& opts, const LazyPath& lpath,
                              uint32_t line_no, size_t& matched, size_t& emitted_this_file,
                              MatchOutput out,
                              splm::fast::detail::Regex::Scratch& scratch) const {
    if (opts.max_count > 0 && matched >= opts.max_count) return;
    if (!match_line_bytes_const(start, stop, opts, scratch)) return;
    ++matched;
    if (opts.files_only) {
      if (out && out.try_claim_emit()) out.append(lpath, 0, {});
      return;
    }
    const bool can_emit_file = (opts.max_emitted_per_file == 0 || emitted_this_file < opts.max_emitted_per_file);
    if (out && !opts.count_only && can_emit_file && out.try_claim_emit()) {
      ++emitted_this_file;
      const uint8_t* line_end = stop;
      if (line_end > start && line_end[-1] == '\r') --line_end;
      out.append(lpath, line_no, {reinterpret_cast<const char*>(start), static_cast<size_t>(line_end - start)});
    }
  }
};

GrepPlan resolve_plan(const GrepTelemetry& telem,
                      const GrepV2Options& opts,
                      const NeuralPlanner* planner,
                      const AotPolicy* aot_policy) {
  GrepPlan plan;

  const bool all_forced = (opts.forced_scan >= 0 && opts.forced_index >= 0 && opts.forced_threads >= 0);
  if (all_forced) {
    plan.ir_prompt = telem.to_ir_prompt();
    plan.scan = static_cast<ScanSchedule>(std::clamp(opts.forced_scan, 0, kNumScanSchedules - 1));
    plan.index = static_cast<IndexSchedule>(std::clamp(opts.forced_index, 0, kNumIndexSchedules - 1));
    plan.threads = static_cast<ThreadSchedule>(std::clamp(opts.forced_threads, 0, kNumThreadSchedules - 1));
    plan.plan_ms = 0.0;
    return plan;
  }

  const bool use_aot =
#if defined(SPLM_GREP_V2_AOT_ONLY)
      true;
#else
      (aot_policy != nullptr) || opts.use_aot_policy || (opts.model_kind == "aot");
#endif

  if (use_aot) {
    const AotPolicy& pol = aot_policy ? *aot_policy : AotPolicy::embedded();
    plan = pol.plan(telem);
  } else {
#if !defined(SPLM_GREP_V2_AOT_ONLY)
    if (planner == nullptr) {
      throw std::runtime_error("NeuralPlanner is required unless AOT policy or forced schedules are selected");
    }
    plan = planner->plan(telem, opts.use_plan_cache);
#endif
  }

  if (opts.forced_scan >= 0) {
    plan.scan = static_cast<ScanSchedule>(std::clamp(opts.forced_scan, 0, kNumScanSchedules - 1));
  }
  if (opts.forced_index >= 0) {
    plan.index = static_cast<IndexSchedule>(std::clamp(opts.forced_index, 0, kNumIndexSchedules - 1));
  }
  if (opts.forced_threads >= 0) {
    plan.threads = static_cast<ThreadSchedule>(std::clamp(opts.forced_threads, 0, kNumThreadSchedules - 1));
  }
  return plan;
}

GrepTelemetry probe_live_telemetry(const std::string& root_dir,
                                   const std::string& pattern,
                                   const GrepV2Options& opts,
                                   bool& is_regular_file,
                                   uint64_t& file_size_out,
                                   const splm::fast::detail::Regex* existing_rx = nullptr) {
  GrepTelemetry t;
  is_regular_file = false;
  file_size_out = 0;

  struct stat st{};
  if (::stat(root_dir.c_str(), &st) == 0 && S_ISREG(st.st_mode)) {
    is_regular_file = true;
    file_size_out = static_cast<uint64_t>(st.st_size);
    t.mode = SearchMode::LiveFile;
    t.num_files = 1;
    t.est_bytes = file_size_out;
    t.max_doc_bytes = file_size_out;
  } else {
    t.mode = SearchMode::LiveDir;
    // Ultra-fast single-syscall top-level directory probe (< 0.03 ms, no inode metadata fault).
    int dfd = ::open(root_dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dfd >= 0) {
#if defined(__APPLE__)
      struct attrlist al{};
      al.bitmapcount = ATTR_BIT_MAP_COUNT;
      al.commonattr = ATTR_CMN_RETURNED_ATTRS | ATTR_CMN_NAME | ATTR_CMN_OBJTYPE;
      char bulk[4096];
      int n = ::getattrlistbulk(dfd, &al, bulk, sizeof(bulk), 0);
      if (n > 0) {
        const char* p = bulk;
        uint32_t subdirs = 0;
        for (int i = 0; i < n && i < 64; ++i) {
          uint32_t rec_len = 0;
          std::memcpy(&rec_len, p, 4);
          const char* f = p + 4;
          attribute_set_t ret{};
          std::memcpy(&ret, f, sizeof(ret));
          f += sizeof(ret);
          const char* name = nullptr;
          if (ret.commonattr & ATTR_CMN_NAME) {
            attrreference_t nr{};
            std::memcpy(&nr, f, sizeof(nr));
            name = f + nr.attr_dataoffset;
            f += sizeof(nr);
          }
          fsobj_type_t otype = VNON;
          if (ret.commonattr & ATTR_CMN_OBJTYPE) {
            std::memcpy(&otype, f, sizeof(otype));
          }
          p += rec_len;
          if (!name || (opts.skip_hidden && name[0] == '.')) continue;
          if (otype == VDIR) ++subdirs;
          else if (otype == VREG) ++t.num_files;
        }
        if (subdirs > 0) {
          // Multi-directory repo tree: align telemetry sample scale with LiveDir training manifold.
          t.num_files = std::max<uint32_t>(t.num_files, 48u);
          t.est_bytes = 2048ULL * 1024ULL;
          t.max_doc_bytes = 256ULL * 1024ULL;
        } else {
          t.est_bytes = static_cast<uint64_t>(std::max<uint32_t>(t.num_files, 1u)) * 8192ULL;
          t.max_doc_bytes = 64ULL * 1024ULL;
        }
      }
#endif
      ::close(dfd);
    }
    if (t.num_files == 0) {
      t.num_files = 48;
      t.est_bytes = 2048ULL * 1024ULL;
      t.max_doc_bytes = 256ULL * 1024ULL;
    }
  }

  t.out_mode = opts.files_only ? OutputMode::Files : (opts.count_only ? OutputMode::Count : OutputMode::Lines);
  t.is_regex = opts.regex;
  t.case_insensitive = opts.case_insensitive;

  std::string_view anchor = pattern;
  std::string rx_first;
  if (opts.regex) {
    if (existing_rx) {
      if (!existing_rx->anchors().empty()) {
        rx_first = existing_rx->anchors().front();
        anchor = rx_first;
      }
    } else {
      splm::fast::detail::Regex rx(pattern, opts.case_insensitive, opts.pcre);
      if (!rx.anchors().empty()) {
        rx_first = rx.anchors().front();
        anchor = rx_first;
      }
    }
  }
  t.needle_len = static_cast<uint32_t>(anchor.size());
  if (!anchor.empty()) {
    size_t o1 = 0, o2 = 0, o3 = 0;
    const auto* ptr = reinterpret_cast<const uint8_t*>(anchor.data());
    pick_anchors_3(ptr, anchor.size(), o1, o2, o3);
    auto adj = [&](uint8_t c) noexcept -> uint32_t {
      if (opts.case_insensitive && c >= 'A' && c <= 'Z') c = static_cast<uint8_t>(c | 0x20u);
      return byte_rarity_score(c);
    };
    t.rarity_1 = adj(ptr[o1]);
    t.rarity_2 = (anchor.size() >= 2) ? adj(ptr[o2]) : t.rarity_1;
    t.rarity_3 = (anchor.size() >= 3) ? adj(ptr[o3]) : t.rarity_2;
    t.repeat_flag = ((anchor.size() >= 2 && ptr[o1] == ptr[o2]) || (t.rarity_1 <= 15 && t.rarity_2 <= 15)) ? 1u : 0u;
  }
  return t;
}

struct FileScanResult {
  size_t bytes = 0;
  size_t matched_lines = 0;
};

// Helper: exact pread loop filling up to `want` bytes at file offset `off`.
size_t pread_exact(int fd, uint8_t* dst, size_t want, size_t off) noexcept {
  size_t got = 0;
  while (got < want) {
    ssize_t r = ::pread(fd, dst + got, want - got, static_cast<off_t>(off + got));
    if (r < 0) {
      if (errno == EINTR) continue;
      break;
    }
    if (r == 0) break;
    got += static_cast<size_t>(r);
  }
  return got;
}

// Find byte offset strictly after the next '\n' starting at `pos` (or `fsz` if none).
size_t find_next_line_start_pread(int fd, size_t pos, size_t fsz) noexcept {
  uint8_t tmp[4096];
  while (pos < fsz) {
    const size_t want = std::min<size_t>(sizeof(tmp), fsz - pos);
    const size_t got = pread_exact(fd, tmp, want, pos);
    if (got == 0) return fsz;
    if (const void* nl = std::memchr(tmp, '\n', got)) {
      return pos + static_cast<size_t>(static_cast<const uint8_t*>(nl) - tmp) + 1u;
    }
    pos += got;
  }
  return fsz;
}

// Ultra-low-RSS parallel pread() intra-file sharded scanner (works for literal, -E, AND -P!).
// Streams 256 KiB L2-hot buffers per worker -> ~4-6 MiB peak RSS on 100 MB files (vs ~101 MiB mmap).
FileScanResult scan_fd_sharded_pread(int fd, size_t fsz, PreparedQuery& query,
                                     const GrepV2Options& opts, const LazyPath& lpath,
                                     MatchOutput out, int sharded_threads) {
  FileScanResult res;
  res.bytes = fsz;

  // Binary prefix check before spawning workers
  if (opts.skip_binary) {
    uint8_t prefix[4096];
    const size_t got = pread_exact(fd, prefix, std::min<size_t>(sizeof(prefix), fsz), 0);
    if (is_binary_prefix(prefix, got)) return res;
  }

  const int n_shards = std::min<int>(sharded_threads, std::max<int>(1, static_cast<int>(fsz / (256 * 1024))));
  if (n_shards <= 1) {
    res.bytes = 0;  // Signal caller to fall back to streaming read
    return res;
  }

  std::vector<size_t> bounds(static_cast<size_t>(n_shards + 1), 0);
  bounds[0] = 0;
  bounds[static_cast<size_t>(n_shards)] = fsz;
  for (int s = 1; s < n_shards; ++s) {
    size_t approx = (fsz * static_cast<size_t>(s)) / static_cast<size_t>(n_shards);
    if (approx < bounds[static_cast<size_t>(s - 1)]) approx = bounds[static_cast<size_t>(s - 1)];
    bounds[static_cast<size_t>(s)] = (approx < fsz) ? find_next_line_start_pread(fd, approx, fsz) : fsz;
  }

  // Pick optimal inner per-shard SIMD kernel
  ScanSchedule inner_sched = ScanSchedule::Neon2Anchor64B;
  if (!query.regex) {
    const auto& a = query.literal_anchors;
    if (a.len >= 3 && byte_rarity_score(a.needle[a.off1]) <= 15) {
      inner_sched = ScanSchedule::Neon3AnchorWord;
    } else if (byte_rarity_score(a.needle[a.off1]) >= 82 && !a.ci) {
      inner_sched = ScanSchedule::MemchrVerify;
    }
  }

  constexpr size_t kSlab = 256 * 1024;

  // 1. files_only (-l): atomic early exit the instant ANY shard finds 1 hit!
  if (opts.files_only) {
    std::atomic<bool> found{false};
    auto worker = [&](int s) {
      const size_t beg = bounds[static_cast<size_t>(s)];
      const size_t end = bounds[static_cast<size_t>(s + 1)];
      if (beg >= end || found.load(std::memory_order_relaxed)) return;
      auto local = query;
      local.scan_sched = inner_sched;
      std::vector<uint8_t> buf(kSlab);
      size_t pos = beg;
      size_t carry = 0;
      GrepV2Options fopts = opts;
      fopts.files_only = true;
      MatchOutput null_out;
      while (pos < end && !found.load(std::memory_order_relaxed)) {
        const size_t want = std::min<size_t>(kSlab - carry, end - pos);
        const size_t got = pread_exact(fd, buf.data() + carry, want, pos);
        if (got == 0) break;
        pos += got;
        size_t have = carry + got;
        size_t complete = have;
        if (pos < end) {
          complete = 0;
          for (size_t i = have; i > 0; --i) {
            if (buf[i - 1] == '\n') { complete = i; break; }
          }
        }
        if (complete > 0) {
          size_t m = 0;
          local.scan_buffer(buf.data(), complete, fopts, lpath, 1, 1, m, null_out);
          if (m > 0) {
            found.store(true, std::memory_order_relaxed);
            return;
          }
          carry = have - complete;
          if (carry > 0) std::memmove(buf.data(), buf.data() + complete, carry);
        } else {
          // Single line > 256 KiB
          std::vector<uint8_t> long_line(buf.data(), buf.data() + have);
          while (pos < end) {
            const size_t old_sz = long_line.size();
            const size_t w2 = std::min<size_t>(kSlab, end - pos);
            long_line.resize(old_sz + w2);
            const size_t g2 = pread_exact(fd, long_line.data() + old_sz, w2, pos);
            long_line.resize(old_sz + g2);
            pos += g2;
            if (g2 == 0) break;
            if (const void* nl = std::memchr(long_line.data() + old_sz, '\n', g2)) {
              const size_t cut = static_cast<size_t>(static_cast<const uint8_t*>(nl) - long_line.data()) + 1u;
              size_t m = 0;
              local.scan_buffer(long_line.data(), cut, fopts, lpath, 1, 1, m, null_out);
              if (m > 0) { found.store(true, std::memory_order_relaxed); return; }
              carry = long_line.size() - cut;
              if (carry > 0) std::memcpy(buf.data(), long_line.data() + cut, carry);
              long_line.clear();
              break;
            }
          }
          if (!long_line.empty()) {
            size_t m = 0;
            local.scan_buffer(long_line.data(), long_line.size(), fopts, lpath, 1, 1, m, null_out);
            if (m > 0) { found.store(true, std::memory_order_relaxed); return; }
            carry = 0;
          }
        }
      }
      if (carry > 0 && !found.load(std::memory_order_relaxed)) {
        size_t m = 0;
        local.scan_buffer(buf.data(), carry, fopts, lpath, 1, 1, m, null_out);
        if (m > 0) found.store(true, std::memory_order_relaxed);
      }
    };
    {
      std::vector<std::jthread> ths;
      ths.reserve(static_cast<size_t>(n_shards - 1));
      for (int s = 1; s < n_shards; ++s) ths.emplace_back(worker, s);
      worker(0);
    }
    if (found.load(std::memory_order_relaxed)) {
      res.matched_lines = 1;
      if (out) out.append(lpath, 0, {});
    }
    return res;
  }

  // 2. count_only (-c) or no output: zero newline counting, pure parallel pread scan!
  if (opts.count_only || !out) {
    std::vector<size_t> counts(static_cast<size_t>(n_shards), 0);
    std::vector<std::exception_ptr> errors(static_cast<size_t>(n_shards));
    auto worker = [&](int s) {
      try {
        const size_t beg = bounds[static_cast<size_t>(s)];
        const size_t end = bounds[static_cast<size_t>(s + 1)];
        if (beg >= end) return;
        auto local = query;
        local.scan_sched = inner_sched;
        std::vector<uint8_t> buf(kSlab);
        size_t pos = beg;
        size_t carry = 0;
        size_t local_cnt = 0;
        GrepV2Options copts = opts;
        copts.count_only = true;
        MatchOutput null_out;
        while (pos < end) {
          const size_t want = std::min<size_t>(kSlab - carry, end - pos);
          const size_t got = pread_exact(fd, buf.data() + carry, want, pos);
          if (got == 0) break;
          pos += got;
          size_t have = carry + got;
          size_t complete = have;
          if (pos < end) {
            complete = 0;
            for (size_t i = have; i > 0; --i) {
              if (buf[i - 1] == '\n') { complete = i; break; }
            }
          }
          if (complete > 0) {
            local.scan_buffer(buf.data(), complete, copts, lpath, 1, 1, local_cnt, null_out);
            carry = have - complete;
            if (carry > 0) std::memmove(buf.data(), buf.data() + complete, carry);
          } else {
            std::vector<uint8_t> long_line(buf.data(), buf.data() + have);
            while (pos < end) {
              const size_t old_sz = long_line.size();
              const size_t w2 = std::min<size_t>(kSlab, end - pos);
              long_line.resize(old_sz + w2);
              const size_t g2 = pread_exact(fd, long_line.data() + old_sz, w2, pos);
              long_line.resize(old_sz + g2);
              pos += g2;
              if (g2 == 0) break;
              if (const void* nl = std::memchr(long_line.data() + old_sz, '\n', g2)) {
                const size_t cut = static_cast<size_t>(static_cast<const uint8_t*>(nl) - long_line.data()) + 1u;
                local.scan_buffer(long_line.data(), cut, copts, lpath, 1, 1, local_cnt, null_out);
                carry = long_line.size() - cut;
                if (carry > 0) std::memcpy(buf.data(), long_line.data() + cut, carry);
                long_line.clear();
                break;
              }
            }
            if (!long_line.empty()) {
              local.scan_buffer(long_line.data(), long_line.size(), copts, lpath, 1, 1, local_cnt, null_out);
              carry = 0;
            }
          }
        }
        if (carry > 0) {
          local.scan_buffer(buf.data(), carry, copts, lpath, 1, 1, local_cnt, null_out);
        }
        counts[static_cast<size_t>(s)] = local_cnt;
      } catch (...) {
        errors[static_cast<size_t>(s)] = std::current_exception();
      }
    };
    {
      std::vector<std::jthread> ths;
      ths.reserve(static_cast<size_t>(n_shards - 1));
      for (int s = 1; s < n_shards; ++s) ths.emplace_back(worker, s);
      worker(0);
    }
    for (auto& e : errors) if (e) std::rethrow_exception(e);
    for (size_t c : counts) res.matched_lines += c;
    return res;
  }

  // 3. Full lines output: single-pass parallel pread + L2-hot SIMD newline counting -> exact ascending lines!
  struct ShardLine {
    uint32_t rel_line;  // 0-based line offset within shard
    size_t text_off;
    size_t text_len;
  };
  struct ShardResult {
    std::vector<ShardLine> hits;
    std::string text_blob;
    size_t total_nl = 0;
    std::exception_ptr error;
  };
  std::vector<ShardResult> sres(static_cast<size_t>(n_shards));

  auto worker = [&](int s) {
    auto& sr = sres[static_cast<size_t>(s)];
    try {
      const size_t beg = bounds[static_cast<size_t>(s)];
      const size_t end = bounds[static_cast<size_t>(s + 1)];
      if (beg >= end) return;
      auto local = query;
      local.scan_sched = inner_sched;
      std::vector<uint8_t> buf(kSlab);
      size_t pos = beg;
      size_t carry = 0;
      uint32_t rel_base = 0;

      // Capture matches into shard-local compact blob with 0-based rel_line
      struct CaptureCtx {
        ShardResult* sr;
      };
      auto process_chunk = [&](const uint8_t* ptr, size_t clen) {
        size_t dummy_matched = 0;
        if (!local.regex) {
          auto cb = [](void* ctx, uint32_t lno, const uint8_t* line_p, size_t line_n) {
            auto* r = static_cast<ShardResult*>(ctx);
            const size_t off = r->text_blob.size();
            r->text_blob.append(reinterpret_cast<const char*>(line_p), line_n);
            r->hits.push_back({lno, off, line_n});
          };
          detail::scan_buffer_lines(inner_sched, ptr, clen, local.literal_anchors,
                                    false, false, rel_base, 1, cb, &sr);
        } else {
          std::vector<GrepMatch> tmp_m;
          MatchOutput tmp_out(&tmp_m, nullptr, nullptr);
          local.scan_buffer(ptr, clen, opts, lpath, rel_base + 1u, 1, dummy_matched, tmp_out);
          for (const auto& gm : tmp_m) {
            const size_t off = sr.text_blob.size();
            sr.text_blob.append(gm.line);
            sr.hits.push_back({gm.line_no - 1u, off, gm.line.size()});
          }
        }
        // Single-pass L2-hot SIMD newline count (only skipped on last shard where total_nl is never needed by later shards!)
        const size_t nl = (s + 1 < n_shards) ? count_newlines_simd(ptr, clen)
                                             : count_newlines_simd(ptr, clen);
        rel_base += static_cast<uint32_t>(nl);
      };

      while (pos < end) {
        const size_t want = std::min<size_t>(kSlab - carry, end - pos);
        const size_t got = pread_exact(fd, buf.data() + carry, want, pos);
        if (got == 0) break;
        pos += got;
        size_t have = carry + got;
        size_t complete = have;
        if (pos < end) {
          complete = 0;
          for (size_t i = have; i > 0; --i) {
            if (buf[i - 1] == '\n') { complete = i; break; }
          }
        }
        if (complete > 0) {
          process_chunk(buf.data(), complete);
          carry = have - complete;
          if (carry > 0) std::memmove(buf.data(), buf.data() + complete, carry);
        } else {
          std::vector<uint8_t> long_line(buf.data(), buf.data() + have);
          while (pos < end) {
            const size_t old_sz = long_line.size();
            const size_t w2 = std::min<size_t>(kSlab, end - pos);
            long_line.resize(old_sz + w2);
            const size_t g2 = pread_exact(fd, long_line.data() + old_sz, w2, pos);
            long_line.resize(old_sz + g2);
            pos += g2;
            if (g2 == 0) break;
            if (const void* nl = std::memchr(long_line.data() + old_sz, '\n', g2)) {
              const size_t cut = static_cast<size_t>(static_cast<const uint8_t*>(nl) - long_line.data()) + 1u;
              process_chunk(long_line.data(), cut);
              carry = long_line.size() - cut;
              if (carry > 0) std::memcpy(buf.data(), long_line.data() + cut, carry);
              long_line.clear();
              break;
            }
          }
          if (!long_line.empty()) {
            process_chunk(long_line.data(), long_line.size());
            carry = 0;
          }
        }
      }
      if (carry > 0) {
        process_chunk(buf.data(), carry);
      }
      sr.total_nl = rel_base;
    } catch (...) {
      sr.error = std::current_exception();
    }
  };
  {
    std::vector<std::jthread> ths;
    ths.reserve(static_cast<size_t>(n_shards - 1));
    for (int s = 1; s < n_shards; ++s) ths.emplace_back(worker, s);
    worker(0);
  }
  for (auto& sr : sres) if (sr.error) std::rethrow_exception(sr.error);

  uint32_t cur_base = 1;
  for (int s = 0; s < n_shards; ++s) {
    const auto& sr = sres[static_cast<size_t>(s)];
    for (const auto& h : sr.hits) {
      out.append(lpath, cur_base + h.rel_line, std::string_view(sr.text_blob.data() + h.text_off, h.text_len));
      ++res.matched_lines;
    }
    cur_base += static_cast<uint32_t>(sr.total_nl);
  }
  return res;
}

FileScanResult scan_fd_v2(int fd, PreparedQuery& query, const GrepV2Options& opts,
                          std::vector<uint8_t>& rbuf, const LazyPath& lpath,
                          MatchOutput out, int sharded_threads,
                          int64_t known_size = -1) {
  FileScanResult res;
  constexpr size_t kChunkSize = 256 * 1024;
  if (rbuf.size() != kChunkSize) rbuf.resize(kChunkSize);

  // ShardedIntraFile fast path for large files (>= 512 KiB): parallel pread() for literal, -E, AND -P!
  const bool simple_opts = (!opts.word_regexp && opts.before_context == 0 && opts.after_context == 0 &&
                            opts.max_count == 0 && opts.max_emitted_per_file == 0 &&
                            opts.max_matches == 0 && opts.max_line_chars == 0);
  if (simple_opts && query.scan_sched == ScanSchedule::ShardedIntraFile && sharded_threads > 1) {
    size_t fsz = 0;
    if (known_size >= 512 * 1024) {
      fsz = static_cast<size_t>(known_size);
    } else if (known_size < 0) {
      struct stat st{};
      if (::fstat(fd, &st) == 0 && st.st_size >= 512 * 1024) {
        fsz = static_cast<size_t>(st.st_size);
      }
    }
    if (fsz >= 512 * 1024) {
      auto sr = scan_fd_sharded_pread(fd, fsz, query, opts, lpath, out, sharded_threads);
      if (sr.bytes > 0) return sr;
    }
  }

  // Fast single-read path when getattrlistbulk already told us exact size <= kChunkSize (1 syscall, zero EOF read!).
  if (known_size > 0 && static_cast<size_t>(known_size) <= kChunkSize) {
    const size_t want = static_cast<size_t>(known_size);
    size_t have = 0;
    while (have < want) {
      ssize_t r = ::read(fd, rbuf.data() + have, want - have);
      if (r < 0) {
        if (errno == EINTR) continue;
        break;
      }
      if (r == 0) break;
      have += static_cast<size_t>(r);
    }
    res.bytes = have;
    if (have == 0 || (opts.skip_binary && is_binary_prefix(rbuf.data(), have))) return res;
    query.scan_buffer(rbuf.data(), have, opts, lpath, 1, 1, res.matched_lines, out);
    return res;
  }

  ssize_t r0 = 0;
  do {
    r0 = ::read(fd, rbuf.data(), kChunkSize);
  } while (r0 < 0 && errno == EINTR);
  if (r0 <= 0) return res;

  size_t have = static_cast<size_t>(r0);
  res.bytes = have;
  if (opts.skip_binary && is_binary_prefix(rbuf.data(), have)) return res;

  if (have < kChunkSize) {
    query.scan_buffer(rbuf.data(), have, opts, lpath, 1, 1, res.matched_lines, out);
    return res;
  }

  const bool need_context = (opts.before_context > 0 || opts.after_context > 0) &&
                            out && !opts.files_only && !opts.count_only;
  if (need_context) {
    constexpr size_t kMaxContextFile = 64ULL * 1024ULL * 1024ULL;
    std::vector<uint8_t> full(rbuf.data(), rbuf.data() + have);
    while (full.size() < kMaxContextFile) {
      const size_t old_sz = full.size();
      const size_t step = std::min<size_t>(kChunkSize, kMaxContextFile - old_sz);
      full.resize(old_sz + step);
      ssize_t r = 0;
      do {
        r = ::read(fd, full.data() + old_sz, step);
      } while (r < 0 && errno == EINTR);
      if (r <= 0) {
        full.resize(old_sz);
        break;
      }
      full.resize(old_sz + static_cast<size_t>(r));
      res.bytes += static_cast<size_t>(r);
    }
    if (full.size() >= kMaxContextFile) {
      uint8_t probe = 0;
      ssize_t pr = 0;
      do {
        pr = ::read(fd, &probe, 1);
      } while (pr < 0 && errno == EINTR);
      if (pr > 0) {
        const std::string_view p = lpath.resolve();
        std::fprintf(stderr, "sup: %.*s: truncated context scan at 64 MiB\n",
                     static_cast<int>(p.size()), p.data());
      }
    }
    query.scan_buffer(full.data(), full.size(), opts, lpath, 1, 1, res.matched_lines, out);
    return res;
  }

  uint32_t base_line = 1;
  size_t emitted_this_file = 0;
  const bool need_line_no = (out && !opts.files_only && !opts.count_only);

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
    size_t complete_len = 0;
    for (size_t i = have; i > 0; --i) {
      if (rbuf[i - 1] == '\n') {
        complete_len = i;
        break;
      }
    }
    if (complete_len > 0) {
      query.scan_buffer(rbuf.data(), complete_len, opts, lpath, base_line, 1,
                        res.matched_lines, out, &emitted_this_file);
      if (opts.files_only && res.matched_lines > 0) return res;
      if (opts.max_count > 0 && res.matched_lines >= opts.max_count) return res;
      if (!opts.collect_file_counts && out && out.global_capped()) return res;
      if (need_line_no) {
        base_line += static_cast<uint32_t>(count_newlines_simd(rbuf.data(), complete_len));
      }
      const size_t carry = have - complete_len;
      if (carry > 0) std::memmove(rbuf.data(), rbuf.data() + complete_len, carry);
      bool eof = false;
      have = fill_until_full_or_eof(carry, eof);
      if (eof) {
        if (have > 0) {
          query.scan_buffer(rbuf.data(), have, opts, lpath, base_line, 1,
                            res.matched_lines, out, &emitted_this_file);
        }
        break;
      }
    } else {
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
        query.scan_buffer(long_line.data(), long_line.size(), opts, lpath, base_line, 1,
                          res.matched_lines, out, &emitted_this_file);
        break;
      }
      const size_t line_end_incl = nl_pos + 1;
      query.scan_buffer(long_line.data(), line_end_incl, opts, lpath, base_line, 1,
                        res.matched_lines, out, &emitted_this_file);
      if (opts.files_only && res.matched_lines > 0) return res;
      if (need_line_no) ++base_line;
      const size_t tail = long_line.size() - line_end_incl;
      if (tail > 0) std::memcpy(rbuf.data(), long_line.data() + line_end_incl, tail);
      std::vector<uint8_t>().swap(long_line);
      if (eof) {
        if (tail > 0) {
          query.scan_buffer(rbuf.data(), tail, opts, lpath, base_line, 1,
                            res.matched_lines, out, &emitted_this_file);
        }
        break;
      }
      have = fill_until_full_or_eof(tail, eof);
      if (eof) {
        if (have > 0) {
          query.scan_buffer(rbuf.data(), have, opts, lpath, base_line, 1,
                            res.matched_lines, out, &emitted_this_file);
        }
        break;
      }
    }
  }
  return res;
}

GrepV2Stats run_streaming_impl(const std::string& root_dir,
                               const std::string& pattern,
                               const GrepV2Options& opts,
                               const NeuralPlanner* planner,
                               const AotPolicy* aot_policy,
                               std::vector<GrepMatch>* matches_out,
                               FdSink* fd_sink) {
  const auto t_start = Clock::now();
  GrepV2Stats total;
  if (!opts.regex && (pattern.empty() || pattern.find('\n') != pattern.npos)) {
    throw std::invalid_argument("Expected a nonempty single-line literal");
  }

  std::shared_ptr<const splm::fast::detail::Regex> rx;
  const bool unicode_ci_literal = !opts.regex && !opts.pcre && opts.case_insensitive && has_non_ascii_byte(pattern);
  if (opts.regex || unicode_ci_literal) {
    const std::string base_pat = unicode_ci_literal ? escape_literal_as_regex(pattern) : pattern;
    const std::string rx_pat = opts.word_regexp
        ? (opts.pcre ? ("\\b(?:" + base_pat + ")\\b")
                     : ("(?:^|[^A-Za-z0-9_])(?:" + base_pat + ")(?:$|[^A-Za-z0-9_])"))
        : base_pat;
    rx = std::make_shared<splm::fast::detail::Regex>(rx_pat, opts.case_insensitive, opts.pcre);
  }

  bool is_reg_file = false;
  uint64_t fsz = 0;
  const GrepTelemetry telem = probe_live_telemetry(root_dir, pattern, opts, is_reg_file, fsz, rx.get());
  const GrepPlan plan = resolve_plan(telem, opts, planner, aot_policy);
  total.plan = plan;
  total.plan_ms = plan.plan_ms;

  const auto t_search = Clock::now();
  const int planned_threads = (opts.threads > 0) ? opts.threads : thread_schedule_count(plan.threads);
  PreparedQuery query(pattern, opts, plan.scan, rx);
  const bool want_output = (!opts.count_only && (matches_out != nullptr || fd_sink != nullptr));
  std::atomic<size_t> global_emitted{0};
  std::atomic<size_t>* global_emitted_ptr = (opts.max_matches > 0) ? &global_emitted : nullptr;

  if (is_reg_file) {
    splm::fast::GlobFilter single_glob(opts.globs, opts.type_globs);
    if (!single_glob.empty()) {
      const std::string_view rel = opts.strip_root.empty()
          ? std::string_view(root_dir)
          : splm::fast::GlobFilter::strip_root(root_dir, opts.strip_root);
      if (!single_glob.match_file(rel, splm::fast::GlobFilter::basename_of(rel))) {
        total.search_ms = std::chrono::duration<double, std::milli>(Clock::now() - t_search).count();
        total.elapsed_ms = std::chrono::duration<double, std::milli>(Clock::now() - t_start).count();
        return total;
      }
    }
    int fd = ::open(root_dir.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
      std::vector<uint8_t> buf;
      std::string out_buf;
      if (fd_sink && want_output) out_buf.reserve(MatchOutput::kFlushThreshold);
      MatchOutput out(want_output ? matches_out : nullptr,
                      (want_output && fd_sink) ? &out_buf : nullptr,
                      want_output ? fd_sink : nullptr,
                      global_emitted_ptr, opts.max_matches, opts.max_line_chars);
      auto r = scan_fd_v2(fd, query, opts, buf, LazyPath::from_view(root_dir), out, planned_threads);
      ::close(fd);
      if (fd_sink && !out_buf.empty()) fd_sink->flush_buffer(out_buf);
      total.files_scanned = 1;
      total.bytes_scanned = r.bytes;
      total.lines_matched = r.matched_lines;
      total.files_matched = (r.matched_lines > 0) ? 1 : 0;
      if (opts.collect_file_counts && r.matched_lines > 0) {
        total.file_counts.emplace_back(root_dir, r.matched_lines);
      }
    }
    if (rx && rx->exceeded_limit()) {
      throw std::runtime_error("Regex match limit exceeded");
    }
    total.search_ms = std::chrono::duration<double, std::milli>(Clock::now() - t_search).count();
    total.elapsed_ms = std::chrono::duration<double, std::milli>(Clock::now() - t_start).count();
    return total;
  }

  // Work-stealing parallel directory walker with bounded FD-cached openat() + publish-before-scan.
  // Keeps APFS purely in directory B-tree leaves (no ATTR_FILE_DATALENGTH) and saturates cores on us 1.
  const bool skip_hidden = opts.skip_hidden && !opts.no_ignore;
  const bool use_gitignore = !opts.no_ignore;
  splm::fast::GlobFilter glob_filter(opts.globs, opts.type_globs);
  std::string root_canon;
  std::shared_ptr<const splm::fast::GitignoreNode> root_gi;
  if (use_gitignore) {
    root_gi = splm::fast::load_root_gitignore(root_dir, &root_canon);
  }

  const int n_threads = std::max(1, planned_threads);
  struct alignas(64) WorkerOut {
    size_t files_scanned = 0;
    size_t files_matched = 0;
    size_t lines_matched = 0;
    size_t bytes_scanned = 0;
    std::vector<GrepMatch> matches;
    std::vector<std::pair<std::string, size_t>> file_counts;
    std::exception_ptr error;
  };
  std::vector<WorkerOut> wouts(static_cast<size_t>(n_threads));

  struct DirTask {
    int fd = -1;
    std::string path;
    std::string canon;
    std::string rel_prefix;
    std::shared_ptr<const splm::fast::GitignoreNode> gi;
    bool is_root = false;
  };
  constexpr int kMaxQueuedDirFds = 128;
  std::atomic<int> open_q_fds{0};

  auto join_canon = [](const std::string& base, const char* nm, size_t nlen) {
    std::string out;
    out.reserve(base.size() + 1 + nlen);
    out.append(base);
    if (!out.empty() && out.back() != '/') out.push_back('/');
    out.append(nm, nlen);
    return out;
  };
  auto join_rel = [](const std::string& rel_prefix, const char* nm, size_t nlen) {
    std::string out;
    out.reserve(rel_prefix.size() + nlen);
    out.append(rel_prefix);
    out.append(nm, nlen);
    return out;
  };

  std::string init_rel;
  if (!opts.strip_root.empty()) {
    std::string_view stripped = splm::fast::GlobFilter::strip_root(root_dir, opts.strip_root);
    if (!stripped.empty() && stripped != root_dir) {
      init_rel.assign(stripped);
      if (init_rel.back() != '/') init_rel.push_back('/');
    }
  }

  std::mutex q_mtx;
  std::condition_variable q_cv;
  std::deque<DirTask> dir_queue;
  dir_queue.push_back({-1, root_dir, root_canon, std::move(init_rel), root_gi, true});
  int active_workers = 0;
  std::atomic<int> idle_workers{n_threads};
  bool done = false;

  auto worker = [&](int tid) {
    auto& wo = wouts[static_cast<size_t>(tid)];
    try {
      std::vector<uint8_t> rbuf;
      std::string out_buf;
      if (fd_sink && want_output) out_buf.reserve(MatchOutput::kFlushThreshold);
      MatchOutput out(
          (want_output && matches_out) ? &wo.matches : nullptr,
          (want_output && fd_sink) ? &out_buf : nullptr,
          (want_output && fd_sink) ? fd_sink : nullptr,
          global_emitted_ptr, opts.max_matches, opts.max_line_chars);
      const size_t retain_cap = (want_output && matches_out) ? opts.max_retained_matches : 0;
      std::string max_retained_path;
      bool at_retain_cap = false;
      auto local = query;
      std::string path_scratch;
      std::vector<DirTask> local_stack;
      local_stack.reserve(64);
      std::vector<DirTask> cur_subdirs;
      cur_subdirs.reserve(32);
      struct FileEntry { uint32_t off; uint32_t len; };
      struct RawEntry { uint32_t off; uint32_t len; bool is_dir; };
      std::vector<FileEntry> cur_files;
      cur_files.reserve(128);
      std::vector<RawEntry> raw_entries;
      raw_entries.reserve(128);
      std::vector<char> name_pool;
      name_pool.reserve(4096);
      bool is_active = false;

#if defined(__APPLE__)
      struct attrlist al{};
      al.bitmapcount = ATTR_BIT_MAP_COUNT;
      al.commonattr = ATTR_CMN_RETURNED_ATTRS | ATTR_CMN_NAME | ATTR_CMN_OBJTYPE;
      std::vector<char> bulk_buf(64 * 1024);
#endif

      for (;;) {
        DirTask task;
        if (!local_stack.empty()) {
          task = std::move(local_stack.back());
          local_stack.pop_back();
        } else {
          std::unique_lock<std::mutex> lk(q_mtx);
          if (is_active) {
            --active_workers;
            is_active = false;
            idle_workers.fetch_add(1, std::memory_order_relaxed);
            if (dir_queue.empty() && active_workers == 0) {
              done = true;
              q_cv.notify_all();
              break;
            }
          }
          q_cv.wait(lk, [&] { return !dir_queue.empty() || done; });
          if (done && dir_queue.empty()) break;
          task = std::move(dir_queue.front());
          dir_queue.pop_front();
          ++active_workers;
          is_active = true;
          idle_workers.fetch_sub(1, std::memory_order_relaxed);
        }

        const bool stop_early = (!opts.collect_file_counts && want_output && out.global_capped());
        int dfd = task.fd;
        if (dfd >= 0) {
          open_q_fds.fetch_sub(1, std::memory_order_relaxed);
          if (stop_early) {
            ::close(dfd);
            dfd = -1;
          }
        } else if (!stop_early) {
          dfd = ::open(task.path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | (task.is_root ? 0 : O_NOFOLLOW));
        }

        if (dfd >= 0) {
          const std::string& cur_dir = task.path;
          raw_entries.clear();
          cur_subdirs.clear();
          cur_files.clear();
          name_pool.clear();
          uint8_t present_mask = 0;
#if defined(__APPLE__)
          for (;;) {
            int n = ::getattrlistbulk(dfd, &al, bulk_buf.data(), bulk_buf.size(), 0);
            if (n <= 0) break;
            const char* p = bulk_buf.data();
            for (int i = 0; i < n; ++i) {
              uint32_t rec_len = 0;
              std::memcpy(&rec_len, p, 4);
              const char* f = p + 4;
              attribute_set_t ret{};
              std::memcpy(&ret, f, sizeof(ret));
              f += sizeof(ret);
              const char* name = nullptr;
              size_t name_len = 0;
              if (ret.commonattr & ATTR_CMN_NAME) {
                attrreference_t nr{};
                std::memcpy(&nr, f, sizeof(nr));
                name = f + nr.attr_dataoffset;
                name_len = (nr.attr_length > 0 && name[nr.attr_length - 1] == '\0')
                               ? static_cast<size_t>(nr.attr_length - 1)
                               : static_cast<size_t>(nr.attr_length);
                f += sizeof(nr);
              }
              fsobj_type_t otype = VNON;
              if (ret.commonattr & ATTR_CMN_OBJTYPE) {
                std::memcpy(&otype, f, sizeof(otype));
              }
              p += rec_len;
              if (!name || name_len == 0) continue;
              if (name[0] == '.') {
                if (use_gitignore && !task.is_root) {
                  present_mask |= splm::fast::ignore_file_mask(std::string_view(name, name_len));
                }
                if (name_len == 1 || (name_len == 2 && name[1] == '.')) continue;
                if (name_len == 4 && std::memcmp(name, ".git", 4) == 0) continue;
                if (skip_hidden && !use_gitignore) continue;
              }
              if (otype == VDIR || otype == VREG) {
                const uint32_t off = static_cast<uint32_t>(name_pool.size());
                name_pool.insert(name_pool.end(), name, name + name_len);
                name_pool.push_back('\0');
                raw_entries.push_back({off, static_cast<uint32_t>(name_len), otype == VDIR});
              }
            }
          }

          std::shared_ptr<const splm::fast::GitignoreNode> cur_gi = task.gi;
          if (use_gitignore && !task.is_root && present_mask != 0) {
            cur_gi = splm::fast::load_child_gitignore(cur_gi, dfd, task.canon, present_mask);
          }

          for (const auto& re : raw_entries) {
            const char* name = name_pool.data() + re.off;
            const size_t name_len = re.len;
            const std::string_view name_sv(name, name_len);
            if (re.is_dir) {
              if (splm::fast::should_skip_entry(cur_gi, task.canon, name_sv, true, skip_hidden)) continue;
              std::string child_rel;
              if (!glob_filter.empty()) {
                child_rel = join_rel(task.rel_prefix, name, name_len);
                if (glob_filter.should_skip_dir(child_rel, name_sv)) continue;
                child_rel.push_back('/');
              }
              std::string sub;
              sub.reserve(cur_dir.size() + 1 + name_len);
              sub.append(cur_dir);
              if (!sub.empty() && sub.back() != '/') sub.push_back('/');
              sub.append(name, name_len);
              int sfd = -1;
              if (open_q_fds.load(std::memory_order_relaxed) < kMaxQueuedDirFds) {
                sfd = ::openat(dfd, name, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
                if (sfd >= 0) open_q_fds.fetch_add(1, std::memory_order_relaxed);
              }
              std::string child_canon = use_gitignore ? join_canon(task.canon, name, name_len) : std::string{};
              cur_subdirs.push_back({sfd, std::move(sub), std::move(child_canon),
                                     std::move(child_rel), cur_gi, false});
            } else {
              if (splm::fast::should_skip_entry(cur_gi, task.canon, name_sv, false, skip_hidden)) continue;
              if (!glob_filter.empty()) {
                std::string entry_rel = join_rel(task.rel_prefix, name, name_len);
                if (!glob_filter.match_file(entry_rel, name_sv)) continue;
              }
              cur_files.push_back({re.off, re.len});
            }
          }

          // Publish discovered subdirectories BEFORE scanning files so idle workers saturate immediately!
          if (!cur_subdirs.empty()) {
            if (n_threads > 1 && idle_workers.load(std::memory_order_relaxed) > 0) {
              std::lock_guard<std::mutex> lk(q_mtx);
              for (auto& s : cur_subdirs) dir_queue.push_back(std::move(s));
              cur_subdirs.clear();
              q_cv.notify_all();
            } else {
              for (auto& s : cur_subdirs) local_stack.push_back(std::move(s));
              cur_subdirs.clear();
            }
          }

          for (const auto& fe : cur_files) {
            if (!opts.collect_file_counts && want_output && out.global_capped()) break;
            const char* nm = name_pool.data() + fe.off;
            int fd = ::openat(dfd, nm, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
            if (fd >= 0) {
              path_scratch.clear();
              LazyPath lp = LazyPath::from_parts(&cur_dir, nm, fe.len, &path_scratch);
              const bool skip_emit = (at_retain_cap && lp.resolve() > max_retained_path);
              auto r = scan_fd_v2(fd, local, opts, rbuf, lp, skip_emit ? MatchOutput{} : out, 1);
              ::close(fd);
              ++wo.files_scanned;
              wo.bytes_scanned += r.bytes;
              wo.lines_matched += r.matched_lines;
              if (r.matched_lines > 0) {
                ++wo.files_matched;
                if (opts.collect_file_counts) {
                  wo.file_counts.emplace_back(std::string(lp.resolve()), r.matched_lines);
                }
                if (retain_cap > 0 && !skip_emit) {
                  compact_retained_matches(wo.matches, retain_cap, max_retained_path, at_retain_cap);
                }
              }
            }
          }
          ::close(dfd);
#else
          DIR* d = ::fdopendir(dfd);
          if (!d) {
            ::close(dfd);
          } else {
            const int active_fd = ::dirfd(d);
            while (const dirent* ent = ::readdir(d)) {
              const char* name = ent->d_name;
              const size_t name_len = std::strlen(name);
              if (name[0] == '.') {
                if (use_gitignore && !task.is_root) {
                  present_mask |= splm::fast::ignore_file_mask(std::string_view(name, name_len));
                }
                if (name_len == 1 || (name_len == 2 && name[1] == '.')) continue;
                if (name_len == 4 && std::memcmp(name, ".git", 4) == 0) continue;
                if (skip_hidden && !use_gitignore) continue;
              }
              bool is_dir = (ent->d_type == DT_DIR);
              bool is_reg = (ent->d_type == DT_REG);
              if (ent->d_type == DT_UNKNOWN) {
                struct stat st{};
                if (::fstatat(active_fd, name, &st, AT_SYMLINK_NOFOLLOW) != 0) continue;
                is_dir = S_ISDIR(st.st_mode);
                is_reg = S_ISREG(st.st_mode);
              }
              if (is_dir || is_reg) {
                const uint32_t off = static_cast<uint32_t>(name_pool.size());
                name_pool.insert(name_pool.end(), name, name + name_len);
                name_pool.push_back('\0');
                raw_entries.push_back({off, static_cast<uint32_t>(name_len), is_dir});
              }
            }

            std::shared_ptr<const splm::fast::GitignoreNode> cur_gi = task.gi;
            if (use_gitignore && !task.is_root && present_mask != 0) {
              cur_gi = splm::fast::load_child_gitignore(cur_gi, active_fd, task.canon, present_mask);
            }

            for (const auto& re : raw_entries) {
              if (!opts.collect_file_counts && want_output && out.global_capped()) break;
              const char* name = name_pool.data() + re.off;
              const size_t name_len = re.len;
              const std::string_view name_sv(name, name_len);
              if (re.is_dir) {
                if (splm::fast::should_skip_entry(cur_gi, task.canon, name_sv, true, skip_hidden)) continue;
                std::string child_rel;
                if (!glob_filter.empty()) {
                  child_rel = join_rel(task.rel_prefix, name, name_len);
                  if (glob_filter.should_skip_dir(child_rel, name_sv)) continue;
                  child_rel.push_back('/');
                }
                std::string sub = cur_dir;
                if (!sub.empty() && sub.back() != '/') sub.push_back('/');
                sub.append(name, name_len);
                std::string child_canon = use_gitignore ? join_canon(task.canon, name, name_len) : std::string{};
                local_stack.push_back({-1, std::move(sub), std::move(child_canon),
                                       std::move(child_rel), cur_gi, false});
              } else {
                if (splm::fast::should_skip_entry(cur_gi, task.canon, name_sv, false, skip_hidden)) continue;
                if (!glob_filter.empty()) {
                  std::string entry_rel = join_rel(task.rel_prefix, name, name_len);
                  if (!glob_filter.match_file(entry_rel, name_sv)) continue;
                }
                int fd = ::openat(active_fd, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
                if (fd >= 0) {
                  path_scratch.clear();
                  LazyPath lp = LazyPath::from_parts(&cur_dir, name, name_len, &path_scratch);
                  const bool skip_emit = (at_retain_cap && lp.resolve() > max_retained_path);
                  auto r = scan_fd_v2(fd, local, opts, rbuf, lp, skip_emit ? MatchOutput{} : out, 1);
                  ::close(fd);
                  ++wo.files_scanned;
                  wo.bytes_scanned += r.bytes;
                  wo.lines_matched += r.matched_lines;
                  if (r.matched_lines > 0) {
                    ++wo.files_matched;
                    if (opts.collect_file_counts) {
                      wo.file_counts.emplace_back(std::string(lp.resolve()), r.matched_lines);
                    }
                    if (retain_cap > 0 && !skip_emit) {
                      compact_retained_matches(wo.matches, retain_cap, max_retained_path, at_retain_cap);
                    }
                  }
                }
              }
            }
            ::closedir(d);
          }
#endif
        }

        if (n_threads > 1 && local_stack.size() > 1 &&
            idle_workers.load(std::memory_order_relaxed) > 0) {
          std::lock_guard<std::mutex> lk(q_mtx);
          const size_t share = std::min<size_t>(
              local_stack.size() - 1,
              static_cast<size_t>(std::max(1, idle_workers.load(std::memory_order_relaxed))));
          for (size_t i = 0; i < share; ++i) {
            dir_queue.push_back(std::move(local_stack.back()));
            local_stack.pop_back();
          }
          q_cv.notify_all();
        }
      }
      for (auto& rem : local_stack) {
        if (rem.fd >= 0) ::close(rem.fd);
      }
      if (retain_cap > 0 && wo.matches.size() > retain_cap) {
        compact_retained_matches(wo.matches, retain_cap, max_retained_path, at_retain_cap, /*force=*/true);
      }
      if (fd_sink && !out_buf.empty()) fd_sink->flush_buffer(out_buf);
    } catch (...) {
      wo.error = std::current_exception();
      std::lock_guard<std::mutex> lk(q_mtx);
      done = true;
      q_cv.notify_all();
    }
  };

  if (n_threads == 1) {
    worker(0);
  } else {
    std::vector<std::jthread> threads;
    threads.reserve(static_cast<size_t>(n_threads - 1));
    for (int t = 1; t < n_threads; ++t) threads.emplace_back(worker, t);
    worker(0);
  }
  for (auto& rem : dir_queue) {
    if (rem.fd >= 0) ::close(rem.fd);
  }

  for (auto& wo : wouts) {
    if (wo.error) std::rethrow_exception(wo.error);
    total.files_scanned += wo.files_scanned;
    total.files_matched += wo.files_matched;
    total.lines_matched += wo.lines_matched;
    total.bytes_scanned += wo.bytes_scanned;
    if (matches_out && !wo.matches.empty()) {
      matches_out->insert(matches_out->end(),
                          std::make_move_iterator(wo.matches.begin()),
                          std::make_move_iterator(wo.matches.end()));
    }
    if (opts.collect_file_counts && !wo.file_counts.empty()) {
      total.file_counts.insert(total.file_counts.end(),
                               std::make_move_iterator(wo.file_counts.begin()),
                               std::make_move_iterator(wo.file_counts.end()));
    }
  }

  if (rx && rx->exceeded_limit()) {
    throw std::runtime_error("Regex match limit exceeded");
  }
  total.search_ms = std::chrono::duration<double, std::milli>(Clock::now() - t_search).count();
  total.elapsed_ms = std::chrono::duration<double, std::milli>(Clock::now() - t_start).count();
  return total;
}

GrepV2Stats run_indexed_impl(const detail::IndexV2Reader& reader,
                             const std::string& pattern,
                             const GrepV2Options& opts,
                             const NeuralPlanner* planner,
                             const AotPolicy* aot_policy,
                             std::vector<GrepMatch>* matches_out,
                             std::vector<std::string>* buffers,
                             FdSink* fd_sink,
                             SessionWorkers* pool) {
  const auto t_start = Clock::now();
  GrepV2Stats total;
  if (buffers) {
    for (auto& chunk : *buffers) chunk.clear();
  }
  if (!opts.regex && (pattern.empty() || pattern.find('\n') != pattern.npos)) {
    throw std::invalid_argument("Expected a nonempty single-line literal");
  }

  // Prepare regex once if needed so both telemetry probe & execution share it.
  std::shared_ptr<const splm::fast::detail::Regex> rx;
  const bool unicode_ci_literal = !opts.regex && !opts.pcre && opts.case_insensitive && has_non_ascii_byte(pattern);
  if (opts.regex || unicode_ci_literal) {
    const std::string base_pat = unicode_ci_literal ? escape_literal_as_regex(pattern) : pattern;
    const std::string rx_pat = opts.word_regexp
        ? (opts.pcre ? ("\\b(?:" + base_pat + ")\\b")
                     : ("(?:^|[^A-Za-z0-9_])(?:" + base_pat + ")(?:$|[^A-Za-z0-9_])"))
        : base_pat;
    rx = std::make_shared<splm::fast::detail::Regex>(rx_pat, opts.case_insensitive, opts.pcre);
  }

  // Single-pass dictionary probe (caches dict & line-accel indices to avoid 3x redundant lookups).
  detail::ProbedLiteral probed;
  const GrepTelemetry telem = rx
      ? reader.probe_regex_telemetry(*rx, pattern, opts)
      : reader.probe_literal_telemetry(pattern, opts, &probed);

  // Instant < 1 us short-circuit when any literal trigram is absent from the index.
  if (!rx && probed.missing_trigram) {
    total.plan = resolve_plan(telem, opts, planner, aot_policy);
    total.plan_ms = total.plan.plan_ms;
    total.elapsed_ms = std::chrono::duration<double, std::milli>(Clock::now() - t_start).count();
    return total;
  }

  const GrepPlan plan = resolve_plan(telem, opts, planner, aot_policy);
  total.plan = plan;
  total.plan_ms = plan.plan_ms;

  const auto t_idx = Clock::now();
  const auto intersection = plan.index == IndexSchedule::LineAccelJump
      ? IndexSchedule::GallopingSkip : plan.index;

  std::vector<uint32_t> local_cands;
  std::vector<uint32_t>& candidates = pool ? pool->cand_buf : local_cands;
  if (rx) {
    candidates = reader.evaluate(rx->query(), intersection);
  } else {
    reader.literal_candidates_probed(probed, pattern, intersection, candidates);
  }

  // Apply optional path_prefixes, excluded_paths, and -g/--glob filters on candidate doc paths before scanning
  const bool has_path_filter = !opts.path_prefixes.empty();
  const bool has_excluded = !opts.excluded_paths.empty();
  splm::fast::GlobFilter glob_filter(opts.globs, opts.type_globs);
  if ((has_path_filter || has_excluded || !glob_filter.empty()) && !candidates.empty()) {
    size_t write = 0;
    for (uint32_t doc : candidates) {
      const std::string_view pv = reader.path(doc);
      const std::string_view rel = opts.strip_root.empty()
          ? pv
          : splm::fast::GlobFilter::strip_root(pv, opts.strip_root);
      if (has_excluded) {
        auto it = std::lower_bound(opts.excluded_paths.begin(), opts.excluded_paths.end(), rel,
                                   [](const std::string& a, std::string_view b) { return a < b; });
        if (it != opts.excluded_paths.end() && *it == rel) continue;
      }
      if (has_path_filter && !matches_any_prefix(rel, opts.path_prefixes)) continue;
      if (!glob_filter.empty() &&
          !glob_filter.match_file(rel, splm::fast::GlobFilter::basename_of(rel))) {
        continue;
      }
      candidates[write++] = doc;
    }
    candidates.resize(write);
  }

  const bool is_snapshot = reader.snapshot();
  const bool has_context = (opts.before_context > 0 || opts.after_context > 0);
  const bool use_line_accel = (plan.index == IndexSchedule::LineAccelJump) &&
                              is_snapshot && reader.has_line_accel() && !has_context;
  detail::LineAccelPlan local_line_plan;
  detail::LineAccelPlan& line_plan = pool ? pool->line_plan_buf : local_line_plan;
  if (use_line_accel) {
    if (rx) {
      line_plan = reader.prepare_line_plan(rx->query());
    } else {
      reader.prepare_line_plan_probed(probed, line_plan);
    }
  } else {
    line_plan.accel_indices.clear();
  }
  total.index_ms = std::chrono::duration<double, std::milli>(Clock::now() - t_idx).count();

  if (candidates.empty()) {
    total.elapsed_ms = std::chrono::duration<double, std::milli>(Clock::now() - t_start).count();
    return total;
  }

  const auto t_search = Clock::now();
  const PreparedQuery query(pattern, opts, plan.scan, rx);

  const size_t planned_threads = static_cast<size_t>(
      opts.threads > 0 ? opts.threads : thread_schedule_count(plan.threads));
  const size_t workers = std::max<size_t>(1, std::min(planned_threads, candidates.size()));
  const size_t chunk_sz = (workers == 1)
      ? candidates.size()
      : std::clamp<size_t>(candidates.size() / (workers * 8), 1, 16);

  const int intra_threads =
      (plan.scan == ScanSchedule::ShardedIntraFile && workers == 1)
          ? static_cast<int>(planned_threads)
          : 1;

  std::atomic<size_t> cursor{0};
  std::atomic<size_t> global_emitted{0};
  std::atomic<size_t>* global_emitted_ptr = (opts.max_matches > 0) ? &global_emitted : nullptr;
  struct alignas(64) Output {
    size_t files_scanned = 0;
    size_t files_matched = 0;
    size_t lines_matched = 0;
    size_t bytes_scanned = 0;
    std::vector<GrepMatch> matches;
    std::vector<std::pair<std::string, size_t>> file_counts;
    std::exception_ptr error;
  };
  std::array<Output, 16> stack_outputs;
  std::vector<Output> heap_outputs;
  Output* outputs = nullptr;
  if (workers <= stack_outputs.size()) {
    outputs = stack_outputs.data();
  } else {
    heap_outputs.resize(workers);
    outputs = heap_outputs.data();
  }
  if (buffers) {
    buffers->resize(workers);
    for (auto& chunk : *buffers) chunk.clear();
  }

  const bool want_output = (!opts.count_only && (matches_out != nullptr || buffers != nullptr || fd_sink != nullptr));

  auto worker = [&](size_t tid, WorkerScratch& sc) {
    auto& out_slot = outputs[tid];
    try {
      std::string stream_buf;
      if (fd_sink && want_output) stream_buf.reserve(MatchOutput::kFlushThreshold);
      MatchOutput out(
          (want_output && matches_out) ? &out_slot.matches : nullptr,
          (want_output && buffers) ? &(*buffers)[tid] : ((want_output && fd_sink) ? &stream_buf : nullptr),
          (want_output && fd_sink) ? fd_sink : nullptr,
          global_emitted_ptr, opts.max_matches, opts.max_line_chars);
      const size_t retain_cap = (want_output && matches_out) ? opts.max_retained_matches : 0;
      std::string max_retained_path;
      bool at_retain_cap = false;

      for (;;) {
        if (!opts.collect_file_counts && want_output && out.global_capped()) break;
        const size_t start_i = (workers == 1)
            ? (cursor.exchange(candidates.size(), std::memory_order_relaxed))
            : cursor.fetch_add(chunk_sz, std::memory_order_relaxed);
        if (start_i >= candidates.size()) break;
        const size_t end_i = (workers == 1) ? candidates.size() : std::min(candidates.size(), start_i + chunk_sz);

        for (size_t i = start_i; i < end_i; ++i) {
          if (!opts.collect_file_counts && want_output && out.global_capped()) break;
          const uint32_t doc = candidates[i];
          const std::string_view pv = (is_snapshot && !want_output && !opts.collect_file_counts)
              ? std::string_view{} : reader.path(doc);
          const LazyPath lpath = LazyPath::from_view(pv);
          const bool skip_emit = (at_retain_cap && pv > max_retained_path);
          MatchOutput file_out = skip_emit ? MatchOutput{} : out;
          FileScanResult r;

          if (is_snapshot) {
            if (line_plan.active() &&
                reader.collect_candidate_lines(line_plan, doc, sc.cand_lines, &sc.cand_lines_scratch)) {
              if (!sc.cand_lines.empty()) {
                const auto doc_bytes = reader.text(doc, sc.decode_scratch);
                size_t emitted_this_file = 0;
                for (uint32_t line_no : sc.cand_lines) {
                  const auto span = reader.line_bounds(doc, line_no);
                  if (span.start > span.end || span.end > doc_bytes.size) {
                    throw std::runtime_error("Corrupt grep index: line span out of bounds");
                  }
                  r.bytes += (span.end - span.start);
                  query.scan_single_line_const(doc_bytes.data + span.start, doc_bytes.data + span.end,
                                               opts, lpath, line_no, r.matched_lines, emitted_this_file,
                                               file_out, sc.rx_scratch);
                  if (opts.files_only && r.matched_lines > 0) break;
                  if (opts.max_count > 0 && r.matched_lines >= opts.max_count) break;
                  if (!opts.collect_file_counts && want_output && out.global_capped()) break;
                }
              }
            } else {
              const auto doc_bytes = reader.text(doc, sc.decode_scratch);
              r.bytes = doc_bytes.size;
              if (r.bytes == 0) continue;
              query.scan_buffer_const(doc_bytes.data, r.bytes, opts, lpath, 1, intra_threads,
                                      r.matched_lines, file_out, sc.rx_scratch);
            }
          } else {
            const char* cpath = nullptr;
            if (reader.paths_nul_terminated()) {
              cpath = pv.data();
            } else {
              sc.path_cstr_buf.assign(pv.data(), pv.size());
              cpath = sc.path_cstr_buf.c_str();
            }
            int fd = ::open(cpath, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
            if (fd < 0) continue;
            PreparedQuery local_q = query;
            r = scan_fd_v2(fd, local_q, opts, sc.rbuf, lpath, file_out, intra_threads);
            ::close(fd);
          }

          ++out_slot.files_scanned;
          out_slot.bytes_scanned += r.bytes;
          out_slot.files_matched += (r.matched_lines != 0);
          out_slot.lines_matched += r.matched_lines;
          if (opts.collect_file_counts && r.matched_lines > 0) {
            out_slot.file_counts.emplace_back(std::string(pv), r.matched_lines);
          }
          if (retain_cap > 0 && !skip_emit && r.matched_lines > 0) {
            compact_retained_matches(out_slot.matches, retain_cap, max_retained_path, at_retain_cap);
          }
        }
      }
      if (retain_cap > 0 && out_slot.matches.size() > retain_cap) {
        compact_retained_matches(out_slot.matches, retain_cap, max_retained_path, at_retain_cap, /*force=*/true);
      }
      if (fd_sink && !stream_buf.empty()) fd_sink->flush_buffer(stream_buf);
    } catch (...) {
      out_slot.error = std::current_exception();
    }
  };

  if (workers == 1) {
    if (pool) {
      worker(0, pool->main_scratch());
    } else {
      WorkerScratch local_sc;
      worker(0, local_sc);
    }
  } else if (pool) {
    pool->run(workers, worker);
  } else {
    std::vector<WorkerScratch> scratches(workers);
    std::vector<std::jthread> threads;
    threads.reserve(workers - 1);
    for (size_t i = 1; i < workers; ++i) {
      threads.emplace_back([&, i] { worker(i, scratches[i]); });
    }
    worker(0, scratches[0]);
  }

  for (size_t i = 0; i < workers; ++i) {
    auto& out_slot = outputs[i];
    if (out_slot.error) std::rethrow_exception(out_slot.error);
    total.files_scanned += out_slot.files_scanned;
    total.bytes_scanned += out_slot.bytes_scanned;
    total.files_matched += out_slot.files_matched;
    total.lines_matched += out_slot.lines_matched;
    if (matches_out && !out_slot.matches.empty()) {
      matches_out->insert(matches_out->end(),
                          std::make_move_iterator(out_slot.matches.begin()),
                          std::make_move_iterator(out_slot.matches.end()));
    }
    if (opts.collect_file_counts && !out_slot.file_counts.empty()) {
      total.file_counts.insert(total.file_counts.end(),
                               std::make_move_iterator(out_slot.file_counts.begin()),
                               std::make_move_iterator(out_slot.file_counts.end()));
    }
  }
  if (rx && rx->exceeded_limit()) {
    throw std::runtime_error("Regex match limit exceeded");
  }
  total.search_ms = std::chrono::duration<double, std::milli>(Clock::now() - t_search).count();
  total.elapsed_ms = std::chrono::duration<double, std::milli>(Clock::now() - t_start).count();
  return total;
}

#if !defined(SPLM_GREP_V2_AOT_ONLY)
std::unique_ptr<NeuralPlanner> make_planner_from_opts(
    const GrepV2Options& opts, NeuralPlanner::Usage usage) {
  const std::string kind = opts.model_kind.empty() ? "nano" : opts.model_kind;
  const std::string weights = !opts.model_path.empty()
      ? opts.model_path
      : (kind == "44m" ? NeuralPlanner::default_44m_weights_path()
                       : NeuralPlanner::default_nano_weights_path());
  const std::string tok = !opts.tokenizer_path.empty()
      ? opts.tokenizer_path
      : NeuralPlanner::default_tokenizer_path();
  const bool prefer_cpu = opts.force_cpu_mlx;
  return std::make_unique<NeuralPlanner>(weights, tok, kind, prefer_cpu, usage);
}
#endif

const AotPolicy* resolve_aot_policy(const GrepV2Options& opts,
                                    std::unique_ptr<AotPolicy>& owned_aot) {
  const bool want_aot =
#if defined(SPLM_GREP_V2_AOT_ONLY)
      true;
#else
      opts.use_aot_policy || (opts.model_kind == "aot") || !opts.policy_weights_path.empty();
#endif
  if (!want_aot) return nullptr;
  if (!opts.policy_weights_path.empty()) {
    owned_aot = std::make_unique<AotPolicy>(AotPolicy::load_from_file(opts.policy_weights_path));
    return owned_aot.get();
  }
  return &AotPolicy::embedded();
}

}  // namespace

// GrepTelemetry IR Prompt & Pattern-Class Cache Key
std::string GrepTelemetry::to_ir_prompt() const {
  const uint32_t df_ratio = (min_df > 0) ? (max_df / min_df) : 0u;
  const uint64_t est_kb = est_bytes >> 10;
  const uint64_t mkb = max_doc_bytes >> 10;
  const uint32_t la_pm = (line_accel_avail && la_total_lines > 0)
      ? static_cast<uint32_t>(std::min<uint64_t>(1000ULL, (static_cast<uint64_t>(la_min_lines) * 1000ULL) / la_total_lines))
      : 0u;

  char buf[40];
  std::snprintf(buf, sizeof(buf),
                "%s/%s%d%d/%u/%u%u%u%u/%u%u/%u/%u/%u/%u/%u/%d%u>",
                mode_code(mode),
                out_code(out_mode),
                is_regex ? 1 : 0,
                case_insensitive ? 1 : 0,
                bucket_len(needle_len),
                bucket_rarity(rarity_1),
                bucket_rarity(rarity_2),
                bucket_rarity(rarity_3),
                repeat_flag ? 1u : 0u,
                std::min<uint32_t>(num_sparse, 9u),
                std::min<uint32_t>(num_bitmap, 9u),
                bucket_log2(min_df),
                bucket_log2(df_ratio),
                bucket_log2(est_kb),
                bucket_log2(mkb),
                bucket_log2(num_files),
                line_accel_avail ? 1 : 0,
                bucket_log2(la_pm));
  return std::string(buf);
}

std::string GrepTelemetry::class_cache_key() const {
  return to_ir_prompt();
}

// High-Level Public Entry Points
GrepV2Stats grep_v2_streaming(const std::string& root_dir,
                              const std::string& pattern,
                              const GrepV2Options& opts,
                              const NeuralPlanner* planner,
                              std::vector<GrepMatch>* matches_out) {
  std::unique_ptr<AotPolicy> owned_aot;
  const AotPolicy* aot = resolve_aot_policy(opts, owned_aot);
#if !defined(SPLM_GREP_V2_AOT_ONLY)
  std::unique_ptr<NeuralPlanner> owned;
  const bool need_planner = !(opts.forced_scan >= 0 && opts.forced_index >= 0 && opts.forced_threads >= 0);
  if (need_planner && !planner && !aot) {
    owned = make_planner_from_opts(opts, NeuralPlanner::Usage::OneShot);
    planner = owned.get();
  }
#endif
  return run_streaming_impl(root_dir, pattern, opts, planner, aot, matches_out, nullptr);
}

GrepV2Stats grep_v2_streaming_to_fd(const std::string& root_dir,
                                    const std::string& pattern,
                                    const GrepV2Options& opts,
                                    int out_fd,
                                    const NeuralPlanner* planner) {
  std::unique_ptr<AotPolicy> owned_aot;
  const AotPolicy* aot = resolve_aot_policy(opts, owned_aot);
#if !defined(SPLM_GREP_V2_AOT_ONLY)
  std::unique_ptr<NeuralPlanner> owned;
  const bool need_planner = !(opts.forced_scan >= 0 && opts.forced_index >= 0 && opts.forced_threads >= 0);
  if (need_planner && !planner && !aot) {
    owned = make_planner_from_opts(opts, NeuralPlanner::Usage::OneShot);
    planner = owned.get();
  }
#endif
  FdSink sink(out_fd);
  return run_streaming_impl(root_dir, pattern, opts, planner, aot, nullptr, &sink);
}

GrepV2Stats grep_v2_indexed(const std::string& index_path,
                            const std::string& pattern,
                            const GrepV2Options& opts,
                            const NeuralPlanner* planner,
                            std::vector<GrepMatch>* matches_out) {
  std::unique_ptr<AotPolicy> owned_aot;
  const AotPolicy* aot = resolve_aot_policy(opts, owned_aot);
#if !defined(SPLM_GREP_V2_AOT_ONLY)
  std::unique_ptr<NeuralPlanner> owned;
  const bool need_planner = !(opts.forced_scan >= 0 && opts.forced_index >= 0 && opts.forced_threads >= 0);
  if (need_planner && !planner && !aot) {
    owned = make_planner_from_opts(opts, NeuralPlanner::Usage::OneShot);
    planner = owned.get();
  }
#endif
  detail::IndexV2Reader reader(index_path);
  return run_indexed_impl(reader, pattern, opts, planner, aot, matches_out, nullptr, nullptr, nullptr);
}

GrepV2Stats grep_v2_indexed_to_fd(const std::string& index_path,
                                  const std::string& pattern,
                                  const GrepV2Options& opts,
                                  int out_fd,
                                  const NeuralPlanner* planner) {
  std::unique_ptr<AotPolicy> owned_aot;
  const AotPolicy* aot = resolve_aot_policy(opts, owned_aot);
#if !defined(SPLM_GREP_V2_AOT_ONLY)
  std::unique_ptr<NeuralPlanner> owned;
  const bool need_planner = !(opts.forced_scan >= 0 && opts.forced_index >= 0 && opts.forced_threads >= 0);
  if (need_planner && !planner && !aot) {
    owned = make_planner_from_opts(opts, NeuralPlanner::Usage::OneShot);
    planner = owned.get();
  }
#endif
  detail::IndexV2Reader reader(index_path);
  FdSink sink(out_fd);
  return run_indexed_impl(reader, pattern, opts, planner, aot, nullptr, nullptr, &sink, nullptr);
}

size_t list_files_v2_streaming(const std::string& root_dir,
                               const GrepV2Options& opts,
                               int out_fd,
                               std::vector<std::string>* paths_out) {
  struct stat st{};
  if (::stat(root_dir.c_str(), &st) == 0 && S_ISREG(st.st_mode)) {
    splm::fast::GlobFilter single_glob(opts.globs, opts.type_globs);
    if (!single_glob.empty()) {
      const std::string_view rel = opts.strip_root.empty()
          ? std::string_view(root_dir)
          : splm::fast::GlobFilter::strip_root(root_dir, opts.strip_root);
      if (!single_glob.match_file(rel, splm::fast::GlobFilter::basename_of(rel))) {
        return 0;
      }
    }
    if (out_fd >= 0) {
      FdSink sink(out_fd);
      std::string buf = root_dir + "\n";
      sink.flush_buffer(buf);
    } else if (paths_out) {
      paths_out->push_back(root_dir);
    }
    return 1;
  }

  const bool skip_hidden = opts.skip_hidden && !opts.no_ignore;
  const bool use_gitignore = !opts.no_ignore;
  splm::fast::GlobFilter glob_filter(opts.globs, opts.type_globs);
  std::string root_canon;
  std::shared_ptr<const splm::fast::GitignoreNode> root_gi;
  if (use_gitignore) {
    root_gi = splm::fast::load_root_gitignore(root_dir, &root_canon);
  }

  const int n_threads = std::max(1, opts.threads > 0 ? opts.threads : 8);
  std::unique_ptr<FdSink> sink;
  if (out_fd >= 0) sink = std::make_unique<FdSink>(out_fd);

  std::vector<size_t> counts(static_cast<size_t>(n_threads), 0);
  std::vector<std::vector<std::string>> wpaths(static_cast<size_t>(n_threads));
  std::vector<std::exception_ptr> errors(static_cast<size_t>(n_threads));

  struct FileDirTask {
    int fd = -1;
    std::string path;
    std::string canon;
    std::string rel_prefix;
    std::shared_ptr<const splm::fast::GitignoreNode> gi;
    bool is_root = false;
  };
  constexpr int kMaxQueuedDirFds = 128;
  std::atomic<int> open_q_fds{0};

  auto join_canon = [](const std::string& base, const char* nm, size_t nlen) {
    std::string out;
    out.reserve(base.size() + 1 + nlen);
    out.append(base);
    if (!out.empty() && out.back() != '/') out.push_back('/');
    out.append(nm, nlen);
    return out;
  };
  auto join_rel = [](const std::string& rel_prefix, const char* nm, size_t nlen) {
    std::string out;
    out.reserve(rel_prefix.size() + nlen);
    out.append(rel_prefix);
    out.append(nm, nlen);
    return out;
  };

  std::string init_rel;
  if (!opts.strip_root.empty()) {
    std::string_view stripped = splm::fast::GlobFilter::strip_root(root_dir, opts.strip_root);
    if (!stripped.empty() && stripped != root_dir) {
      init_rel.assign(stripped);
      if (init_rel.back() != '/') init_rel.push_back('/');
    }
  }

  std::mutex q_mtx;
  std::condition_variable q_cv;
  std::deque<FileDirTask> dir_queue;
  dir_queue.push_back({-1, root_dir, root_canon, std::move(init_rel), root_gi, true});
  int active_workers = 0;
  std::atomic<int> idle_workers{n_threads};
  bool done = false;

  auto worker = [&](int tid) {
    try {
      std::string out_buf;
      if (sink) out_buf.reserve(64 * 1024);
      auto& my_paths = wpaths[static_cast<size_t>(tid)];
      std::vector<FileDirTask> local_stack;
      local_stack.reserve(64);
      bool is_active = false;
      size_t local_count = 0;

      struct RawListEntry { uint32_t off; uint32_t len; bool is_dir; };
      std::vector<RawListEntry> raw_entries;
      raw_entries.reserve(128);
      std::vector<char> name_pool;
      name_pool.reserve(4096);
#if defined(__APPLE__)
      struct attrlist al{};
      al.bitmapcount = ATTR_BIT_MAP_COUNT;
      al.commonattr = ATTR_CMN_RETURNED_ATTRS | ATTR_CMN_NAME | ATTR_CMN_OBJTYPE;
      std::vector<char> bulk_buf(64 * 1024);
#endif

      for (;;) {
        FileDirTask task;
        if (!local_stack.empty()) {
          task = std::move(local_stack.back());
          local_stack.pop_back();
        } else {
          std::unique_lock<std::mutex> lk(q_mtx);
          if (is_active) {
            --active_workers;
            is_active = false;
            idle_workers.fetch_add(1, std::memory_order_relaxed);
            if (dir_queue.empty() && active_workers == 0) {
              done = true;
              q_cv.notify_all();
              break;
            }
          }
          q_cv.wait(lk, [&] { return !dir_queue.empty() || done; });
          if (done && dir_queue.empty()) break;
          task = std::move(dir_queue.front());
          dir_queue.pop_front();
          ++active_workers;
          is_active = true;
          idle_workers.fetch_sub(1, std::memory_order_relaxed);
        }

        int dfd = task.fd;
        if (dfd >= 0) {
          open_q_fds.fetch_sub(1, std::memory_order_relaxed);
        } else {
          dfd = ::open(task.path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | (task.is_root ? 0 : O_NOFOLLOW));
        }
        const std::string& cur_dir = task.path;
        const bool need_slash = (!cur_dir.empty() && cur_dir.back() != '/');
        if (dfd >= 0) {
          raw_entries.clear();
          name_pool.clear();
          uint8_t present_mask = 0;
#if defined(__APPLE__)
          for (;;) {
            int n = ::getattrlistbulk(dfd, &al, bulk_buf.data(), bulk_buf.size(), 0);
            if (n <= 0) break;
            const char* p = bulk_buf.data();
            for (int i = 0; i < n; ++i) {
              uint32_t rec_len = 0;
              std::memcpy(&rec_len, p, 4);
              const char* f = p + 4;
              attribute_set_t ret{};
              std::memcpy(&ret, f, sizeof(ret));
              f += sizeof(ret);
              const char* name = nullptr;
              size_t name_len = 0;
              if (ret.commonattr & ATTR_CMN_NAME) {
                attrreference_t nr{};
                std::memcpy(&nr, f, sizeof(nr));
                name = f + nr.attr_dataoffset;
                name_len = (nr.attr_length > 0 && name[nr.attr_length - 1] == '\0')
                               ? static_cast<size_t>(nr.attr_length - 1)
                               : static_cast<size_t>(nr.attr_length);
                f += sizeof(nr);
              }
              fsobj_type_t otype = VNON;
              if (ret.commonattr & ATTR_CMN_OBJTYPE) {
                std::memcpy(&otype, f, sizeof(otype));
              }
              p += rec_len;
              if (!name || name_len == 0) continue;
              if (name[0] == '.') {
                if (use_gitignore && !task.is_root) {
                  present_mask |= splm::fast::ignore_file_mask(std::string_view(name, name_len));
                }
                if (name_len == 1 || (name_len == 2 && name[1] == '.')) continue;
                if (name_len == 4 && std::memcmp(name, ".git", 4) == 0) continue;
                if (skip_hidden && !use_gitignore) continue;
              }
              if (otype == VDIR || otype == VREG) {
                const uint32_t off = static_cast<uint32_t>(name_pool.size());
                name_pool.insert(name_pool.end(), name, name + name_len);
                name_pool.push_back('\0');
                raw_entries.push_back({off, static_cast<uint32_t>(name_len), otype == VDIR});
              }
            }
          }

          std::shared_ptr<const splm::fast::GitignoreNode> cur_gi = task.gi;
          if (use_gitignore && !task.is_root && present_mask != 0) {
            cur_gi = splm::fast::load_child_gitignore(cur_gi, dfd, task.canon, present_mask);
          }

          for (const auto& re : raw_entries) {
            const char* name = name_pool.data() + re.off;
            const size_t name_len = re.len;
            const std::string_view name_sv(name, name_len);
            if (re.is_dir) {
              if (splm::fast::should_skip_entry(cur_gi, task.canon, name_sv, true, skip_hidden)) continue;
              std::string child_rel;
              if (!glob_filter.empty()) {
                child_rel = join_rel(task.rel_prefix, name, name_len);
                if (glob_filter.should_skip_dir(child_rel, name_sv)) continue;
                child_rel.push_back('/');
              }
              std::string sub;
              sub.reserve(cur_dir.size() + 1 + name_len);
              sub.append(cur_dir);
              if (need_slash) sub.push_back('/');
              sub.append(name, name_len);
              int sfd = -1;
              if (open_q_fds.load(std::memory_order_relaxed) < kMaxQueuedDirFds) {
                sfd = ::openat(dfd, name, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
                if (sfd >= 0) open_q_fds.fetch_add(1, std::memory_order_relaxed);
              }
              std::string child_canon = use_gitignore ? join_canon(task.canon, name, name_len) : std::string{};
              local_stack.push_back({sfd, std::move(sub), std::move(child_canon),
                                     std::move(child_rel), cur_gi, false});
            } else {
              if (splm::fast::should_skip_entry(cur_gi, task.canon, name_sv, false, skip_hidden)) continue;
              if (!glob_filter.empty()) {
                std::string entry_rel = join_rel(task.rel_prefix, name, name_len);
                if (!glob_filter.match_file(entry_rel, name_sv)) continue;
              }
              ++local_count;
              if (sink) {
                out_buf.append(cur_dir);
                if (need_slash) out_buf.push_back('/');
                out_buf.append(name, name_len);
                out_buf.push_back('\n');
                if (out_buf.size() >= MatchOutput::kFlushThreshold) {
                  sink->flush_buffer(out_buf);
                }
              } else if (paths_out) {
                std::string full;
                full.reserve(cur_dir.size() + 1 + name_len);
                full.append(cur_dir);
                if (need_slash) full.push_back('/');
                full.append(name, name_len);
                my_paths.push_back(std::move(full));
              }
            }
          }
          ::close(dfd);
#else
          DIR* d = ::fdopendir(dfd);
          if (!d) {
            ::close(dfd);
          } else {
            const int active_fd = ::dirfd(d);
            while (const dirent* ent = ::readdir(d)) {
              const char* name = ent->d_name;
              const size_t name_len = std::strlen(name);
              if (name[0] == '.') {
                if (use_gitignore && !task.is_root) {
                  present_mask |= splm::fast::ignore_file_mask(std::string_view(name, name_len));
                }
                if (name_len == 1 || (name_len == 2 && name[1] == '.')) continue;
                if (name_len == 4 && std::memcmp(name, ".git", 4) == 0) continue;
                if (skip_hidden && !use_gitignore) continue;
              }
              bool is_dir = (ent->d_type == DT_DIR);
              bool is_reg = (ent->d_type == DT_REG);
              if (ent->d_type == DT_UNKNOWN) {
                struct stat est{};
                if (::fstatat(active_fd, name, &est, AT_SYMLINK_NOFOLLOW) != 0) continue;
                is_dir = S_ISDIR(est.st_mode);
                is_reg = S_ISREG(est.st_mode);
              }
              if (is_dir || is_reg) {
                const uint32_t off = static_cast<uint32_t>(name_pool.size());
                name_pool.insert(name_pool.end(), name, name + name_len);
                name_pool.push_back('\0');
                raw_entries.push_back({off, static_cast<uint32_t>(name_len), is_dir});
              }
            }

            std::shared_ptr<const splm::fast::GitignoreNode> cur_gi = task.gi;
            if (use_gitignore && !task.is_root && present_mask != 0) {
              cur_gi = splm::fast::load_child_gitignore(cur_gi, active_fd, task.canon, present_mask);
            }

            for (const auto& re : raw_entries) {
              const char* name = name_pool.data() + re.off;
              const size_t name_len = re.len;
              const std::string_view name_sv(name, name_len);
              if (re.is_dir) {
                if (splm::fast::should_skip_entry(cur_gi, task.canon, name_sv, true, skip_hidden)) continue;
                std::string child_rel;
                if (!glob_filter.empty()) {
                  child_rel = join_rel(task.rel_prefix, name, name_len);
                  if (glob_filter.should_skip_dir(child_rel, name_sv)) continue;
                  child_rel.push_back('/');
                }
                std::string sub = cur_dir;
                if (need_slash) sub.push_back('/');
                sub.append(name, name_len);
                std::string child_canon = use_gitignore ? join_canon(task.canon, name, name_len) : std::string{};
                local_stack.push_back({-1, std::move(sub), std::move(child_canon),
                                       std::move(child_rel), cur_gi, false});
              } else {
                if (splm::fast::should_skip_entry(cur_gi, task.canon, name_sv, false, skip_hidden)) continue;
                if (!glob_filter.empty()) {
                  std::string entry_rel = join_rel(task.rel_prefix, name, name_len);
                  if (!glob_filter.match_file(entry_rel, name_sv)) continue;
                }
                ++local_count;
                if (sink) {
                  out_buf.append(cur_dir);
                  if (need_slash) out_buf.push_back('/');
                  out_buf.append(name, name_len);
                  out_buf.push_back('\n');
                  if (out_buf.size() >= MatchOutput::kFlushThreshold) {
                    sink->flush_buffer(out_buf);
                  }
                } else if (paths_out) {
                  std::string full;
                  full.reserve(cur_dir.size() + 1 + name_len);
                  full.append(cur_dir);
                  if (need_slash) full.push_back('/');
                  full.append(name, name_len);
                  my_paths.push_back(std::move(full));
                }
              }
            }
            ::closedir(d);
          }
#endif
        }

        if (n_threads > 1 && local_stack.size() > 1 &&
            idle_workers.load(std::memory_order_relaxed) > 0) {
          std::lock_guard<std::mutex> lk(q_mtx);
          const size_t share = std::min<size_t>(
              local_stack.size() - 1,
              static_cast<size_t>(std::max(1, idle_workers.load(std::memory_order_relaxed))));
          for (size_t i = 0; i < share; ++i) {
            dir_queue.push_back(std::move(local_stack.back()));
            local_stack.pop_back();
          }
          q_cv.notify_all();
        }
      }
      for (auto& rem : local_stack) {
        if (rem.fd >= 0) ::close(rem.fd);
      }
      if (sink && !out_buf.empty()) sink->flush_buffer(out_buf);
      counts[static_cast<size_t>(tid)] = local_count;
    } catch (...) {
      errors[static_cast<size_t>(tid)] = std::current_exception();
      std::lock_guard<std::mutex> lk(q_mtx);
      done = true;
      q_cv.notify_all();
    }
  };

  if (n_threads == 1) {
    worker(0);
  } else {
    std::vector<std::jthread> ths;
    ths.reserve(static_cast<size_t>(n_threads - 1));
    for (int t = 1; t < n_threads; ++t) ths.emplace_back(worker, t);
    worker(0);
  }
  for (auto& rem : dir_queue) {
    if (rem.fd >= 0) ::close(rem.fd);
  }
  for (auto& e : errors) if (e) std::rethrow_exception(e);
  size_t total = 0;
  for (size_t c : counts) total += c;
  if (paths_out) {
    paths_out->reserve(paths_out->size() + total);
    for (auto& wp : wpaths) {
      paths_out->insert(paths_out->end(),
                        std::make_move_iterator(wp.begin()),
                        std::make_move_iterator(wp.end()));
    }
  }
  return total;
}

size_t list_files_v2_indexed(const std::string& index_path,
                             int out_fd,
                             const GrepV2Options& opts,
                             std::vector<std::string>* paths_out) {
  detail::IndexV2Reader reader(index_path);
  const uint32_t n = reader.num_files();
  splm::fast::GlobFilter glob_filter(opts.globs, opts.type_globs);
  const bool has_filter = !glob_filter.empty() || !opts.path_prefixes.empty();

  if (!has_filter && !paths_out && out_fd < 0) return n;

  if (!has_filter && !paths_out && out_fd >= 0 && reader.paths_nul_terminated()) {
    FdSink sink(out_fd);
    const std::string_view blob = reader.paths_blob_view();
    std::string chunk;
    chunk.reserve(64 * 1024);
    size_t pos = 0;
    while (pos < blob.size()) {
      const size_t take = std::min<size_t>(64 * 1024, blob.size() - pos);
      chunk.assign(blob.data() + pos, take);
      for (char& c : chunk) {
        if (c == '\0') c = '\n';
      }
      sink.flush_buffer(chunk);
      pos += take;
    }
    return n;
  }

  std::unique_ptr<FdSink> sink;
  if (out_fd >= 0) sink = std::make_unique<FdSink>(out_fd);
  std::string buf;
  if (sink) buf.reserve(64 * 1024);
  if (paths_out) paths_out->reserve(paths_out->size() + n);

  size_t count = 0;
  for (uint32_t d = 0; d < n; ++d) {
    const std::string_view p = reader.path(d);
    if (has_filter) {
      const std::string_view rel = opts.strip_root.empty()
          ? p
          : splm::fast::GlobFilter::strip_root(p, opts.strip_root);
      if (!opts.path_prefixes.empty() && !matches_any_prefix(rel, opts.path_prefixes)) continue;
      if (!glob_filter.empty() &&
          !glob_filter.match_file(rel, splm::fast::GlobFilter::basename_of(rel))) continue;
    }
    ++count;
    if (sink) {
      buf.append(p);
      buf.push_back('\n');
      if (buf.size() >= MatchOutput::kFlushThreshold) sink->flush_buffer(buf);
    } else if (paths_out) {
      paths_out->emplace_back(p.data(), p.size());
    }
  }
  if (sink && !buf.empty()) sink->flush_buffer(buf);
  return count;
}

std::vector<size_t> grep_v2_batch_counts(const std::string& target,
                                         const std::vector<std::string>& patterns,
                                         const GrepV2Options& opts,
                                         bool is_index) {
  GrepV2Options copts = opts;
  copts.count_only = true;
  copts.files_only = false;
  std::vector<size_t> out;
  out.reserve(patterns.size());

  std::unique_ptr<AotPolicy> owned_aot;
  const AotPolicy* aot = resolve_aot_policy(copts, owned_aot);
#if !defined(SPLM_GREP_V2_AOT_ONLY)
  std::unique_ptr<NeuralPlanner> owned_mlx;
  const NeuralPlanner* mlx_p = nullptr;
  const bool need_planner = !(copts.forced_scan >= 0 && copts.forced_index >= 0 && copts.forced_threads >= 0);
  if (need_planner && !aot) {
    owned_mlx = make_planner_from_opts(copts, NeuralPlanner::Usage::Resident);
    mlx_p = owned_mlx.get();
  }
#else
  const NeuralPlanner* mlx_p = nullptr;
#endif

  if (is_index) {
    detail::IndexV2Reader reader(target);
    SessionWorkers pool;
    for (const auto& pat : patterns) {
      auto st = run_indexed_impl(reader, pat, copts, mlx_p, aot, nullptr, nullptr, nullptr, &pool);
      out.push_back(st.lines_matched);
    }
  } else {
    for (const auto& pat : patterns) {
      auto st = run_streaming_impl(target, pat, copts, mlx_p, aot, nullptr, nullptr);
      out.push_back(st.lines_matched);
    }
  }
  return out;
}

// Resident GrepV2Session (Loads mmap snapshot + AOT C++23 or MLX planner ONCE)
struct GrepV2Session::Impl {
  detail::IndexV2Reader index;
#if !defined(SPLM_GREP_V2_AOT_ONLY)
  std::unique_ptr<NeuralPlanner> planner;
#endif
  std::unique_ptr<AotPolicy> owned_aot;
  const AotPolicy* aot = nullptr;
  double load_ms = 0.0;
  mutable SessionWorkers workers;

  Impl(const std::string& index_path, const GrepV2Options& init_opts)
      : index(index_path) {
    if (!index.snapshot()) {
      throw std::invalid_argument("Session requires an index built with --snapshot");
    }
    const bool need_planner =
        !(init_opts.forced_scan >= 0 && init_opts.forced_index >= 0 && init_opts.forced_threads >= 0);
    if (need_planner) {
      const auto t0 = Clock::now();
      aot = resolve_aot_policy(init_opts, owned_aot);
#if !defined(SPLM_GREP_V2_AOT_ONLY)
      if (!aot) {
        planner = make_planner_from_opts(init_opts, NeuralPlanner::Usage::Resident);
      }
#endif
      load_ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
    }
  }
};

GrepV2Session::GrepV2Session(const std::string& index_path, const GrepV2Options& init_opts)
    : impl_(std::make_unique<Impl>(index_path, init_opts)) {}

GrepV2Session::~GrepV2Session() = default;

double GrepV2Session::planner_load_ms() const noexcept { return impl_->load_ms; }
uint64_t GrepV2Session::planner_param_count() const noexcept {
  if (impl_->aot) return impl_->aot->param_count();
#if !defined(SPLM_GREP_V2_AOT_ONLY)
  if (impl_->planner) return impl_->planner->param_count();
#endif
  return 0;
}
const std::string& GrepV2Session::planner_model_kind() const noexcept {
  static const std::string kNone = "forced";
  static const std::string kAot = "aot-neon";
  if (impl_->aot) return kAot;
#if !defined(SPLM_GREP_V2_AOT_ONLY)
  if (impl_->planner) return impl_->planner->model_kind();
#endif
  return kNone;
}
const std::string& GrepV2Session::planner_device() const noexcept {
  static const std::string kNone = "none";
  static const std::string kAotDev = "cpu-neon-aot";
  if (impl_->aot) return kAotDev;
#if !defined(SPLM_GREP_V2_AOT_ONLY)
  if (impl_->planner) return impl_->planner->device_name();
#endif
  return kNone;
}
size_t GrepV2Session::plan_cache_hits() const noexcept {
#if !defined(SPLM_GREP_V2_AOT_ONLY)
  if (impl_->planner) return impl_->planner->plan_cache_hits();
#endif
  return 0;
}
size_t GrepV2Session::plan_cache_misses() const noexcept {
#if !defined(SPLM_GREP_V2_AOT_ONLY)
  if (impl_->planner) return impl_->planner->plan_cache_misses();
#endif
  return 0;
}

GrepTelemetry GrepV2Session::probe_telemetry(const std::string& pattern, const GrepV2Options& opts) const {
  if (opts.regex) {
    splm::fast::detail::Regex rx(pattern, opts.case_insensitive, opts.pcre);
    return impl_->index.probe_regex_telemetry(rx, pattern, opts);
  }
  return impl_->index.probe_literal_telemetry(pattern, opts);
}

GrepV2Stats GrepV2Session::search(const std::string& pattern,
                                  const GrepV2Options& opts,
                                  std::vector<GrepMatch>* matches_out) const {
#if !defined(SPLM_GREP_V2_AOT_ONLY)
  const NeuralPlanner* p = impl_->planner.get();
#else
  const NeuralPlanner* p = nullptr;
#endif
  return run_indexed_impl(impl_->index, pattern, opts, p, impl_->aot,
                          matches_out, nullptr, nullptr, &impl_->workers);
}

GrepV2Stats GrepV2Session::search_formatted(const std::string& pattern,
                                            const GrepV2Options& opts,
                                            std::vector<std::string>& chunks) const {
  if (opts.count_only) {
    auto st = search(pattern, opts, nullptr);
    chunks.assign(1, std::to_string(st.lines_matched) + "\n");
    return st;
  }
#if !defined(SPLM_GREP_V2_AOT_ONLY)
  const NeuralPlanner* p = impl_->planner.get();
#else
  const NeuralPlanner* p = nullptr;
#endif
  return run_indexed_impl(impl_->index, pattern, opts, p, impl_->aot,
                          nullptr, &chunks, nullptr, &impl_->workers);
}

size_t GrepV2Session::list_files(std::vector<std::string>& paths_out,
                                 const GrepV2Options& opts) const {
  const uint32_t n = impl_->index.num_files();
  splm::fast::GlobFilter glob_filter(opts.globs, opts.type_globs);
  const bool has_filter = !glob_filter.empty() || !opts.path_prefixes.empty();
  paths_out.reserve(paths_out.size() + n);
  size_t count = 0;
  for (uint32_t d = 0; d < n; ++d) {
    const std::string_view p = impl_->index.path(d);
    const std::string_view rel = opts.strip_root.empty()
        ? p
        : splm::fast::GlobFilter::strip_root(p, opts.strip_root);
    if (has_filter) {
      if (!opts.path_prefixes.empty() && !matches_any_prefix(rel, opts.path_prefixes)) continue;
      if (!glob_filter.empty() &&
          !glob_filter.match_file(rel, splm::fast::GlobFilter::basename_of(rel))) continue;
    }
    ++count;
    paths_out.emplace_back(rel.data(), rel.size());
  }
  return count;
}

uint32_t GrepV2Session::num_files() const noexcept {
  return impl_->index.num_files();
}

}  // namespace splm::grep_v2
