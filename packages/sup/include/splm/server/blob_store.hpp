#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace splm::server {

using BlobSha = std::array<uint8_t, 20>;
using BlobId = uint32_t;

inline constexpr BlobId kInvalidBlobId = std::numeric_limits<BlobId>::max();

// Flags stored in BlobMeta::flags.
inline constexpr uint32_t kBlobFlagZstd = 1u << 0;

struct BlobShaHash {
  size_t operator()(const BlobSha& sha) const noexcept;
};

std::string sha_to_hex(const BlobSha& sha);
bool hex_to_sha(std::string_view hex, BlobSha& out) noexcept;

// Fast deterministic zero-dependency 64-bit integrity checksum (XXH64).
uint64_t checksum64(const void* data, size_t len) noexcept;

// Durable atomic file write: temp file in same directory -> write -> fsync ->
// rename -> parent directory fsync.
void atomic_write_file(const std::filesystem::path& target,
                       const void* data,
                       size_t size);
void fsync_directory(const std::filesystem::path& dir);

// ASCII case-folded 24-bit trigram helpers.
inline constexpr uint8_t ascii_lower(uint8_t c) noexcept {
  return (c >= 'A' && c <= 'Z') ? static_cast<uint8_t>(c + 32u) : c;
}

inline constexpr uint32_t pack_trigram(uint8_t a, uint8_t b, uint8_t c) noexcept {
  return (static_cast<uint32_t>(ascii_lower(a)) << 16u) |
         (static_cast<uint32_t>(ascii_lower(b)) << 8u) |
         static_cast<uint32_t>(ascii_lower(c));
}

// Extracts all unique sorted ASCII-lowercased 24-bit trigrams from `text`.
// Never caps or skips high-trigram text files.
void extract_unique_trigrams(std::string_view text, std::vector<uint32_t>& out);

enum class SymbolKind : uint8_t {
  Function = 1,
  Type = 2,
  Macro = 3,
  Variable = 4,
};

struct SymbolDef {
  std::string name;
  SymbolKind kind = SymbolKind::Function;
  uint32_t line = 0;  // 1-based line number
  uint32_t col = 0;   // 1-based byte column within line
};

// Fast multi-language definition extractor (C/C++/Go/Python/Rust/JS/TS).
void extract_symbols(std::string_view content, std::vector<SymbolDef>& out);

struct BlobMeta {
  BlobSha sha{};
  uint64_t data_offset = 0;
  uint32_t stored_size = 0;
  uint32_t raw_size = 0;
  uint32_t flags = 0;
  uint64_t payload_hash64 = 0;
  uint32_t sym_offset = 0;
  uint32_t sym_count = 0;
};

struct BlobIngestItem {
  BlobSha sha{};
  std::string content;
};

struct IngestResult {
  std::vector<BlobId> ids;
  uint32_t ingested_count = 0;
  uint32_t reused_count = 0;
  uint64_t raw_bytes_ingested = 0;
  uint64_t stored_bytes_ingested = 0;
};

struct BlobStoreOptions {
  uint32_t num_threads = 0;  // 0 = hardware_concurrency (clamped to >= 1)
  int zstd_level = 3;
};

struct BlobIngestOptions {
  // When true (P1 default), updates the global `<data_dir>/blobs/trigrams.idx`.
  // When false (P2 immutable layers), skips global trigram merging so delta
  // ingestion is strictly O(new_blobs) in CPU, memory, and disk.
  bool update_global_trigrams = true;
  bool extract_symbols = true;
};

// Content-addressed, zstd-compressed, checksummed, durably persisted blob store
// with per-blob extracted symbols and a shared trigram inverted index.
//
// Read operations (`read_blob`, `find_blob`, `blob_meta`, `blob_symbols`,
// `query_trigrams_and`, `query_trigrams_or`) are thread-safe and lock-free.
class BlobStore {
 public:
  static std::unique_ptr<BlobStore> open(const std::filesystem::path& data_dir,
                                         BlobStoreOptions opts = {});

  ~BlobStore();

  BlobStore(const BlobStore&) = delete;
  BlobStore& operator=(const BlobStore&) = delete;
  BlobStore(BlobStore&&) = delete;
  BlobStore& operator=(BlobStore&&) = delete;

  const std::filesystem::path& data_dir() const noexcept { return data_dir_; }
  const std::filesystem::path& blobs_dir() const noexcept { return blobs_dir_; }

  // Lock-free queries.
  uint32_t blob_count() const noexcept;
  uint32_t trigram_count() const noexcept;
  std::optional<BlobId> find_blob(const BlobSha& sha) const noexcept;
  BlobMeta blob_meta(BlobId id) const;
  std::vector<SymbolDef> blob_symbols(BlobId id) const;

  // Lock-free content retrieval directly from mmap'd blob data segment into
  // caller-provided `out` buffer (using reusable thread-local ZSTD_DCtx).
  bool read_blob(BlobId id, std::string& out) const;

  // Bounded-memory sharded hot-blob read returning immutable shared content
  // (zero-copy on cache hit; falls back to ZSTD decompression on miss).
  // When `cache_hit_out` is non-null, sets `*cache_hit_out` to true on ReadCache hit.
  std::shared_ptr<const std::string> read_blob_cached(
      BlobId id,
      bool* cache_hit_out = nullptr) const;

  // Shared trigram inverted index queries returning sorted unique BlobIds.
  std::vector<BlobId> query_trigrams_and(
      std::span<const uint32_t> trigrams) const;
  std::vector<BlobId> query_trigrams_or(
      std::span<const uint32_t> trigrams) const;

  // Parallel deduplicated batch ingestion. Skips blobs whose BlobSha is already
  // stored, compresses (+ optionally trigrams & extracts symbols) for new blobs
  // in parallel, appends durably, and atomically persists an incremental
  // metadata segment in O(new_blobs).
  IngestResult ingest_blobs(std::span<const BlobIngestItem> items,
                            BlobIngestOptions opts = {});

  // Total bytes occupied on disk under `<data_dir>/blobs/`.
  uint64_t total_disk_bytes() const;

  // Total bytes currently mmap'd by the active snapshot.
  uint64_t mapped_bytes() const noexcept;

 private:
  struct MetaSegment;
  struct Snapshot;
  struct ReadCache;

  BlobStore(std::filesystem::path data_dir, BlobStoreOptions opts);
  void init_or_load();
  std::shared_ptr<const Snapshot> load_snapshot() const noexcept;
  void publish_snapshot(std::shared_ptr<const Snapshot> snap);

  std::filesystem::path data_dir_;
  std::filesystem::path blobs_dir_;
  BlobStoreOptions opts_;

  mutable std::mutex write_mutex_;
  mutable std::shared_mutex sha_mutex_;
  std::unordered_map<BlobSha, BlobId, BlobShaHash> sha_to_id_;
  uint64_t committed_data_bytes_ = 0;
  uint64_t next_seg_seq_ = 1;

  mutable std::shared_mutex snap_mutex_;
  std::shared_ptr<const Snapshot> active_snapshot_;
  std::unique_ptr<ReadCache> read_cache_;
};

}  // namespace splm::server
