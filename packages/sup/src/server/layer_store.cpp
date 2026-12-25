#include "splm/server/layer_store.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <exception>
#include <fcntl.h>
#include <git2.h>
#include <iterator>
#include <limits>
#include <queue>
#include <re2/re2.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <unordered_set>
#include <zstd.h>

#if defined(__aarch64__)
#include <arm_neon.h>
#elif defined(__SSE2__)
#include <emmintrin.h>
#endif

namespace splm::server {
namespace {

constexpr char kLayerMagic[8] = {'S', 'P', 'L', 'M', 'L', 'Y', 'R', '1'};
constexpr uint32_t kLayerVersion = 1;
constexpr uint32_t kLayerStateWriting = 0;
constexpr uint32_t kLayerStateComplete = 1;
constexpr uint32_t kLayerFlagZstdBody = 1u << 0u;

constexpr size_t kLayerFileHeaderBytes = 64;
constexpr size_t kLayerBodyHeaderBytes = 112;
constexpr size_t kChangedEntryBytes = 36;  // path_off(4)+path_len(4)+mode(4)+blob_id(4)+sha(20)
constexpr size_t kTombEntryBytes = 8;      // path_off(4)+path_len(4)

constexpr size_t kCompactTrigHeaderBytes = 24;
constexpr size_t kCompactTrigDirEntryBytes = 8;
constexpr uint32_t kTrigMask = 0x00FFFFFFu;
constexpr uint32_t kTrigFlagBitset = 1u << 31u;
constexpr uint32_t kTrigFlagInline1 = 1u << 30u;
constexpr uint32_t kTrigFlagInline2 = 1u << 29u;
constexpr uint32_t kTrigFlagsMask =
    kTrigFlagBitset | kTrigFlagInline1 | kTrigFlagInline2;

// Layers with <= 4096 changed paths are stored zstd-compressed on disk so
// 200+ deltas consume minimal disk space; larger base layers are stored
// uncompressed for zero-copy mmap.
constexpr uint32_t kCompressLayerDocThreshold = 4096u;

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

inline void write_le32(uint8_t* p, uint32_t v) noexcept {
  std::memcpy(p, &v, sizeof(v));
}

inline void write_le64(uint8_t* p, uint64_t v) noexcept {
  std::memcpy(p, &v, sizeof(v));
}

inline void append_le32(std::vector<uint8_t>& buf, uint32_t v) {
  const size_t pos = buf.size();
  buf.resize(pos + sizeof(v));
  write_le32(buf.data() + pos, v);
}

inline void append_le64(std::vector<uint8_t>& buf, uint64_t v) {
  const size_t pos = buf.size();
  buf.resize(pos + sizeof(v));
  write_le64(buf.data() + pos, v);
}

inline void pad_to_8(std::vector<uint8_t>& buf) {
  const size_t rem = buf.size() & 7u;
  if (rem != 0u) {
    buf.resize(buf.size() + (8u - rem), 0u);
  }
}

inline void append_varint(std::vector<uint8_t>& buf, uint32_t v) {
  while (v >= 0x80u) {
    buf.push_back(static_cast<uint8_t>((v & 0x7Fu) | 0x80u));
    v >>= 7u;
  }
  buf.push_back(static_cast<uint8_t>(v));
}

inline bool read_varint(const uint8_t* data,
                        size_t size,
                        size_t& pos,
                        uint32_t& out) noexcept {
  uint32_t result = 0;
  unsigned shift = 0;
  while (pos < size) {
    const uint8_t b = data[pos++];
    if (shift == 28u && (b & 0xF0u) != 0u) {
      return false;
    }
    result |= static_cast<uint32_t>(b & 0x7Fu) << shift;
    if ((b & 0x80u) == 0u) {
      out = result;
      return true;
    }
    shift += 7u;
    if (shift >= 35u) return false;
  }
  return false;
}

inline uint32_t bitset_word_count(uint32_t num_docs) noexcept {
  return (num_docs + 63u) / 64u;
}

inline bool should_use_bitset(uint32_t doc_freq, uint32_t num_docs) noexcept {
  return num_docs >= 64u &&
         static_cast<uint64_t>(doc_freq) * 8ULL >=
             static_cast<uint64_t>(num_docs);
}

inline bool is_hidden_doc(std::span<const uint64_t> hidden_bits,
                          uint32_t doc_id) noexcept {
  if (hidden_bits.empty()) return false;
  const size_t w = static_cast<size_t>(doc_id >> 6u);
  if (w >= hidden_bits.size()) return false;
  return (hidden_bits[w] & (1ULL << (doc_id & 63u))) != 0ULL;
}

void write_all_fd(int fd, const uint8_t* data, size_t size, const char* what) {
  size_t written = 0;
  while (written < size) {
    const ssize_t rc = ::write(fd, data + written, size - written);
    if (rc < 0) {
      if (errno == EINTR) continue;
      throw std::runtime_error(std::string(what) + ": write failed: " +
                               std::strerror(errno));
    }
    if (rc == 0) {
      throw std::runtime_error(std::string(what) + ": short write (0 bytes)");
    }
    written += static_cast<size_t>(rc);
  }
}

void pwrite_all_fd(int fd,
                   const uint8_t* data,
                   size_t size,
                   off_t offset,
                   const char* what) {
  size_t written = 0;
  while (written < size) {
    const ssize_t rc = ::pwrite(fd, data + written, size - written,
                                offset + static_cast<off_t>(written));
    if (rc < 0) {
      if (errno == EINTR) continue;
      throw std::runtime_error(std::string(what) + ": pwrite failed: " +
                               std::strerror(errno));
    }
    if (rc == 0) {
      throw std::runtime_error(std::string(what) + ": short pwrite (0 bytes)");
    }
    written += static_cast<size_t>(rc);
  }
}

void validate_layer_id(std::string_view layer_id) {
  if (layer_id.empty()) {
    throw std::invalid_argument("layer_id must not be empty");
  }
  if (layer_id == "." || layer_id == ".." ||
      layer_id.find('/') != std::string_view::npos ||
      layer_id.find('\\') != std::string_view::npos ||
      layer_id.find("..") != std::string_view::npos ||
      layer_id.find('\0') != std::string_view::npos) {
    throw std::invalid_argument("invalid layer_id: '" + std::string(layer_id) +
                                "'");
  }
}

class LayerMmap {
 public:
  LayerMmap() = default;
  ~LayerMmap() { reset(); }
  LayerMmap(const LayerMmap&) = delete;
  LayerMmap& operator=(const LayerMmap&) = delete;

  bool open_readonly(const std::filesystem::path& path, std::string& err_out) {
    reset();
    const int fd = ::open(path.c_str(), O_RDONLY);
    if (fd < 0) {
      err_out = "open failed: " + std::string(std::strerror(errno));
      return false;
    }
    struct stat st {};
    if (::fstat(fd, &st) != 0) {
      err_out = "fstat failed: " + std::string(std::strerror(errno));
      ::close(fd);
      return false;
    }
    if (st.st_size < 0) {
      err_out = "negative file size";
      ::close(fd);
      return false;
    }
    const size_t sz = static_cast<size_t>(st.st_size);
    if (sz == 0) {
      ::close(fd);
      return true;
    }
    void* p = ::mmap(nullptr, sz, PROT_READ, MAP_SHARED, fd, 0);
    const int err = errno;
    ::close(fd);
    if (p == MAP_FAILED) {
      err_out = "mmap failed: " + std::string(std::strerror(err));
      return false;
    }
    data_ = static_cast<const uint8_t*>(p);
    size_ = sz;
    return true;
  }

  void reset() noexcept {
    if (data_ != nullptr && size_ > 0) {
      ::munmap(const_cast<uint8_t*>(data_), size_);
    }
    data_ = nullptr;
    size_ = 0;
  }

  const uint8_t* data() const noexcept { return data_; }
  size_t size() const noexcept { return size_; }

 private:
  const uint8_t* data_ = nullptr;
  size_t size_ = 0;
};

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
// Compact Per-Layer Trigram Index (Inline-1, Inline-2, Delta-Varint, Bitset)
// ============================================================================

struct CompactTrigView {
  uint32_t num_docs = 0;
  uint32_t num_trigrams = 0;
  const uint8_t* dir = nullptr;
  const uint8_t* postings = nullptr;
  uint64_t postings_bytes = 0;

  bool init_and_validate(const uint8_t* base,
                         size_t len,
                         uint32_t expected_docs,
                         std::string& err_out) noexcept {
    if (len < kCompactTrigHeaderBytes) {
      err_out = "compact trigram header truncated";
      return false;
    }
    num_docs = read_le32(base);
    num_trigrams = read_le32(base + 4);
    postings_bytes = read_le64(base + 8);
    if (num_docs != expected_docs) {
      err_out = "compact trigram num_docs mismatch";
      return false;
    }
    const uint64_t expected_len =
        static_cast<uint64_t>(kCompactTrigHeaderBytes) +
        static_cast<uint64_t>(num_trigrams) * kCompactTrigDirEntryBytes +
        postings_bytes;
    if (len != expected_len) {
      err_out = "compact trigram byte size mismatch";
      return false;
    }
    dir = base + kCompactTrigHeaderBytes;
    postings = dir + static_cast<size_t>(num_trigrams) * kCompactTrigDirEntryBytes;

    const uint64_t bitset_bytes =
        static_cast<uint64_t>(bitset_word_count(num_docs)) * 8ULL;
    uint32_t prev_t = 0;
    for (uint32_t i = 0; i < num_trigrams; ++i) {
      const uint8_t* ep = dir + static_cast<size_t>(i) * kCompactTrigDirEntryBytes;
      const uint32_t kf = read_le32(ep);
      const uint32_t val = read_le32(ep + 4);
      const uint32_t trig = kf & kTrigMask;
      const uint32_t flags = kf & kTrigFlagsMask;
      if (i > 0u && trig <= prev_t) {
        err_out = "compact trigram directory not strictly sorted";
        return false;
      }
      prev_t = trig;
      if (flags == kTrigFlagInline1) {
        if (val >= num_docs) {
          err_out = "compact trigram inline1 doc out of range";
          return false;
        }
      } else if (flags == kTrigFlagInline2) {
        const uint32_t d0 = val & 0xFFFFu;
        const uint32_t d1 = val >> 16u;
        if (d0 >= d1 || d1 >= num_docs) {
          err_out = "compact trigram inline2 docs invalid";
          return false;
        }
      } else if (flags == kTrigFlagBitset) {
        if (static_cast<uint64_t>(val) + bitset_bytes > postings_bytes) {
          err_out = "compact trigram bitset out of bounds";
          return false;
        }
      } else if (flags == 0u) {
        if (val >= postings_bytes) {
          err_out = "compact trigram varint offset out of bounds";
          return false;
        }
        size_t pos = val;
        uint32_t df = 0;
        if (!read_varint(postings, static_cast<size_t>(postings_bytes), pos,
                         df) ||
            df == 0u || df > num_docs) {
          err_out = "compact trigram varint doc_freq invalid";
          return false;
        }
      } else {
        err_out = "compact trigram unknown flag combination";
        return false;
      }
    }
    return true;
  }

  struct DirHit {
    uint32_t flags = 0;
    uint32_t val = 0;
    uint32_t est_df = 0;
  };

  bool lookup(uint32_t trigram, DirHit& out) const noexcept {
    uint32_t lo = 0;
    uint32_t hi = num_trigrams;
    while (lo < hi) {
      const uint32_t mid = lo + (hi - lo) / 2u;
      const uint8_t* ep =
          dir + static_cast<size_t>(mid) * kCompactTrigDirEntryBytes;
      const uint32_t kf = read_le32(ep);
      const uint32_t mid_t = kf & kTrigMask;
      if (mid_t < trigram) {
        lo = mid + 1u;
      } else if (mid_t > trigram) {
        hi = mid;
      } else {
        out.flags = kf & kTrigFlagsMask;
        out.val = read_le32(ep + 4);
        if (out.flags == kTrigFlagInline1) {
          out.est_df = 1u;
        } else if (out.flags == kTrigFlagInline2) {
          out.est_df = 2u;
        } else if (out.flags == kTrigFlagBitset) {
          out.est_df = num_docs;
        } else {
          size_t pos = out.val;
          uint32_t df = 0;
          if (!read_varint(postings, static_cast<size_t>(postings_bytes), pos,
                           df)) {
            return false;
          }
          out.est_df = df;
        }
        return true;
      }
    }
    return false;
  }

  void decode_list(const DirHit& h,
                   std::span<const uint64_t> hidden_bits,
                   std::vector<uint32_t>& out) const {
    out.clear();
    if (h.flags == kTrigFlagInline1) {
      if (!is_hidden_doc(hidden_bits, h.val)) out.push_back(h.val);
      return;
    }
    if (h.flags == kTrigFlagInline2) {
      const uint32_t d0 = h.val & 0xFFFFu;
      const uint32_t d1 = h.val >> 16u;
      if (!is_hidden_doc(hidden_bits, d0)) out.push_back(d0);
      if (!is_hidden_doc(hidden_bits, d1)) out.push_back(d1);
      return;
    }
    if (h.flags == kTrigFlagBitset) {
      const uint32_t nwords = bitset_word_count(num_docs);
      const uint8_t* p = postings + h.val;
      for (uint32_t w = 0; w < nwords; ++w) {
        uint64_t word = read_le64(p + static_cast<size_t>(w) * 8u);
        if (w < hidden_bits.size()) {
          word &= ~hidden_bits[w];
        }
        while (word != 0ULL) {
          const unsigned bit = static_cast<unsigned>(std::countr_zero(word));
          const uint32_t id = (w << 6u) + bit;
          if (id < num_docs) out.push_back(id);
          word &= (word - 1ULL);
        }
      }
      return;
    }
    // Delta-varint: leading varint is df.
    size_t pos = h.val;
    const size_t total = static_cast<size_t>(postings_bytes);
    uint32_t df = 0;
    if (!read_varint(postings, total, pos, df)) return;
    out.reserve(df);
    uint32_t prev = 0;
    for (uint32_t i = 0; i < df; ++i) {
      uint32_t delta = 0;
      if (!read_varint(postings, total, pos, delta)) break;
      const uint32_t id = (i == 0u) ? delta : (prev + delta + 1u);
      prev = id;
      if (id < num_docs && !is_hidden_doc(hidden_bits, id)) {
        out.push_back(id);
      }
    }
  }

