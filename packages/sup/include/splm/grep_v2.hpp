#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace splm::grep_v2 {

// Distinct Algorithmic Schedule Axes (4 x 4 x 4 = 64 combinations)

enum class ScanSchedule : int {
  Neon2Anchor64B = 0,    // 64B unrolled NEON 2-rare-anchor memmem
  MemchrVerify = 1,      // Single rarest-byte memchr + verify
  Neon3AnchorWord = 2,   // 64B unrolled NEON 3-anchor / word-aligned filter
  ShardedIntraFile = 3,  // Multi-core intra-file sharded scan
};

enum class IndexSchedule : int {
  SparseVarintBitmap = 0,  // Sparse varint decode + O(1) bitmap filter -> full-doc scan
  WordwiseBitmapAnd = 1,   // NEON/64-bit wordwise bitmap AND -> full-doc scan
  GallopingSkip = 2,       // Gallop over skipped candidates, then scan documents
  LineAccelJump = 3,       // Adaptive doc intersection + restart-indexed line-level accelerator jump
};

enum class ThreadSchedule : int {
  Threads1 = 0,
  Threads2 = 1,
  Threads4 = 2,
  Threads8 = 3,
};

constexpr int kNumScanSchedules = 4;
constexpr int kNumIndexSchedules = 4;
constexpr int kNumThreadSchedules = 4;

const char* scan_schedule_name(ScanSchedule s) noexcept;
const char* index_schedule_name(IndexSchedule s) noexcept;
const char* thread_schedule_name(ThreadSchedule s) noexcept;
int thread_schedule_count(ThreadSchedule s) noexcept;

// Workload and corpus telemetry for the MLX planner
enum class SearchMode : int {
  LiveFile = 0,
  LiveDir = 1,
  IdxCompact = 2,
  IdxSnapshot = 3,
  IdxSnapshotLz4 = 4,
  IdxSnapshotLine = 5,
};

enum class OutputMode : int {
  Lines = 0,
  Count = 1,
  Files = 2,
};

struct GrepTelemetry {
  SearchMode mode = SearchMode::LiveDir;
  OutputMode out_mode = OutputMode::Lines;
  bool is_regex = false;
  bool case_insensitive = false;
  uint32_t needle_len = 0;       // effective literal or first regex anchor length
  uint32_t rarity_1 = 0;         // rarest byte rarity score (1..95)
  uint32_t rarity_2 = 0;         // 2nd rarest byte rarity score (1..95)
  uint32_t rarity_3 = 0;         // 3rd rarest byte rarity score (1..95)
  uint32_t repeat_flag = 0;      // 1 if repeated chars or all low-rarity bytes
  uint32_t num_trigrams = 0;     // unique query trigrams
  uint32_t num_sparse = 0;       // sparse varint trigrams
  uint32_t num_bitmap = 0;       // dense bitmap trigrams
  uint32_t min_df = 0;           // smallest posting list df (0 if absent or live)
  uint32_t max_df = 0;           // largest posting list df
  uint32_t num_files = 0;        // snapshot or sampled file count
  uint64_t est_bytes = 0;        // exact file bytes or estimated candidate bytes
  uint64_t max_doc_bytes = 0;    // largest observed document size
  bool line_accel_avail = false; // whether line-accel can safely cover this query
  uint32_t la_num_trigs = 0;     // number of accelerated trigrams available
  uint32_t la_min_lines = 0;     // rarest accelerated trigram total line postings
  uint32_t la_total_lines = 0;   // total indexed corpus lines

  // Compact deterministic IR prompt for MLX SplmModelV2 tokenization.
  std::string to_ir_prompt() const;

  // Coarse discrete telemetry key for optional --plan-cache (pattern-class caching).
  std::string class_cache_key() const;
};

struct GrepPlan {
  ScanSchedule scan = ScanSchedule::Neon2Anchor64B;
  IndexSchedule index = IndexSchedule::SparseVarintBitmap;
  ThreadSchedule threads = ThreadSchedule::Threads4;
  double plan_ms = 0.0;
  bool from_cache = false;
  std::string ir_prompt;
};

struct GrepMatch {
  std::string path;
  uint32_t line_no = 0;
  std::string line;
  std::vector<std::string> before;
  std::vector<std::string> after;
  bool line_truncated = false;
};

struct GrepV2Options {
  bool case_insensitive = false;
  bool count_only = false;
  bool files_only = false;
  bool skip_hidden = true;
  bool skip_binary = true;
  bool no_ignore = false;
  bool regex = false;
  bool pcre = false;             // -P / --pcre2 lookahead, lookbehind, backreferences
  int threads = 0;               // 0 => neural planner selects 1T/2T/4T/8T; >0 => explicit user override
  std::string index_path;
  bool snapshot = false;
  bool compress_snapshot = false;
  bool line_index = false;

