#pragma once

#include "splm/server/blob_store.hpp"

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace splm::server {

inline constexpr uint64_t kDefaultMaxBlobBytes = 2ULL * 1024ULL * 1024ULL;  // 2 MiB

// Exact Spec Section 3 P1 binary rule:
// treat a blob as binary if it contains a NUL byte after byte 0.
bool is_binary_blob(std::string_view data) noexcept;

struct IndexOptions {
  uint64_t max_blob_bytes = kDefaultMaxBlobBytes;
  uint32_t num_threads = 0;  // 0 = hardware_concurrency
  // If non-empty, persist the resulting VersionManifest atomically here.
  std::filesystem::path manifest_path;
};

struct VersionDocEntry {
  std::string path;
  uint32_t mode = 0;
  BlobSha blob_sha{};
  BlobId blob_id = kInvalidBlobId;
};

struct IndexVersionStats {
  uint32_t files_indexed = 0;
  uint32_t blobs_reused = 0;
  uint32_t blobs_ingested = 0;
  uint32_t skipped_too_large = 0;
  uint32_t skipped_binary = 0;
  uint32_t skipped_submodules = 0;
  uint32_t symlinks_indexed = 0;
};

struct VersionManifest {
  std::string repo_path;
  std::string rev;
  BlobSha commit_sha{};
  BlobSha tree_sha{};
  std::vector<VersionDocEntry> entries;  // Sorted lexicographically by path.
  IndexVersionStats stats;

  // Derived index mapping BlobId -> doc indices into `entries`, sorted by
  // (blob_id, doc_idx). Maintained by `rebuild_blob_index()`.
  std::vector<std::pair<BlobId, uint32_t>> blob_to_doc;

  void rebuild_blob_index();

  // Durable persistence with 64-bit integrity checksum, fsync + atomic rename +
  // parent directory fsync.
  void save(const std::filesystem::path& path) const;
  static VersionManifest load(const std::filesystem::path& path);
};

struct SearchHit {
  std::string path;
  uint32_t line_number = 0;  // 1-based line number
  std::string line_text;

  bool operator==(const SearchHit&) const = default;
};

// Literal search over a VersionManifest backed by a deduplicated BlobStore.
// Uses the shared trigram inverted index and SIMD/memchr verification over
// zstd-decompressed blobs. Results are sorted by (path, line_number).
std::vector<SearchHit> search_literal(const BlobStore& store,
                                      const VersionManifest& manifest,
                                      std::string_view query,
                                      bool case_sensitive = true);

// Git bare-repo (and standard-repo) tree indexer using libgit2.
class GitIndexer {
 public:
  explicit GitIndexer(BlobStore& store);

  VersionManifest index_version(const std::filesystem::path& repo_path,
                                std::string_view rev,
                                const IndexOptions& opts = {});

  std::vector<SearchHit> search_literal(const VersionManifest& manifest,
                                        std::string_view query,
                                        bool case_sensitive = true) const;

 private:
  BlobStore& store_;
};

}  // namespace splm::server
