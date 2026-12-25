#pragma once

#include "splm/server/blob_store.hpp"
#include "splm/server/git_indexer.hpp"

#include <cstdint>
#include <filesystem>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace splm::server {

// Typed fail-closed error thrown whenever a requested layer is missing,
// still `.writing`, truncated, or fails integrity checksum verification.
// Maps to HTTP 409 (`{"error": "layer_not_ready", "layer": "<id>"}`) in P5.
class LayerNotReadyError : public std::runtime_error {
 public:
  explicit LayerNotReadyError(std::string layer_id,
                              std::string detail = {});

  std::string_view error_code() const noexcept { return "layer_not_ready"; }
  const std::string& layer_id() const noexcept { return layer_id_; }

 private:
  std::string layer_id_;
};

// Typed error thrown when unloading/removing a layer that still has dependent
// child layers without `cascade == true`. Maps to HTTP 409 Conflict in P5.
class LayerDependencyError : public std::runtime_error {
 public:
  LayerDependencyError(std::string layer_id,
                       std::vector<std::string> dependents);

  const std::string& layer_id() const noexcept { return layer_id_; }
  const std::vector<std::string>& dependents() const noexcept {
    return dependents_;
  }

 private:
  std::string layer_id_;
  std::vector<std::string> dependents_;
};

struct LayerFileEntry {
  std::string path;
  uint32_t mode = 0;
  BlobSha blob_sha{};
  BlobId blob_id = kInvalidBlobId;
};

struct LayerBuildOptions {
  uint64_t max_blob_bytes = kDefaultMaxBlobBytes;
  uint32_t num_threads = 0;  // 0 = hardware_concurrency
  uint16_t rename_threshold = 50;
  int zstd_level = 3;
};

struct LayerBuildStats {
  uint32_t changed_files = 0;
  uint32_t tombstones = 0;
  uint32_t renamed_files = 0;
  uint32_t blobs_ingested = 0;
  uint32_t blobs_reused = 0;
  uint32_t skipped_too_large = 0;
  uint32_t skipped_binary = 0;
  uint32_t skipped_submodules = 0;
  uint32_t symlinks_indexed = 0;
  uint64_t raw_changed_bytes = 0;
  uint64_t layer_file_bytes = 0;
  double build_ms = 0.0;
};

// Immutable, checksummed on-disk layer (base or O(changed) delta).
// Large base layers are zero-copy mmap'd; compact delta layers are stored
// zstd-compressed on disk and loaded once into compact read-only memory.
class Layer {
 public:
  ~Layer();

  Layer(const Layer&) = delete;
  Layer& operator=(const Layer&) = delete;
  Layer(Layer&&) = delete;
  Layer& operator=(Layer&&) = delete;

  // Loads and strictly verifies a `<layer_id>.layer` file. Throws
  // LayerNotReadyError if state != Complete, truncated, or checksum mismatch.
  static std::shared_ptr<const Layer> load(const std::filesystem::path& path,
                                           std::string_view expected_layer_id = {});

  const std::string& layer_id() const noexcept { return layer_id_; }
  const std::string& parent_layer_id() const noexcept { return parent_layer_id_; }
  const std::string& repo() const noexcept { return repo_; }
  const std::string& label() const noexcept { return label_; }
  const std::string& commit_sha() const noexcept { return commit_sha_; }
  bool is_base() const noexcept { return parent_layer_id_.empty(); }
  uint64_t file_bytes() const noexcept { return file_bytes_; }
  uint64_t mapped_bytes() const noexcept;

  uint32_t num_changed() const noexcept { return num_changed_; }
  uint32_t num_tombstones() const noexcept { return num_tombstones_; }
  uint32_t content_trigram_count() const noexcept;
  uint32_t path_trigram_count() const noexcept;

  // Zero-copy accessors into sorted `changed_paths` [0 .. num_changed()).
  std::string_view changed_path(uint32_t local_doc_id) const noexcept;
  uint32_t changed_mode(uint32_t local_doc_id) const noexcept;
  BlobId changed_blob_id(uint32_t local_doc_id) const noexcept;
  BlobSha changed_blob_sha(uint32_t local_doc_id) const noexcept;
  LayerFileEntry changed_entry(uint32_t local_doc_id) const;