  std::vector<uint32_t> query_and(std::span<const uint32_t> trigrams,
                                  std::span<const uint64_t> hidden_bits) const {
    if (num_docs == 0u) return {};
    if (trigrams.empty()) {
      std::vector<uint32_t> all;
      all.reserve(num_docs);
      for (uint32_t d = 0; d < num_docs; ++d) {
        if (!is_hidden_doc(hidden_bits, d)) all.push_back(d);
      }
      return all;
    }

    std::vector<uint32_t> uniq(trigrams.begin(), trigrams.end());
    std::sort(uniq.begin(), uniq.end());
    uniq.erase(std::unique(uniq.begin(), uniq.end()), uniq.end());

    std::vector<DirHit> hits;
    hits.reserve(uniq.size());
    for (const uint32_t t : uniq) {
      DirHit h;
      if (!lookup(t, h)) return {};
      hits.push_back(h);
    }

    std::sort(hits.begin(), hits.end(),
              [](const DirHit& a, const DirHit& b) {
                return a.est_df < b.est_df;
              });

    std::vector<uint32_t> candidates;
    decode_list(hits[0], hidden_bits, candidates);

    std::vector<uint32_t> rhs;
    std::vector<uint32_t> merged;
    for (size_t i = 1; i < hits.size() && !candidates.empty(); ++i) {
      const DirHit& h = hits[i];
      if (h.flags == kTrigFlagInline1) {
        const uint32_t target = h.val;
        const bool found =
            std::binary_search(candidates.begin(), candidates.end(), target);
        candidates.clear();
        if (found) candidates.push_back(target);
      } else if (h.flags == kTrigFlagInline2) {
        const uint32_t d0 = h.val & 0xFFFFu;
        const uint32_t d1 = h.val >> 16u;
        const bool f0 =
            std::binary_search(candidates.begin(), candidates.end(), d0);
        const bool f1 =
            std::binary_search(candidates.begin(), candidates.end(), d1);
        candidates.clear();
        if (f0) candidates.push_back(d0);
        if (f1) candidates.push_back(d1);
      } else if (h.flags == kTrigFlagBitset) {
        const uint8_t* bits = postings + h.val;
        size_t widx = 0;
        for (const uint32_t id : candidates) {
          const uint64_t word =
              read_le64(bits + static_cast<size_t>(id >> 6u) * 8u);
          if ((word & (1ULL << (id & 63u))) != 0ULL) {
            candidates[widx++] = id;
          }
        }
        candidates.resize(widx);
      } else {
        decode_list(h, {}, rhs);
        merged.clear();
        merged.reserve(std::min(candidates.size(), rhs.size()));
        std::set_intersection(candidates.begin(), candidates.end(), rhs.begin(),
                              rhs.end(), std::back_inserter(merged));
        candidates.swap(merged);
      }
    }
    return candidates;
  }