  // Agent-ready filtering, context & output-budget controls
  std::vector<std::string> globs;         // -g / --glob (repeatable)
  std::vector<std::string> type_globs;    // -t / --type: expanded language-type globs (ANDed with globs)
  std::vector<std::string> path_prefixes; // optional indexed path prefix filters
  std::vector<std::string> excluded_paths; // optional sorted relative paths to skip in indexed search
  std::string strip_root;                 // optional root prefix for glob matching on indexed paths
  bool word_regexp = false;               // -w / --word-regexp
  uint32_t before_context = 0;            // -B / --before-context
  uint32_t after_context = 0;             // -A / --after-context
  size_t max_count = 0;                   // -m / --max-count (max matching lines per file; 0 = unlimited)
  size_t max_emitted_per_file = 0;        // cap emitted matches per file while still counting all matches (0 = unlimited)
  size_t max_matches = 0;                 // --max-matches (max total matching lines returned; 0 = unlimited)
  size_t max_retained_matches = 0;        // bound retained GrepMatch structs to deterministic top-K while keeping exact counts (0 = unlimited)
  size_t max_line_chars = 0;              // --max-line-chars (truncate line text at N bytes + "..."; 0 = unlimited)
  bool collect_file_counts = false;       // populate GrepV2Stats::file_counts for --per-file / --json / MCP

  // Neural planner options
  bool use_aot_policy = false;   // true => pure C++23 AOT NEON/AVX2 neural policy (< 1 us, zero MLX)
  std::string policy_weights_path;  // optional .splmpol override for AOT policy
  std::string model_path;        // empty => default checkpoint for model_kind
  std::string tokenizer_path;    // empty => models/cpp_bpe_8k.bin
  std::string model_kind = "nano";  // "nano" (~0.6M SplmModelV2), "44m" (43.9M), or "aot" (AOT C++23 NEON)
  bool use_plan_cache = false;   // cache neural plan per pattern-class in resident sessions
  bool force_cpu_mlx = true;     // Device preference for nano. The 44m model uses Metal.

  // Optional forced schedule overrides (-1 = use neural planner) for oracle measurement & tests
  int forced_scan = -1;
  int forced_index = -1;
  int forced_threads = -1;
};

struct GrepV2Stats {
  size_t files_scanned = 0;
  size_t files_matched = 0;
  size_t lines_matched = 0;
  size_t bytes_scanned = 0;
  double plan_ms = 0.0;
  double index_ms = 0.0;
  double search_ms = 0.0;
  double elapsed_ms = 0.0;
  GrepPlan plan;
  std::vector<std::pair<std::string, size_t>> file_counts;
};

struct IndexV2Stats {
  size_t files_indexed = 0;
  size_t bytes_indexed = 0;
  size_t unique_trigrams = 0;
  size_t total_postings = 0;
  size_t index_bytes = 0;
  double elapsed_ms = 0.0;
};

// Literal search primitives

uint8_t byte_rarity_score(uint8_t c) noexcept;

void pick_anchors_3(const uint8_t* needle, size_t len,
                    size_t& off1, size_t& off2, size_t& off3) noexcept;

const uint8_t* scan_memmem_dispatch(ScanSchedule sched,
                                    const uint8_t* hay, size_t hay_len,
                                    const uint8_t* needle, size_t needle_len,
                                    bool case_insensitive = false) noexcept;

size_t scan_count_lines_dispatch(ScanSchedule sched,
                                 const uint8_t* buf, size_t len,
                                 const uint8_t* needle, size_t needle_len,
                                 bool case_insensitive = false,
                                 int threads = 1) noexcept;

void scan_find_lines_dispatch(ScanSchedule sched,
                              const uint8_t* buf, size_t len,
                              const uint8_t* needle, size_t needle_len,
                              bool case_insensitive,
                              int threads,
                              std::vector<std::pair<uint32_t, std::string>>& out);

size_t count_newlines_simd(const uint8_t* p, size_t len) noexcept;

// MLX splm-v2 schedule planner
struct PlannerTrainSample {
  std::string ir_prompt;
  int scan_label = 0;
  int index_label = 0;
  int thread_label = 0;
  float sample_weight = 1.0f;
  // Optional Boltzmann targets from measured timings.
  bool has_soft_targets = false;
  float scan_probs[kNumScanSchedules] = {0.f, 0.f, 0.f, 0.f};
  float index_probs[kNumIndexSchedules] = {0.f, 0.f, 0.f, 0.f};
  float thread_probs[kNumThreadSchedules] = {0.f, 0.f, 0.f, 0.f};
};

struct PlannerTrainConfig {
  std::string model_kind = "nano";      // "nano" or "44m"
  std::string init_weights_path;        // for "44m": models/splm_fast_v2_44m.safetensors
  std::string tokenizer_path;
  std::string out_weights_path;
  int epochs = 25;
  int batch_size = 32;
  float lr = 3e-3f;
  float weight_decay = 1e-2f;
  int fixed_seq_len = 40;
  uint64_t seed = 20261213ULL;
};

struct PlannerTrainReport {
  uint64_t param_count = 0;
  int fixed_seq_len = 40;
  double train_loss = 0.0;
  double val_loss = 0.0;
  double val_scan_acc = 0.0;
  double val_index_acc = 0.0;
  double val_thread_acc = 0.0;
  double train_elapsed_s = 0.0;
};