  // O(log N) lookup by exact repo-relative path.
  std::optional<uint32_t> find_changed_path(std::string_view path) const noexcept;

  // Zero-copy accessors into sorted `tombstones` [0 .. num_tombstones()).
  std::string_view tombstone_path(uint32_t idx) const noexcept;
  bool has_tombstone(std::string_view path) const noexcept;

  // Embedded per-layer trigram index queries, returning sorted local doc IDs
  // with any docs marked in `hidden_bits` excluded.
  std::vector<uint32_t> query_content_trigrams_and(
      std::span<const uint32_t> trigrams,
      std::span<const uint64_t> hidden_bits = {}) const;
  std::vector<uint32_t> query_content_trigrams_or(
      std::span<const uint32_t> trigrams,
      std::span<const uint64_t> hidden_bits = {}) const;
  std::vector<uint32_t> query_path_trigrams_and(
      std::span<const uint32_t> trigrams,
      std::span<const uint64_t> hidden_bits = {}) const;

 private:
  struct Impl;
  Layer();

  std::unique_ptr<Impl> impl_;
  std::string layer_id_;
  std::string parent_layer_id_;
  std::string repo_;
  std::string label_;
  std::string commit_sha_;
  uint64_t file_bytes_ = 0;
  uint32_t num_changed_ = 0;
  uint32_t num_tombstones_ = 0;

  friend class LayerCatalog;
};

// Resolved multi-layer stack [L_0, L_1, ..., L_k] (base first, later wins).
struct ResolvedStack {
  std::string repo;
  std::vector<std::shared_ptr<const Layer>> layers;
  // Per-layer bitset of hidden local_doc_ids (empty if layer has 0 hidden docs).
  std::vector<std::vector<uint64_t>> hidden_local_docs;

  bool is_hidden(size_t layer_idx, uint32_t local_doc_id) const noexcept {
    if (layer_idx >= hidden_local_docs.size()) return false;
    const auto& bits = hidden_local_docs[layer_idx];
    const size_t w = static_cast<size_t>(local_doc_id >> 6u);
    if (w >= bits.size()) return false;
    return (bits[w] & (1ULL << (local_doc_id & 63u))) != 0ULL;
  }

  // Resolves a single path under stack precedence (last layer wins unless
  // tombstoned by a later layer).
  std::optional<LayerFileEntry> resolve_path(std::string_view path) const;

  // Total visible (non-hidden) files across the stack.
  size_t visible_file_count() const noexcept;
};

// Manages immutable base + delta layers under `<data_dir>/layers/`,
// multi-stack resolution, unlimited label attribution, and safe removal.
class LayerCatalog {
 public:
  static std::unique_ptr<LayerCatalog> open(
      BlobStore& store,
      const std::filesystem::path& data_dir);

  // Opens a LayerCatalog without scanning `<data_dir>/layers/` yet (for
  // servers that want to serve `/healthz -> 503` while loading layers).
  static std::unique_ptr<LayerCatalog> open_empty(
      BlobStore& store,
      const std::filesystem::path& data_dir);

  ~LayerCatalog();

  LayerCatalog(const LayerCatalog&) = delete;
  LayerCatalog& operator=(const LayerCatalog&) = delete;

  const std::filesystem::path& data_dir() const noexcept { return data_dir_; }
  const std::filesystem::path& layers_dir() const noexcept { return layers_dir_; }
  BlobStore& blob_store() noexcept { return store_; }
  const BlobStore& blob_store() const noexcept { return store_; }

  // Reloads/scans `<data_dir>/layers/` for complete `.layer` files.
  // Never loads `.writing` or corrupt/truncated files.
  void scan_layers();

  // Loads a single verified `.layer` file (default `<layers_dir>/<layer_id>.layer`
  // or explicit `custom_path`) and atomically swaps the catalog snapshot.
  std::shared_ptr<const Layer> load_layer(
      std::string_view layer_id,
      const std::filesystem::path& custom_path = {});

  // Unloads a layer (and descendants if `cascade == true`) from memory by
  // atomically swapping the catalog snapshot. Refuses with LayerDependencyError
  // if child layers depend on it unless `cascade == true`. Only deletes disk
  // files when `delete_files == true`.
  std::vector<std::string> unload_layer(std::string_view layer_id,
                                        bool cascade = false,
                                        bool delete_files = false);