  std::vector<uint32_t> query_or(std::span<const uint32_t> trigrams,
                                 std::span<const uint64_t> hidden_bits) const {
    if (num_docs == 0u || trigrams.empty()) return {};

    std::vector<uint32_t> uniq(trigrams.begin(), trigrams.end());
    std::sort(uniq.begin(), uniq.end());
    uniq.erase(std::unique(uniq.begin(), uniq.end()), uniq.end());

    std::vector<DirHit> hits;
    hits.reserve(uniq.size());
    uint64_t total_df = 0;
    bool any_bitset = false;
    for (const uint32_t t : uniq) {
      DirHit h;
      if (lookup(t, h)) {
        total_df += h.est_df;
        any_bitset = any_bitset || (h.flags == kTrigFlagBitset);
        hits.push_back(h);
      }
    }
    if (hits.empty()) return {};

    if (any_bitset || total_df * 4ULL >= static_cast<uint64_t>(num_docs)) {
      const uint32_t nwords = bitset_word_count(num_docs);
      std::vector<uint64_t> bits(nwords, 0ULL);
      std::vector<uint32_t> tmp;
      for (const DirHit& h : hits) {
        if (h.flags == kTrigFlagBitset) {
          const uint8_t* p = postings + h.val;
          for (uint32_t w = 0; w < nwords; ++w) {
            bits[w] |= read_le64(p + static_cast<size_t>(w) * 8u);
          }
        } else {
          decode_list(h, {}, tmp);
          for (const uint32_t id : tmp) {
            bits[id >> 6u] |= (1ULL << (id & 63u));
          }
        }
      }
      std::vector<uint32_t> result;
      for (uint32_t w = 0; w < nwords; ++w) {
        uint64_t word = bits[w];
        if (w < hidden_bits.size()) word &= ~hidden_bits[w];
        while (word != 0ULL) {
          const unsigned bit = static_cast<unsigned>(std::countr_zero(word));
          const uint32_t id = (w << 6u) + bit;
          if (id < num_docs) result.push_back(id);
          word &= (word - 1ULL);
        }
      }
      return result;
    }

    std::vector<uint32_t> result;
    result.reserve(static_cast<size_t>(total_df));
    std::vector<uint32_t> tmp;
    for (const DirHit& h : hits) {
      decode_list(h, hidden_bits, tmp);
      result.insert(result.end(), tmp.begin(), tmp.end());
    }
    std::sort(result.begin(), result.end());
    result.erase(std::unique(result.begin(), result.end()), result.end());
    return result;
  }
};

struct RawDirEntry {
  uint32_t key_and_flags = 0;
  uint32_t val = 0;
};

void encode_compact_posting(uint32_t trigram,
                            const std::vector<uint32_t>& ids,
                            uint32_t num_docs,
                            std::vector<RawDirEntry>& dir_out,
                            std::vector<uint8_t>& postings_out) {
  const uint32_t df = static_cast<uint32_t>(ids.size());
  if (df == 0u) return;
  if (df == 1u) {
    dir_out.push_back(RawDirEntry{trigram | kTrigFlagInline1, ids[0]});
    return;
  }
  if (df == 2u && num_docs <= 65536u) {
    const uint32_t packed = (ids[0] & 0xFFFFu) | ((ids[1] & 0xFFFFu) << 16u);
    dir_out.push_back(RawDirEntry{trigram | kTrigFlagInline2, packed});
    return;
  }
  if (postings_out.size() > std::numeric_limits<uint32_t>::max()) {
    throw std::runtime_error("CompactTrigramIndex postings exceeded 4 GiB");
  }
  const uint32_t offset = static_cast<uint32_t>(postings_out.size());
  if (should_use_bitset(df, num_docs)) {
    const uint32_t nwords = bitset_word_count(num_docs);
    const size_t start = postings_out.size();
    postings_out.resize(start + static_cast<size_t>(nwords) * 8u, 0u);
    uint8_t* dst = postings_out.data() + start;
    for (const uint32_t id : ids) {
      const size_t w = static_cast<size_t>(id >> 6u);
      const uint64_t cur = read_le64(dst + w * 8u);
      write_le64(dst + w * 8u, cur | (1ULL << (id & 63u)));
    }
    dir_out.push_back(RawDirEntry{trigram | kTrigFlagBitset, offset});
  } else {
    append_varint(postings_out, df);
    uint32_t prev = 0;
    for (uint32_t i = 0; i < df; ++i) {
      const uint32_t delta = (i == 0u) ? ids[i] : (ids[i] - prev - 1u);
      append_varint(postings_out, delta);
      prev = ids[i];
    }
    dir_out.push_back(RawDirEntry{trigram, offset});
  }
}

void serialize_compact_trigram_index(uint32_t num_docs,
                                     const std::vector<RawDirEntry>& dir,
                                     const std::vector<uint8_t>& postings,
                                     std::vector<uint8_t>& out) {
  out.reserve(out.size() + kCompactTrigHeaderBytes +
              dir.size() * kCompactTrigDirEntryBytes + postings.size());
  append_le32(out, num_docs);
  append_le32(out, static_cast<uint32_t>(dir.size()));
  append_le64(out, static_cast<uint64_t>(postings.size()));
  append_le64(out, 0ULL);
  for (const RawDirEntry& e : dir) {
    append_le32(out, e.key_and_flags);
    append_le32(out, e.val);
  }
  if (!postings.empty()) {
    out.insert(out.end(), postings.begin(), postings.end());
  }
}

// Builds a CompactTrigramIndex over `num_docs` texts using `get_text(doc_id, scratch)`.
// Uses 64-bucket parallel radix partitioning for large layers (> 1024 docs) and
// a lean single-threaded sort for small delta layers.
template <typename TextProvider>
void build_compact_trigram_index(uint32_t num_docs,
                                 uint32_t num_threads,
                                 TextProvider&& get_text,
                                 std::vector<uint8_t>& out) {
  if (num_docs == 0u) {
    serialize_compact_trigram_index(0u, {}, {}, out);
    return;
  }

  if (num_docs <= 1024u || num_threads <= 1u) {
    std::vector<uint64_t> pairs;
    pairs.reserve(static_cast<size_t>(num_docs) * 128u);
    std::string scratch_text;
    std::vector<uint32_t> trigs;
    for (uint32_t d = 0; d < num_docs; ++d) {
      const std::string_view tv = get_text(d, scratch_text);
      extract_unique_trigrams(tv, trigs);
      for (const uint32_t t : trigs) {
        pairs.push_back((static_cast<uint64_t>(t) << 32u) |
                        static_cast<uint64_t>(d));
      }
    }
    std::sort(pairs.begin(), pairs.end());

    std::vector<RawDirEntry> dir;
    std::vector<uint8_t> postings;
    std::vector<uint32_t> ids;
    size_t i = 0;
    while (i < pairs.size()) {
      const uint32_t t = static_cast<uint32_t>(pairs[i] >> 32u);
      ids.clear();
      while (i < pairs.size() && static_cast<uint32_t>(pairs[i] >> 32u) == t) {
        ids.push_back(static_cast<uint32_t>(pairs[i] & 0xFFFFFFFFu));
        ++i;
      }
      encode_compact_posting(t, ids, num_docs, dir, postings);
    }
    serialize_compact_trigram_index(num_docs, dir, postings, out);
    return;
  }

  // Parallel 64-bucket build for large base layers (e.g., 50,000 files).
  constexpr uint32_t kBuckets = 64u;
  const uint32_t workers = std::min<uint32_t>(num_threads, 16u);

  // Pass 1: Parallel trigram extraction into per-worker 64 radix buckets.
  std::vector<std::array<std::vector<uint64_t>, kBuckets>> worker_buckets(workers);
  std::exception_ptr err_ptr = nullptr;
  std::mutex err_mu;

  {
    std::vector<std::thread> threads;
    threads.reserve(workers);
    for (uint32_t w = 0; w < workers; ++w) {
      const uint32_t d_begin =
          static_cast<uint32_t>((static_cast<uint64_t>(num_docs) * w) / workers);
      const uint32_t d_end = static_cast<uint32_t>(
          (static_cast<uint64_t>(num_docs) * (w + 1u)) / workers);
      threads.emplace_back([&, w, d_begin, d_end]() {
        try {
          std::string scratch_text;
          std::vector<uint32_t> trigs;
          auto& buckets = worker_buckets[w];
          for (uint32_t d = d_begin; d < d_end; ++d) {
            const std::string_view tv = get_text(d, scratch_text);
            extract_unique_trigrams(tv, trigs);
            for (const uint32_t t : trigs) {
              buckets[t >> 18u].push_back((static_cast<uint64_t>(t) << 32u) |
                                          static_cast<uint64_t>(d));
            }
          }
        } catch (...) {
          std::lock_guard<std::mutex> g(err_mu);
          if (!err_ptr) err_ptr = std::current_exception();
        }
      });
    }
    for (auto& th : threads) th.join();
  }
  if (err_ptr) std::rethrow_exception(err_ptr);

  // Pass 2: Parallel sort & encode per bucket (buckets are strictly ordered!).
  std::vector<std::vector<RawDirEntry>> bucket_dirs(kBuckets);
  std::vector<std::vector<uint8_t>> bucket_postings(kBuckets);
  std::atomic<uint32_t> next_bucket{0};

  {
    std::vector<std::thread> threads;
    threads.reserve(workers);
    for (uint32_t w = 0; w < workers; ++w) {
      threads.emplace_back([&]() {
        try {
          std::vector<uint64_t> merged;
          std::vector<uint32_t> ids;
          while (true) {
            const uint32_t b = next_bucket.fetch_add(1, std::memory_order_relaxed);
            if (b >= kBuckets) break;
            size_t total_pairs = 0;
            for (uint32_t t = 0; t < workers; ++t) {
              total_pairs += worker_buckets[t][b].size();
            }
            if (total_pairs == 0u) continue;
            merged.clear();
            merged.reserve(total_pairs);
            for (uint32_t t = 0; t < workers; ++t) {
              auto& wb = worker_buckets[t][b];
              merged.insert(merged.end(), wb.begin(), wb.end());
              wb.clear();
              wb.shrink_to_fit();
            }
            std::sort(merged.begin(), merged.end());

            auto& bdir = bucket_dirs[b];
            auto& bpost = bucket_postings[b];
            size_t i = 0;
            while (i < merged.size()) {
              const uint32_t trig = static_cast<uint32_t>(merged[i] >> 32u);
              ids.clear();
              while (i < merged.size() &&
                     static_cast<uint32_t>(merged[i] >> 32u) == trig) {
                ids.push_back(static_cast<uint32_t>(merged[i] & 0xFFFFFFFFu));
                ++i;
              }
              encode_compact_posting(trig, ids, num_docs, bdir, bpost);
            }
          }
        } catch (...) {
          std::lock_guard<std::mutex> g(err_mu);
          if (!err_ptr) err_ptr = std::current_exception();
        }
      });
    }
    for (auto& th : threads) th.join();
  }
  if (err_ptr) std::rethrow_exception(err_ptr);

  // Pass 3: Merge ordered bucket directories and postings.
  size_t total_dir = 0;
  size_t total_post = 0;
  for (uint32_t b = 0; b < kBuckets; ++b) {
    total_dir += bucket_dirs[b].size();
    total_post += bucket_postings[b].size();
  }
  if (total_post > std::numeric_limits<uint32_t>::max()) {
    throw std::runtime_error("CompactTrigramIndex postings exceeded 4 GiB");
  }

  std::vector<RawDirEntry> all_dir;
  all_dir.reserve(total_dir);
  std::vector<uint8_t> all_postings;
  all_postings.reserve(total_post);

  for (uint32_t b = 0; b < kBuckets; ++b) {
    const uint32_t base_off = static_cast<uint32_t>(all_postings.size());
    for (RawDirEntry e : bucket_dirs[b]) {
      const uint32_t flags = e.key_and_flags & kTrigFlagsMask;
      if (flags != kTrigFlagInline1 && flags != kTrigFlagInline2) {
        e.val += base_off;
      }
      all_dir.push_back(e);
    }
    all_postings.insert(all_postings.end(), bucket_postings[b].begin(),
                        bucket_postings[b].end());
    bucket_dirs[b].clear();
    bucket_postings[b].clear();
  }

  serialize_compact_trigram_index(num_docs, all_dir, all_postings, out);
}

// ============================================================================
// Fast SIMD / memchr literal & line scanning helpers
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
    const void* hit = std::memchr(cur, static_cast<unsigned char>(first),
                                  static_cast<size_t>(limit - cur));
    if (hit == nullptr) return std::string_view::npos;
    const auto* p = static_cast<const char*>(hit);
    if (nlen == 1u) return static_cast<size_t>(p - base);
    if (p[nlen - 1u] == last &&
        (nlen == 2u ||
         std::memcmp(p + 1u, needle.data() + 1u, nlen - 2u) == 0)) {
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
      const void* hit = std::memchr(base + pos, first_lo, limit - pos);
      if (hit == nullptr) return std::string_view::npos;
      const size_t idx =
          static_cast<size_t>(static_cast<const char*>(hit) - base);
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

std::string to_ascii_lower_str(std::string_view s) {
  std::string out(s.size(), '\0');
  for (size_t i = 0; i < s.size(); ++i) {
    out[i] = static_cast<char>(ascii_lower(static_cast<uint8_t>(s[i])));
  }
  return out;
}

struct LineMatch {
  uint32_t line_number = 0;
  size_t start = 0;
  size_t end = 0;
};

void scan_blob_lines_literal(std::string_view content,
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

// ============================================================================
// Sound Regex Trigram & Anchor Extractor (Zero False Negatives)
// ============================================================================

struct RegexBranchPlan {
  std::vector<uint32_t> trigrams;
  std::string longest_literal;
};

struct RegexTrigramPlan {
  // If empty, fall back to scanning all visible documents (always sound).
  // Otherwise, union of candidate sets produced by ANDing each branch's trigrams.
  std::vector<RegexBranchPlan> branches;
  bool has_inline_flags = false;
};

void extract_branch_literals(std::string_view branch, RegexBranchPlan& out) {
  std::string cur;
  auto flush = [&]() {
    if (cur.size() >= 3u) {
      std::vector<uint32_t> trigs;
      extract_unique_trigrams(cur, trigs);
      out.trigrams.insert(out.trigrams.end(), trigs.begin(), trigs.end());
      if (cur.size() > out.longest_literal.size()) {
        out.longest_literal = cur;
      }
    }
    cur.clear();
  };

  size_t i = 0;
  const size_t n = branch.size();
  while (i < n) {
    const char c = branch[i];
    if (c == '\\') {
      if (i + 1u >= n) {
        flush();
        break;
      }
      const char next = branch[i + 1u];
      if (next == 'Q') {
        // Literal quote \Q...\E
        const size_t end_q = branch.find("\\E", i + 2u);
        if (end_q == std::string_view::npos) {
          flush();
          break;
        }
        const std::string_view lit = branch.substr(i + 2u, end_q - (i + 2u));
        if (lit.find('\n') != std::string_view::npos) {
          flush();
        } else {
          cur.append(lit.data(), lit.size());
        }
        i = end_q + 2u;
        continue;
      }
      if (next == 't') {
        cur.push_back('\t');
        i += 2u;
        continue;
      }
      // Escape classes / anchors / backrefs / hex / unicode -> break literal run.
      if ((next >= 'a' && next <= 'z') || (next >= 'A' && next <= 'Z') ||
          (next >= '0' && next <= '9')) {
        flush();
        i += 2u;
        continue;
      }
      // Punctuation escape (\., \_, \(, \-, \/, \\, etc.): literal char.
      cur.push_back(next);
      i += 2u;
      continue;
    }

    if (c == '[') {
      flush();
      ++i;
      if (i < n && branch[i] == '^') ++i;
      if (i < n && branch[i] == ']') ++i;
      while (i < n) {
        if (branch[i] == '\\' && i + 1u < n) {
          i += 2u;
        } else if (branch[i] == ']') {
          ++i;
          break;
        } else {
          ++i;
        }
      }
      continue;
    }

    if (c == '(') {
      flush();
      int depth = 1;
      ++i;
      while (i < n && depth > 0) {
        if (branch[i] == '\\' && i + 1u < n) {
          i += 2u;
        } else if (branch[i] == '[') {
          ++i;
          if (i < n && branch[i] == '^') ++i;
          if (i < n && branch[i] == ']') ++i;
          while (i < n && branch[i] != ']') {
            if (branch[i] == '\\' && i + 1u < n) {
              i += 2u;
            } else {
              ++i;
            }
          }
          if (i < n) ++i;
        } else if (branch[i] == '(') {
          ++depth;
          ++i;
        } else if (branch[i] == ')') {
          --depth;
          ++i;
        } else {
          ++i;
        }
      }
      continue;
    }

    if (c == '.' || c == '^' || c == '$') {
      flush();
      ++i;
      continue;
    }

    if (c == '*' || c == '?') {
      if (!cur.empty()) cur.pop_back();
      flush();
      ++i;
      if (i < n && branch[i] == '?') ++i;  // non-greedy
      continue;
    }

    if (c == '+') {
      flush();  // preceding literal char is required at least once
      ++i;
      if (i < n && branch[i] == '?') ++i;
      continue;
    }

    if (c == '{') {
      // Check for repetition quantifier {m} or {m,n} or {m,}.
      size_t j = i + 1u;
      if (j < n && branch[j] >= '0' && branch[j] <= '9') {
        uint64_t min_rep = 0;
        while (j < n && branch[j] >= '0' && branch[j] <= '9') {
          min_rep = min_rep * 10ULL + static_cast<uint64_t>(branch[j] - '0');
          ++j;
        }
        if (j < n && branch[j] == ',') {
          ++j;
          while (j < n && branch[j] >= '0' && branch[j] <= '9') ++j;
        }
        if (j < n && branch[j] == '}') {
          if (min_rep == 0ULL && !cur.empty()) {
            cur.pop_back();
          }
          flush();
          i = j + 1u;
          if (i < n && branch[i] == '?') ++i;
          continue;
        }
      }
      // Literal '{'
      cur.push_back(c);
      ++i;
      continue;
    }

    if (c == '\n') {
      flush();
      ++i;
      continue;
    }

    cur.push_back(c);
    ++i;
  }
  flush();

  std::sort(out.trigrams.begin(), out.trigrams.end());
  out.trigrams.erase(std::unique(out.trigrams.begin(), out.trigrams.end()),
                     out.trigrams.end());
}

RegexTrigramPlan build_regex_trigram_plan(std::string_view pattern) {
  RegexTrigramPlan plan;
  if (pattern.empty()) return plan;
  if (pattern.find("(?") != std::string_view::npos) {
    plan.has_inline_flags = true;
  }

  // Strip balanced outer capturing/non-capturing group `( ... )` if it wraps
  // the entire expression (and is not a flag group `(?i:...)` with quantifier).
  auto try_strip_outer_parens = [](std::string_view p) -> std::string_view {
    if (p.size() < 2u || p.front() != '(' || p.back() != ')') return p;
    if (p.size() >= 3u && p[1] == '?') {
      if (p.size() >= 4u && p[2] == ':') {
        // Non-capturing (?:...)
      } else {
        return p;
      }
    }
    int depth = 0;
    for (size_t i = 0; i < p.size(); ++i) {
      if (p[i] == '\\' && i + 1u < p.size()) {
        ++i;
        continue;
      }
      if (p[i] == '[') {
        ++i;
        if (i < p.size() && p[i] == '^') ++i;
        if (i < p.size() && p[i] == ']') ++i;
        while (i < p.size() && p[i] != ']') {
          if (p[i] == '\\' && i + 1u < p.size()) ++i;
          ++i;
        }
        continue;
      }
      if (p[i] == '(') {
        ++depth;
      } else if (p[i] == ')') {
        --depth;
        if (depth == 0 && i + 1u < p.size()) {
          return p;  // Closed before the end -> not wrapping entire pattern.
        }
      }
    }
    if (depth != 0) return p;
    if (p.size() >= 4u && p[1] == '?' && p[2] == ':') {
      return p.substr(3u, p.size() - 4u);
    }
    return p.substr(1u, p.size() - 2u);
  };

  std::string_view work = try_strip_outer_parens(pattern);

  // Split by top-level '|'.
  std::vector<std::string_view> raw_branches;
  size_t seg_start = 0;
  int depth = 0;
  for (size_t i = 0; i < work.size(); ++i) {
    if (work[i] == '\\' && i + 1u < work.size()) {
      ++i;
      continue;
    }
    if (work[i] == '[') {
      ++i;
      if (i < work.size() && work[i] == '^') ++i;
      if (i < work.size() && work[i] == ']') ++i;
      while (i < work.size() && work[i] != ']') {
        if (work[i] == '\\' && i + 1u < work.size()) ++i;
        ++i;
      }
      continue;
    }
    if (work[i] == '(') {
      ++depth;
    } else if (work[i] == ')') {
      --depth;
      if (depth < 0) return plan;
    } else if (work[i] == '|' && depth == 0) {
      raw_branches.push_back(work.substr(seg_start, i - seg_start));
      seg_start = i + 1u;
    }
  }
  if (depth != 0) return plan;
  raw_branches.push_back(work.substr(seg_start));

  plan.branches.reserve(raw_branches.size());
  for (const std::string_view rb : raw_branches) {
    RegexBranchPlan bp;
    extract_branch_literals(rb, bp);
    if (bp.trigrams.empty()) {
      // One branch cannot be pruned -> fall back to full scan for 100% soundness.
      plan.branches.clear();
      return plan;
    }
    plan.branches.push_back(std::move(bp));
  }
  return plan;
}

void scan_blob_lines_regex(std::string_view content,
                           const re2::RE2& re,
                           std::string_view anchor,
                           std::string_view anchor_lower,
                           bool anchor_cs,
                           std::vector<LineMatch>& out) {
  out.clear();
  if (content.empty()) return;

  if (!anchor.empty()) {
    size_t search_pos = 0;
    size_t last_counted_pos = 0;
    uint32_t current_line = 1;
    while (search_pos < content.size()) {
      const size_t hit = anchor_cs
                             ? find_literal_cs(content, anchor, search_pos)
                             : find_literal_ci(content, anchor_lower, search_pos);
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

      const re2::StringPiece line_sp(content.data() + line_start,
                                     line_end - line_start);
      if (re2::RE2::PartialMatch(line_sp, re)) {
        out.push_back(LineMatch{current_line, line_start, line_end});
      }

      if (line_end >= content.size()) break;
      search_pos = line_end + 1u;
      last_counted_pos = search_pos;
      ++current_line;
    }
    return;
  }

  uint32_t line_no = 1;
  size_t pos = 0;
  while (pos < content.size()) {
    const void* nl = std::memchr(content.data() + pos, '\n', content.size() - pos);
    const size_t line_end =
        (nl == nullptr)
            ? content.size()
            : static_cast<size_t>(static_cast<const char*>(nl) - content.data());
    const re2::StringPiece line_sp(content.data() + pos, line_end - pos);
    if (re2::RE2::PartialMatch(line_sp, re)) {
      out.push_back(LineMatch{line_no, pos, line_end});
    }
    if (nl == nullptr) break;
    pos = line_end + 1u;
    ++line_no;
  }
}

// ============================================================================
// Layer Serialization & Atomic Persistence (.writing -> fsync -> Complete -> rename)
// ============================================================================

struct BuiltChangedDoc {
  std::string path;
  uint32_t mode = 0;
  BlobSha blob_sha{};
  BlobId blob_id = kInvalidBlobId;
  // Index into `new_items` if freshly read in this build, else `npos`.
  size_t new_item_idx = std::numeric_limits<size_t>::max();
};

uint64_t write_layer_atomically(
    const std::filesystem::path& layers_dir,
    std::string_view layer_id,
    std::string_view parent_layer_id,
    std::string_view repo,
    std::string_view label,
    std::string_view commit_sha,
    const std::vector<BuiltChangedDoc>& changed_docs,
    const std::vector<std::string>& tombstones,
    const std::vector<uint8_t>& content_trigrams_buf,
    const std::vector<uint8_t>& path_trigrams_buf,
    int zstd_level) {
  std::filesystem::create_directories(layers_dir);

  // Assemble uncompressed body layout.
  std::vector<uint8_t> body;
  body.resize(kLayerBodyHeaderBytes, 0u);

  body.insert(body.end(), layer_id.begin(), layer_id.end());
  body.insert(body.end(), parent_layer_id.begin(), parent_layer_id.end());
  body.insert(body.end(), repo.begin(), repo.end());
  body.insert(body.end(), label.begin(), label.end());
  body.insert(body.end(), commit_sha.begin(), commit_sha.end());
  pad_to_8(body);

  // Build changed paths blob and entries table.
  std::string changed_paths_blob;
  size_t total_changed_path_bytes = 0;
  for (const auto& d : changed_docs) total_changed_path_bytes += d.path.size();
  changed_paths_blob.reserve(total_changed_path_bytes);

  const uint64_t changed_entries_off = body.size();
  body.reserve(body.size() + changed_docs.size() * kChangedEntryBytes +
               total_changed_path_bytes + tombstones.size() * 48u +
               content_trigrams_buf.size() + path_trigrams_buf.size() + 64u);

  for (const auto& d : changed_docs) {
    const uint32_t path_off = static_cast<uint32_t>(changed_paths_blob.size());
    const uint32_t path_len = static_cast<uint32_t>(d.path.size());
    changed_paths_blob.append(d.path);
    append_le32(body, path_off);
    append_le32(body, path_len);
    append_le32(body, d.mode);
    append_le32(body, d.blob_id);
    body.insert(body.end(), d.blob_sha.begin(), d.blob_sha.end());
  }

  const uint64_t changed_paths_blob_off = body.size();
  const uint64_t changed_paths_blob_len = changed_paths_blob.size();
  if (!changed_paths_blob.empty()) {
    const auto* p = reinterpret_cast<const uint8_t*>(changed_paths_blob.data());
    body.insert(body.end(), p, p + changed_paths_blob.size());
  }
  pad_to_8(body);

  // Build tombstones entries table and blob.
  std::string tomb_paths_blob;
  size_t total_tomb_bytes = 0;
  for (const auto& t : tombstones) total_tomb_bytes += t.size();
  tomb_paths_blob.reserve(total_tomb_bytes);

  const uint64_t tomb_entries_off = body.size();
  for (const auto& t : tombstones) {
    const uint32_t path_off = static_cast<uint32_t>(tomb_paths_blob.size());
    const uint32_t path_len = static_cast<uint32_t>(t.size());
    tomb_paths_blob.append(t);
    append_le32(body, path_off);
    append_le32(body, path_len);
  }

  const uint64_t tomb_paths_blob_off = body.size();
  const uint64_t tomb_paths_blob_len = tomb_paths_blob.size();
  if (!tomb_paths_blob.empty()) {
    const auto* p = reinterpret_cast<const uint8_t*>(tomb_paths_blob.data());
    body.insert(body.end(), p, p + tomb_paths_blob.size());
  }
  pad_to_8(body);

  const uint64_t content_trigrams_off = body.size();
  const uint64_t content_trigrams_len = content_trigrams_buf.size();
  body.insert(body.end(), content_trigrams_buf.begin(),
              content_trigrams_buf.end());
  pad_to_8(body);

  const uint64_t path_trigrams_off = body.size();
  const uint64_t path_trigrams_len = path_trigrams_buf.size();
  body.insert(body.end(), path_trigrams_buf.begin(), path_trigrams_buf.end());

  // Populate Body Header (112 bytes).
  uint8_t* bh = body.data();
  write_le32(bh + 0, static_cast<uint32_t>(layer_id.size()));
  write_le32(bh + 4, static_cast<uint32_t>(parent_layer_id.size()));
  write_le32(bh + 8, static_cast<uint32_t>(repo.size()));
  write_le32(bh + 12, static_cast<uint32_t>(label.size()));
  write_le32(bh + 16, static_cast<uint32_t>(commit_sha.size()));
  write_le32(bh + 20, static_cast<uint32_t>(changed_docs.size()));
  write_le32(bh + 24, static_cast<uint32_t>(tombstones.size()));
  write_le32(bh + 28, 0u);
  write_le64(bh + 32, changed_entries_off);
  write_le64(bh + 40, changed_paths_blob_off);
  write_le64(bh + 48, changed_paths_blob_len);
  write_le64(bh + 56, tomb_entries_off);
  write_le64(bh + 64, tomb_paths_blob_off);
  write_le64(bh + 72, tomb_paths_blob_len);
  write_le64(bh + 80, content_trigrams_off);
  write_le64(bh + 88, content_trigrams_len);
  write_le64(bh + 96, path_trigrams_off);
  write_le64(bh + 104, path_trigrams_len);

  // Compress small delta layers on disk; leave large base layers uncompressed
  // for zero-copy mmap.
  uint32_t flags = 0u;
  std::vector<uint8_t> compressed_body;
  const uint8_t* stored_ptr = body.data();
  size_t stored_len = body.size();
  if (changed_docs.size() <= kCompressLayerDocThreshold && !body.empty()) {
    const size_t bound = ZSTD_compressBound(body.size());
    compressed_body.resize(bound);
    const size_t csz = ZSTD_compress(compressed_body.data(), bound, body.data(),
                                     body.size(), zstd_level);
    if (!ZSTD_isError(csz) && csz < body.size()) {
      compressed_body.resize(csz);
      flags |= kLayerFlagZstdBody;
      stored_ptr = compressed_body.data();
      stored_len = compressed_body.size();
    }
  }

  const uint64_t body_csum = checksum64(stored_ptr, stored_len);

  auto make_file_header = [&](uint32_t state) {
    std::array<uint8_t, kLayerFileHeaderBytes> hdr{};
    std::memcpy(hdr.data(), kLayerMagic, 8);
    write_le32(hdr.data() + 8, kLayerVersion);
    write_le32(hdr.data() + 12, state);
    write_le32(hdr.data() + 16, flags);
    write_le32(hdr.data() + 20, 0u);
    write_le64(hdr.data() + 24, static_cast<uint64_t>(body.size()));
    write_le64(hdr.data() + 32, static_cast<uint64_t>(stored_len));
    write_le64(hdr.data() + 40, 0ULL);
    write_le64(hdr.data() + 48, body_csum);
    if (state == kLayerStateComplete) {
      const uint64_t hdr_csum = checksum64(hdr.data(), 56u);
      write_le64(hdr.data() + 56, hdr_csum);
    } else {
      write_le64(hdr.data() + 56, 0ULL);
    }
    return hdr;
  };

  const std::filesystem::path writing_path =
      layers_dir / (std::string(layer_id) + ".writing");
  const std::filesystem::path final_path =
      layers_dir / (std::string(layer_id) + ".layer");

  const int fd = ::open(writing_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC,
                        static_cast<mode_t>(0644));
  if (fd < 0) {
    throw std::runtime_error("open(" + writing_path.string() +
                             ") failed: " + std::strerror(errno));
  }

  try {
    // Step 1: Write header with state = Writing (0) and full body bytes.
    const auto writing_hdr = make_file_header(kLayerStateWriting);
    write_all_fd(fd, writing_hdr.data(), writing_hdr.size(),
                 "layer writing header");
    if (stored_len > 0u) {
      write_all_fd(fd, stored_ptr, stored_len, "layer body");
    }
    if (::fsync(fd) != 0) {
      throw std::runtime_error("fsync(" + writing_path.string() +
                               ") failed: " + std::strerror(errno));
    }

    // Step 2: Patch header with state = Complete (1) + 64-bit checksum and fsync.
    const auto complete_hdr = make_file_header(kLayerStateComplete);
    pwrite_all_fd(fd, complete_hdr.data(), complete_hdr.size(), 0,
                  "layer complete header");
    if (::fsync(fd) != 0) {
      throw std::runtime_error("fsync complete(" + writing_path.string() +
                               ") failed: " + std::strerror(errno));
    }
  } catch (...) {
    ::close(fd);
    throw;
  }

  if (::close(fd) != 0) {
    throw std::runtime_error("close(" + writing_path.string() +
                             ") failed: " + std::strerror(errno));
  }

  // Step 3: Atomically rename `<layer_id>.writing` -> `<layer_id>.layer` and
  // fsync the layers directory.
  if (::rename(writing_path.c_str(), final_path.c_str()) != 0) {
    throw std::runtime_error("rename(" + writing_path.string() + " -> " +
                             final_path.string() +
                             ") failed: " + std::strerror(errno));
  }
  fsync_directory(layers_dir);

  return static_cast<uint64_t>(kLayerFileHeaderBytes + stored_len);
}

}  // namespace

// ============================================================================
// LayerNotReadyError
// ============================================================================

LayerNotReadyError::LayerNotReadyError(std::string layer_id, std::string detail)
    : std::runtime_error("layer_not_ready: layer '" + layer_id + "'" +
                         (detail.empty() ? "" : (": " + detail))),
      layer_id_(std::move(layer_id)) {}

namespace {
std::string format_dependency_error_msg(
    const std::string& target,
    const std::vector<std::string>& dependents) {
  std::string dep_list;
  for (size_t i = 0; i < dependents.size() && i < 4u; ++i) {
    if (i > 0u) dep_list += ", ";
    dep_list += dependents[i];
  }
  return "cannot remove layer '" + target +
         "': depended on by child layer(s): " + dep_list +
         " (pass cascade=true to remove descendants)";
}
}  // namespace

LayerDependencyError::LayerDependencyError(std::string layer_id,
                                           std::vector<std::string> dependents)
    : std::runtime_error(format_dependency_error_msg(layer_id, dependents)),
      layer_id_(std::move(layer_id)),
      dependents_(std::move(dependents)) {}

// ============================================================================
// Layer Implementation
// ============================================================================

struct Layer::Impl {
  LayerMmap mmap_file;
  std::vector<uint8_t> owned_body;  // Non-empty iff body was zstd-compressed.
  const uint8_t* body = nullptr;
  size_t body_len = 0;

  const uint8_t* changed_entries = nullptr;
  const char* changed_paths_blob = nullptr;
  uint64_t changed_paths_blob_len = 0;

  const uint8_t* tomb_entries = nullptr;
  const char* tomb_paths_blob = nullptr;
  uint64_t tomb_paths_blob_len = 0;

  CompactTrigView content_trigrams;
  CompactTrigView path_trigrams;
};

Layer::Layer() : impl_(std::make_unique<Impl>()) {}
Layer::~Layer() = default;

std::shared_ptr<const Layer> Layer::load(const std::filesystem::path& path,
                                         std::string_view expected_layer_id) {
  const std::string fallback_id =
      expected_layer_id.empty() ? path.stem().string()
                                : std::string(expected_layer_id);

  auto layer = std::shared_ptr<Layer>(new Layer());
  std::string err;
  if (!layer->impl_->mmap_file.open_readonly(path, err)) {
    throw LayerNotReadyError(fallback_id, err);
  }

  const uint8_t* file_ptr = layer->impl_->mmap_file.data();
  const size_t file_sz = layer->impl_->mmap_file.size();
  layer->file_bytes_ = file_sz;

  if (file_sz < kLayerFileHeaderBytes) {
    throw LayerNotReadyError(fallback_id, "file header truncated");
  }
  if (std::memcmp(file_ptr, kLayerMagic, 8) != 0) {
    throw LayerNotReadyError(fallback_id, "invalid layer magic");
  }
  if (read_le32(file_ptr + 8) != kLayerVersion) {
    throw LayerNotReadyError(fallback_id, "unsupported layer version");
  }
  const uint32_t state = read_le32(file_ptr + 12);
  if (state != kLayerStateComplete) {
    throw LayerNotReadyError(fallback_id, "layer state is not complete");
  }
  const uint32_t flags = read_le32(file_ptr + 16);
  const uint64_t raw_body_size = read_le64(file_ptr + 24);
  const uint64_t stored_body_size = read_le64(file_ptr + 32);
  const uint64_t stored_body_csum = read_le64(file_ptr + 48);
  const uint64_t stored_hdr_csum = read_le64(file_ptr + 56);

  if (file_sz != kLayerFileHeaderBytes + stored_body_size) {
    throw LayerNotReadyError(fallback_id, "file size mismatch");
  }
  if (checksum64(file_ptr, 56u) != stored_hdr_csum) {
    throw LayerNotReadyError(fallback_id, "header checksum mismatch");
  }
  const uint8_t* stored_body = file_ptr + kLayerFileHeaderBytes;
  if (checksum64(stored_body, static_cast<size_t>(stored_body_size)) !=
      stored_body_csum) {
    throw LayerNotReadyError(fallback_id, "body checksum mismatch");
  }

  if ((flags & kLayerFlagZstdBody) != 0u) {
    layer->impl_->owned_body.resize(static_cast<size_t>(raw_body_size));
    const size_t rc = ZSTD_decompress(layer->impl_->owned_body.data(),
                                      static_cast<size_t>(raw_body_size),
                                      stored_body,
                                      static_cast<size_t>(stored_body_size));
    if (ZSTD_isError(rc) || rc != raw_body_size) {
      throw LayerNotReadyError(fallback_id, "zstd body decompression failed");
    }
    layer->impl_->body = layer->impl_->owned_body.data();
    layer->impl_->body_len = layer->impl_->owned_body.size();
    // Unmap the small compressed file now that we own the decompressed body.
    layer->impl_->mmap_file.reset();
  } else {
    if (stored_body_size != raw_body_size) {
      throw LayerNotReadyError(fallback_id, "uncompressed body size mismatch");
    }
    layer->impl_->body = stored_body;
    layer->impl_->body_len = static_cast<size_t>(raw_body_size);
  }

  const uint8_t* body = layer->impl_->body;
  const size_t body_len = layer->impl_->body_len;
  if (body_len < kLayerBodyHeaderBytes) {
    throw LayerNotReadyError(fallback_id, "body header truncated");
  }

  const uint32_t layer_id_len = read_le32(body + 0);
  const uint32_t parent_id_len = read_le32(body + 4);
  const uint32_t repo_len = read_le32(body + 8);
  const uint32_t label_len = read_le32(body + 12);
  const uint32_t commit_sha_len = read_le32(body + 16);
  const uint32_t num_changed = read_le32(body + 20);
  const uint32_t num_tombstones = read_le32(body + 24);
  const uint64_t changed_entries_off = read_le64(body + 32);
  const uint64_t changed_paths_blob_off = read_le64(body + 40);
  const uint64_t changed_paths_blob_len = read_le64(body + 48);
  const uint64_t tomb_entries_off = read_le64(body + 56);
  const uint64_t tomb_paths_blob_off = read_le64(body + 64);
  const uint64_t tomb_paths_blob_len = read_le64(body + 72);
  const uint64_t content_trigrams_off = read_le64(body + 80);
  const uint64_t content_trigrams_len = read_le64(body + 88);
  const uint64_t path_trigrams_off = read_le64(body + 96);
  const uint64_t path_trigrams_len = read_le64(body + 104);

  auto check_slice = [&](uint64_t off, uint64_t len, const char* what) {
    if (off > body_len || len > body_len - off) {
      throw LayerNotReadyError(fallback_id,
                               std::string(what) + " out of bounds");
    }
  };

  size_t str_off = kLayerBodyHeaderBytes;
  auto read_str = [&](uint32_t len, const char* what) {
    check_slice(str_off, len, what);
    std::string s(reinterpret_cast<const char*>(body + str_off), len);
    str_off += len;
    return s;
  };

  layer->layer_id_ = read_str(layer_id_len, "layer_id");
  layer->parent_layer_id_ = read_str(parent_id_len, "parent_layer_id");
  layer->repo_ = read_str(repo_len, "repo");
  layer->label_ = read_str(label_len, "label");
  layer->commit_sha_ = read_str(commit_sha_len, "commit_sha");
  layer->num_changed_ = num_changed;
  layer->num_tombstones_ = num_tombstones;

  if (!expected_layer_id.empty() && layer->layer_id_ != expected_layer_id) {
    throw LayerNotReadyError(fallback_id, "layer_id header mismatch");
  }

  check_slice(changed_entries_off,
              static_cast<uint64_t>(num_changed) * kChangedEntryBytes,
              "changed_entries");
  check_slice(changed_paths_blob_off, changed_paths_blob_len,
              "changed_paths_blob");
  check_slice(tomb_entries_off,
              static_cast<uint64_t>(num_tombstones) * kTombEntryBytes,
              "tomb_entries");
  check_slice(tomb_paths_blob_off, tomb_paths_blob_len, "tomb_paths_blob");
  check_slice(content_trigrams_off, content_trigrams_len, "content_trigrams");
  check_slice(path_trigrams_off, path_trigrams_len, "path_trigrams");

  layer->impl_->changed_entries = body + changed_entries_off;
  layer->impl_->changed_paths_blob =
      reinterpret_cast<const char*>(body + changed_paths_blob_off);
  layer->impl_->changed_paths_blob_len = changed_paths_blob_len;

  layer->impl_->tomb_entries = body + tomb_entries_off;
  layer->impl_->tomb_paths_blob =
      reinterpret_cast<const char*>(body + tomb_paths_blob_off);
  layer->impl_->tomb_paths_blob_len = tomb_paths_blob_len;

  // Validate changed_entries path slices and sorted order.
  for (uint32_t i = 0; i < num_changed; ++i) {
    const uint8_t* ep =
        layer->impl_->changed_entries + static_cast<size_t>(i) * kChangedEntryBytes;
    const uint32_t poff = read_le32(ep);
    const uint32_t plen = read_le32(ep + 4);
    if (poff > changed_paths_blob_len || plen > changed_paths_blob_len - poff) {
      throw LayerNotReadyError(fallback_id, "changed path slice out of bounds");
    }
    if (i > 0u && layer->changed_path(i) <= layer->changed_path(i - 1u)) {
      throw LayerNotReadyError(fallback_id, "changed paths not strictly sorted");
    }
  }
  for (uint32_t i = 0; i < num_tombstones; ++i) {
    const uint8_t* ep =
        layer->impl_->tomb_entries + static_cast<size_t>(i) * kTombEntryBytes;
    const uint32_t poff = read_le32(ep);
    const uint32_t plen = read_le32(ep + 4);
    if (poff > tomb_paths_blob_len || plen > tomb_paths_blob_len - poff) {
      throw LayerNotReadyError(fallback_id, "tombstone path slice out of bounds");
    }
    if (i > 0u && layer->tombstone_path(i) <= layer->tombstone_path(i - 1u)) {
      throw LayerNotReadyError(fallback_id, "tombstones not strictly sorted");
    }
  }

  std::string trig_err;
  if (!layer->impl_->content_trigrams.init_and_validate(
          body + content_trigrams_off, static_cast<size_t>(content_trigrams_len),
          num_changed, trig_err)) {
    throw LayerNotReadyError(fallback_id, "content trigrams: " + trig_err);
  }
  if (!layer->impl_->path_trigrams.init_and_validate(
          body + path_trigrams_off, static_cast<size_t>(path_trigrams_len),
          num_changed, trig_err)) {
    throw LayerNotReadyError(fallback_id, "path trigrams: " + trig_err);
  }

  return layer;
}

uint64_t Layer::mapped_bytes() const noexcept {
  return static_cast<uint64_t>(impl_->mmap_file.size() +
                               impl_->owned_body.size());
}

uint32_t Layer::content_trigram_count() const noexcept {
  return impl_->content_trigrams.num_trigrams;
}

uint32_t Layer::path_trigram_count() const noexcept {
  return impl_->path_trigrams.num_trigrams;
}

std::string_view Layer::changed_path(uint32_t local_doc_id) const noexcept {
  const uint8_t* ep =
      impl_->changed_entries + static_cast<size_t>(local_doc_id) * kChangedEntryBytes;
  const uint32_t poff = read_le32(ep);
  const uint32_t plen = read_le32(ep + 4);
  return std::string_view(impl_->changed_paths_blob + poff, plen);
}

uint32_t Layer::changed_mode(uint32_t local_doc_id) const noexcept {
  const uint8_t* ep =
      impl_->changed_entries + static_cast<size_t>(local_doc_id) * kChangedEntryBytes;
  return read_le32(ep + 8);
}

BlobId Layer::changed_blob_id(uint32_t local_doc_id) const noexcept {
  const uint8_t* ep =
      impl_->changed_entries + static_cast<size_t>(local_doc_id) * kChangedEntryBytes;
  return read_le32(ep + 12);
}

BlobSha Layer::changed_blob_sha(uint32_t local_doc_id) const noexcept {
  const uint8_t* ep =
      impl_->changed_entries + static_cast<size_t>(local_doc_id) * kChangedEntryBytes;
  BlobSha sha{};
  std::memcpy(sha.data(), ep + 16, 20);
  return sha;
}

LayerFileEntry Layer::changed_entry(uint32_t local_doc_id) const {
  LayerFileEntry e;
  const std::string_view p = changed_path(local_doc_id);
  e.path.assign(p.data(), p.size());
  e.mode = changed_mode(local_doc_id);
  e.blob_id = changed_blob_id(local_doc_id);
  e.blob_sha = changed_blob_sha(local_doc_id);
  return e;
}

std::optional<uint32_t> Layer::find_changed_path(
    std::string_view path) const noexcept {
  uint32_t lo = 0;
  uint32_t hi = num_changed_;
  while (lo < hi) {
    const uint32_t mid = lo + (hi - lo) / 2u;
    const std::string_view cur = changed_path(mid);
    if (cur < path) {
      lo = mid + 1u;
    } else if (cur > path) {
      hi = mid;
    } else {
      return mid;
    }
  }
  return std::nullopt;
}

std::string_view Layer::tombstone_path(uint32_t idx) const noexcept {
  const uint8_t* ep =
      impl_->tomb_entries + static_cast<size_t>(idx) * kTombEntryBytes;
  const uint32_t poff = read_le32(ep);
  const uint32_t plen = read_le32(ep + 4);
  return std::string_view(impl_->tomb_paths_blob + poff, plen);
}

bool Layer::has_tombstone(std::string_view path) const noexcept {
  uint32_t lo = 0;
  uint32_t hi = num_tombstones_;
  while (lo < hi) {
    const uint32_t mid = lo + (hi - lo) / 2u;
    const std::string_view cur = tombstone_path(mid);
    if (cur < path) {
      lo = mid + 1u;
    } else if (cur > path) {
      hi = mid;
    } else {
      return true;
    }
  }
  return false;
}

std::vector<uint32_t> Layer::query_content_trigrams_and(
    std::span<const uint32_t> trigrams,
    std::span<const uint64_t> hidden_bits) const {
  return impl_->content_trigrams.query_and(trigrams, hidden_bits);
}

std::vector<uint32_t> Layer::query_content_trigrams_or(
    std::span<const uint32_t> trigrams,
    std::span<const uint64_t> hidden_bits) const {
  return impl_->content_trigrams.query_or(trigrams, hidden_bits);
}

std::vector<uint32_t> Layer::query_path_trigrams_and(
    std::span<const uint32_t> trigrams,
    std::span<const uint64_t> hidden_bits) const {
  return impl_->path_trigrams.query_and(trigrams, hidden_bits);
}

// ============================================================================
// ResolvedStack
// ============================================================================

std::optional<LayerFileEntry> ResolvedStack::resolve_path(
    std::string_view path) const {
  for (size_t i = layers.size(); i > 0; --i) {
    const Layer& layer = *layers[i - 1u];
    if (auto doc = layer.find_changed_path(path); doc.has_value()) {
      return layer.changed_entry(*doc);
    }
    if (layer.has_tombstone(path)) {
      return std::nullopt;
    }
  }
  return std::nullopt;
}

size_t ResolvedStack::visible_file_count() const noexcept {
  size_t total = 0;
  for (size_t i = 0; i < layers.size(); ++i) {
    size_t hidden = 0;
    if (i < hidden_local_docs.size()) {
      for (const uint64_t w : hidden_local_docs[i]) {
        hidden += static_cast<size_t>(std::popcount(w));
      }
    }
    total += static_cast<size_t>(layers[i]->num_changed()) - hidden;
  }
  return total;
}

// ============================================================================
// LayerCatalog
// ============================================================================

std::unique_ptr<LayerCatalog> LayerCatalog::open(
    BlobStore& store,
    const std::filesystem::path& data_dir) {
  auto cat = std::unique_ptr<LayerCatalog>(new LayerCatalog(store, data_dir));
  cat->scan_layers();
  return cat;
}

std::unique_ptr<LayerCatalog> LayerCatalog::open_empty(
    BlobStore& store,
    const std::filesystem::path& data_dir) {
  auto cat = std::unique_ptr<LayerCatalog>(new LayerCatalog(store, data_dir));
  std::filesystem::create_directories(cat->layers_dir_);
  return cat;
}

LayerCatalog::LayerCatalog(BlobStore& store, std::filesystem::path data_dir)
    : store_(store),
      data_dir_(std::move(data_dir)),
      layers_dir_(data_dir_ / "layers"),
      active_snapshot_(std::make_shared<const Snapshot>()) {}

LayerCatalog::~LayerCatalog() = default;

std::shared_ptr<const LayerCatalog::Snapshot> LayerCatalog::load_snapshot()
    const noexcept {
  std::shared_lock<std::shared_mutex> lock(snap_mutex_);
  return active_snapshot_;
}

void LayerCatalog::publish_snapshot(std::shared_ptr<const Snapshot> snap) {
  std::unique_lock<std::shared_mutex> lock(snap_mutex_);
  active_snapshot_ = std::move(snap);
}

void LayerCatalog::scan_layers() {
  std::filesystem::create_directories(layers_dir_);

  auto next_snap = std::make_shared<Snapshot>();
  for (const auto& entry : std::filesystem::directory_iterator(layers_dir_)) {
    if (!entry.is_regular_file()) continue;
    const auto& p = entry.path();
    const std::string fname = p.filename().string();
    // Never load `.writing` or temporary files.
    if (!fname.ends_with(".layer")) continue;
    const std::string id = fname.substr(0, fname.size() - 6u);
    if (id.empty()) continue;

    // Also refuse if a `.writing` sibling exists for the same layer ID.
    if (std::filesystem::exists(layers_dir_ / (id + ".writing"))) {
      continue;
    }

    try {
      auto layer = Layer::load(p, id);
      next_snap->layers.emplace(layer->layer_id(), std::move(layer));
    } catch (const LayerNotReadyError&) {
      // Corrupt/truncated/incomplete `.layer` file: never load, fail closed.
    }
  }

  std::lock_guard<std::mutex> wlock(write_mutex_);
  publish_snapshot(std::move(next_snap));
}

std::shared_ptr<const Layer> LayerCatalog::load_layer(
    std::string_view layer_id,
    const std::filesystem::path& custom_path) {
  if (layer_id.empty() && custom_path.empty()) {
    throw std::invalid_argument("load_layer requires layer_id or path");
  }
  if (!layer_id.empty()) {
    validate_layer_id(layer_id);
  }

  std::filesystem::path target_path = custom_path;
  if (target_path.empty()) {
    const std::string id_str(layer_id);
    if (std::filesystem::exists(layers_dir_ / (id_str + ".writing"))) {
      throw LayerNotReadyError(id_str, "layer is currently writing");
    }
    target_path = layers_dir_ / (id_str + ".layer");
  }

  auto loaded = Layer::load(target_path, layer_id);
  {
    std::lock_guard<std::mutex> wlock(write_mutex_);
    auto prev = load_snapshot();
    auto next = std::make_shared<Snapshot>();
    if (prev) next->layers = prev->layers;
    next->layers[loaded->layer_id()] = loaded;
    publish_snapshot(std::move(next));
  }
  return loaded;
}

LayerBuildStats LayerCatalog::build_base_layer(
    const std::filesystem::path& git_dir,
    std::string_view repo,
    std::string_view label,
    std::string_view commit_ref,
    std::string_view layer_id,
    const LayerBuildOptions& opts) {
  const auto t_start = std::chrono::steady_clock::now();
  validate_layer_id(layer_id);
  if (repo.empty()) {
    throw std::invalid_argument("repo must not be empty");
  }
  if (has_layer(layer_id)) {
    throw std::runtime_error("layer already exists: " + std::string(layer_id));
  }

  LibGit2Runtime::ensure_initialized();
  const uint32_t num_threads =
      (opts.num_threads == 0u)
          ? std::max<uint32_t>(1u, std::thread::hardware_concurrency())
          : opts.num_threads;

  GitPtr<git_repository, git_repository_free> git_repo;
  int rc = git_repository_open_ext(git_repo.out(), git_dir.c_str(),
                                   GIT_REPOSITORY_OPEN_NO_SEARCH, nullptr);
  if (rc != 0) {
    throw std::runtime_error("Failed to open git repo " + git_dir.string() +
                             ": " + git_last_error_msg(rc));
  }

  std::string ref_str(commit_ref);
  GitPtr<git_object, git_object_free> rev_obj;
  rc = git_revparse_single(rev_obj.out(), git_repo.get(), ref_str.c_str());
  if (rc != 0) {
    throw std::runtime_error("Failed to resolve ref '" + ref_str +
                             "': " + git_last_error_msg(rc));
  }
  GitPtr<git_object, git_object_free> peeled;
  rc = git_object_peel(peeled.out(), rev_obj.get(), GIT_OBJECT_COMMIT);
  if (rc != 0) {
    throw std::runtime_error("Failed to peel ref '" + ref_str +
                             "' to commit: " + git_last_error_msg(rc));
  }
  const auto* commit = reinterpret_cast<const git_commit*>(peeled.get());
  const std::string commit_sha_hex = sha_to_hex(oid_to_sha(git_commit_id(commit)));

  GitPtr<git_tree, git_tree_free> tree;
  rc = git_commit_tree(tree.out(), commit);
  if (rc != 0) {
    throw std::runtime_error("git_commit_tree failed: " + git_last_error_msg(rc));
  }

  GitPtr<git_odb, git_odb_free> odb;
  rc = git_repository_odb(odb.out(), git_repo.get());
  if (rc != 0) {
    throw std::runtime_error("git_repository_odb failed: " +
                             git_last_error_msg(rc));
  }

  enum class BatchBlobStatus : uint8_t {
    PendingIngest,
    SkippedTooLarge,
    SkippedBinary,
  };

  struct WalkCtx {
    git_repository* repo = nullptr;
    git_odb* odb = nullptr;
    BlobStore* store = nullptr;
    uint64_t max_blob_bytes = kDefaultMaxBlobBytes;
    LayerBuildStats* stats = nullptr;
    std::vector<BuiltChangedDoc> docs;
    std::vector<BlobIngestItem> ingest_items;
    std::unordered_map<BlobSha, std::pair<BatchBlobStatus, size_t>, BlobShaHash>
        seen_new;
    std::string error;
  };

  LayerBuildStats stats;
  WalkCtx ctx;
  ctx.repo = git_repo.get();
  ctx.odb = odb.get();
  ctx.store = &store_;
  ctx.max_blob_bytes = opts.max_blob_bytes;
  ctx.stats = &stats;

  auto walk_cb = [](const char* root, const git_tree_entry* entry,
                    void* payload) -> int {
    auto* c = static_cast<WalkCtx*>(payload);
    const git_filemode_t mode = git_tree_entry_filemode(entry);
    if (mode == GIT_FILEMODE_TREE) return 0;
    if (mode == GIT_FILEMODE_COMMIT) {
      ++c->stats->skipped_submodules;
      return 0;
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

    if (auto existing = c->store->find_blob(sha); existing.has_value()) {
      const BlobMeta meta = c->store->blob_meta(*existing);
      if (meta.raw_size > c->max_blob_bytes) {
        ++c->stats->skipped_too_large;
        return 0;
      }
      BuiltChangedDoc doc;
      doc.path = std::move(full_path);
      doc.mode = static_cast<uint32_t>(mode);
      doc.blob_sha = sha;
      doc.blob_id = *existing;
      c->docs.push_back(std::move(doc));
      c->stats->raw_changed_bytes += meta.raw_size;
      ++c->stats->blobs_reused;
      if (is_symlink) ++c->stats->symlinks_indexed;
      return 0;
    }

    if (auto it = c->seen_new.find(sha); it != c->seen_new.end()) {
      if (it->second.first == BatchBlobStatus::SkippedTooLarge) {
        ++c->stats->skipped_too_large;
        return 0;
      }
      if (it->second.first == BatchBlobStatus::SkippedBinary) {
        ++c->stats->skipped_binary;
        return 0;
      }
      BuiltChangedDoc doc;
      doc.path = std::move(full_path);
      doc.mode = static_cast<uint32_t>(mode);
      doc.blob_sha = sha;
      doc.new_item_idx = it->second.second;
      c->stats->raw_changed_bytes +=
          c->ingest_items[it->second.second].content.size();
      c->docs.push_back(std::move(doc));
      ++c->stats->blobs_reused;
      if (is_symlink) ++c->stats->symlinks_indexed;
      return 0;
    }

    size_t raw_size = 0;
    git_object_t obj_type = GIT_OBJECT_ANY;
    int hrc = git_odb_read_header(&raw_size, &obj_type, c->odb, oid);
    if (hrc != 0) {
      c->error = "git_odb_read_header failed for " + full_path + ": " +
                 git_last_error_msg(hrc);
      return -1;
    }
    if (static_cast<uint64_t>(raw_size) > c->max_blob_bytes) {
      c->seen_new.emplace(
          sha, std::make_pair(BatchBlobStatus::SkippedTooLarge, size_t{0}));
      ++c->stats->skipped_too_large;
      return 0;
    }

    GitPtr<git_blob, git_blob_free> blob;
    int brc = git_blob_lookup(blob.out(), c->repo, oid);
    if (brc != 0) {
      c->error = "git_blob_lookup failed for " + full_path + ": " +
                 git_last_error_msg(brc);
      return -1;
    }
    const auto blob_len = static_cast<size_t>(git_blob_rawsize(blob.get()));
    if (static_cast<uint64_t>(blob_len) > c->max_blob_bytes) {
      c->seen_new.emplace(
          sha, std::make_pair(BatchBlobStatus::SkippedTooLarge, size_t{0}));
      ++c->stats->skipped_too_large;
      return 0;
    }
    const auto* raw_ptr =
        static_cast<const char*>(git_blob_rawcontent(blob.get()));
    const std::string_view content_view(
        (blob_len > 0 && raw_ptr != nullptr) ? raw_ptr : "", blob_len);

    if (!is_symlink && is_binary_blob(content_view)) {
      c->seen_new.emplace(
          sha, std::make_pair(BatchBlobStatus::SkippedBinary, size_t{0}));
      ++c->stats->skipped_binary;
      return 0;
    }

    const size_t idx = c->ingest_items.size();
    BlobIngestItem item;
    item.sha = sha;
    item.content.assign(content_view.data(), content_view.size());
    c->ingest_items.push_back(std::move(item));
    c->seen_new.emplace(sha,
                        std::make_pair(BatchBlobStatus::PendingIngest, idx));
    c->stats->raw_changed_bytes += blob_len;

    BuiltChangedDoc doc;
    doc.path = std::move(full_path);
    doc.mode = static_cast<uint32_t>(mode);
    doc.blob_sha = sha;
    doc.new_item_idx = idx;
    c->docs.push_back(std::move(doc));
    if (is_symlink) ++c->stats->symlinks_indexed;
    return 0;
  };

  rc = git_tree_walk(tree.get(), GIT_TREEWALK_PRE, walk_cb, &ctx);
  if (rc != 0) {
    if (!ctx.error.empty()) throw std::runtime_error(ctx.error);
    throw std::runtime_error("git_tree_walk failed: " + git_last_error_msg(rc));
  }

  // Ingest new blobs into BlobStore WITHOUT rewriting global trigrams.idx.
  BlobIngestOptions ingest_opts;
  ingest_opts.update_global_trigrams = false;
  ingest_opts.extract_symbols = true;
  const IngestResult ingest_res = store_.ingest_blobs(ctx.ingest_items, ingest_opts);
  stats.blobs_ingested = ingest_res.ingested_count;
  stats.blobs_reused += ingest_res.reused_count;

  for (auto& d : ctx.docs) {
    if (d.blob_id == kInvalidBlobId) {
      d.blob_id = ingest_res.ids[d.new_item_idx];
    }
  }

  std::sort(ctx.docs.begin(), ctx.docs.end(),
            [](const BuiltChangedDoc& a, const BuiltChangedDoc& b) {
              return a.path < b.path;
            });
  stats.changed_files = static_cast<uint32_t>(ctx.docs.size());

  // Build embedded content & path trigram indexes in parallel.
  std::vector<uint8_t> content_trigrams_buf;
  build_compact_trigram_index(
      stats.changed_files, num_threads,
      [&](uint32_t doc_id, std::string& scratch) -> std::string_view {
        const auto& d = ctx.docs[doc_id];
        if (d.new_item_idx != std::numeric_limits<size_t>::max()) {
          return ctx.ingest_items[d.new_item_idx].content;
        }
        if (!store_.read_blob(d.blob_id, scratch)) {
          scratch.clear();
        }
        return scratch;
      },
      content_trigrams_buf);

  // Release raw ingested content buffers before serializing the layer file.
  ctx.ingest_items.clear();
  ctx.ingest_items.shrink_to_fit();

  std::vector<uint8_t> path_trigrams_buf;
  build_compact_trigram_index(
      stats.changed_files, num_threads,
      [&](uint32_t doc_id, std::string&) -> std::string_view {
        return ctx.docs[doc_id].path;
      },
      path_trigrams_buf);

  const std::vector<std::string> empty_tombstones;
  stats.layer_file_bytes = write_layer_atomically(
      layers_dir_, layer_id, /*parent_layer_id=*/"", repo, label, commit_sha_hex,
      ctx.docs, empty_tombstones, content_trigrams_buf, path_trigrams_buf,
      opts.zstd_level);

  auto loaded = Layer::load(layers_dir_ / (std::string(layer_id) + ".layer"),
                            layer_id);
  {
    std::lock_guard<std::mutex> wlock(write_mutex_);
    auto prev = load_snapshot();
    auto next = std::make_shared<Snapshot>();
    if (prev) next->layers = prev->layers;
    next->layers[loaded->layer_id()] = std::move(loaded);
    publish_snapshot(std::move(next));
  }

  const auto t_end = std::chrono::steady_clock::now();
  stats.build_ms =
      std::chrono::duration<double, std::milli>(t_end - t_start).count();
  return stats;
}

LayerBuildStats LayerCatalog::build_delta_layer(
    const std::filesystem::path& git_dir,
    std::string_view parent_layer_id,
    std::string_view label,
    std::string_view commit_ref,
    std::string_view layer_id,
    const LayerBuildOptions& opts) {
  const auto t_start = std::chrono::steady_clock::now();
  validate_layer_id(layer_id);
  if (has_layer(layer_id)) {
    throw std::runtime_error("layer already exists: " + std::string(layer_id));
  }

  const auto parent = require_layer(parent_layer_id);
  const std::string& repo = parent->repo();

  LibGit2Runtime::ensure_initialized();
  const uint32_t num_threads =
      (opts.num_threads == 0u)
          ? std::max<uint32_t>(1u, std::thread::hardware_concurrency())
          : opts.num_threads;

  GitPtr<git_repository, git_repository_free> git_repo;
  int rc = git_repository_open_ext(git_repo.out(), git_dir.c_str(),
                                   GIT_REPOSITORY_OPEN_NO_SEARCH, nullptr);
  if (rc != 0) {
    throw std::runtime_error("Failed to open git repo " + git_dir.string() +
                             ": " + git_last_error_msg(rc));
  }

  // Resolve parent commit & tree via stored 40-hex commit_sha.
  git_oid parent_oid{};
  rc = git_oid_fromstr(&parent_oid, parent->commit_sha().c_str());
  if (rc != 0) {
    throw std::runtime_error("Invalid parent commit_sha '" +
                             parent->commit_sha() + "'");
  }
  GitPtr<git_commit, git_commit_free> parent_commit;
  rc = git_commit_lookup(parent_commit.out(), git_repo.get(), &parent_oid);
  if (rc != 0) {
    throw std::runtime_error("Failed to lookup parent commit '" +
                             parent->commit_sha() +
                             "': " + git_last_error_msg(rc));
  }
  GitPtr<git_tree, git_tree_free> parent_tree;
  rc = git_commit_tree(parent_tree.out(), parent_commit.get());
  if (rc != 0) {
    throw std::runtime_error("git_commit_tree(parent) failed: " +
                             git_last_error_msg(rc));
  }

  // Resolve target commit & tree.
  std::string ref_str(commit_ref);
  GitPtr<git_object, git_object_free> rev_obj;
  rc = git_revparse_single(rev_obj.out(), git_repo.get(), ref_str.c_str());
  if (rc != 0) {
    throw std::runtime_error("Failed to resolve ref '" + ref_str +
                             "': " + git_last_error_msg(rc));
  }
  GitPtr<git_object, git_object_free> peeled;
  rc = git_object_peel(peeled.out(), rev_obj.get(), GIT_OBJECT_COMMIT);
  if (rc != 0) {
    throw std::runtime_error("Failed to peel ref '" + ref_str +
                             "' to commit: " + git_last_error_msg(rc));
  }
  const auto* target_commit = reinterpret_cast<const git_commit*>(peeled.get());
  const std::string target_sha_hex =
      sha_to_hex(oid_to_sha(git_commit_id(target_commit)));

  GitPtr<git_tree, git_tree_free> target_tree;
  rc = git_commit_tree(target_tree.out(), target_commit);
  if (rc != 0) {
    throw std::runtime_error("git_commit_tree(target) failed: " +
                             git_last_error_msg(rc));
  }

  GitPtr<git_odb, git_odb_free> odb;
  rc = git_repository_odb(odb.out(), git_repo.get());
  if (rc != 0) {
    throw std::runtime_error("git_repository_odb failed: " +
                             git_last_error_msg(rc));
  }

  // O(changed) tree-to-tree diff + rename detection via libgit2.
  git_diff_options diff_opts = GIT_DIFF_OPTIONS_INIT;
  diff_opts.flags = GIT_DIFF_INCLUDE_TYPECHANGE;
  GitPtr<git_diff, git_diff_free> diff;
  rc = git_diff_tree_to_tree(diff.out(), git_repo.get(), parent_tree.get(),
                             target_tree.get(), &diff_opts);
  if (rc != 0) {
    throw std::runtime_error("git_diff_tree_to_tree failed: " +
                             git_last_error_msg(rc));
  }

  git_diff_find_options find_opts = GIT_DIFF_FIND_OPTIONS_INIT;
  find_opts.flags = GIT_DIFF_FIND_RENAMES;
  find_opts.rename_threshold = opts.rename_threshold;
  rc = git_diff_find_similar(diff.get(), &find_opts);
  if (rc != 0) {
    throw std::runtime_error("git_diff_find_similar failed: " +
                             git_last_error_msg(rc));
  }

  enum class BatchBlobStatus : uint8_t {
    PendingIngest,
    SkippedTooLarge,
    SkippedBinary,
  };

  LayerBuildStats stats;
  std::vector<BuiltChangedDoc> changed_docs;
  std::vector<std::string> tombstones;
  std::vector<BlobIngestItem> ingest_items;
  std::unordered_map<BlobSha, std::pair<BatchBlobStatus, size_t>, BlobShaHash>
      seen_new;

  const size_t num_deltas = git_diff_num_deltas(diff.get());
  changed_docs.reserve(num_deltas);
  tombstones.reserve(num_deltas);

  auto add_new_file = [&](const git_diff_file& nf) {
    const uint16_t mode = nf.mode;
    if (mode == GIT_FILEMODE_COMMIT) {
      ++stats.skipped_submodules;
      return;
    }
    const bool is_symlink = (mode == GIT_FILEMODE_LINK);
    if (!is_symlink && mode != GIT_FILEMODE_BLOB &&
        mode != GIT_FILEMODE_BLOB_EXECUTABLE) {
      return;
    }
    if (nf.path == nullptr) return;

    const BlobSha sha = oid_to_sha(&nf.id);
    std::string full_path(nf.path);

    if (auto existing = store_.find_blob(sha); existing.has_value()) {
      const BlobMeta meta = store_.blob_meta(*existing);
      if (meta.raw_size > opts.max_blob_bytes) {
        ++stats.skipped_too_large;
        return;
      }
      BuiltChangedDoc doc;
      doc.path = std::move(full_path);
      doc.mode = static_cast<uint32_t>(mode);
      doc.blob_sha = sha;
      doc.blob_id = *existing;
      changed_docs.push_back(std::move(doc));
      stats.raw_changed_bytes += meta.raw_size;
      ++stats.blobs_reused;
      if (is_symlink) ++stats.symlinks_indexed;
      return;
    }

    if (auto it = seen_new.find(sha); it != seen_new.end()) {
      if (it->second.first == BatchBlobStatus::SkippedTooLarge) {
        ++stats.skipped_too_large;
        return;
      }
      if (it->second.first == BatchBlobStatus::SkippedBinary) {
        ++stats.skipped_binary;
        return;
      }
      BuiltChangedDoc doc;
      doc.path = std::move(full_path);
      doc.mode = static_cast<uint32_t>(mode);
      doc.blob_sha = sha;
      doc.new_item_idx = it->second.second;
      stats.raw_changed_bytes += ingest_items[it->second.second].content.size();
      changed_docs.push_back(std::move(doc));
      ++stats.blobs_reused;
      if (is_symlink) ++stats.symlinks_indexed;
      return;
    }

    size_t raw_size = 0;
    git_object_t obj_type = GIT_OBJECT_ANY;
    int hrc = git_odb_read_header(&raw_size, &obj_type, odb.get(), &nf.id);
    if (hrc != 0) {
      throw std::runtime_error("git_odb_read_header failed for " + full_path +
                               ": " + git_last_error_msg(hrc));
    }
    if (static_cast<uint64_t>(raw_size) > opts.max_blob_bytes) {
      seen_new.emplace(
          sha, std::make_pair(BatchBlobStatus::SkippedTooLarge, size_t{0}));
      ++stats.skipped_too_large;
      return;
    }

    GitPtr<git_blob, git_blob_free> blob;
    int brc = git_blob_lookup(blob.out(), git_repo.get(), &nf.id);
    if (brc != 0) {
      throw std::runtime_error("git_blob_lookup failed for " + full_path +
                               ": " + git_last_error_msg(brc));
    }
    const auto blob_len = static_cast<size_t>(git_blob_rawsize(blob.get()));
    if (static_cast<uint64_t>(blob_len) > opts.max_blob_bytes) {
      seen_new.emplace(
          sha, std::make_pair(BatchBlobStatus::SkippedTooLarge, size_t{0}));
      ++stats.skipped_too_large;
      return;
    }
    const auto* raw_ptr =
        static_cast<const char*>(git_blob_rawcontent(blob.get()));
    const std::string_view content_view(
        (blob_len > 0 && raw_ptr != nullptr) ? raw_ptr : "", blob_len);

    if (!is_symlink && is_binary_blob(content_view)) {
      seen_new.emplace(sha,
                       std::make_pair(BatchBlobStatus::SkippedBinary, size_t{0}));
      ++stats.skipped_binary;
      return;
    }

    const size_t idx = ingest_items.size();
    BlobIngestItem item;
    item.sha = sha;
    item.content.assign(content_view.data(), content_view.size());
    ingest_items.push_back(std::move(item));
    seen_new.emplace(sha, std::make_pair(BatchBlobStatus::PendingIngest, idx));
    stats.raw_changed_bytes += blob_len;

    BuiltChangedDoc doc;
    doc.path = std::move(full_path);
    doc.mode = static_cast<uint32_t>(mode);
    doc.blob_sha = sha;
    doc.new_item_idx = idx;
    changed_docs.push_back(std::move(doc));
    if (is_symlink) ++stats.symlinks_indexed;
  };

  for (size_t i = 0; i < num_deltas; ++i) {
    const git_diff_delta* d = git_diff_get_delta(diff.get(), i);
    if (d == nullptr) continue;
    switch (d->status) {
      case GIT_DELTA_ADDED:
      case GIT_DELTA_COPIED:
        add_new_file(d->new_file);
        break;
      case GIT_DELTA_DELETED:
        if (d->old_file.path != nullptr) {
          tombstones.emplace_back(d->old_file.path);
        }
        break;
      case GIT_DELTA_MODIFIED:
      case GIT_DELTA_TYPECHANGE:
        if (d->old_file.path != nullptr) {
          tombstones.emplace_back(d->old_file.path);
        }
        add_new_file(d->new_file);
        break;
      case GIT_DELTA_RENAMED:
        ++stats.renamed_files;
        if (d->old_file.path != nullptr) {
          tombstones.emplace_back(d->old_file.path);
        }
        add_new_file(d->new_file);
        break;
      default:
        break;
    }
  }

  // O(changed) blob ingestion (no global trigram rewrite!).
  BlobIngestOptions ingest_opts;
  ingest_opts.update_global_trigrams = false;
  ingest_opts.extract_symbols = true;
  const IngestResult ingest_res = store_.ingest_blobs(ingest_items, ingest_opts);
  stats.blobs_ingested = ingest_res.ingested_count;
  stats.blobs_reused += ingest_res.reused_count;

  for (auto& d : changed_docs) {
    if (d.blob_id == kInvalidBlobId) {
      d.blob_id = ingest_res.ids[d.new_item_idx];
    }
  }

  std::sort(changed_docs.begin(), changed_docs.end(),
            [](const BuiltChangedDoc& a, const BuiltChangedDoc& b) {
              return a.path < b.path;
            });
  std::sort(tombstones.begin(), tombstones.end());
  tombstones.erase(std::unique(tombstones.begin(), tombstones.end()),
                   tombstones.end());

  stats.changed_files = static_cast<uint32_t>(changed_docs.size());
  stats.tombstones = static_cast<uint32_t>(tombstones.size());

  // Build compact per-layer content & path trigram indexes in O(changed).
  std::vector<uint8_t> content_trigrams_buf;
  build_compact_trigram_index(
      stats.changed_files, num_threads,
      [&](uint32_t doc_id, std::string& scratch) -> std::string_view {
        const auto& d = changed_docs[doc_id];
        if (d.new_item_idx != std::numeric_limits<size_t>::max()) {
          return ingest_items[d.new_item_idx].content;
        }
        if (!store_.read_blob(d.blob_id, scratch)) {
          scratch.clear();
        }
        return scratch;
      },
      content_trigrams_buf);

  ingest_items.clear();
  ingest_items.shrink_to_fit();

  std::vector<uint8_t> path_trigrams_buf;
  build_compact_trigram_index(
      stats.changed_files, num_threads,
      [&](uint32_t doc_id, std::string&) -> std::string_view {
        return changed_docs[doc_id].path;
      },
      path_trigrams_buf);

  stats.layer_file_bytes = write_layer_atomically(
      layers_dir_, layer_id, parent_layer_id, repo, label, target_sha_hex,
      changed_docs, tombstones, content_trigrams_buf, path_trigrams_buf,
      opts.zstd_level);

  auto loaded = Layer::load(layers_dir_ / (std::string(layer_id) + ".layer"),
                            layer_id);
  {
    std::lock_guard<std::mutex> wlock(write_mutex_);
    auto prev = load_snapshot();
    auto next = std::make_shared<Snapshot>();
    if (prev) next->layers = prev->layers;
    next->layers[loaded->layer_id()] = std::move(loaded);
    publish_snapshot(std::move(next));
  }

  const auto t_end = std::chrono::steady_clock::now();
  stats.build_ms =
      std::chrono::duration<double, std::milli>(t_end - t_start).count();
  return stats;
}

bool LayerCatalog::has_layer(std::string_view layer_id) const {
  auto snap = load_snapshot();
  return snap && snap->layers.find(std::string(layer_id)) != snap->layers.end();
}

std::shared_ptr<const Layer> LayerCatalog::get_layer(
    std::string_view layer_id) const {
  auto snap = load_snapshot();
  if (!snap) return nullptr;
  auto it = snap->layers.find(std::string(layer_id));
  if (it == snap->layers.end()) return nullptr;
  return it->second;
}

std::shared_ptr<const Layer> LayerCatalog::require_layer(
    std::string_view layer_id) const {
  const std::string key(layer_id);
  if (auto snap = load_snapshot()) {
    auto it = snap->layers.find(key);
    if (it != snap->layers.end()) {
      return it->second;
    }
  }
  const std::filesystem::path writing_path = layers_dir_ / (key + ".writing");
  if (std::filesystem::exists(writing_path)) {
    throw LayerNotReadyError(key, "layer is currently writing");
  }
  throw LayerNotReadyError(key, "layer not loaded or incomplete");
}

std::vector<std::shared_ptr<const Layer>> LayerCatalog::list_layers(
    std::string_view repo) const {
  auto snap = load_snapshot();
  std::vector<std::shared_ptr<const Layer>> out;
  if (!snap) return out;
  out.reserve(snap->layers.size());
  for (const auto& [id, layer] : snap->layers) {
    if (repo.empty() || layer->repo() == repo) {
      out.push_back(layer);
    }
  }
  std::sort(out.begin(), out.end(), [](const auto& a, const auto& b) {
    return a->layer_id() < b->layer_id();
  });
  return out;
}

ResolvedStack LayerCatalog::resolve_stack(
    std::string_view repo,
    std::span<const std::string> layer_ids) const {
  if (layer_ids.empty()) {
    throw std::invalid_argument("resolve_stack requires at least one layer_id");
  }

  ResolvedStack stack;
  stack.repo = std::string(repo);
  stack.layers.reserve(layer_ids.size());

  auto snap = load_snapshot();
  for (const std::string& id : layer_ids) {
    // Fail closed if a `.writing` artifact exists or layer is not loaded.
    auto it = snap ? snap->layers.find(id)
                   : std::unordered_map<std::string,
                                        std::shared_ptr<const Layer>>::const_iterator{};
    if (!snap || it == snap->layers.end()) {
      const std::filesystem::path writing_path =
          layers_dir_ / (id + ".writing");
      if (std::filesystem::exists(writing_path)) {
        throw LayerNotReadyError(id, "layer is currently writing");
      }
      throw LayerNotReadyError(id, "layer not loaded or incomplete");
    }
    const auto& layer = it->second;
    if (!repo.empty() && layer->repo() != repo) {
      throw std::invalid_argument("layer '" + id + "' belongs to repo '" +
                                  layer->repo() + "', expected '" +
                                  std::string(repo) + "'");
    }
    if (stack.repo.empty()) {
      stack.repo = layer->repo();
    }
    stack.layers.push_back(layer);
  }

  // Compute per-layer `hidden_local_docs` bitsets.
  // For each layer i < k, any path appearing in later layer j's tombstones OR
  // changed_paths hides layer i's entry for that path.
  const size_t k = stack.layers.size();
  stack.hidden_local_docs.resize(k);
  for (size_t i = 0; i + 1u < k; ++i) {
    const Layer& earlier = *stack.layers[i];
    if (earlier.num_changed() == 0u) continue;
    std::vector<uint64_t> bits;
    auto hide_doc = [&](uint32_t doc_id) {
      if (bits.empty()) {
        bits.resize(bitset_word_count(earlier.num_changed()), 0ULL);
      }
      bits[doc_id >> 6u] |= (1ULL << (doc_id & 63u));
    };

    for (size_t j = i + 1u; j < k; ++j) {
      const Layer& later = *stack.layers[j];
      const uint32_t nt = later.num_tombstones();
      for (uint32_t t = 0; t < nt; ++t) {
        if (auto doc = earlier.find_changed_path(later.tombstone_path(t));
            doc.has_value()) {
          hide_doc(*doc);
        }
      }
      const uint32_t nc = later.num_changed();
      for (uint32_t c = 0; c < nc; ++c) {
        if (auto doc = earlier.find_changed_path(later.changed_path(c));
            doc.has_value()) {
          hide_doc(*doc);
        }
      }
    }
    stack.hidden_local_docs[i] = std::move(bits);
  }

  return stack;
}

ResolvedStack LayerCatalog::resolve_stack_for_layer(
    std::string_view layer_id) const {
  std::vector<std::string> chain;
  std::string repo;
  std::unordered_set<std::string> visited;

  std::string cur(layer_id);
  auto snap = load_snapshot();
  while (!cur.empty()) {
    if (!visited.insert(cur).second) {
      throw std::runtime_error("cycle detected in layer parent chain at '" +
                               cur + "'");
    }
    if (!snap || snap->layers.find(cur) == snap->layers.end()) {
      const std::filesystem::path writing_path =
          layers_dir_ / (cur + ".writing");
      if (std::filesystem::exists(writing_path)) {
        throw LayerNotReadyError(cur, "layer is currently writing");
      }
      throw LayerNotReadyError(cur, "layer not loaded or incomplete");
    }
    const auto& layer = snap->layers.at(cur);
    if (repo.empty()) repo = layer->repo();
    chain.push_back(cur);
    cur = layer->parent_layer_id();
  }
  std::reverse(chain.begin(), chain.end());
  return resolve_stack(repo, chain);
}

std::vector<std::string> LayerCatalog::labels_for_path_blob(
    std::string_view repo,
    std::string_view path,
    const BlobSha& blob_sha) const {
  auto snap = load_snapshot();
  std::vector<std::shared_ptr<const Layer>> repo_layers;
  std::unordered_map<std::string, const Layer*> by_id;
  if (snap) {
    repo_layers.reserve(snap->layers.size());
    by_id.reserve(snap->layers.size());
    for (const auto& [id, layer] : snap->layers) {
      if (layer->repo() == repo) {
        repo_layers.push_back(layer);
        by_id.emplace(id, layer.get());
      }
    }
  }

  // Memoized top-down resolution of `path` -> optional<BlobSha> across all
  // layers in `repo`. Shared bases are queried ONCE regardless of how many
  // hundreds or thousands of labels/hotfixes descend from them.
  enum class MemoState : uint8_t { Unvisited, Visiting, Valid, MissingParent };
  struct MemoEntry {
    MemoState state = MemoState::Unvisited;
    std::optional<BlobSha> resolved_sha;
  };
  std::unordered_map<const Layer*, MemoEntry> memo;
  memo.reserve(repo_layers.size());

  auto resolve_for = [&](auto&& self, const Layer* layer) -> MemoEntry {
    auto& entry = memo[layer];
    if (entry.state == MemoState::Valid ||
        entry.state == MemoState::MissingParent) {
      return entry;
    }
    if (entry.state == MemoState::Visiting) {
      entry.state = MemoState::MissingParent;
      return entry;
    }
    entry.state = MemoState::Visiting;

    if (auto doc = layer->find_changed_path(path); doc.has_value()) {
      entry.resolved_sha = layer->changed_blob_sha(*doc);
      entry.state = MemoState::Valid;
      return entry;
    }
    if (layer->has_tombstone(path)) {
      entry.resolved_sha = std::nullopt;
      entry.state = MemoState::Valid;
      return entry;
    }
    if (layer->is_base()) {
      entry.resolved_sha = std::nullopt;
      entry.state = MemoState::Valid;
      return entry;
    }

    auto pit = by_id.find(layer->parent_layer_id());
    if (pit == by_id.end()) {
      entry.state = MemoState::MissingParent;
      entry.resolved_sha = std::nullopt;
      return entry;
    }
    const MemoEntry parent_res = self(self, pit->second);
    entry.state = parent_res.state;
    entry.resolved_sha = parent_res.resolved_sha;
    return entry;
  };

  std::vector<std::string> labels;
  for (const auto& layer : repo_layers) {
    const MemoEntry m = resolve_for(resolve_for, layer.get());
    if (m.state == MemoState::Valid && m.resolved_sha.has_value() &&
        *m.resolved_sha == blob_sha) {
      labels.push_back(layer->label());
    }
  }
  std::sort(labels.begin(), labels.end());
  labels.erase(std::unique(labels.begin(), labels.end()), labels.end());
  return labels;
}

std::vector<std::string> LayerCatalog::unload_layer(std::string_view layer_id,
                                                    bool cascade,
                                                    bool delete_files) {
  const std::string target(layer_id);
  std::lock_guard<std::mutex> wlock(write_mutex_);
  auto prev = load_snapshot();
  if (!prev || prev->layers.find(target) == prev->layers.end()) {
    throw LayerNotReadyError(target, "cannot unload: layer not found");
  }

  // Build parent -> children map to detect dependents & transitive descendants.
  std::unordered_map<std::string, std::vector<std::string>> children_of;
  for (const auto& [id, layer] : prev->layers) {
    if (!layer->parent_layer_id().empty()) {
      children_of[layer->parent_layer_id()].push_back(id);
    }
  }

  auto cit = children_of.find(target);
  if (cit != children_of.end() && !cit->second.empty() && !cascade) {
    std::vector<std::string> deps = cit->second;
    std::sort(deps.begin(), deps.end());
    throw LayerDependencyError(target, std::move(deps));
  }

  // BFS to collect target + all descendants (only target if no children).
  std::vector<std::string> to_remove;
  std::queue<std::string> q;
  std::unordered_set<std::string> seen;
  q.push(target);
  seen.insert(target);
  while (!q.empty()) {
    std::string cur = std::move(q.front());
    q.pop();
    to_remove.push_back(cur);
    auto it = children_of.find(cur);
    if (it != children_of.end()) {
      for (const std::string& ch : it->second) {
        if (seen.insert(ch).second) {
          q.push(ch);
        }
      }
    }
  }

  auto next = std::make_shared<Snapshot>();
  next->layers = prev->layers;
  for (const std::string& id : to_remove) {
    next->layers.erase(id);
  }
  publish_snapshot(std::move(next));

  if (delete_files) {
    for (const std::string& id : to_remove) {
      std::error_code ec;
      std::filesystem::remove(layers_dir_ / (id + ".layer"), ec);
      std::filesystem::remove(layers_dir_ / (id + ".writing"), ec);
    }
    fsync_directory(layers_dir_);
  }

  std::sort(to_remove.begin(), to_remove.end());
  return to_remove;
}

std::vector<std::string> LayerCatalog::remove_layer(std::string_view layer_id,
                                                    bool cascade) {
  return unload_layer(layer_id, cascade, /*delete_files=*/true);
}

size_t LayerCatalog::layer_count() const noexcept {
  auto snap = load_snapshot();
  return snap ? snap->layers.size() : 0u;
}

uint64_t LayerCatalog::total_disk_bytes() const {
  uint64_t total = 0;
  std::error_code ec;
  for (const auto& entry :
       std::filesystem::directory_iterator(layers_dir_, ec)) {
    if (entry.is_regular_file(ec)) {
      total += entry.file_size(ec);
    }
  }
  return total;
}

uint64_t LayerCatalog::total_mapped_bytes() const noexcept {
  uint64_t total = store_.mapped_bytes();
  auto snap = load_snapshot();
  if (snap) {
    for (const auto& [id, layer] : snap->layers) {
      total += layer->mapped_bytes();
    }
  }
  return total;
}

// ============================================================================
// Stack Search Primitives (Literal + RE2 Regex + `file:` / `-file:`)
// ============================================================================

namespace {

struct CompiledFileFilter {
  std::unique_ptr<re2::RE2> pos_re;
  std::unique_ptr<re2::RE2> neg_re;
  RegexTrigramPlan pos_plan;

  explicit CompiledFileFilter(std::string_view file_regex,
                              std::string_view neg_file_regex) {
    if (!file_regex.empty()) {
      re2::RE2::Options o;
      o.set_log_errors(false);
      pos_re = std::make_unique<re2::RE2>(
          re2::StringPiece(file_regex.data(), file_regex.size()), o);
      if (!pos_re->ok()) {
        throw std::invalid_argument("invalid file regex '" +
                                    std::string(file_regex) +
                                    "': " + pos_re->error());
      }
      pos_plan = build_regex_trigram_plan(file_regex);
    }
    if (!neg_file_regex.empty()) {
      re2::RE2::Options o;
      o.set_log_errors(false);
      neg_re = std::make_unique<re2::RE2>(
          re2::StringPiece(neg_file_regex.data(), neg_file_regex.size()), o);
      if (!neg_re->ok()) {
        throw std::invalid_argument("invalid negative file regex '" +
                                    std::string(neg_file_regex) +
                                    "': " + neg_re->error());
      }
    }
  }

  bool matches_path(std::string_view path) const noexcept {
    const re2::StringPiece sp(path.data(), path.size());
    if (pos_re && !re2::RE2::PartialMatch(sp, *pos_re)) return false;
    if (neg_re && re2::RE2::PartialMatch(sp, *neg_re)) return false;
    return true;
  }

  // Returns sorted local_doc_ids matching `pos_plan` via layer's path_trigrams,
  // or `std::nullopt` if path trigram pruning is unavailable.
  std::optional<std::vector<uint32_t>> prune_layer_paths(
      const Layer& layer,
      std::span<const uint64_t> hidden_bits) const {
    if (!pos_re || pos_plan.branches.empty()) return std::nullopt;
    if (pos_plan.branches.size() == 1u) {
      return layer.query_path_trigrams_and(pos_plan.branches[0].trigrams,
                                           hidden_bits);
    }
    std::vector<uint32_t> merged;
    for (const auto& br : pos_plan.branches) {
      auto sub = layer.query_path_trigrams_and(br.trigrams, hidden_bits);
      merged.insert(merged.end(), sub.begin(), sub.end());
    }
    std::sort(merged.begin(), merged.end());
    merged.erase(std::unique(merged.begin(), merged.end()), merged.end());
    return merged;
  }
};

struct CandidateRef {
  BlobId blob_id = kInvalidBlobId;
  uint32_t layer_idx = 0;
  uint32_t local_doc_id = 0;
};

template <typename ScanBlobFn>
std::vector<SearchHit> execute_candidates(
    const BlobStore& store,
    const ResolvedStack& stack,
    std::vector<CandidateRef>& cands,
    ScanBlobFn&& scan_blob) {
  if (cands.empty()) return {};

  // Group candidates by BlobId so shared blobs are decompressed & scanned ONCE.
  std::sort(cands.begin(), cands.end(),
            [](const CandidateRef& a, const CandidateRef& b) {
              return a.blob_id < b.blob_id;
            });

  struct Group {
    BlobId blob_id = kInvalidBlobId;
    size_t begin = 0;
    size_t end = 0;
  };
  std::vector<Group> groups;
  groups.reserve(cands.size());
  size_t i = 0;
  while (i < cands.size()) {
    const BlobId id = cands[i].blob_id;
    const size_t start = i;
    while (i < cands.size() && cands[i].blob_id == id) ++i;
    groups.push_back(Group{id, start, i});
  }

  const unsigned hc = std::thread::hardware_concurrency();
  const size_t num_threads =
      (groups.size() < 32u)
          ? 1u
          : std::min<size_t>((hc == 0u ? 4u : hc), groups.size() / 16u);

  std::vector<std::vector<SearchHit>> per_thread(num_threads);
  std::atomic<size_t> cursor{0};

  auto worker = [&](size_t tid) {
    auto& local_hits = per_thread[tid];
    std::string blob_buf;
    std::vector<LineMatch> line_matches;
    while (true) {
      const size_t idx = cursor.fetch_add(1, std::memory_order_relaxed);
      if (idx >= groups.size()) break;
      const Group& grp = groups[idx];
      if (!store.read_blob(grp.blob_id, blob_buf)) continue;

      scan_blob(blob_buf, line_matches);
      if (line_matches.empty()) continue;

      for (size_t k = grp.begin; k < grp.end; ++k) {
        const CandidateRef& cr = cands[k];
        const std::string_view p =
            stack.layers[cr.layer_idx]->changed_path(cr.local_doc_id);
        for (const LineMatch& lm : line_matches) {
          SearchHit hit;
          hit.path.assign(p.data(), p.size());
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
  for (const auto& v : per_thread) total_hits += v.size();
  std::vector<SearchHit> hits;
  hits.reserve(total_hits);
  for (auto& v : per_thread) {
    for (auto& h : v) hits.push_back(std::move(h));
  }

  std::sort(hits.begin(), hits.end(),
            [](const SearchHit& a, const SearchHit& b) {
              if (a.path != b.path) return a.path < b.path;
              return a.line_number < b.line_number;
            });
  return hits;
}

}  // namespace

std::vector<SearchHit> search_stack_literal(
    const BlobStore& store,
    const ResolvedStack& stack,
    std::string_view query,
    bool case_sensitive,
    std::string_view file_regex,
    std::string_view neg_file_regex) {
  if (stack.layers.empty()) return {};
  if (query.find('\n') != std::string_view::npos) return {};

  CompiledFileFilter file_filter(file_regex, neg_file_regex);

  std::vector<uint32_t> query_trigs;
  const bool use_content_trigs = (query.size() >= 3u);
  if (use_content_trigs) {
    extract_unique_trigrams(query, query_trigs);
  }

  std::vector<CandidateRef> cands;
  for (size_t li = 0; li < stack.layers.size(); ++li) {
    const Layer& layer = *stack.layers[li];
    if (layer.num_changed() == 0u) continue;
    const std::span<const uint64_t> hidden =
        (li < stack.hidden_local_docs.size())
            ? std::span<const uint64_t>(stack.hidden_local_docs[li])
            : std::span<const uint64_t>{};

    std::vector<uint32_t> doc_ids;
    auto path_cands = file_filter.prune_layer_paths(layer, hidden);

    if (use_content_trigs) {
      doc_ids = layer.query_content_trigrams_and(query_trigs, hidden);
      if (path_cands.has_value()) {
        std::vector<uint32_t> inter;
        inter.reserve(std::min(doc_ids.size(), path_cands->size()));
        std::set_intersection(doc_ids.begin(), doc_ids.end(),
                              path_cands->begin(), path_cands->end(),
                              std::back_inserter(inter));
        doc_ids.swap(inter);
      }
    } else if (path_cands.has_value()) {
      doc_ids = std::move(*path_cands);
    } else {
      doc_ids.reserve(layer.num_changed());
      for (uint32_t d = 0; d < layer.num_changed(); ++d) {
        if (!is_hidden_doc(hidden, d)) doc_ids.push_back(d);
      }
    }

    for (const uint32_t d : doc_ids) {
      if (!file_filter.matches_path(layer.changed_path(d))) continue;
      cands.push_back(CandidateRef{layer.changed_blob_id(d),
                                   static_cast<uint32_t>(li), d});
    }
  }

  const std::string query_lower =
      case_sensitive ? std::string{} : to_ascii_lower_str(query);

  return execute_candidates(
      store, stack, cands,
      [&](std::string_view content, std::vector<LineMatch>& out) {
        scan_blob_lines_literal(content, query, query_lower, case_sensitive,
                                out);
      });
}

std::vector<SearchHit> search_stack_regex(
    const BlobStore& store,
    const ResolvedStack& stack,
    std::string_view re2_pattern,
    std::string_view file_regex,
    std::string_view neg_file_regex,
    bool case_sensitive) {
  if (stack.layers.empty()) return {};

  re2::RE2::Options re_opts;
  re_opts.set_log_errors(false);
  re_opts.set_case_sensitive(case_sensitive);
  re2::RE2 re(re2::StringPiece(re2_pattern.data(), re2_pattern.size()), re_opts);
  if (!re.ok()) {
    throw std::invalid_argument("invalid RE2 regex '" +
                                std::string(re2_pattern) + "': " + re.error());
  }

  CompiledFileFilter file_filter(file_regex, neg_file_regex);
  const RegexTrigramPlan plan = build_regex_trigram_plan(re2_pattern);

  // Single-branch longest literal anchor accelerates line-by-line RE2 matching
  // with 100% soundness.
  std::string anchor;
  std::string anchor_lower;
  bool anchor_cs = case_sensitive && !plan.has_inline_flags;
  if (plan.branches.size() == 1u &&
      plan.branches[0].longest_literal.size() >= 3u) {
    anchor = plan.branches[0].longest_literal;
    if (!anchor_cs) {
      anchor_lower = to_ascii_lower_str(anchor);
    }
  }

  std::vector<CandidateRef> cands;
  for (size_t li = 0; li < stack.layers.size(); ++li) {
    const Layer& layer = *stack.layers[li];
    if (layer.num_changed() == 0u) continue;
    const std::span<const uint64_t> hidden =
        (li < stack.hidden_local_docs.size())
            ? std::span<const uint64_t>(stack.hidden_local_docs[li])
            : std::span<const uint64_t>{};

    auto path_cands = file_filter.prune_layer_paths(layer, hidden);
    std::vector<uint32_t> doc_ids;

    if (!plan.branches.empty()) {
      if (plan.branches.size() == 1u) {
        doc_ids = layer.query_content_trigrams_and(plan.branches[0].trigrams,
                                                   hidden);
      } else {
        for (const auto& br : plan.branches) {
          auto sub = layer.query_content_trigrams_and(br.trigrams, hidden);
          doc_ids.insert(doc_ids.end(), sub.begin(), sub.end());
        }
        std::sort(doc_ids.begin(), doc_ids.end());
        doc_ids.erase(std::unique(doc_ids.begin(), doc_ids.end()),
                      doc_ids.end());
      }
      if (path_cands.has_value()) {
        std::vector<uint32_t> inter;
        inter.reserve(std::min(doc_ids.size(), path_cands->size()));
        std::set_intersection(doc_ids.begin(), doc_ids.end(),
                              path_cands->begin(), path_cands->end(),
                              std::back_inserter(inter));
        doc_ids.swap(inter);
      }
    } else if (path_cands.has_value()) {
      doc_ids = std::move(*path_cands);
    } else {
      doc_ids.reserve(layer.num_changed());
      for (uint32_t d = 0; d < layer.num_changed(); ++d) {
        if (!is_hidden_doc(hidden, d)) doc_ids.push_back(d);
      }
    }

    for (const uint32_t d : doc_ids) {
      if (!file_filter.matches_path(layer.changed_path(d))) continue;
      cands.push_back(CandidateRef{layer.changed_blob_id(d),
                                   static_cast<uint32_t>(li), d});
    }
  }

  return execute_candidates(
      store, stack, cands,
      [&](std::string_view content, std::vector<LineMatch>& out) {
        scan_blob_lines_regex(content, re, anchor, anchor_lower, anchor_cs,
                              out);
      });
}

}  // namespace splm::server
