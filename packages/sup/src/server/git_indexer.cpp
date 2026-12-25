#include "splm/server/git_indexer.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <fcntl.h>
#include <git2.h>
#include <iterator>
#include <mutex>
#include <stdexcept>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <unordered_map>

#if defined(__aarch64__)
#include <arm_neon.h>
#elif defined(__SSE2__)
#include <emmintrin.h>
#endif

namespace splm::server {
namespace {

constexpr char kManifestMagic[8] = {'S', 'P', 'L', 'M', 'M', 'A', 'N', '1'};
constexpr uint32_t kManifestVersion = 1;
constexpr size_t kManifestHeaderBytes = 80;
constexpr size_t kManifestStatsBytes = 28;  // 7 * uint32_t

inline uint32_t read_le32(const uint8_t* p) noexcept {
  uint32_t v = 0;
  std::memcpy(&v, p, sizeof(v));
  return v;
}

inline uint64_t read_le64(const uint8_t* p) noexcept {
  uint64_t v = 0;
  std::memcpy(&v, p, sizeof(v));
  return v;
}

inline void write_le64(uint8_t* p, uint64_t v) noexcept {
  std::memcpy(p, &v, sizeof(v));
}

inline void append_le32(std::vector<uint8_t>& buf, uint32_t v) {
  const size_t pos = buf.size();
  buf.resize(pos + sizeof(v));
  std::memcpy(buf.data() + pos, &v, sizeof(v));
}

inline void append_le64(std::vector<uint8_t>& buf, uint64_t v) {
  const size_t pos = buf.size();
  buf.resize(pos + sizeof(v));
  std::memcpy(buf.data() + pos, &v, sizeof(v));
}

void read_whole_file(const std::filesystem::path& path,
                     std::vector<uint8_t>& out) {
  const int fd = ::open(path.c_str(), O_RDONLY);
  if (fd < 0) {
    throw std::runtime_error("open(" + path.string() +
                             ") failed: " + std::strerror(errno));
  }
  struct stat st {};
  if (::fstat(fd, &st) != 0) {
    const int err = errno;
    ::close(fd);
    throw std::runtime_error("fstat(" + path.string() +
                             ") failed: " + std::strerror(err));
  }
  if (st.st_size < 0) {
    ::close(fd);
    throw std::runtime_error("negative file size: " + path.string());
  }
  const size_t total = static_cast<size_t>(st.st_size);
  out.resize(total);
  size_t off = 0;
  while (off < total) {
    const ssize_t rc = ::read(fd, out.data() + off, total - off);
    if (rc < 0) {
      if (errno == EINTR) continue;
      const int err = errno;
      ::close(fd);
      throw std::runtime_error("read(" + path.string() +
                               ") failed: " + std::strerror(err));
    }
    if (rc == 0) break;
    off += static_cast<size_t>(rc);
  }
  ::close(fd);
  if (off != total) {
    throw std::runtime_error("short read on " + path.string());
  }
}

// Process-lifetime libgit2 initializer.
class LibGit2Runtime {
 public:
  static void ensure_initialized() {
    static LibGit2Runtime runtime;
    (void)runtime;
  }