class NeuralPlanner {
 public:
  enum class Usage { Resident, OneShot };

  NeuralPlanner(const std::string& weights_safetensors,
                const std::string& tokenizer_bin,
                const std::string& model_kind = "nano",
                bool prefer_cpu = true,
                Usage usage = Usage::Resident);
  ~NeuralPlanner();

  NeuralPlanner(NeuralPlanner&&) noexcept;
  NeuralPlanner& operator=(NeuralPlanner&&) noexcept;
  NeuralPlanner(const NeuralPlanner&) = delete;
  NeuralPlanner& operator=(const NeuralPlanner&) = delete;

  static std::string default_nano_weights_path();
  static std::string default_44m_weights_path();
  static std::string default_tokenizer_path();

  uint64_t param_count() const noexcept;
  int fixed_seq_len() const noexcept;
  const std::string& model_kind() const noexcept;
  const std::string& device_name() const noexcept;

  // Live MLX forward pass -> (ScanSchedule, IndexSchedule, ThreadSchedule).
  GrepPlan plan(const GrepTelemetry& telemetry, bool use_plan_cache = false) const;
  GrepPlan plan_from_prompt(const std::string& ir_prompt) const;

  void clear_plan_cache() const;
  size_t plan_cache_hits() const noexcept;
  size_t plan_cache_misses() const noexcept;

  // Train the nano model or fit a selector to the frozen 44m backbone.
  static PlannerTrainReport train_and_save(const std::vector<PlannerTrainSample>& train_samples,
                                           const std::vector<PlannerTrainSample>& val_samples,
                                           const PlannerTrainConfig& cfg);

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

// High-Level Search, Index, and Resident Neural Session API

IndexV2Stats build_trigram_index_v2(const std::string& root_dir,
                                    const std::string& index_path,
                                    const GrepV2Options& opts);

GrepV2Stats grep_v2_streaming(const std::string& root_dir,
                              const std::string& pattern,
                              const GrepV2Options& opts,
                              const NeuralPlanner* planner = nullptr,
                              std::vector<GrepMatch>* matches_out = nullptr);

GrepV2Stats grep_v2_streaming_to_fd(const std::string& root_dir,
                                    const std::string& pattern,
                                    const GrepV2Options& opts,
                                    int out_fd,
                                    const NeuralPlanner* planner = nullptr);

GrepV2Stats grep_v2_indexed(const std::string& index_path,
                            const std::string& pattern,
                            const GrepV2Options& opts,
                            const NeuralPlanner* planner = nullptr,
                            std::vector<GrepMatch>* matches_out = nullptr);

GrepV2Stats grep_v2_indexed_to_fd(const std::string& index_path,
                                  const std::string& pattern,
                                  const GrepV2Options& opts,
                                  int out_fd,
                                  const NeuralPlanner* planner = nullptr);

// Fast parallel file enumeration (--files) and multi-pattern count (--batch-count).
size_t list_files_v2_streaming(const std::string& root_dir,
                               const GrepV2Options& opts,
                               int out_fd,
                               std::vector<std::string>* paths_out = nullptr);

size_t list_files_v2_indexed(const std::string& index_path,
                             int out_fd,
                             const GrepV2Options& opts = {},
                             std::vector<std::string>* paths_out = nullptr);

std::vector<size_t> grep_v2_batch_counts(const std::string& target,
                                         const std::vector<std::string>& patterns,
                                         const GrepV2Options& opts,
                                         bool is_index);

// Resident neural grep session: loads mmap snapshot + MLX SplmModelV2 planner ONCE.
class GrepV2Session {
 public:
  explicit GrepV2Session(const std::string& index_path,
                         const GrepV2Options& init_opts = {});
  ~GrepV2Session();

  GrepV2Session(const GrepV2Session&) = delete;
  GrepV2Session& operator=(const GrepV2Session&) = delete;

  double planner_load_ms() const noexcept;
  uint64_t planner_param_count() const noexcept;
  const std::string& planner_model_kind() const noexcept;
  const std::string& planner_device() const noexcept;
  size_t plan_cache_hits() const noexcept;
  size_t plan_cache_misses() const noexcept;

  // Probe dictionary telemetry for a query without running search (for benchmarking/data collection).
  GrepTelemetry probe_telemetry(const std::string& pattern, const GrepV2Options& opts) const;

  // Execute search using resident MLX planner (or forced schedule overrides in opts).
  GrepV2Stats search(const std::string& pattern,
                     const GrepV2Options& opts,
                     std::vector<GrepMatch>* matches_out = nullptr) const;

  // Overwrites reusable worker chunk buffers with unframed CLI response + returns full timing stats.
  GrepV2Stats search_formatted(const std::string& pattern,
                               const GrepV2Options& opts,
                               std::vector<std::string>& chunks) const;

  // Enumerate all indexed paths in this resident snapshot.
  size_t list_files(std::vector<std::string>& paths_out,
                    const GrepV2Options& opts = {}) const;

  uint32_t num_files() const noexcept;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace splm::grep_v2