  // Build an immutable base layer via full libgit2 tree walk.
  LayerBuildStats build_base_layer(const std::filesystem::path& git_dir,
                                   std::string_view repo,
                                   std::string_view label,
                                   std::string_view commit_ref,
                                   std::string_view layer_id,
                                   const LayerBuildOptions& opts = {});

  // Build an immutable O(changed) delta layer on top of `parent_layer_id` via
  // libgit2 `git_diff_tree_to_tree` + `git_diff_find_similar` (renames).
  LayerBuildStats build_delta_layer(const std::filesystem::path& git_dir,
                                    std::string_view parent_layer_id,
                                    std::string_view label,
                                    std::string_view commit_ref,
                                    std::string_view layer_id,
                                    const LayerBuildOptions& opts = {});

  bool has_layer(std::string_view layer_id) const;
  std::shared_ptr<const Layer> get_layer(std::string_view layer_id) const;
  std::shared_ptr<const Layer> require_layer(std::string_view layer_id) const;
  std::vector<std::shared_ptr<const Layer>> list_layers(
      std::string_view repo = {}) const;

  // Validates every layer in `layer_ids` is loaded & complete (else throws
  // LayerNotReadyError) and computes per-layer hidden bitsets.
  ResolvedStack resolve_stack(std::string_view repo,
                              std::span<const std::string> layer_ids) const;
  ResolvedStack resolve_stack(
      std::string_view repo,
      std::initializer_list<std::string> layer_ids) const {
    return resolve_stack(repo,
                         std::span<const std::string>(layer_ids.begin(),
                                                      layer_ids.size()));
  }

  // Walks `parent_layer_id` chain from root base down to `layer_id`.
  ResolvedStack resolve_stack_for_layer(std::string_view layer_id) const;

  // Unlimited label attribution: returns sorted unique labels of EVERY loaded
  // layer in `repo` whose resolved stack maps `path` to `blob_sha`.
  std::vector<std::string> labels_for_path_blob(
      std::string_view repo,
      std::string_view path,
      const BlobSha& blob_sha) const;

  // Safe layer removal: refuses if any loaded layer has parent == `layer_id`
  // unless `cascade == true` (in which case removes layer + all descendants).
  // Returns the IDs of all removed layers.
  std::vector<std::string> remove_layer(std::string_view layer_id,
                                        bool cascade = false);

  size_t layer_count() const noexcept;
  uint64_t total_disk_bytes() const;
  uint64_t total_mapped_bytes() const noexcept;

 private:
  struct Snapshot {
    std::unordered_map<std::string, std::shared_ptr<const Layer>> layers;
  };

  LayerCatalog(BlobStore& store, std::filesystem::path data_dir);
  std::shared_ptr<const Snapshot> load_snapshot() const noexcept;
  void publish_snapshot(std::shared_ptr<const Snapshot> snap);

  BlobStore& store_;
  std::filesystem::path data_dir_;
  std::filesystem::path layers_dir_;

  mutable std::mutex write_mutex_;
  mutable std::shared_mutex snap_mutex_;
  std::shared_ptr<const Snapshot> active_snapshot_;
};

// Stack-aware literal search using per-layer embedded trigram indexes +
// hidden-doc bitsets + optional `file:` / `-file:` RE2 filters.
// Results are sorted by (path, line_number) with 100% git grep -n parity.
std::vector<SearchHit> search_stack_literal(
    const BlobStore& store,
    const ResolvedStack& stack,
    std::string_view query,
    bool case_sensitive = true,
    std::string_view file_regex = {},
    std::string_view neg_file_regex = {});

// Stack-aware RE2 regex search using sound regex trigram extraction,
// path trigram pruning for `file:`, and line-by-line RE2 verification.
// Results are sorted by (path, line_number) with 100% git grep -n -E parity.
std::vector<SearchHit> search_stack_regex(
    const BlobStore& store,
    const ResolvedStack& stack,
    std::string_view re2_pattern,
    std::string_view file_regex = {},
    std::string_view neg_file_regex = {},
    bool case_sensitive = true);

}  // namespace splm::server