 private:
  LibGit2Runtime() {
    if (git_libgit2_init() < 0) {
      throw std::runtime_error("git_libgit2_init failed");
    }
  }
  ~LibGit2Runtime() { git_libgit2_shutdown(); }
};

std::string git_last_error_msg(int code) {
  const git_error* err = git_error_last();
  if (err != nullptr && err->message != nullptr) {
    return std::string(err->message) + " (code=" + std::to_string(code) + ")";
  }
  return "libgit2 error code=" + std::to_string(code);
}

template <typename T, void (*FreeFn)(T*)>
struct GitPtr {
  T* ptr = nullptr;
  GitPtr() = default;
  ~GitPtr() { reset(); }
  GitPtr(const GitPtr&) = delete;
  GitPtr& operator=(const GitPtr&) = delete;
  void reset(T* p = nullptr) noexcept {
    if (ptr != nullptr) FreeFn(ptr);
    ptr = p;
  }
  T* get() const noexcept { return ptr; }
  T** out() noexcept {
    reset();
    return &ptr;
  }
};

inline BlobSha oid_to_sha(const git_oid* oid) noexcept {
  BlobSha sha{};
  std::memcpy(sha.data(), oid->id, 20);
  return sha;
}

// ============================================================================
// Fast SIMD / memchr literal matching helpers
// ============================================================================

inline size_t find_literal_cs(std::string_view hay,
                              std::string_view needle,
                              size_t start) noexcept {
  const size_t nlen = needle.size();
  if (nlen == 0u) return start <= hay.size() ? start : std::string_view::npos;
  if (start > hay.size() || hay.size() - start < nlen) {
    return std::string_view::npos;
  }

  const char* base = hay.data();
  const char* cur = base + start;
  const char* const limit = base + hay.size() - nlen + 1u;
  const char first = needle[0];
  const char last = needle[nlen - 1u];

  while (cur < limit) {
    const void* hit =
        std::memchr(cur, static_cast<unsigned char>(first),
                    static_cast<size_t>(limit - cur));
    if (hit == nullptr) return std::string_view::npos;
    const auto* p = static_cast<const char*>(hit);
    if (nlen == 1u) return static_cast<size_t>(p - base);
    if (p[nlen - 1u] == last &&
        (nlen == 2u || std::memcmp(p + 1u, needle.data() + 1u, nlen - 2u) == 0)) {
      return static_cast<size_t>(p - base);
    }
    cur = p + 1u;
  }
  return std::string_view::npos;
}

inline bool ascii_eq_ci(const char* a, const char* b_lower, size_t n) noexcept {
  for (size_t i = 0; i < n; ++i) {
    if (ascii_lower(static_cast<uint8_t>(a[i])) !=
        static_cast<uint8_t>(b_lower[i])) {
      return false;
    }
  }
  return true;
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

  if (!first_is_alpha) {
    while (pos < limit) {
      const void* hit =
          std::memchr(base + pos, first_lo, limit - pos);
      if (hit == nullptr) return std::string_view::npos;
      const size_t idx = static_cast<size_t>(static_cast<const char*>(hit) - base);
      if (nlen == 1u) return idx;
      if (ascii_lower(static_cast<uint8_t>(base[idx + nlen - 1u])) == last_lo &&
          (nlen == 2u ||
           ascii_eq_ci(base + idx + 1u, needle_lower.data() + 1u, nlen - 2u))) {
        return idx;
      }
      pos = idx + 1u;
    }
    return std::string_view::npos;
  }

#if defined(__aarch64__)
  const uint8x16_t v_lo = vdupq_n_u8(first_lo);
  const uint8x16_t v_hi = vdupq_n_u8(first_hi);
  while (pos + 16u <= limit) {
    const uint8x16_t chunk =
        vld1q_u8(reinterpret_cast<const uint8_t*>(base + pos));
    const uint8x16_t eq =
        vorrq_u8(vceqq_u8(chunk, v_lo), vceqq_u8(chunk, v_hi));
    if (vmaxvq_u8(eq) != 0u) {
      for (size_t k = 0; k < 16u; ++k) {
        const size_t idx = pos + k;
        const uint8_t c = static_cast<uint8_t>(base[idx]);
        if ((c == first_lo || c == first_hi) &&
            (nlen == 1u ||
             (ascii_lower(static_cast<uint8_t>(base[idx + nlen - 1u])) ==
                  last_lo &&
              (nlen == 2u ||
               ascii_eq_ci(base + idx + 1u, needle_lower.data() + 1u,
                           nlen - 2u))))) {
          return idx;
        }
      }
    }
    pos += 16u;
  }
#elif defined(__SSE2__)
  const __m128i v_lo = _mm_set1_epi8(static_cast<char>(first_lo));
  const __m128i v_hi = _mm_set1_epi8(static_cast<char>(first_hi));
  while (pos + 16u <= limit) {
    const __m128i chunk =
        _mm_loadu_si128(reinterpret_cast<const __m128i*>(base + pos));
    const __m128i eq =
        _mm_or_si128(_mm_cmpeq_epi8(chunk, v_lo), _mm_cmpeq_epi8(chunk, v_hi));
    uint32_t mask = static_cast<uint32_t>(_mm_movemask_epi8(eq));
    while (mask != 0u) {
      const unsigned bit = static_cast<unsigned>(__builtin_ctz(mask));
      const size_t idx = pos + bit;
      if (nlen == 1u ||
          (ascii_lower(static_cast<uint8_t>(base[idx + nlen - 1u])) == last_lo &&
           (nlen == 2u ||
            ascii_eq_ci(base + idx + 1u, needle_lower.data() + 1u, nlen - 2u)))) {
        return idx;
      }
      mask &= (mask - 1u);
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
            ascii_eq_ci(base + pos + 1u, needle_lower.data() + 1u, nlen - 2u)))) {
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
  while (pos < len) {
    const void* hit = std::memchr(data + pos, '\n', len - pos);
    if (hit == nullptr) break;
    ++count;
    pos = static_cast<size_t>(static_cast<const char*>(hit) - data) + 1u;
  }
  return count;
}

struct LineMatch {
  uint32_t line_number = 0;
  size_t start = 0;
  size_t end = 0;
};

void scan_blob_lines(std::string_view content,
                     std::string_view query,
                     std::string_view query_lower,
                     bool case_sensitive,
                     std::vector<LineMatch>& out) {
  out.clear();
  if (content.empty()) return;

  if (query.empty()) {
    uint32_t line_no = 1;
    size_t pos = 0;
    while (pos < content.size()) {
      const size_t nl = content.find('\n', pos);
      const size_t end = (nl == std::string_view::npos) ? content.size() : nl;
      out.push_back(LineMatch{line_no, pos, end});
      if (nl == std::string_view::npos) break;
      pos = nl + 1u;
      ++line_no;
    }
    return;
  }

  size_t search_pos = 0;
  size_t last_counted_pos = 0;
  uint32_t current_line = 1;

  while (search_pos < content.size()) {
    const size_t hit = case_sensitive
                           ? find_literal_cs(content, query, search_pos)
                           : find_literal_ci(content, query_lower, search_pos);
    if (hit == std::string_view::npos) break;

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

    out.push_back(LineMatch{current_line, line_start, line_end});

    if (line_end >= content.size()) break;
    search_pos = line_end + 1u;
    last_counted_pos = search_pos;
    ++current_line;
  }
}

}  // namespace

bool is_binary_blob(std::string_view data) noexcept {
  return data.size() > 1u &&
         std::memchr(data.data() + 1u, 0, data.size() - 1u) != nullptr;
}

void VersionManifest::rebuild_blob_index() {
  blob_to_doc.clear();
  blob_to_doc.reserve(entries.size());
  for (uint32_t i = 0; i < entries.size(); ++i) {
    blob_to_doc.emplace_back(entries[i].blob_id, i);
  }
  std::sort(blob_to_doc.begin(), blob_to_doc.end());
}

void VersionManifest::save(const std::filesystem::path& path) const {
  std::vector<uint8_t> buf;
  size_t est = kManifestHeaderBytes + kManifestStatsBytes + repo_path.size() +
               rev.size() + entries.size() * 64u;
  buf.reserve(est);

  // Header (80 bytes, checksum64 at offset 72).
  buf.insert(buf.end(), kManifestMagic, kManifestMagic + 8);
  append_le32(buf, kManifestVersion);
  append_le32(buf, 0u);  // flags
  append_le32(buf, static_cast<uint32_t>(entries.size()));
  append_le32(buf, static_cast<uint32_t>(repo_path.size()));
  append_le32(buf, static_cast<uint32_t>(rev.size()));
  append_le32(buf, 0u);  // reserved
  buf.insert(buf.end(), commit_sha.begin(), commit_sha.end());
  buf.insert(buf.end(), tree_sha.begin(), tree_sha.end());
  append_le64(buf, 0ULL);  // checksum64 placeholder at offset 72

  // Stats (28 bytes).
  append_le32(buf, stats.files_indexed);
  append_le32(buf, stats.blobs_reused);
  append_le32(buf, stats.blobs_ingested);
  append_le32(buf, stats.skipped_too_large);
  append_le32(buf, stats.skipped_binary);
  append_le32(buf, stats.skipped_submodules);
  append_le32(buf, stats.symlinks_indexed);

  // Strings.
  buf.insert(buf.end(), repo_path.begin(), repo_path.end());
  buf.insert(buf.end(), rev.begin(), rev.end());

  // Entries (full untruncated path with uint32_t length).
  for (const VersionDocEntry& e : entries) {
    append_le32(buf, static_cast<uint32_t>(e.path.size()));
    append_le32(buf, e.mode);
    append_le32(buf, e.blob_id);
    buf.insert(buf.end(), e.blob_sha.begin(), e.blob_sha.end());
    buf.insert(buf.end(), e.path.begin(), e.path.end());
  }

  const uint64_t csum = checksum64(buf.data(), buf.size());
  write_le64(buf.data() + 72u, csum);

  atomic_write_file(path, buf.data(), buf.size());
}

VersionManifest VersionManifest::load(const std::filesystem::path& path) {
  std::vector<uint8_t> buf;
  read_whole_file(path, buf);

  if (buf.size() < kManifestHeaderBytes + kManifestStatsBytes) {
    throw std::runtime_error("VersionManifest corrupted: file truncated");
  }
  if (std::memcmp(buf.data(), kManifestMagic, 8) != 0) {
    throw std::runtime_error("VersionManifest corrupted: invalid magic");
  }
  if (read_le32(buf.data() + 8) != kManifestVersion) {
    throw std::runtime_error("VersionManifest corrupted: unsupported version");
  }
  const uint32_t num_entries = read_le32(buf.data() + 16);
  const uint32_t repo_path_len = read_le32(buf.data() + 20);
  const uint32_t rev_len = read_le32(buf.data() + 24);
  const uint64_t stored_csum = read_le64(buf.data() + 72);

  write_le64(buf.data() + 72u, 0ULL);
  if (checksum64(buf.data(), buf.size()) != stored_csum) {
    throw std::runtime_error("VersionManifest corrupted: checksum mismatch");
  }

  VersionManifest m;
  std::memcpy(m.commit_sha.data(), buf.data() + 32, 20);
  std::memcpy(m.tree_sha.data(), buf.data() + 52, 20);

  size_t off = kManifestHeaderBytes;
  m.stats.files_indexed = read_le32(buf.data() + off);
  m.stats.blobs_reused = read_le32(buf.data() + off + 4);
  m.stats.blobs_ingested = read_le32(buf.data() + off + 8);
  m.stats.skipped_too_large = read_le32(buf.data() + off + 12);
  m.stats.skipped_binary = read_le32(buf.data() + off + 16);
  m.stats.skipped_submodules = read_le32(buf.data() + off + 20);
  m.stats.symlinks_indexed = read_le32(buf.data() + off + 24);
  off += kManifestStatsBytes;

  if (repo_path_len > buf.size() - off) {
    throw std::runtime_error("VersionManifest corrupted: repo_path out of bounds");
  }
  m.repo_path.assign(reinterpret_cast<const char*>(buf.data() + off),
                     repo_path_len);
  off += repo_path_len;

  if (rev_len > buf.size() - off) {
    throw std::runtime_error("VersionManifest corrupted: rev out of bounds");
  }
  m.rev.assign(reinterpret_cast<const char*>(buf.data() + off), rev_len);
  off += rev_len;

  m.entries.reserve(num_entries);
  for (uint32_t i = 0; i < num_entries; ++i) {
    constexpr size_t kEntryFixedBytes = 32;  // 3 * uint32_t + 20B sha
    if (kEntryFixedBytes > buf.size() - off) {
      throw std::runtime_error("VersionManifest corrupted: entry header truncated");
    }
    const uint32_t path_len = read_le32(buf.data() + off);
    const uint32_t mode = read_le32(buf.data() + off + 4);
    const BlobId blob_id = read_le32(buf.data() + off + 8);
    BlobSha sha{};
    std::memcpy(sha.data(), buf.data() + off + 12, 20);
    off += kEntryFixedBytes;

    if (path_len > buf.size() - off) {
      throw std::runtime_error("VersionManifest corrupted: entry path truncated");
    }
    VersionDocEntry entry;
    entry.path.assign(reinterpret_cast<const char*>(buf.data() + off), path_len);
    entry.mode = mode;
    entry.blob_sha = sha;
    entry.blob_id = blob_id;
    off += path_len;
    m.entries.push_back(std::move(entry));
  }

  if (off != buf.size()) {
    throw std::runtime_error("VersionManifest corrupted: trailing garbage bytes");
  }

  m.rebuild_blob_index();
  return m;
}

GitIndexer::GitIndexer(BlobStore& store) : store_(store) {}

VersionManifest GitIndexer::index_version(
    const std::filesystem::path& repo_path,
    std::string_view rev,
    const IndexOptions& opts) {
  LibGit2Runtime::ensure_initialized();

  GitPtr<git_repository, git_repository_free> repo;
  int rc = git_repository_open_ext(repo.out(), repo_path.c_str(),
                                   GIT_REPOSITORY_OPEN_NO_SEARCH, nullptr);
  if (rc != 0) {
    throw std::runtime_error("Failed to open git repo " + repo_path.string() +
                             ": " + git_last_error_msg(rc));
  }

  std::string rev_str(rev);
  GitPtr<git_object, git_object_free> rev_obj;
  rc = git_revparse_single(rev_obj.out(), repo.get(), rev_str.c_str());
  if (rc != 0) {
    throw std::runtime_error("Failed to resolve rev '" + rev_str + "' in " +
                             repo_path.string() + ": " + git_last_error_msg(rc));
  }

  GitPtr<git_object, git_object_free> peeled_obj;
  rc = git_object_peel(peeled_obj.out(), rev_obj.get(), GIT_OBJECT_COMMIT);
  if (rc != 0) {
    throw std::runtime_error("Failed to peel rev '" + rev_str +
                             "' to commit: " + git_last_error_msg(rc));
  }
  const auto* commit = reinterpret_cast<const git_commit*>(peeled_obj.get());

  GitPtr<git_tree, git_tree_free> tree;
  rc = git_commit_tree(tree.out(), commit);
  if (rc != 0) {
    throw std::runtime_error("git_commit_tree failed: " + git_last_error_msg(rc));
  }

  GitPtr<git_odb, git_odb_free> odb;
  rc = git_repository_odb(odb.out(), repo.get());
  if (rc != 0) {
    throw std::runtime_error("git_repository_odb failed: " +
                             git_last_error_msg(rc));
  }

  VersionManifest manifest;
  manifest.repo_path = repo_path.string();
  manifest.rev = rev_str;
  manifest.commit_sha = oid_to_sha(git_commit_id(commit));
  manifest.tree_sha = oid_to_sha(git_tree_id(tree.get()));

  enum class BatchBlobStatus : uint8_t {
    PendingIngest,
    SkippedTooLarge,
    SkippedBinary,
  };

  struct PendingEntry {
    std::string path;
    uint32_t mode = 0;
    BlobSha sha{};
    BlobId existing_id = kInvalidBlobId;
    size_t ingest_idx = std::numeric_limits<size_t>::max();
  };

  struct WalkCtx {
    git_repository* repo = nullptr;
    git_odb* odb = nullptr;
    BlobStore* store = nullptr;
    uint64_t max_blob_bytes = kDefaultMaxBlobBytes;
    IndexVersionStats* stats = nullptr;
    std::vector<PendingEntry> pending_entries;
    std::vector<BlobIngestItem> ingest_items;
    std::unordered_map<BlobSha, std::pair<BatchBlobStatus, size_t>, BlobShaHash>
        seen_new_blobs;
    std::string error;
  };

  WalkCtx ctx;
  ctx.repo = repo.get();
  ctx.odb = odb.get();
  ctx.store = &store_;
  ctx.max_blob_bytes = opts.max_blob_bytes;
  ctx.stats = &manifest.stats;

  auto walk_cb = [](const char* root, const git_tree_entry* entry,
                    void* payload) -> int {
    auto* c = static_cast<WalkCtx*>(payload);
    const git_filemode_t mode = git_tree_entry_filemode(entry);

    if (mode == GIT_FILEMODE_TREE) {
      return 0;  // Descend into subtree.
    }
    if (mode == GIT_FILEMODE_COMMIT) {
      ++c->stats->skipped_submodules;
      return 0;  // Skip gitlinks / submodules.
    }

    const bool is_symlink = (mode == GIT_FILEMODE_LINK);
    if (!is_symlink && mode != GIT_FILEMODE_BLOB &&
        mode != GIT_FILEMODE_BLOB_EXECUTABLE) {
      return 0;
    }

    const git_oid* oid = git_tree_entry_id(entry);
    const BlobSha sha = oid_to_sha(oid);
    std::string full_path(root);
    full_path.append(git_tree_entry_name(entry));

    // 1. Check if this exact blob SHA is already stored in BlobStore.
    if (auto existing = c->store->find_blob(sha); existing.has_value()) {
      const BlobMeta meta = c->store->blob_meta(*existing);
      if (meta.raw_size > c->max_blob_bytes) {
        ++c->stats->skipped_too_large;
        return 0;
      }
      PendingEntry pe;
      pe.path = std::move(full_path);
      pe.mode = static_cast<uint32_t>(mode);
      pe.sha = sha;
      pe.existing_id = *existing;
      c->pending_entries.push_back(std::move(pe));
      ++c->stats->blobs_reused;
      if (is_symlink) ++c->stats->symlinks_indexed;
      return 0;
    }

    // 2. Check if we already inspected this new blob SHA earlier in this tree.
    if (auto it = c->seen_new_blobs.find(sha); it != c->seen_new_blobs.end()) {
      if (it->second.first == BatchBlobStatus::SkippedTooLarge) {
        ++c->stats->skipped_too_large;
        return 0;
      }
      if (it->second.first == BatchBlobStatus::SkippedBinary) {
        ++c->stats->skipped_binary;
        return 0;
      }
      PendingEntry pe;
      pe.path = std::move(full_path);
      pe.mode = static_cast<uint32_t>(mode);
      pe.sha = sha;
      pe.ingest_idx = it->second.second;
      c->pending_entries.push_back(std::move(pe));
      ++c->stats->blobs_reused;
      if (is_symlink) ++c->stats->symlinks_indexed;
      return 0;
    }

    // 3. Check raw blob size via ODB header before inflating large blobs.
    size_t raw_size = 0;
    git_object_t obj_type = GIT_OBJECT_ANY;
    int hrc = git_odb_read_header(&raw_size, &obj_type, c->odb, oid);
    if (hrc != 0) {
      c->error = "git_odb_read_header failed for " + full_path + ": " +
                 git_last_error_msg(hrc);
      return -1;
    }
    if (static_cast<uint64_t>(raw_size) > c->max_blob_bytes) {
      c->seen_new_blobs.emplace(sha,
                                std::make_pair(BatchBlobStatus::SkippedTooLarge,
                                               size_t{0}));
      ++c->stats->skipped_too_large;
      return 0;
    }

    // 4. Load blob bytes (regular file or symlink target bytes).
    GitPtr<git_blob, git_blob_free> blob;
    int brc = git_blob_lookup(blob.out(), c->repo, oid);
    if (brc != 0) {
      c->error = "git_blob_lookup failed for " + full_path + ": " +
                 git_last_error_msg(brc);
      return -1;
    }

    const auto blob_len = static_cast<size_t>(git_blob_rawsize(blob.get()));
    if (static_cast<uint64_t>(blob_len) > c->max_blob_bytes) {
      c->seen_new_blobs.emplace(sha,
                                std::make_pair(BatchBlobStatus::SkippedTooLarge,
                                               size_t{0}));
      ++c->stats->skipped_too_large;
      return 0;
    }

    const auto* raw_ptr =
        static_cast<const char*>(git_blob_rawcontent(blob.get()));
    const std::string_view content_view(
        (blob_len > 0 && raw_ptr != nullptr) ? raw_ptr : "", blob_len);

    if (!is_symlink && is_binary_blob(content_view)) {
      c->seen_new_blobs.emplace(sha,
                                std::make_pair(BatchBlobStatus::SkippedBinary,
                                               size_t{0}));
      ++c->stats->skipped_binary;
      return 0;
    }

    const size_t ingest_idx = c->ingest_items.size();
    BlobIngestItem item;
    item.sha = sha;
    item.content.assign(content_view.data(), content_view.size());
    c->ingest_items.push_back(std::move(item));
    c->seen_new_blobs.emplace(
        sha, std::make_pair(BatchBlobStatus::PendingIngest, ingest_idx));

    PendingEntry pe;
    pe.path = std::move(full_path);
    pe.mode = static_cast<uint32_t>(mode);
    pe.sha = sha;
    pe.ingest_idx = ingest_idx;
    c->pending_entries.push_back(std::move(pe));
    if (is_symlink) ++c->stats->symlinks_indexed;
    return 0;
  };

  rc = git_tree_walk(tree.get(), GIT_TREEWALK_PRE, walk_cb, &ctx);
  if (rc != 0) {
    if (!ctx.error.empty()) {
      throw std::runtime_error(ctx.error);
    }
    throw std::runtime_error("git_tree_walk failed: " + git_last_error_msg(rc));
  }

  // Parallel batch ingest of all newly discovered unique blobs.
  const IngestResult ingest_res = store_.ingest_blobs(ctx.ingest_items);
  manifest.stats.blobs_ingested = ingest_res.ingested_count;
  manifest.stats.blobs_reused += ingest_res.reused_count;

  manifest.entries.reserve(ctx.pending_entries.size());
  for (PendingEntry& pe : ctx.pending_entries) {
    VersionDocEntry doc;
    doc.path = std::move(pe.path);
    doc.mode = pe.mode;
    doc.blob_sha = pe.sha;
    doc.blob_id = (pe.existing_id != kInvalidBlobId)
                      ? pe.existing_id
                      : ingest_res.ids[pe.ingest_idx];
    manifest.entries.push_back(std::move(doc));
  }

  std::sort(manifest.entries.begin(), manifest.entries.end(),
            [](const VersionDocEntry& a, const VersionDocEntry& b) {
              return a.path < b.path;
            });
  manifest.stats.files_indexed = static_cast<uint32_t>(manifest.entries.size());
  manifest.rebuild_blob_index();

  if (!opts.manifest_path.empty()) {
    manifest.save(opts.manifest_path);
  }

  return manifest;
}

std::vector<SearchHit> GitIndexer::search_literal(
    const VersionManifest& manifest,
    std::string_view query,
    bool case_sensitive) const {
  return splm::server::search_literal(store_, manifest, query, case_sensitive);
}

std::vector<SearchHit> search_literal(const BlobStore& store,
                                      const VersionManifest& manifest,
                                      std::string_view query,
                                      bool case_sensitive) {
  if (manifest.entries.empty()) return {};
  if (query.find('\n') != std::string_view::npos) return {};

  // Ensure we have a valid blob_to_doc mapping even if caller mutated entries.
  std::vector<std::pair<BlobId, uint32_t>> local_b2d;
  const std::vector<std::pair<BlobId, uint32_t>>* b2d = &manifest.blob_to_doc;
  if (b2d->size() != manifest.entries.size()) {
    local_b2d.reserve(manifest.entries.size());
    for (uint32_t i = 0; i < manifest.entries.size(); ++i) {
      local_b2d.emplace_back(manifest.entries[i].blob_id, i);
    }
    std::sort(local_b2d.begin(), local_b2d.end());
    b2d = &local_b2d;
  }

  struct CandidateGroup {
    BlobId blob_id = 0;
    size_t b2d_begin = 0;
    size_t b2d_end = 0;
  };
  std::vector<CandidateGroup> groups;

  if (query.size() >= 3u) {
    std::vector<uint32_t> trigrams;
    extract_unique_trigrams(query, trigrams);
    const std::vector<BlobId> cand_blobs = store.query_trigrams_and(trigrams);
    if (cand_blobs.empty()) return {};

    groups.reserve(std::min(cand_blobs.size(), b2d->size()));
    size_t bi = 0;
    size_t ci = 0;
    while (ci < cand_blobs.size() && bi < b2d->size()) {
      const BlobId target = cand_blobs[ci];
      const BlobId cur = (*b2d)[bi].first;
      if (cur < target) {
        // Gallop / lower_bound when skipping many manifest entries.
        auto it = std::lower_bound(
            b2d->begin() + static_cast<std::ptrdiff_t>(bi), b2d->end(), target,
            [](const auto& pair, BlobId id) { return pair.first < id; });
        bi = static_cast<size_t>(it - b2d->begin());
      } else if (cur > target) {
        ++ci;
      } else {
        const size_t start = bi;
        while (bi < b2d->size() && (*b2d)[bi].first == target) {
          ++bi;
        }
        groups.push_back(CandidateGroup{target, start, bi});
        ++ci;
      }
    }
  } else {
    // Query shorter than 3 bytes: check every unique BlobId in manifest.
    size_t bi = 0;
    while (bi < b2d->size()) {
      const BlobId id = (*b2d)[bi].first;
      const size_t start = bi;
      while (bi < b2d->size() && (*b2d)[bi].first == id) {
        ++bi;
      }
      groups.push_back(CandidateGroup{id, start, bi});
    }
  }

  if (groups.empty()) return {};

  std::string query_lower;
  if (!case_sensitive) {
    query_lower.resize(query.size());
    for (size_t i = 0; i < query.size(); ++i) {
      query_lower[i] =
          static_cast<char>(ascii_lower(static_cast<uint8_t>(query[i])));
    }
  }

  const unsigned hc = std::thread::hardware_concurrency();
  const size_t num_threads =
      (groups.size() < 32u)
          ? 1u
          : std::min<size_t>((hc == 0u ? 4u : hc), groups.size() / 16u);

  std::vector<std::vector<SearchHit>> per_thread_hits(num_threads);
  std::atomic<size_t> cursor{0};

  auto worker = [&](size_t tid) {
    auto& local_hits = per_thread_hits[tid];
    std::string blob_buf;
    std::vector<LineMatch> line_matches;
    while (true) {
      const size_t idx = cursor.fetch_add(1, std::memory_order_relaxed);
      if (idx >= groups.size()) break;
      const CandidateGroup& grp = groups[idx];
      if (!store.read_blob(grp.blob_id, blob_buf)) continue;

      scan_blob_lines(blob_buf, query, query_lower, case_sensitive, line_matches);
      if (line_matches.empty()) continue;

      for (size_t k = grp.b2d_begin; k < grp.b2d_end; ++k) {
        const uint32_t doc_idx = (*b2d)[k].second;
        const std::string& doc_path = manifest.entries[doc_idx].path;
        for (const LineMatch& lm : line_matches) {
          SearchHit hit;
          hit.path = doc_path;
          hit.line_number = lm.line_number;
          hit.line_text.assign(blob_buf.data() + lm.start, lm.end - lm.start);
          local_hits.push_back(std::move(hit));
        }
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

  size_t total_hits = 0;
  for (const auto& v : per_thread_hits) total_hits += v.size();
  std::vector<SearchHit> hits;
  hits.reserve(total_hits);
  for (auto& v : per_thread_hits) {
    for (auto& h : v) hits.push_back(std::move(h));
  }

  std::sort(hits.begin(), hits.end(),
            [](const SearchHit& a, const SearchHit& b) {
              if (a.path != b.path) return a.path < b.path;
              return a.line_number < b.line_number;
            });
  return hits;
}

}  // namespace splm::server
