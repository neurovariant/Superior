#if defined(__linux__) && !defined(_DEFAULT_SOURCE)
#define _DEFAULT_SOURCE 1
#endif

#include "grep_index.hpp"
#include "splm/fast/path_filter.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <dirent.h>
#include <fcntl.h>
#include <iterator>
#include <limits>
#include <memory>
#include <stdexcept>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/uio.h>
#if defined(__APPLE__)
#include <sys/attr.h>
#include <sys/vnode.h>
#endif
#include <thread>
#include <unistd.h>
#include <unordered_set>

namespace splm::fast::detail {
namespace {

using Clock = std::chrono::steady_clock;

constexpr std::array<uint8_t, 256> make_lower_table() noexcept {
  std::array<uint8_t, 256> t{};
  for (int i = 0; i < 256; ++i) {
    t[static_cast<size_t>(i)] =
        (i >= 'A' && i <= 'Z') ? static_cast<uint8_t>(i | 0x20) : static_cast<uint8_t>(i);
  }
  return t;
}

constexpr auto kLower = make_lower_table();

inline uint32_t pack_trigram_lower(uint8_t a, uint8_t b, uint8_t c) noexcept {
  return (static_cast<uint32_t>(kLower[a]) << 16) |
         (static_cast<uint32_t>(kLower[b]) << 8) |
         static_cast<uint32_t>(kLower[c]);
}

inline uint32_t permute_trigram(uint32_t trig) noexcept {
  const uint32_t lo = trig & 0xffffu;
  const uint32_t bucket = ((trig >> 16) ^ ((lo * 2654435761u) >> 24)) & 0xffu;
  return (bucket << 16) | lo;
}

inline uint32_t unpermute_trigram(uint32_t key) noexcept {
  const uint32_t lo = key & 0xffffu;
  const uint32_t bucket = (key >> 16) & 0xffu;
  const uint32_t hi = (bucket ^ ((lo * 2654435761u) >> 24)) & 0xffu;
  return (hi << 16) | lo;
}

inline uint64_t align8(uint64_t v) noexcept { return (v + 7ULL) & ~7ULL; }

inline bool is_binary_prefix(const uint8_t* buf, size_t len) noexcept {
  return std::memchr(buf, 0, std::min<size_t>(len, 65536)) != nullptr;
}

inline void require(bool ok, const char* msg = "Corrupt grep index") {
  if (!ok) throw std::runtime_error(msg);
}

// ============================================================================
// Legacy V1 Header (SPLMIDX1 / SPLMSNP1)
// ============================================================================
struct alignas(8) HeaderV1 {
  char magic[8];
  uint32_t num_files;
  uint32_t num_trigrams;
  uint64_t paths_off;
  uint64_t paths_bytes;
  uint64_t path_offs_off;
  uint64_t trig_keys_off;
  uint64_t post_offs_off;
  uint64_t postings_off;
  uint64_t total_postings;
};

// ============================================================================
// SPLMIDX2 Binary Format Structures (Little-Endian, 8-byte aligned sections)
// ============================================================================
struct alignas(8) HeaderV2 {
  char magic[8];               // "SPLMIDX2"
  uint32_t flags;              // kIndexFlagSnapshot | kIndexFlagLz4Snapshot | kIndexFlagLineAccel
  uint32_t header_bytes;       // sizeof(HeaderV2) == 112
  uint32_t num_files;
  uint32_t num_trigrams;
  uint64_t total_postings;
  uint64_t paths_off;
  uint64_t paths_bytes;
  uint64_t path_offs_off;      // uint32_t[num_files + 1]
  uint64_t dict_off;           // DictionaryEntry[num_trigrams + 1]
  uint64_t postings_off;
  uint64_t postings_bytes;
  uint64_t snapshot_offs_off;  // uint64_t[num_files + 1] if snapshot
  uint64_t raw_sizes_off;      // uint32_t[num_files] if LZ4 snapshot
  uint64_t line_accel_off;     // LineAccelHeader if line_accel
  uint64_t file_bytes;
};
static_assert(sizeof(HeaderV2) == 112);

struct alignas(8) DictionaryEntry {
  uint32_t key_codec;  // (permuted_key << 8) | codec (0=delta-varint, 1=bitmap)
  uint32_t df;
  uint64_t offset;     // byte offset within postings payload
};
static_assert(sizeof(DictionaryEntry) == 16);

struct alignas(8) LineAccelHeader {
  uint32_t num_trigrams;
  uint32_t restart_stride;     // 128
  uint32_t total_lines;
  uint32_t total_restarts;
  uint64_t doc_first_line_off; // uint32_t[num_files + 1]
  uint64_t line_starts_off;    // uint32_t[total_lines + num_files]
  uint64_t entries_off;        // LineAccelEntry[num_trigrams] (sorted by raw_trigram)
  uint64_t restarts_off;       // LineRestart[total_restarts]
  uint64_t postings_off;
  uint64_t postings_bytes;
};
static_assert(sizeof(LineAccelHeader) == 64);

struct alignas(8) LineAccelEntry {
  uint32_t raw_trigram;        // unpermuted 24-bit folded trigram
  uint32_t count;              // total matching lines
  uint32_t restart_begin;      // index into restarts table
  uint32_t restart_count;      // number of restart entries
  uint64_t payload_off;        // byte offset within line postings payload
  uint64_t payload_end;        // byte end offset within line postings payload
};
static_assert(sizeof(LineAccelEntry) == 32);

struct alignas(8) LineRestart {
  uint32_t line_id;            // first global line_id of this block
  uint32_t byte_off;           // byte offset relative to entry.payload_off
};
static_assert(sizeof(LineRestart) == 8);

// ============================================================================
// Unsigned LEB128 Varint Helpers
// ============================================================================
inline void append_uvarint(std::vector<uint8_t>& out, uint32_t v) {
  while (v >= 0x80u) {
    out.push_back(static_cast<uint8_t>((v & 0x7fu) | 0x80u));
    v >>= 7;
  }
  out.push_back(static_cast<uint8_t>(v));
}

inline bool read_uvarint(const uint8_t*& p, const uint8_t* end, uint32_t& out) noexcept {
  uint32_t val = 0;
  unsigned shift = 0;
  while (p < end) {
    const uint8_t byte = *p++;
    if (shift == 28 && (byte & 0xf0u) != 0) return false;  // uint32 overflow
    val |= static_cast<uint32_t>(byte & 0x7fu) << shift;
    if ((byte & 0x80u) == 0) {
      out = val;
      return true;
    }
    shift += 7;
    if (shift > 28) return false;
  }
  return false;
}

// ============================================================================
// Pure C++23 Zero-Dependency Standard LZ4 Block Codec
// ============================================================================
inline uint64_t load_u64_le(const uint8_t* p) noexcept {
  uint64_t v = 0;
  std::memcpy(&v, p, 8);
  return v;
}

inline uint32_t load_u32_le(const uint8_t* p) noexcept {
  uint32_t v = 0;
  std::memcpy(&v, p, 4);
  return v;
}

inline uint16_t load_u16_le(const uint8_t* p) noexcept {
  uint16_t v = 0;
  std::memcpy(&v, p, 2);
  return v;
}

inline void store_u16_le(uint8_t* p, uint16_t v) noexcept { std::memcpy(p, &v, 2); }

// Fast zero-dependency 64-bit streaming integrity checksum (XXH64-style 4-lane mixer).
class StreamChecksum64 {
 public:
  static constexpr uint64_t kPrime1 = 0x9E3779B185EBCA87ULL;
  static constexpr uint64_t kPrime2 = 0xC2B2AE3D27D4EB4FULL;
  static constexpr uint64_t kPrime3 = 0x165667B19E3779F9ULL;
  static constexpr uint64_t kPrime4 = 0x85EBCA77C2B2AE63ULL;
  static constexpr uint64_t kPrime5 = 0x27D4EB2F165667C5ULL;
  static constexpr uint64_t kSeed = 0x53504C4D49445832ULL;  // "SPLMIDX2"

  StreamChecksum64() noexcept
      : v1_(kSeed + kPrime1 + kPrime2),
        v2_(kSeed + kPrime2),
        v3_(kSeed),
        v4_(kSeed - kPrime1) {}

  void update(const uint8_t* p, size_t len) noexcept {
    if (len == 0) return;
    total_len_ += len;
    if (buf_len_ + len < 32) {
      std::memcpy(buf_ + buf_len_, p, len);
      buf_len_ += len;
      return;
    }
    if (buf_len_ > 0) {
      const size_t fill = 32 - buf_len_;
      std::memcpy(buf_ + buf_len_, p, fill);
      process_stripe(buf_);
      p += fill;
      len -= fill;
      buf_len_ = 0;
    }
    while (len >= 32) {
      process_stripe(p);
      p += 32;
      len -= 32;
    }
    if (len > 0) {
      std::memcpy(buf_, p, len);
      buf_len_ = len;
    }
  }

  uint64_t finalize() const noexcept {
    uint64_t h = 0;
    if (total_len_ >= 32) {
      h = std::rotl(v1_, 1) + std::rotl(v2_, 7) + std::rotl(v3_, 12) + std::rotl(v4_, 18);
      h = merge_round(h, v1_);
      h = merge_round(h, v2_);
      h = merge_round(h, v3_);
      h = merge_round(h, v4_);
    } else {
      h = kSeed + kPrime5;
    }
    h += total_len_;

    size_t i = 0;
    while (i + 8 <= buf_len_) {
      const uint64_t k1 = round(0, load_u64_le(buf_ + i));
      h ^= k1;
      h = std::rotl(h, 27) * kPrime1 + kPrime4;
      i += 8;
    }
    if (i + 4 <= buf_len_) {
      h ^= static_cast<uint64_t>(load_u32_le(buf_ + i)) * kPrime1;
      h = std::rotl(h, 23) * kPrime2 + kPrime3;
      i += 4;
    }
    while (i < buf_len_) {
      h ^= static_cast<uint64_t>(buf_[i]) * kPrime5;
      h = std::rotl(h, 11) * kPrime1;
      ++i;
    }
    h ^= h >> 33;
    h *= kPrime2;
    h ^= h >> 29;
    h *= kPrime3;
    h ^= h >> 32;
    return h;
  }

 private:
  static inline uint64_t round(uint64_t acc, uint64_t input) noexcept {
    acc += input * kPrime2;
    acc = std::rotl(acc, 31);
    acc *= kPrime1;
    return acc;
  }

  static inline uint64_t merge_round(uint64_t acc, uint64_t val) noexcept {
    val = round(0, val);
    acc ^= val;
    acc = acc * kPrime1 + kPrime4;
    return acc;
  }

  inline void process_stripe(const uint8_t* p) noexcept {
    v1_ = round(v1_, load_u64_le(p + 0));
    v2_ = round(v2_, load_u64_le(p + 8));
    v3_ = round(v3_, load_u64_le(p + 16));
    v4_ = round(v4_, load_u64_le(p + 24));
  }

  uint64_t v1_ = 0;
  uint64_t v2_ = 0;
  uint64_t v3_ = 0;
  uint64_t v4_ = 0;
  uint64_t total_len_ = 0;
  uint8_t buf_[32]{};
  size_t buf_len_ = 0;
};

struct DirId {
  dev_t dev;
  ino_t ino;
  bool operator==(const DirId&) const noexcept = default;
};

struct DirIdHash {
  size_t operator()(const DirId& id) const noexcept {
    const uint64_t a = static_cast<uint64_t>(id.dev);
    const uint64_t b = static_cast<uint64_t>(id.ino);
    return static_cast<size_t>((a * 0x9E3779B185EBCA87ULL) ^
                               (b + 0x9E3779B97F4A7C15ULL + (a << 6) + (a >> 2)));
  }
};

// Compresses src[0..src_len) into dst using standard LZ4 block format.
// Returns true if compressed output is strictly smaller than src_len.
bool lz4_compress_block(const uint8_t* src, size_t src_len, std::vector<uint8_t>& dst) {
  dst.clear();
  if (src_len < 16) return false;
  dst.resize(src_len);  // if we ever approach src_len, abort and store raw!

  constexpr unsigned kHashLog = 14;
  constexpr size_t kHashSize = 1u << kHashLog;
  constexpr size_t kMinMatch = 4;
  constexpr size_t kLastLiterals = 5;
  constexpr size_t kMfLimit = 12;

  std::array<uint32_t, kHashSize> hash_table{};
  auto hash4 = [](uint32_t v) noexcept -> uint32_t {
    return (v * 2654435761u) >> (32u - kHashLog);
  };

  uint8_t* op = dst.data();
  uint8_t* const oend = dst.data() + src_len;
  const uint8_t* ip = src;
  const uint8_t* anchor = src;
  const uint8_t* const iend = src + src_len;
  const uint8_t* const mflimit = iend - kMfLimit;
  const uint8_t* const matchlimit = iend - kLastLiterals;

  if (src_len >= kMfLimit + 1) {
    hash_table[hash4(load_u32_le(ip))] = 0;
    ++ip;
    while (ip < mflimit) {
      const uint8_t* match = nullptr;
      uint32_t step = 1;
      uint32_t search_miss = 1u << 6;
      while (true) {
        const uint32_t cur_pos = static_cast<uint32_t>(ip - src);
        const uint32_t v = load_u32_le(ip);
        const uint32_t h = hash4(v);
        const uint32_t ref_pos = hash_table[h];
        hash_table[h] = cur_pos;
        if (cur_pos > ref_pos && (cur_pos - ref_pos) <= 65535u && load_u32_le(src + ref_pos) == v) {
          match = src + ref_pos;
          break;
        }
        const uint8_t* next_ip = ip + step;
        step = (search_miss++ >> 6);
        if (next_ip >= mflimit) {
          ip = mflimit;
          break;
        }
        ip = next_ip;
      }
      if (!match) break;

      // Extend match backward within current literal run
      while (ip > anchor && match > src && ip[-1] == match[-1]) {
        --ip;
        --match;
      }

      const size_t lit_len = static_cast<size_t>(ip - anchor);
      // Reserve worst-case space: 1 token + lit length bytes + lit_len + 2 offset + match length bytes
      if (op + 1 + lit_len + (lit_len / 255) + 8 >= oend) return false;

      uint8_t* const token = op++;
      if (lit_len >= 15) {
        *token = 0xf0u;
        size_t rem = lit_len - 15;
        while (rem >= 255) {
          *op++ = 255;
          rem -= 255;
        }
        *op++ = static_cast<uint8_t>(rem);
      } else {
        *token = static_cast<uint8_t>(lit_len << 4);
      }
      if (lit_len) {
        std::memcpy(op, anchor, lit_len);
        op += lit_len;
      }

      store_u16_le(op, static_cast<uint16_t>(ip - match));
      op += 2;

      ip += kMinMatch;
      match += kMinMatch;
      const uint8_t* const match_start = ip;
      while (ip + 8 <= matchlimit && std::memcmp(ip, match, 8) == 0) {
        ip += 8;
        match += 8;
      }
      while (ip < matchlimit && *ip == *match) {
        ++ip;
        ++match;
      }
      const size_t match_ext = static_cast<size_t>(ip - match_start);
      if (match_ext >= 15) {
        *token |= 0x0fu;
        size_t rem = match_ext - 15;
        if (op + (rem / 255) + 2 >= oend) return false;
        while (rem >= 255) {
          *op++ = 255;
          rem -= 255;
        }
        *op++ = static_cast<uint8_t>(rem);
      } else {
        *token |= static_cast<uint8_t>(match_ext);
      }

      anchor = ip;
      if (ip < mflimit) {
        hash_table[hash4(load_u32_le(ip - 2))] = static_cast<uint32_t>((ip - 2) - src);
      }
    }
  }

  // Last literals
  const size_t last_lit = static_cast<size_t>(iend - anchor);
  if (op + 1 + last_lit + (last_lit / 255) + 1 >= oend) return false;
  if (last_lit >= 15) {
    *op++ = 0xf0u;
    size_t rem = last_lit - 15;
    while (rem >= 255) {
      *op++ = 255;
      rem -= 255;
    }
    *op++ = static_cast<uint8_t>(rem);
  } else {
    *op++ = static_cast<uint8_t>(last_lit << 4);
  }
  if (last_lit) {
    std::memcpy(op, anchor, last_lit);
    op += last_lit;
  }

  const size_t out_len = static_cast<size_t>(op - dst.data());
  if (out_len >= src_len) return false;
  dst.resize(out_len);
  return true;
}

void lz4_decompress_block(const uint8_t* src, size_t src_len,
                          uint8_t* dst, size_t dst_len) {
  const uint8_t* ip = src;
  const uint8_t* const iend = src + src_len;
  uint8_t* op = dst;
  uint8_t* const oend = dst + dst_len;

  while (ip < iend) {
    const uint8_t token = *ip++;
    size_t lit_len = token >> 4;
    if (lit_len == 15) {
      for (;;) {
        require(ip < iend, "Corrupt LZ4 stream: truncated literal length");
        const uint8_t s = *ip++;
        require(lit_len <= std::numeric_limits<size_t>::max() - s, "Corrupt LZ4 literal length");
        lit_len += s;
        if (s != 255) break;
      }
    }
    require(lit_len <= static_cast<size_t>(iend - ip), "Corrupt LZ4 stream: truncated literals");
    require(lit_len <= static_cast<size_t>(oend - op), "Corrupt LZ4 stream: literal overflow");
    if (lit_len) {
      std::memcpy(op, ip, lit_len);
      ip += lit_len;
      op += lit_len;
    }
    if (ip == iend) break;  // End of block after final literals

    require(static_cast<size_t>(iend - ip) >= 2, "Corrupt LZ4 stream: truncated offset");
    const uint16_t offset = load_u16_le(ip);
    ip += 2;
    require(offset > 0 && offset <= static_cast<size_t>(op - dst), "Corrupt LZ4 stream: bad offset");

    size_t match_len = (token & 0x0fu) + 4;
    if ((token & 0x0fu) == 15) {
      for (;;) {
        require(ip < iend, "Corrupt LZ4 stream: truncated match length");
        const uint8_t s = *ip++;
        require(match_len <= std::numeric_limits<size_t>::max() - s, "Corrupt LZ4 match length");
        match_len += s;
        if (s != 255) break;
      }
    }
    require(match_len <= static_cast<size_t>(oend - op), "Corrupt LZ4 stream: match overflow");

    const uint8_t* match = op - offset;
    if (offset >= match_len) {
      std::memcpy(op, match, match_len);
      op += match_len;
    } else if (offset >= 8) {
      size_t rem = match_len;
      while (rem >= 8) {
        std::memcpy(op, match, 8);
        op += 8;
        match += 8;
        rem -= 8;
      }
      while (rem--) *op++ = *match++;
    } else {
      for (size_t i = 0; i < match_len; ++i) op[i] = match[i];
      op += match_len;
    }
  }
  require(op == oend, "Corrupt LZ4 stream: decompressed size mismatch");
}

// ============================================================================
// Batched writev writer for zero-copy index publication
// ============================================================================
class VectoredWriter {
 public:
  explicit VectoredWriter(int fd) : fd_(fd) {}

  void add(const void* data, size_t len, bool hash = true) {
    if (len == 0) return;
    constexpr size_t kMaxChunk = 1ULL << 30;
    const auto* p = static_cast<const uint8_t*>(data);
    if (hash) hasher_.update(p, len);
    while (len > 0) {
      const size_t n = std::min(len, kMaxChunk);
      iovs_.push_back({const_cast<uint8_t*>(p), n});
      p += n;
      len -= n;
      if (iovs_.size() >= kBatchLimit) flush();
    }
  }

  void pad_to_8(uint64_t current_bytes) {
    static constexpr uint8_t kZeros[8]{};
    const uint64_t pad = align8(current_bytes) - current_bytes;
    if (pad) add(kZeros, static_cast<size_t>(pad));
  }

  uint64_t checksum() const noexcept { return hasher_.finalize(); }

  void flush() {
    size_t idx = 0;
    while (idx < iovs_.size()) {
      const int cnt = static_cast<int>(std::min<size_t>(iovs_.size() - idx, kBatchLimit));
      ssize_t n = ::writev(fd_, iovs_.data() + idx, cnt);
      if (n < 0) {
        if (errno == EINTR) continue;
        throw std::runtime_error("Cannot write index");
      }
      if (n == 0) throw std::runtime_error("Short write on index");
      size_t written = static_cast<size_t>(n);
      while (written > 0 && idx < iovs_.size()) {
        if (written >= iovs_[idx].iov_len) {
          written -= iovs_[idx].iov_len;
          ++idx;
        } else {
          iovs_[idx].iov_base = static_cast<uint8_t*>(iovs_[idx].iov_base) + written;
          iovs_[idx].iov_len -= written;
          written = 0;
        }
      }
    }
    iovs_.clear();
  }

 private:
  static constexpr size_t kBatchLimit = 512;
  int fd_;
  std::vector<struct iovec> iovs_;
  StreamChecksum64 hasher_;
};

// ============================================================================
// Fast Directory Enumeration (getattrlistbulk on macOS, readdir elsewhere)
// ============================================================================
std::vector<std::string> enumerate_files(const std::string& root_dir,
                                         const std::string& index_path,
                                         const GrepOptions& opts) {
  std::vector<std::string> files;
  files.reserve(1024);

  struct stat out_st{};
  const bool have_out_stat = (::stat(index_path.c_str(), &out_st) == 0);
  std::string out_basename;
  if (have_out_stat) {
    const size_t slash = index_path.rfind('/');
    out_basename = (slash == std::string::npos) ? index_path : index_path.substr(slash + 1);
  }

  auto is_output_file = [&](int dirfd, const char* nm, size_t nlen) -> bool {
    if (!have_out_stat || nlen != out_basename.size() || std::memcmp(nm, out_basename.data(), nlen) != 0)
      return false;
    struct stat st{};
    return ::fstatat(dirfd, nm, &st, AT_SYMLINK_NOFOLLOW) == 0 &&
           st.st_dev == out_st.st_dev && st.st_ino == out_st.st_ino;
  };

  auto join = [](const std::string& base, const char* nm, size_t nlen) {
    std::string out;
    out.reserve(base.size() + 1 + nlen);
    out.append(base);
    if (!out.empty() && out.back() != '/') out.push_back('/');
    out.append(nm, nlen);
    return out;
  };

  const bool skip_hidden = opts.skip_hidden && !opts.no_ignore;
  const bool use_gitignore = !opts.no_ignore;
  GlobFilter glob_filter(opts.globs, opts.type_globs);

  std::string root_canon;
  std::shared_ptr<const GitignoreNode> root_gi;
  if (use_gitignore) {
    root_gi = load_root_gitignore(root_dir, &root_canon);
  }

  struct EnumDir {
    std::string path;
    std::string canon;
    std::string rel_prefix;  // "" at root, "a/b/" in subdirs
    std::shared_ptr<const GitignoreNode> gi;
    bool is_root = false;
  };
  std::deque<EnumDir> q;
  q.push_back({root_dir, root_canon, {}, root_gi, true});
  std::unordered_set<DirId, DirIdHash> visited_dirs;

  auto join_rel = [](const std::string& rel_prefix, const char* nm, size_t nlen) {
    std::string out;
    out.reserve(rel_prefix.size() + nlen);
    out.append(rel_prefix);
    out.append(nm, nlen);
    return out;
  };

  struct RawEntry {
    uint32_t off;
    uint32_t len;
    bool is_dir;
  };
  std::vector<RawEntry> raw_entries;
  std::vector<char> name_pool;
  raw_entries.reserve(256);
  name_pool.reserve(8192);

#if defined(__APPLE__)
  struct attrlist al{};
  al.bitmapcount = ATTR_BIT_MAP_COUNT;
  al.commonattr = ATTR_CMN_RETURNED_ATTRS | ATTR_CMN_NAME | ATTR_CMN_OBJTYPE;
  constexpr size_t kAttrBuf = 64 * 1024;
  std::unique_ptr<uint8_t[]> abuf(new uint8_t[kAttrBuf]);
#endif

  while (!q.empty()) {
    EnumDir item = std::move(q.front());
    q.pop_front();
    const std::string& dp = item.path;
    const int open_flags = O_RDONLY | O_DIRECTORY | O_CLOEXEC | (item.is_root ? 0 : O_NOFOLLOW);

    int dirfd = ::open(dp.c_str(), open_flags);
    if (dirfd < 0) {
      if (opts.snapshot) throw std::runtime_error("Cannot read directory: " + dp);
      continue;
    }
    {
      struct stat dst{};
      if (::fstat(dirfd, &dst) == 0 && !visited_dirs.insert({dst.st_dev, dst.st_ino}).second) {
        ::close(dirfd);
        continue;
      }
    }

    raw_entries.clear();
    name_pool.clear();
    uint8_t present_mask = 0;
    DIR* d = nullptr;
    int active_fd = dirfd;

#if defined(__APPLE__)
    bool bulk_failed = false;
    bool any_bulk = false;
    for (;;) {
      const int cnt = ::getattrlistbulk(dirfd, &al, abuf.get(), kAttrBuf, 0);
      if (cnt < 0) {
        if (!any_bulk) {
          bulk_failed = true;
          break;
        }
        ::close(dirfd);
        if (opts.snapshot) throw std::runtime_error("Cannot enumerate directory: " + dp);
        dirfd = -1;
        active_fd = -1;
        break;
      }
      if (cnt == 0) break;
      any_bulk = true;
      const uint8_t* p = abuf.get();
      for (int i = 0; i < cnt; ++i) {
        uint32_t rec_len = 0;
        std::memcpy(&rec_len, p, sizeof(rec_len));
        const uint8_t* f = p + sizeof(uint32_t);
        attribute_set_t ret{};
        std::memcpy(&ret, f, sizeof(ret));
        f += sizeof(attribute_set_t);

        const char* nm = nullptr;
        uint32_t attr_nlen = 0;
        if (ret.commonattr & ATTR_CMN_NAME) {
          attrreference_t nr{};
          std::memcpy(&nr, f, sizeof(nr));
          nm = reinterpret_cast<const char*>(f + nr.attr_dataoffset);
          attr_nlen = nr.attr_length;
          f += sizeof(attrreference_t);
        }
        fsobj_type_t otype = VNON;
        if (ret.commonattr & ATTR_CMN_OBJTYPE) {
          std::memcpy(&otype, f, sizeof(otype));
          f += sizeof(fsobj_type_t);
        }
        p += rec_len;

        if (!nm || nm[0] == '\0') continue;
        const size_t slen = (attr_nlen > 0 && nm[attr_nlen - 1] == '\0')
                                ? static_cast<size_t>(attr_nlen - 1)
                                : std::strlen(nm);
        if (nm[0] == '.') {
          if (use_gitignore && !item.is_root) {
            present_mask |= ignore_file_mask(std::string_view(nm, slen));
          }
          if (nm[1] == '\0' || (nm[1] == '.' && nm[2] == '\0')) continue;
          if (slen == 4 && std::memcmp(nm, ".git", 4) == 0) continue;
          if (skip_hidden && !use_gitignore) continue;
        }
        if (otype == VNON) {
          struct stat st{};
          if (::fstatat(dirfd, nm, &st, AT_SYMLINK_NOFOLLOW) == 0) {
            if (S_ISDIR(st.st_mode)) otype = VDIR;
            else if (S_ISREG(st.st_mode)) otype = VREG;
          } else if (opts.snapshot) {
            ::close(dirfd);
            throw std::runtime_error("Cannot identify file in " + dp);
          }
        }
        if (otype == VDIR || otype == VREG) {
          const uint32_t off = static_cast<uint32_t>(name_pool.size());
          name_pool.insert(name_pool.end(), nm, nm + slen);
          name_pool.push_back('\0');
          raw_entries.push_back({off, static_cast<uint32_t>(slen), otype == VDIR});
        }
      }
    }
    if (bulk_failed) {
      d = ::fdopendir(dirfd);
      if (!d) {
        ::close(dirfd);
        if (opts.snapshot) throw std::runtime_error("Cannot read directory: " + dp);
        continue;
      }
      dirfd = -1;
      active_fd = ::dirfd(d);
    }
#else
    d = ::fdopendir(dirfd);
    if (!d) {
      ::close(dirfd);
      if (opts.snapshot) throw std::runtime_error("Cannot read directory: " + dp);
      continue;
    }
    dirfd = -1;
    active_fd = ::dirfd(d);
#endif

    if (d) {
      for (;;) {
        errno = 0;
        struct dirent* ent = ::readdir(d);
        if (!ent) {
          if (errno && opts.snapshot) {
            ::closedir(d);
            throw std::runtime_error("Cannot enumerate directory: " + dp);
          }
          break;
        }
        const char* nm = ent->d_name;
        const size_t slen = std::strlen(nm);
        if (nm[0] == '.') {
          if (use_gitignore && !item.is_root) {
            present_mask |= ignore_file_mask(std::string_view(nm, slen));
          }
          if (nm[1] == '\0' || (nm[1] == '.' && nm[2] == '\0')) continue;
          if (slen == 4 && std::memcmp(nm, ".git", 4) == 0) continue;
          if (skip_hidden && !use_gitignore) continue;
        }
        unsigned char dtype = ent->d_type;
        if (dtype == DT_UNKNOWN) {
          struct stat st{};
          if (::fstatat(active_fd, nm, &st, AT_SYMLINK_NOFOLLOW) == 0) {
            if (S_ISDIR(st.st_mode)) dtype = DT_DIR;
            else if (S_ISREG(st.st_mode)) dtype = DT_REG;
          } else if (opts.snapshot) {
            ::closedir(d);
            throw std::runtime_error("Cannot identify file in " + dp);
          }
        }
        if (dtype == DT_DIR || dtype == DT_REG) {
          const uint32_t off = static_cast<uint32_t>(name_pool.size());
          name_pool.insert(name_pool.end(), nm, nm + slen);
          name_pool.push_back('\0');
          raw_entries.push_back({off, static_cast<uint32_t>(slen), dtype == DT_DIR});
        }
      }
    }

    if (active_fd >= 0) {
      std::shared_ptr<const GitignoreNode> cur_gi = item.gi;
      if (use_gitignore && !item.is_root && present_mask != 0) {
        cur_gi = load_child_gitignore(cur_gi, active_fd, item.canon, present_mask);
      }
      for (const auto& re : raw_entries) {
        const char* nm = name_pool.data() + re.off;
        const size_t slen = re.len;
        const std::string_view name_sv(nm, slen);
        if (re.is_dir) {
          if (should_skip_entry(cur_gi, item.canon, name_sv, true, skip_hidden)) continue;
          std::string child_rel = join_rel(item.rel_prefix, nm, slen);
          if (!glob_filter.empty() && glob_filter.should_skip_dir(child_rel, name_sv)) continue;
          child_rel.push_back('/');
          std::string child_canon = use_gitignore ? join(item.canon, nm, slen) : std::string{};
          q.push_back({join(dp, nm, slen), std::move(child_canon), std::move(child_rel), cur_gi, false});
        } else {
          if (should_skip_entry(cur_gi, item.canon, name_sv, false, skip_hidden)) continue;
          if (!glob_filter.empty()) {
            std::string entry_rel = join_rel(item.rel_prefix, nm, slen);
            if (!glob_filter.match_file(entry_rel, name_sv)) continue;
          }
          if (!is_output_file(active_fd, nm, slen)) {
            files.push_back(join(dp, nm, slen));
          }
        }
      }
    }

    if (d) ::closedir(d);
    else if (dirfd >= 0) ::close(dirfd);
  }

  std::sort(files.begin(), files.end());
  return files;
}

// ============================================================================
// Sorted posting intersection / union helpers (V1 + V2)
// ============================================================================
void intersect_sorted_u32(std::vector<uint32_t>& cur, const uint32_t* post, size_t plen) {
  if (cur.empty() || plen == 0) {
    cur.clear();
    return;
  }
  std::vector<uint32_t> out;
  out.reserve(std::min(cur.size(), plen));
  if (plen > cur.size() * 8) {
    size_t pos = 0;
    for (uint32_t doc : cur) {
      if (pos >= plen) break;
      if (post[pos] >= doc) {
        if (post[pos] == doc) out.push_back(doc);
        continue;
      }
      size_t step = 1;
      size_t lo = pos;
      while (pos + step < plen && post[pos + step] < doc) {
        lo = pos + step;
        step <<= 1;
      }
      const size_t hi = (pos + step < plen) ? (pos + step + 1) : plen;
      size_t base = lo;
      size_t len = hi - lo;
      while (len > 1) {
        const size_t half = len >> 1;
        base += (post[base + half] <= doc) ? half : 0;
        len -= half;
      }
      if (post[base] == doc) {
        out.push_back(doc);
        pos = base + 1;
      } else {
        pos = (post[base] < doc) ? (base + 1) : base;
      }
    }
  } else {
    size_t i = 0, j = 0;
    while (i < cur.size() && j < plen) {
      const uint32_t a = cur[i], b = post[j];
      if (a == b) {
        out.push_back(a);
        ++i;
        ++j;
      } else if (a < b) {
        ++i;
      } else {
        ++j;
      }
    }
  }
  cur.swap(out);
}

}  // namespace

uint64_t compute_index_checksum64(const uint8_t* data, size_t len) noexcept {
  StreamChecksum64 h;
  h.update(data, len);
  return h.finalize();
}

// ============================================================================
// SPLMIDX2 Parallel 256-Bucket Presence-Bitmap Index Builder
// ============================================================================
std::vector<std::string> index_inputs(const std::string& root_dir, const GrepOptions& opts) {
  return enumerate_files(root_dir, {}, opts);
}

IndexStats build_index_v2(const std::string& root_dir,
                          const std::string& index_path,
                          const GrepOptions& opts, bool require_complete) {
  if ((opts.compress_snapshot || opts.line_index) && !opts.snapshot) {
    throw std::invalid_argument("--compress and --line-index require --snapshot");
  }

  const auto t0 = Clock::now();
  IndexStats stats;

  std::vector<std::string> files = enumerate_files(root_dir, index_path, opts);
  if (files.size() > std::numeric_limits<uint32_t>::max()) {
    throw std::runtime_error("Too many files");
  }
  const uint32_t num_files = static_cast<uint32_t>(files.size());

  const int hw = std::max(1, static_cast<int>(std::thread::hardware_concurrency()));
  const int n_threads = (opts.threads > 0) ? opts.threads : std::min<int>(8, hw);

  constexpr uint32_t kBlockDocs = 64;
  const uint32_t num_blocks = (num_files + kBlockDocs - 1u) / kBlockDocs;

  struct BlockPostings {
    std::array<uint32_t, 257> offs{};
    std::vector<uint32_t> entries;  // (low16 << 6) | local_doc
  };
  std::vector<BlockPostings> blocks(num_blocks);

  // Snapshot / line-accel per-block contiguous storage.
  // Keeping 64 docs per contiguous >=256 KiB buffer avoids thousands of small
  // per-file heap allocations that pin empty macOS Malloc Small magazines in RSS.
  struct BlockDocs {
    std::array<uint64_t, kBlockDocs + 1> offs{};
    std::vector<uint8_t> data;
  };
  std::vector<BlockDocs> block_docs(opts.snapshot ? num_blocks : 0);
  std::vector<uint32_t> raw_sizes(opts.snapshot ? num_files : 0, 0);
  // If both compress_snapshot and line_index are requested, we keep raw_docs briefly for pass 2
  std::vector<BlockDocs> raw_block_docs_for_lines(
      (opts.snapshot && opts.line_index && opts.compress_snapshot) ? num_blocks : 0);
  std::vector<std::vector<uint32_t>> doc_line_starts(opts.line_index ? num_files : 0);

  std::atomic<uint32_t> next_block{0};
  std::atomic<bool> incomplete{false};
  struct alignas(64) ExtractStats {
    size_t bytes = 0;
    size_t text_files = 0;
  };
  std::vector<ExtractStats> estats(static_cast<size_t>(n_threads));

  auto extract_worker = [&](int tid) {
    auto& es = estats[static_cast<size_t>(tid)];
    constexpr size_t kInitialRead = 128 * 1024;
    constexpr size_t kMaxFileBytes = static_cast<size_t>(kMaxIndexFileBytes);
    std::vector<uint8_t> fbuf(kInitialRead);
    std::vector<uint8_t> comp_buf;
    std::vector<uint64_t> seen(1u << 18, 0);  // 2 MiB exact 24-bit presence bitmap
    std::vector<uint32_t> touched;
    touched.reserve(16384);
    std::array<std::vector<uint32_t>, 256> tmp_buckets;
    for (auto& b : tmp_buckets) b.reserve(512);

    while (true) {
      const uint32_t blk = next_block.fetch_add(1, std::memory_order_relaxed);
      if (blk >= num_blocks) break;

      for (auto& b : tmp_buckets) b.clear();

      const uint32_t doc_begin = blk * kBlockDocs;
      const uint32_t doc_end = std::min(num_files, doc_begin + kBlockDocs);
      const uint32_t doc_count = doc_end - doc_begin;

      if (opts.snapshot) {
        block_docs[blk].data.reserve(256 * 1024);
        if (opts.line_index && opts.compress_snapshot) {
          raw_block_docs_for_lines[blk].data.reserve(256 * 1024);
        }
      }

      for (uint32_t doc_id = doc_begin; doc_id < doc_end; ++doc_id) {
        const uint32_t local_doc = doc_id - doc_begin;
        if (opts.snapshot) {
          block_docs[blk].offs[local_doc] = block_docs[blk].data.size();
          if (opts.line_index && opts.compress_snapshot) {
            raw_block_docs_for_lines[blk].offs[local_doc] = raw_block_docs_for_lines[blk].data.size();
          }
        }
        int fd = ::open(files[doc_id].c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        if (fd < 0) {
          incomplete.store(true, std::memory_order_relaxed);
          continue;
        }

        if (fbuf.size() < kInitialRead) fbuf.resize(kInitialRead);
        ssize_t r0 = 0;
        do {
          r0 = ::read(fd, fbuf.data(), kInitialRead);
        } while (r0 < 0 && errno == EINTR);

        if (r0 < 0) {
          ::close(fd);
          incomplete.store(true, std::memory_order_relaxed);
          continue;
        }
        size_t got = static_cast<size_t>(r0);

        if (got == 0) {
          ::close(fd);
          continue;
        }
        // Skip binary files BEFORE enforcing the 64 MiB text-file snapshot limit so huge
        // non-ignored binaries (e.g. weights, archives, media) do not abort workspace indexing.
        if (opts.skip_binary && is_binary_prefix(fbuf.data(), got)) {
          ::close(fd);
          continue;
        }

        if (got == kInitialRead) {
          struct stat st{};
          if (::fstat(fd, &st) != 0 || st.st_size < 0 || static_cast<uint64_t>(st.st_size) > kMaxFileBytes) {
            ::close(fd);
            incomplete.store(true, std::memory_order_relaxed);
            continue;
          }
          const size_t fsz = static_cast<size_t>(st.st_size);
          if (fsz > got) {
            if (fbuf.size() < fsz) fbuf.resize(fsz);
            while (got < fsz) {
              ssize_t r = ::read(fd, fbuf.data() + got, fsz - got);
              if (r < 0 && errno == EINTR) continue;
              if (r <= 0) break;
              got += static_cast<size_t>(r);
            }
            if (got != fsz) {
              ::close(fd);
              incomplete.store(true, std::memory_order_relaxed);
              continue;
            }
          }
          // Check for files that grew past fstat or special files
          if (got == kInitialRead && fsz == kInitialRead) {
            uint8_t extra = 0;
            ssize_t probe = 0;
            do {
              probe = ::read(fd, &extra, 1);
            } while (probe < 0 && errno == EINTR);
            if (probe > 0) {
              ::close(fd);
              incomplete.store(true, std::memory_order_relaxed);
              continue;
            }
          }
        }
        ::close(fd);

        es.bytes += got;
        ++es.text_files;

        if (opts.snapshot) {
          raw_sizes[doc_id] = static_cast<uint32_t>(got);
          auto& bd = block_docs[blk].data;
          if (opts.compress_snapshot) {
            if (opts.line_index) {
              auto& rd = raw_block_docs_for_lines[blk].data;
              rd.insert(rd.end(), fbuf.data(), fbuf.data() + got);
            }
            if (lz4_compress_block(fbuf.data(), got, comp_buf)) {
              bd.insert(bd.end(), comp_buf.begin(), comp_buf.end());
            } else {
              bd.insert(bd.end(), fbuf.data(), fbuf.data() + got);
            }
          } else {
            bd.insert(bd.end(), fbuf.data(), fbuf.data() + got);
          }
        }

        if (opts.line_index) {
          auto& ls = doc_line_starts[doc_id];
          ls.push_back(0);
          const uint8_t* p = fbuf.data();
          const uint8_t* const end = p + got;
          const uint8_t* cur = p;
          while (cur < end) {
            const uint8_t* nl = static_cast<const uint8_t*>(std::memchr(cur, '\n', static_cast<size_t>(end - cur)));
            if (!nl) break;
            const uint32_t next_off = static_cast<uint32_t>((nl + 1) - p);
            if (next_off < got) ls.push_back(next_off);
            cur = nl + 1;
          }
          // Sentinel so end of line k is always ls[k + 1] - 1 (even for last line without trailing '\n').
          ls.push_back(static_cast<uint32_t>(p[got - 1] == '\n' ? got : got + 1));
        }

        if (got < 3) continue;
        const uint8_t* p = fbuf.data();
        uint32_t t = (static_cast<uint32_t>(kLower[p[0]]) << 8) | kLower[p[1]];
        for (size_t i = 2; i < got; ++i) {
          t = ((t << 8) | kLower[p[i]]) & 0x00ffffffu;
          const uint32_t w = t >> 6;
          const uint64_t bit = uint64_t{1} << (t & 63u);
          if ((seen[w] & bit) == 0) {
            if (seen[w] == 0) touched.push_back(w);
            seen[w] |= bit;
            const uint32_t lo = t & 0xffffu;
            const uint32_t bkt = ((t >> 16) ^ ((lo * 2654435761u) >> 24)) & 0xffu;
            tmp_buckets[bkt].push_back((lo << 6) | local_doc);
          }
        }
        for (uint32_t w : touched) seen[w] = 0;
        touched.clear();
      }

      if (opts.snapshot) {
        block_docs[blk].offs[doc_count] = block_docs[blk].data.size();
        if (opts.line_index && opts.compress_snapshot) {
          raw_block_docs_for_lines[blk].offs[doc_count] = raw_block_docs_for_lines[blk].data.size();
        }
      }

      auto& bp = blocks[blk];
      uint32_t total = 0;
      for (size_t b = 0; b < 256; ++b) {
        bp.offs[b] = total;
        total += static_cast<uint32_t>(tmp_buckets[b].size());
      }
      bp.offs[256] = total;
      bp.entries.resize(total);
      for (size_t b = 0; b < 256; ++b) {
        if (!tmp_buckets[b].empty()) {
          std::memcpy(bp.entries.data() + bp.offs[b], tmp_buckets[b].data(),
                      tmp_buckets[b].size() * sizeof(uint32_t));
        }
      }
    }
  };

  {
    std::vector<std::jthread> ths;
    ths.reserve(static_cast<size_t>(n_threads > 0 ? n_threads - 1 : 0));
    for (int t = 1; t < n_threads; ++t) ths.emplace_back(extract_worker, t);
    extract_worker(0);
  }

  if ((opts.snapshot || require_complete) && incomplete.load(std::memory_order_relaxed)) {
    throw std::runtime_error("Snapshot incomplete: unreadable, changed, or oversized file (64 MiB maximum)");
  }

  for (const auto& es : estats) {
    stats.bytes_indexed += es.bytes;
    stats.files_indexed += es.text_files;
  }

  // Step 2: Parallel 256-bucket inversion + adaptive codec encoding (zero global sort!)
  struct BucketEncoded {
    std::vector<DictionaryEntry> dict;
    std::vector<uint8_t> payload;
    uint64_t postings = 0;
  };
  std::array<BucketEncoded, 256> encoded_buckets;
  const uint32_t bitmap_words = (num_files + 63u) / 64u;
  const size_t bitmap_bytes = static_cast<size_t>(bitmap_words) * sizeof(uint64_t);
  std::atomic<uint32_t> next_bkt{0};

  auto invert_worker = [&]() {
    std::vector<uint32_t> counts(65536, 0);
    std::vector<uint32_t> offsets(65536, 0);
    std::vector<uint32_t> used_lo;
    used_lo.reserve(2048);
    std::vector<uint32_t> scatter_docs;
    std::vector<uint8_t> varint_tmp;
    varint_tmp.reserve(4096);
    std::vector<uint64_t> bm_tmp(bitmap_words, 0);

    while (true) {
      const uint32_t bkt = next_bkt.fetch_add(1, std::memory_order_relaxed);
      if (bkt >= 256) break;

      used_lo.clear();
      uint64_t total_in_bkt = 0;
      for (uint32_t blk = 0; blk < num_blocks; ++blk) {
        const auto& bp = blocks[blk];
        const uint32_t s = bp.offs[bkt];
        const uint32_t e = bp.offs[bkt + 1];
        total_in_bkt += (e - s);
        const uint32_t* p = bp.entries.data();
        for (uint32_t i = s; i < e; ++i) {
          const uint32_t lo = p[i] >> 6;
          if (counts[lo] == 0) used_lo.push_back(lo);
          ++counts[lo];
        }
      }
      if (total_in_bkt == 0) continue;

      std::sort(used_lo.begin(), used_lo.end());
      uint32_t cursor = 0;
      for (uint32_t lo : used_lo) {
        offsets[lo] = cursor;
        cursor += counts[lo];
      }

      scatter_docs.resize(cursor);
      for (uint32_t blk = 0; blk < num_blocks; ++blk) {
        const auto& bp = blocks[blk];
        const uint32_t s = bp.offs[bkt];
        const uint32_t e = bp.offs[bkt + 1];
        const uint32_t doc_base = blk * kBlockDocs;
        const uint32_t* p = bp.entries.data();
        for (uint32_t i = s; i < e; ++i) {
          const uint32_t packed = p[i];
          const uint32_t lo = packed >> 6;
          scatter_docs[offsets[lo]++] = doc_base + (packed & 63u);
        }
      }

      auto& out = encoded_buckets[bkt];
      out.dict.reserve(used_lo.size());
      out.payload.reserve(static_cast<size_t>(total_in_bkt) * 2);
      out.postings = total_in_bkt;

      uint32_t read_pos = 0;
      for (uint32_t lo : used_lo) {
        const uint32_t df = counts[lo];
        counts[lo] = 0;  // reset only touched slots
        const uint32_t* docs = scatter_docs.data() + read_pos;
        read_pos += df;

        const uint32_t permuted_key = (bkt << 16) | lo;
        const uint64_t pay_off = out.payload.size();

        varint_tmp.clear();
        uint32_t prev = 0;
        for (uint32_t i = 0; i < df; ++i) {
          const uint32_t d = docs[i];
          const uint32_t gap = (i == 0) ? (d + 1u) : (d - prev);
          append_uvarint(varint_tmp, gap);
          prev = d;
        }

        if (bitmap_bytes > 0 && varint_tmp.size() > bitmap_bytes) {
          // Adaptive codec 1: 64-bit word bitmap (smaller & faster!)
          std::fill(bm_tmp.begin(), bm_tmp.end(), 0ULL);
          for (uint32_t i = 0; i < df; ++i) {
            const uint32_t d = docs[i];
            bm_tmp[d >> 6] |= uint64_t{1} << (d & 63u);
          }
          const auto* raw_bm = reinterpret_cast<const uint8_t*>(bm_tmp.data());
          out.payload.insert(out.payload.end(), raw_bm, raw_bm + bitmap_bytes);
          out.dict.push_back({(permuted_key << 8) | 1u, df, pay_off});
        } else {
          // Adaptive codec 0: unsigned LEB128 delta-varint
          out.payload.insert(out.payload.end(), varint_tmp.begin(), varint_tmp.end());
          out.dict.push_back({(permuted_key << 8) | 0u, df, pay_off});
        }
      }
    }
  };

  {
    std::vector<std::jthread> ths;
    ths.reserve(static_cast<size_t>(n_threads > 0 ? n_threads - 1 : 0));
    for (int t = 1; t < n_threads; ++t) ths.emplace_back(invert_worker);
    invert_worker();
  }
  blocks.clear();
  blocks.shrink_to_fit();

  // Merge bucket dictionaries with global payload offsets
  uint64_t total_trigrams = 0;
  uint64_t total_postings = 0;
  uint64_t total_postings_bytes = 0;
  for (const auto& b : encoded_buckets) {
    total_trigrams += b.dict.size();
    total_postings += b.postings;
    total_postings_bytes += b.payload.size();
  }
  if (total_trigrams > std::numeric_limits<uint32_t>::max()) {
    throw std::runtime_error("Too many trigrams");
  }

  std::vector<DictionaryEntry> global_dict;
  global_dict.reserve(static_cast<size_t>(total_trigrams) + 1);
  uint64_t running_off = 0;
  for (auto& b : encoded_buckets) {
    for (auto entry : b.dict) {
      entry.offset += running_off;
      global_dict.push_back(entry);
    }
    running_off += b.payload.size();
  }
  global_dict.push_back({0u, 0u, running_off});  // sentinel

  // Step 3: Optional Line-Level Accelerator (high-df trigrams in snapshot mode)
  LineAccelHeader line_hdr{};
  std::vector<uint32_t> doc_first_line;
  std::vector<uint32_t> flat_line_starts;
  std::vector<LineAccelEntry> line_entries;
  std::vector<LineRestart> line_restarts;
  std::vector<uint8_t> line_payload;

  if (opts.line_index) {
    // Compute global line numbering
    doc_first_line.resize(num_files + 1, 0);
    uint64_t total_lines_64 = 0;
    for (uint32_t d = 0; d < num_files; ++d) {
      doc_first_line[d] = static_cast<uint32_t>(total_lines_64);
      const size_t n_lines = doc_line_starts[d].empty() ? 0 : (doc_line_starts[d].size() - 1);
      total_lines_64 += n_lines;
    }
    if (total_lines_64 > std::numeric_limits<uint32_t>::max() - num_files - 2) {
      throw std::runtime_error("Too many lines for line-level accelerator");
    }
    doc_first_line[num_files] = static_cast<uint32_t>(total_lines_64);
    flat_line_starts.reserve(static_cast<size_t>(total_lines_64) + num_files);
    for (uint32_t d = 0; d < num_files; ++d) {
      if (doc_line_starts[d].empty()) {
        flat_line_starts.push_back(0);
      } else {
        flat_line_starts.insert(flat_line_starts.end(), doc_line_starts[d].begin(), doc_line_starts[d].end());
      }
      std::vector<uint32_t>().swap(doc_line_starts[d]);
    }

    // Select candidate high-df trigrams (e.g. df >= 37.5% on large corpora, >= 25% on small)
    const uint32_t min_df = (num_files >= 256u)
                                ? std::max<uint32_t>(256u, (num_files * 3u) / 8u)
                                : std::max<uint32_t>(2u, num_files / 4u);
    std::vector<uint32_t> cand_raw_trigs;
    for (size_t i = 0; i < total_trigrams; ++i) {
      if (global_dict[i].df >= min_df) {
        cand_raw_trigs.push_back(unpermute_trigram(global_dict[i].key_codec >> 8));
      }
    }
    std::sort(cand_raw_trigs.begin(), cand_raw_trigs.end());

    // Cap candidate trigrams to <= 65534 so we can map any 24-bit trigram to uint16_t slot in O(1)
    if (cand_raw_trigs.size() > 65534) cand_raw_trigs.resize(65534);
    const uint32_t num_cand = static_cast<uint32_t>(cand_raw_trigs.size());

    if (num_cand > 0 && total_lines_64 > 0) {
      constexpr uint16_t kAbsent = 0xffffu;
      std::vector<uint16_t> trig_to_slot(1u << 24, kAbsent);
      for (uint32_t i = 0; i < num_cand; ++i) {
        trig_to_slot[cand_raw_trigs[i]] = static_cast<uint16_t>(i);
      }

      // Parallel scan over raw snapshot bytes to collect line_ids per candidate trigram.
      // Partition docs into n_threads contiguous ranges so line_ids per range are already sorted!
      const auto& raw_blocks_ref = opts.compress_snapshot ? raw_block_docs_for_lines : block_docs;
      const uint32_t max_lines_per_trig = std::max<uint32_t>(
          64u, static_cast<uint32_t>(std::min<uint64_t>(total_lines_64, uint64_t{8} * num_files)));

      // First pass: fast exact line counts per candidate trigram to prune overly ubiquitous ones (like "   ")
      std::vector<std::vector<uint32_t>> thread_counts(static_cast<size_t>(n_threads),
                                                       std::vector<uint32_t>(num_cand, 0));
      auto count_lines_worker = [&](int tid) {
        const uint32_t d_start = static_cast<uint32_t>((uint64_t{num_files} * tid) / n_threads);
        const uint32_t d_end = static_cast<uint32_t>((uint64_t{num_files} * (tid + 1)) / n_threads);
        auto& cnt = thread_counts[static_cast<size_t>(tid)];
        std::vector<uint32_t> last_seen(num_cand, UINT32_MAX);

        for (uint32_t d = d_start; d < d_end; ++d) {
          const auto& bd = raw_blocks_ref[d / kBlockDocs];
          const uint32_t loc = d % kBlockDocs;
          const uint64_t doc_s = bd.offs[loc];
          const uint64_t doc_e = bd.offs[loc + 1];
          const size_t doc_sz = static_cast<size_t>(doc_e - doc_s);
          const uint32_t n_lines = doc_first_line[d + 1] - doc_first_line[d];
          if (n_lines == 0 || doc_sz < 3) continue;
          const uint32_t base_off = doc_first_line[d] + d;
          const uint32_t first_lid = doc_first_line[d];
          const uint8_t* ptr = bd.data.data() + doc_s;
          for (uint32_t k = 0; k < n_lines; ++k) {
            const uint32_t s = flat_line_starts[base_off + k];
            const uint32_t e = flat_line_starts[base_off + k + 1] - 1;
            if (e - s < 3) continue;
            const uint32_t lid = first_lid + k;
            uint32_t t = (static_cast<uint32_t>(kLower[ptr[s]]) << 8) | kLower[ptr[s + 1]];
            for (uint32_t pos = s + 2; pos < e; ++pos) {
              t = ((t << 8) | kLower[ptr[pos]]) & 0x00ffffffu;
              const uint16_t slot = trig_to_slot[t];
              if (slot != kAbsent && last_seen[slot] != lid) {
                last_seen[slot] = lid;
                ++cnt[slot];
              }
            }
          }
        }
      };

      {
        std::vector<std::jthread> ths;
        for (int t = 1; t < n_threads; ++t) ths.emplace_back(count_lines_worker, t);
        count_lines_worker(0);
      }

      // Filter to selective trigrams (total_hits <= max_lines_per_trig and > 0)
      std::vector<uint32_t> selected_raw_trigs;
      std::vector<uint32_t> selected_counts;
      std::fill(trig_to_slot.begin(), trig_to_slot.end(), kAbsent);
      for (uint32_t i = 0; i < num_cand; ++i) {
        uint32_t tot = 0;
        for (int t = 0; t < n_threads; ++t) tot += thread_counts[static_cast<size_t>(t)][i];
        if (tot > 0 && tot <= max_lines_per_trig) {
          const uint16_t new_slot = static_cast<uint16_t>(selected_raw_trigs.size());
          trig_to_slot[cand_raw_trigs[i]] = new_slot;
          selected_raw_trigs.push_back(cand_raw_trigs[i]);
          selected_counts.push_back(tot);
        }
      }
      thread_counts.clear();
      thread_counts.shrink_to_fit();

      const uint32_t num_sel = static_cast<uint32_t>(selected_raw_trigs.size());
      if (num_sel > 0) {
        // Second pass: collect exact sorted line_ids per thread-range into flat per-trigram vectors
        std::vector<std::vector<std::vector<uint32_t>>> range_lists(
            static_cast<size_t>(n_threads), std::vector<std::vector<uint32_t>>(num_sel));

        auto collect_lines_worker = [&](int tid) {
          const uint32_t d_start = static_cast<uint32_t>((uint64_t{num_files} * tid) / n_threads);
          const uint32_t d_end = static_cast<uint32_t>((uint64_t{num_files} * (tid + 1)) / n_threads);
          auto& lists = range_lists[static_cast<size_t>(tid)];
          std::vector<uint32_t> last_seen(num_sel, UINT32_MAX);

          for (uint32_t d = d_start; d < d_end; ++d) {
            const auto& bd = raw_blocks_ref[d / kBlockDocs];
            const uint32_t loc = d % kBlockDocs;
            const uint64_t doc_s = bd.offs[loc];
            const uint64_t doc_e = bd.offs[loc + 1];
            const size_t doc_sz = static_cast<size_t>(doc_e - doc_s);
            const uint32_t n_lines = doc_first_line[d + 1] - doc_first_line[d];
            if (n_lines == 0 || doc_sz < 3) continue;
            const uint32_t base_off = doc_first_line[d] + d;
            const uint32_t first_lid = doc_first_line[d];
            const uint8_t* ptr = bd.data.data() + doc_s;
            for (uint32_t k = 0; k < n_lines; ++k) {
              const uint32_t s = flat_line_starts[base_off + k];
              const uint32_t e = flat_line_starts[base_off + k + 1] - 1;
              if (e - s < 3) continue;
              const uint32_t lid = first_lid + k;
              uint32_t t = (static_cast<uint32_t>(kLower[ptr[s]]) << 8) | kLower[ptr[s + 1]];
              for (uint32_t pos = s + 2; pos < e; ++pos) {
                t = ((t << 8) | kLower[ptr[pos]]) & 0x00ffffffu;
                const uint16_t slot = trig_to_slot[t];
                if (slot != kAbsent && last_seen[slot] != lid) {
                  last_seen[slot] = lid;
                  lists[slot].push_back(lid);
                }
              }
            }
          }
        };

        {
          std::vector<std::jthread> ths;
          for (int t = 1; t < n_threads; ++t) ths.emplace_back(collect_lines_worker, t);
          collect_lines_worker(0);
        }

        // Encode each selected trigram's sorted line_id list with restart table every 128 postings!
        constexpr uint32_t kRestartStride = 128;
        line_entries.reserve(num_sel);
        for (uint32_t s = 0; s < num_sel; ++s) {
          const uint64_t pay_start = line_payload.size();
          const uint32_t r_start = static_cast<uint32_t>(line_restarts.size());
          uint32_t written = 0;
          uint32_t prev = 0;
          for (int t = 0; t < n_threads; ++t) {
            for (uint32_t lid : range_lists[static_cast<size_t>(t)][s]) {
              if ((written & (kRestartStride - 1u)) == 0) {
                line_restarts.push_back({lid, static_cast<uint32_t>(line_payload.size() - pay_start)});
                append_uvarint(line_payload, lid + 1u);
              } else {
                append_uvarint(line_payload, lid - prev);
              }
              prev = lid;
              ++written;
            }
            std::vector<uint32_t>().swap(range_lists[static_cast<size_t>(t)][s]);
          }
          line_entries.push_back({
              selected_raw_trigs[s],
              written,
              r_start,
              static_cast<uint32_t>(line_restarts.size() - r_start),
              pay_start,
              line_payload.size(),
          });
        }
      }
    }
    raw_block_docs_for_lines.clear();
    raw_block_docs_for_lines.shrink_to_fit();
  }

  // Step 4: Pack NUL-terminated file paths
  std::string paths_blob;
  std::vector<uint32_t> path_offs;
  path_offs.reserve(num_files + 1);
  for (const auto& f : files) {
    path_offs.push_back(static_cast<uint32_t>(paths_blob.size()));
    if (f.size() + 1 > std::numeric_limits<uint32_t>::max() - paths_blob.size()) {
      throw std::runtime_error("Index paths too large");
    }
    paths_blob.append(f);
    paths_blob.push_back('\0');
  }
  path_offs.push_back(static_cast<uint32_t>(paths_blob.size()));

  // Step 5: Compute 8-byte aligned layout
  HeaderV2 hdr{};
  std::memcpy(hdr.magic, "SPLMIDX2", 8);
  hdr.flags = (opts.snapshot ? kIndexFlagSnapshot : 0u) |
              (opts.compress_snapshot ? kIndexFlagLz4Snapshot : 0u) |
              (opts.line_index ? kIndexFlagLineAccel : 0u) |
              kIndexFlagChecksum;
  hdr.header_bytes = sizeof(HeaderV2);
  hdr.num_files = num_files;
  hdr.num_trigrams = static_cast<uint32_t>(total_trigrams);
  hdr.total_postings = total_postings;

  uint64_t cur = align8(sizeof(HeaderV2));
  hdr.paths_off = cur;
  hdr.paths_bytes = paths_blob.size();
  cur = align8(cur + hdr.paths_bytes);

  hdr.path_offs_off = cur;
  cur = align8(cur + path_offs.size() * sizeof(uint32_t));

  hdr.dict_off = cur;
  cur = align8(cur + global_dict.size() * sizeof(DictionaryEntry));

  hdr.postings_off = cur;
  hdr.postings_bytes = total_postings_bytes;
  cur = align8(cur + hdr.postings_bytes);

  std::vector<uint64_t> snapshot_offs;
  if (opts.snapshot) {
    if (opts.compress_snapshot) {
      hdr.raw_sizes_off = cur;
      cur = align8(cur + static_cast<uint64_t>(num_files) * sizeof(uint32_t));
    }
    hdr.snapshot_offs_off = cur;
    cur = align8(cur + static_cast<uint64_t>(num_files + 1) * sizeof(uint64_t));
    snapshot_offs.reserve(num_files + 1);
    snapshot_offs.push_back(cur);
    for (uint32_t blk = 0; blk < num_blocks; ++blk) {
      const uint32_t doc_begin = blk * kBlockDocs;
      const uint32_t doc_end = std::min(num_files, doc_begin + kBlockDocs);
      const uint32_t doc_count = doc_end - doc_begin;
      const auto& bd = block_docs[blk];
      for (uint32_t loc = 0; loc < doc_count; ++loc) {
        snapshot_offs.push_back(snapshot_offs.back() + (bd.offs[loc + 1] - bd.offs[loc]));
      }
    }
    cur = align8(snapshot_offs.back());
  }

  if (opts.line_index) {
    hdr.line_accel_off = cur;
    line_hdr.num_trigrams = static_cast<uint32_t>(line_entries.size());
    line_hdr.restart_stride = 128;
    line_hdr.total_lines = doc_first_line.empty() ? 0u : doc_first_line[num_files];
    line_hdr.total_restarts = static_cast<uint32_t>(line_restarts.size());
    cur = align8(cur + sizeof(LineAccelHeader));

    line_hdr.doc_first_line_off = cur;
    cur = align8(cur + doc_first_line.size() * sizeof(uint32_t));

    line_hdr.line_starts_off = cur;
    cur = align8(cur + flat_line_starts.size() * sizeof(uint32_t));

    line_hdr.entries_off = cur;
    cur = align8(cur + line_entries.size() * sizeof(LineAccelEntry));

    line_hdr.restarts_off = cur;
    cur = align8(cur + line_restarts.size() * sizeof(LineRestart));

    line_hdr.postings_off = cur;
    line_hdr.postings_bytes = line_payload.size();
    cur = align8(cur + line_hdr.postings_bytes);
  }

  hdr.file_bytes = cur + sizeof(uint64_t);

  // Step 6: Atomic private-temp publication with batched writev + checksum + fsync
  std::string tmp = index_path + ".tmp.XXXXXX";
  int fd = ::mkstemp(tmp.data());
  if (fd < 0) throw std::runtime_error("Cannot create index: " + index_path);
  try {
    VectoredWriter w(fd);
    uint64_t pos = 0;
    auto emit_aligned = [&](const void* data, size_t len) {
      w.add(data, len);
      pos += len;
      w.pad_to_8(pos);
      pos = align8(pos);
    };

    emit_aligned(&hdr, sizeof(hdr));
    emit_aligned(paths_blob.data(), paths_blob.size());
    emit_aligned(path_offs.data(), path_offs.size() * sizeof(uint32_t));
    emit_aligned(global_dict.data(), global_dict.size() * sizeof(DictionaryEntry));
    for (const auto& b : encoded_buckets) {
      w.add(b.payload.data(), b.payload.size());
      pos += b.payload.size();
    }
    w.pad_to_8(pos);
    pos = align8(pos);

    if (opts.snapshot) {
      if (opts.compress_snapshot) {
        emit_aligned(raw_sizes.data(), raw_sizes.size() * sizeof(uint32_t));
      }
      emit_aligned(snapshot_offs.data(), snapshot_offs.size() * sizeof(uint64_t));
      for (const auto& bd : block_docs) {
        if (!bd.data.empty()) {
          w.add(bd.data.data(), bd.data.size());
          pos += bd.data.size();
        }
      }
      w.pad_to_8(pos);
      pos = align8(pos);
    }

    if (opts.line_index) {
      emit_aligned(&line_hdr, sizeof(line_hdr));
      emit_aligned(doc_first_line.data(), doc_first_line.size() * sizeof(uint32_t));
      emit_aligned(flat_line_starts.data(), flat_line_starts.size() * sizeof(uint32_t));
      emit_aligned(line_entries.data(), line_entries.size() * sizeof(LineAccelEntry));
      emit_aligned(line_restarts.data(), line_restarts.size() * sizeof(LineRestart));
      emit_aligned(line_payload.data(), line_payload.size());
    }

    const uint64_t body_checksum = w.checksum();
    w.add(&body_checksum, sizeof(body_checksum), /*hash=*/false);
    pos += sizeof(body_checksum);

    w.flush();
    require(pos == hdr.file_bytes, "Internal layout size mismatch");

    while (::fsync(fd) != 0) {
      if (errno == EINTR) continue;
      throw std::runtime_error("Cannot fsync index: " + index_path);
    }

    const int rc = ::close(fd);
    fd = -1;
    if (rc != 0 || ::rename(tmp.c_str(), index_path.c_str()) != 0) {
      throw std::runtime_error("Cannot publish index: " + index_path);
    }
  } catch (...) {
    if (fd >= 0) ::close(fd);
    ::unlink(tmp.c_str());
    throw;
  }

  // Fsync parent directory to make the atomic rename durable across crashes.
  {
    const size_t slash = index_path.rfind('/');
    const std::string parent_dir =
        (slash == std::string::npos) ? "." : (slash == 0 ? "/" : index_path.substr(0, slash));
    int dir_fd = ::open(parent_dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dir_fd >= 0) {
      while (::fsync(dir_fd) != 0) {
        if (errno == EINTR) continue;
        break;
      }
      ::close(dir_fd);
    }
  }

  stats.unique_trigrams = static_cast<size_t>(total_trigrams);
  stats.total_postings = static_cast<size_t>(total_postings);
  stats.index_bytes = static_cast<size_t>(hdr.file_bytes);
  stats.elapsed_ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
  return stats;
}

// ============================================================================
// IndexReader Implementation (V1 + V2 + Adaptive Intersection + Line Accel)
// ============================================================================
struct IndexReader::Impl {
  struct Unmap {
    size_t size = 0;
    void operator()(void* addr) const noexcept {
      if (addr && size) ::munmap(addr, size);
    }
  };

  std::unique_ptr<void, Unmap> mapping{nullptr, Unmap{0}};
  const uint8_t* raw = nullptr;
  size_t file_size = 0;

  bool v2 = false;
  bool is_snapshot = false;
  bool is_lz4 = false;
  bool has_line_acc = false;

  uint32_t num_files = 0;
  uint32_t num_trigrams = 0;
  uint64_t total_postings = 0;

  // Shared path table
  const char* paths_blob = nullptr;
  uint64_t paths_bytes = 0;
  const uint32_t* path_offs = nullptr;

  // V1 tables
  const uint32_t* v1_trig_keys = nullptr;
  const uint32_t* v1_post_offs = nullptr;
  const uint32_t* v1_postings = nullptr;

  // V2 tables
  const DictionaryEntry* v2_dict = nullptr;
  const uint8_t* v2_postings = nullptr;
  uint64_t v2_postings_bytes = 0;
  uint32_t bitmap_words = 0;
  size_t bitmap_bytes = 0;

  // Snapshot tables
  const uint64_t* snapshot_offs = nullptr;
  const uint32_t* raw_sizes = nullptr;

  // Line accelerator tables (V2 optional)
  uint32_t la_num_trigrams = 0;
  uint32_t la_restart_stride = 128;
  uint32_t la_total_lines = 0;
  uint32_t la_total_restarts = 0;
  const uint32_t* la_doc_first_line = nullptr;
  const uint32_t* la_line_starts = nullptr;
  const LineAccelEntry* la_entries = nullptr;
  const LineRestart* la_restarts = nullptr;
  const uint8_t* la_postings = nullptr;
  uint64_t la_postings_bytes = 0;

  struct SectionRange {
    uint64_t start = 0;
    uint64_t end = 0;
  };

  uint64_t payload_end = 0;

  SectionRange check_table(uint64_t offset, uint64_t count, size_t elem_size, size_t align) const {
    require(offset <= payload_end && (offset % align) == 0 &&
            count <= (payload_end - offset) / elem_size,
            "Corrupt grep index: table out of bounds");
    return {offset, offset + count * elem_size};
  }

  static void check_no_overlaps(std::vector<SectionRange>& sections) {
    std::sort(sections.begin(), sections.end(), [](const SectionRange& a, const SectionRange& b) {
      return (a.start != b.start) ? (a.start < b.start) : (a.end < b.end);
    });
    for (size_t i = 1; i < sections.size(); ++i) {
      require(sections[i - 1].end <= sections[i].start, "Corrupt grep index: overlapping sections");
    }
  }

  explicit Impl(const std::string& index_path) {
    int ifd = ::open(index_path.c_str(), O_RDONLY | O_CLOEXEC);
    if (ifd < 0) throw std::runtime_error("Cannot open trigram index: " + index_path);
    struct stat ist{};
    if (::fstat(ifd, &ist) != 0 || !S_ISREG(ist.st_mode) ||
        ist.st_size < static_cast<off_t>(sizeof(HeaderV1))) {
      ::close(ifd);
      throw std::runtime_error("Corrupt trigram index: " + index_path);
    }
    file_size = static_cast<size_t>(ist.st_size);
    void* base = ::mmap(nullptr, file_size, PROT_READ, MAP_PRIVATE, ifd, 0);
    ::close(ifd);
    if (base == MAP_FAILED) throw std::runtime_error("mmap failed on index: " + index_path);

    mapping = {base, Unmap{file_size}};
    raw = static_cast<const uint8_t*>(base);

    if (file_size >= sizeof(HeaderV2) && std::memcmp(raw, "SPLMIDX2", 8) == 0) {
      init_v2();
    } else if (std::memcmp(raw, "SPLMIDX1", 8) == 0 || std::memcmp(raw, "SPLMSNP1", 8) == 0) {
      init_v1();
    } else {
      throw std::runtime_error("Corrupt grep index: unknown magic");
    }
  }

  void init_v1() {
    v2 = false;
    payload_end = file_size;
    const auto* hdr = reinterpret_cast<const HeaderV1*>(raw);
    is_snapshot = (std::memcmp(hdr->magic, "SPLMSNP1", 8) == 0);
    num_files = hdr->num_files;
    num_trigrams = hdr->num_trigrams;
    total_postings = hdr->total_postings;

    std::vector<SectionRange> sections;
    sections.reserve(8);
    sections.push_back({0, sizeof(HeaderV1)});
    sections.push_back(check_table(hdr->paths_off, hdr->paths_bytes, 1, 1));
    sections.push_back(check_table(hdr->path_offs_off, static_cast<uint64_t>(num_files) + 1ULL, 4, 4));
    sections.push_back(check_table(hdr->trig_keys_off, num_trigrams, 4, 4));
    sections.push_back(check_table(hdr->post_offs_off, static_cast<uint64_t>(num_trigrams) + 1ULL, 4, 4));
    sections.push_back(check_table(hdr->postings_off, total_postings, 4, 4));

    paths_blob = reinterpret_cast<const char*>(raw + hdr->paths_off);
    paths_bytes = hdr->paths_bytes;
    path_offs = reinterpret_cast<const uint32_t*>(raw + hdr->path_offs_off);
    v1_trig_keys = reinterpret_cast<const uint32_t*>(raw + hdr->trig_keys_off);
    v1_post_offs = reinterpret_cast<const uint32_t*>(raw + hdr->post_offs_off);
    v1_postings = reinterpret_cast<const uint32_t*>(raw + hdr->postings_off);

    require(path_offs[0] == 0 && path_offs[num_files] == paths_bytes);
    for (uint32_t i = 0; i < num_files; ++i) {
      require(path_offs[i] <= path_offs[i + 1] && path_offs[i + 1] <= paths_bytes);
    }

    require(v1_post_offs[0] == 0 && v1_post_offs[num_trigrams] == total_postings);
    for (uint32_t i = 0; i < num_trigrams; ++i) {
      if (i > 0) require(v1_trig_keys[i - 1] < v1_trig_keys[i], "Corrupt grep index: unsorted V1 dict");
      require(v1_post_offs[i] <= v1_post_offs[i + 1] && v1_post_offs[i + 1] <= total_postings);
    }

    if (is_snapshot) {
      const uint64_t post_end = hdr->postings_off + total_postings * 4ULL;
      require(post_end <= file_size - (align8(post_end) - post_end));
      const uint64_t table = align8(post_end);
      sections.push_back(check_table(table, static_cast<uint64_t>(num_files) + 1ULL, 8, 8));
      snapshot_offs = reinterpret_cast<const uint64_t*>(raw + table);
      const uint64_t data_start = table + (static_cast<uint64_t>(num_files) + 1ULL) * 8ULL;
      require(snapshot_offs[0] == data_start && snapshot_offs[num_files] == file_size);
      for (uint32_t i = 0; i < num_files; ++i) {
        require(snapshot_offs[i] <= snapshot_offs[i + 1] && snapshot_offs[i + 1] <= file_size);
        require(snapshot_offs[i + 1] - snapshot_offs[i] <= kMaxIndexFileBytes);
      }
      sections.push_back({snapshot_offs[0], snapshot_offs[num_files]});
    }

    check_no_overlaps(sections);
  }

  void init_v2() {
    v2 = true;
    const auto* hdr = reinterpret_cast<const HeaderV2*>(raw);
    require(hdr->header_bytes == sizeof(HeaderV2));
    require((hdr->flags & ~(kIndexFlagSnapshot | kIndexFlagLz4Snapshot | kIndexFlagLineAccel |
                            kIndexFlagChecksum)) == 0);
    require(hdr->file_bytes == file_size);

    const bool has_checksum = (hdr->flags & kIndexFlagChecksum) != 0;
    if (has_checksum) {
      require(file_size >= sizeof(HeaderV2) + sizeof(uint64_t), "Corrupt grep index: truncated checksum");
      payload_end = file_size - sizeof(uint64_t);
      const uint64_t expected_csum = load_u64_le(raw + payload_end);
      const uint64_t actual_csum = compute_index_checksum64(raw, static_cast<size_t>(payload_end));
      require(actual_csum == expected_csum, "Corrupt grep index: checksum mismatch");
    } else {
      payload_end = file_size;
    }

    is_snapshot = (hdr->flags & kIndexFlagSnapshot) != 0;
    is_lz4 = (hdr->flags & kIndexFlagLz4Snapshot) != 0;
    has_line_acc = (hdr->flags & kIndexFlagLineAccel) != 0;
    require(!is_lz4 || is_snapshot);
    require(!has_line_acc || is_snapshot);

    num_files = hdr->num_files;
    num_trigrams = hdr->num_trigrams;
    total_postings = hdr->total_postings;
    const uint64_t bw64 = (static_cast<uint64_t>(num_files) + 63ULL) / 64ULL;
    require(bw64 <= std::numeric_limits<uint32_t>::max(), "Corrupt grep index: bitmap overflow");
    bitmap_words = static_cast<uint32_t>(bw64);
    bitmap_bytes = static_cast<size_t>(bitmap_words) * sizeof(uint64_t);

    std::vector<SectionRange> sections;
    sections.reserve(16);
    sections.push_back({0, sizeof(HeaderV2)});
    if (has_checksum) {
      sections.push_back({payload_end, file_size});
    }

    sections.push_back(check_table(hdr->paths_off, hdr->paths_bytes, 1, 1));
    sections.push_back(check_table(hdr->path_offs_off, static_cast<uint64_t>(num_files) + 1ULL, 4, 4));
    sections.push_back(check_table(hdr->dict_off, static_cast<uint64_t>(num_trigrams) + 1ULL,
                                   sizeof(DictionaryEntry), 8));
    sections.push_back(check_table(hdr->postings_off, hdr->postings_bytes, 1, 1));

    paths_blob = reinterpret_cast<const char*>(raw + hdr->paths_off);
    paths_bytes = hdr->paths_bytes;
    path_offs = reinterpret_cast<const uint32_t*>(raw + hdr->path_offs_off);
    v2_dict = reinterpret_cast<const DictionaryEntry*>(raw + hdr->dict_off);
    v2_postings = raw + hdr->postings_off;
    v2_postings_bytes = hdr->postings_bytes;

    require(path_offs[0] == 0 && path_offs[num_files] == paths_bytes);
    for (uint32_t i = 0; i < num_files; ++i) {
      require(path_offs[i] < path_offs[i + 1] && path_offs[i + 1] <= paths_bytes);
      require(paths_blob[path_offs[i + 1] - 1] == '\0');
    }

    // Validate dictionary sentinel, strict sorting, codecs, df bounds, and monotonic posting slices
    require(v2_dict[num_trigrams].offset == v2_postings_bytes);
    for (uint32_t i = 0; i < num_trigrams; ++i) {
      const auto& entry = v2_dict[i];
      const uint32_t codec = entry.key_codec & 0xffu;
      require(codec <= 1u, "Corrupt grep index: invalid posting codec");
      require(entry.df <= num_files, "Corrupt grep index: df exceeds num_files");
      const uint64_t start = entry.offset;
      const uint64_t end = v2_dict[i + 1].offset;
      require(start <= end && end <= v2_postings_bytes, "Corrupt grep index: bad posting bounds");
      if (codec == 1u) {
        require(end - start == bitmap_bytes, "Corrupt grep index: bad bitmap size");
      }
      if (i > 0) {
        require((v2_dict[i - 1].key_codec >> 8) < (entry.key_codec >> 8),
                "Corrupt grep index: unsorted dictionary");
      }
    }

    if (is_snapshot) {
      if (is_lz4) {
        sections.push_back(check_table(hdr->raw_sizes_off, num_files, 4, 4));
        raw_sizes = reinterpret_cast<const uint32_t*>(raw + hdr->raw_sizes_off);
      }
      const auto snap_offs_sec =
          check_table(hdr->snapshot_offs_off, static_cast<uint64_t>(num_files) + 1ULL, 8, 8);
      sections.push_back(snap_offs_sec);
      snapshot_offs = reinterpret_cast<const uint64_t*>(raw + hdr->snapshot_offs_off);
      const uint64_t min_off = align8(snap_offs_sec.end);
      const uint64_t max_off = has_line_acc ? hdr->line_accel_off : payload_end;
      require(max_off <= payload_end);
      require(snapshot_offs[0] >= min_off && snapshot_offs[0] <= snapshot_offs[num_files] &&
              snapshot_offs[num_files] <= max_off);
      for (uint32_t i = 0; i < num_files; ++i) {
        require(snapshot_offs[i] <= snapshot_offs[i + 1] && snapshot_offs[i + 1] <= max_off);
        const uint64_t stored_sz = snapshot_offs[i + 1] - snapshot_offs[i];
        if (is_lz4) {
          require(raw_sizes[i] <= kMaxIndexFileBytes, "Corrupt grep index: raw_size exceeds limit");
          require(stored_sz <= raw_sizes[i]);
        } else {
          require(stored_sz <= kMaxIndexFileBytes, "Corrupt grep index: snapshot doc exceeds limit");
        }
      }
      sections.push_back({snapshot_offs[0], snapshot_offs[num_files]});
    }

    if (has_line_acc) {
      sections.push_back(check_table(hdr->line_accel_off, 1, sizeof(LineAccelHeader), 8));
      const auto* lh = reinterpret_cast<const LineAccelHeader*>(raw + hdr->line_accel_off);
      require(lh->restart_stride > 0 && (lh->restart_stride & (lh->restart_stride - 1u)) == 0);
      la_num_trigrams = lh->num_trigrams;
      la_restart_stride = lh->restart_stride;
      la_total_lines = lh->total_lines;
      la_total_restarts = lh->total_restarts;

      require(static_cast<uint64_t>(la_total_lines) + static_cast<uint64_t>(num_files) <=
                  std::numeric_limits<uint32_t>::max(),
              "Corrupt line accel: total_lines overflow");

      sections.push_back(check_table(lh->doc_first_line_off, static_cast<uint64_t>(num_files) + 1ULL, 4, 4));
      sections.push_back(check_table(lh->line_starts_off, static_cast<uint64_t>(la_total_lines) + num_files, 4, 4));
      sections.push_back(check_table(lh->entries_off, la_num_trigrams, sizeof(LineAccelEntry), 8));
      sections.push_back(check_table(lh->restarts_off, la_total_restarts, sizeof(LineRestart), 8));
      sections.push_back(check_table(lh->postings_off, lh->postings_bytes, 1, 1));

      la_doc_first_line = reinterpret_cast<const uint32_t*>(raw + lh->doc_first_line_off);
      la_line_starts = reinterpret_cast<const uint32_t*>(raw + lh->line_starts_off);
      la_entries = reinterpret_cast<const LineAccelEntry*>(raw + lh->entries_off);
      la_restarts = reinterpret_cast<const LineRestart*>(raw + lh->restarts_off);
      la_postings = raw + lh->postings_off;
      la_postings_bytes = lh->postings_bytes;

      require(la_doc_first_line[0] == 0 && la_doc_first_line[num_files] == la_total_lines);
      for (uint32_t d = 0; d < num_files; ++d) {
        require(la_doc_first_line[d] <= la_doc_first_line[d + 1]);
        const uint32_t n_lines = la_doc_first_line[d + 1] - la_doc_first_line[d];
        const uint32_t base_idx = la_doc_first_line[d] + d;
        const uint32_t raw_len = is_lz4
            ? raw_sizes[d]
            : static_cast<uint32_t>(snapshot_offs[d + 1] - snapshot_offs[d]);
        require(la_line_starts[base_idx] == 0, "Corrupt line accel: first line_start nonzero");
        for (uint32_t k = 0; k < n_lines; ++k) {
          const uint32_t start = la_line_starts[base_idx + k];
          const uint32_t next_v = la_line_starts[base_idx + k + 1];
          require(next_v > start && (next_v - 1u) <= raw_len,
                  "Corrupt line accel: line_starts out of bounds");
        }
      }
      for (uint32_t i = 0; i < la_num_trigrams; ++i) {
        const auto& e = la_entries[i];
        require(e.payload_off <= e.payload_end && e.payload_end <= la_postings_bytes);
        require(static_cast<uint64_t>(e.restart_begin) + e.restart_count <= la_total_restarts);
        if (i > 0) require(la_entries[i - 1].raw_trigram < e.raw_trigram);
        if (e.count > 0) require(e.restart_count > 0, "Corrupt line accel: missing restarts");
        const uint64_t entry_payload_len = e.payload_end - e.payload_off;
        for (uint32_t r = 0; r < e.restart_count; ++r) {
          const auto& cur_r = la_restarts[e.restart_begin + r];
          require(cur_r.byte_off <= entry_payload_len, "Corrupt line accel: restart byte_off out of bounds");
          require(cur_r.line_id < la_total_lines, "Corrupt line accel: restart line_id out of bounds");
          if (r > 0) {
            const auto& prev_r = la_restarts[e.restart_begin + r - 1];
            require(prev_r.line_id < cur_r.line_id, "Corrupt line accel: non-monotonic restart line_id");
            require(prev_r.byte_off < cur_r.byte_off, "Corrupt line accel: non-monotonic restart byte_off");
          }
        }
      }
    }

    check_no_overlaps(sections);
  }

  std::string_view get_path(uint32_t doc) const noexcept {
    if (doc >= num_files) return {};
    const uint32_t s = path_offs[doc];
    const uint32_t e = path_offs[doc + 1];
    const size_t len = v2 ? static_cast<size_t>(e - s - 1) : static_cast<size_t>(e - s);
    return {paths_blob + s, len};
  }

  // Lookup trigram in V2 dictionary (returns entry index, or -1 if absent)
  int64_t lookup_v2(uint32_t raw_trig) const {
    if (num_trigrams == 0) return -1;
    const uint32_t pk = permute_trigram(raw_trig);
    size_t b = 0;
    size_t len = num_trigrams;
    while (len > 1) {
      const size_t half = len >> 1;
      b += ((v2_dict[b + half].key_codec >> 8) <= pk) ? half : 0;
      len -= half;
    }
    if ((v2_dict[b].key_codec >> 8) != pk) return -1;
    const uint32_t codec = v2_dict[b].key_codec & 0xffu;
    require(codec <= 1u, "Corrupt grep index: invalid posting codec");
    const uint64_t start = v2_dict[b].offset;
    const uint64_t end = v2_dict[b + 1].offset;
    require(start <= end && end <= v2_postings_bytes, "Corrupt grep index: bad posting bounds");
    if (codec == 1u) {
      require(end - start == bitmap_bytes, "Corrupt grep index: bad bitmap size");
    }
    return static_cast<int64_t>(b);
  }

  // Lookup trigram in V1 dictionary (returns entry index, or -1 if absent)
  int64_t lookup_v1(uint32_t raw_trig) const {
    if (num_trigrams == 0) return -1;
    size_t b = 0;
    size_t len = num_trigrams;
    while (len > 1) {
      const size_t half = len >> 1;
      b += (v1_trig_keys[b + half] <= raw_trig) ? half : 0;
      len -= half;
    }
    if (v1_trig_keys[b] != raw_trig) return -1;
    const uint32_t start = v1_post_offs[b];
    const uint32_t end = v1_post_offs[b + 1];
    require(start <= end && end <= total_postings, "Corrupt grep index: bad V1 posting bounds");
    return static_cast<int64_t>(b);
  }

  void decode_v2_varint(size_t dict_idx, std::vector<uint32_t>& out) const {
    const auto& entry = v2_dict[dict_idx];
    require(entry.df <= num_files, "Corrupt grep index: df exceeds num_files");
    const uint8_t* p = v2_postings + entry.offset;
    const uint8_t* const end = v2_postings + v2_dict[dict_idx + 1].offset;
    out.clear();
    out.reserve(entry.df);
    uint32_t doc = 0;
    bool first = true;
    while (p < end) {
      require(out.size() < entry.df, "Corrupt grep index: posting count exceeds df");
      uint32_t gap = 0;
      require(read_uvarint(p, end, gap) && gap >= 1u, "Corrupt grep index: invalid varint gap");
      if (first) {
        doc = gap - 1u;
        first = false;
      } else {
        require(gap <= num_files && doc < num_files - gap, "Corrupt grep index: doc_id overflow");
        doc += gap;
      }
      require(doc < num_files, "Corrupt grep index: doc_id out of range");
      out.push_back(doc);
    }
    require(out.size() == entry.df, "Corrupt grep index: df mismatch");
  }

  void filter_by_v2_varint(std::vector<uint32_t>& cur, size_t dict_idx) const {
    if (cur.empty()) return;
    const auto& entry = v2_dict[dict_idx];
    require(entry.df <= num_files, "Corrupt grep index: df exceeds num_files");
    const uint8_t* p = v2_postings + entry.offset;
    const uint8_t* const end = v2_postings + v2_dict[dict_idx + 1].offset;
    std::vector<uint32_t> out;
    out.reserve(std::min<size_t>(cur.size(), entry.df));
    size_t ci = 0;
    uint32_t doc = 0;
    uint32_t seen_cnt = 0;
    bool first = true;
    while (p < end) {
      require(seen_cnt < entry.df, "Corrupt grep index: posting count exceeds df");
      uint32_t gap = 0;
      require(read_uvarint(p, end, gap) && gap >= 1u, "Corrupt grep index: invalid varint gap");
      if (first) {
        doc = gap - 1u;
        first = false;
      } else {
        require(gap <= num_files && doc < num_files - gap, "Corrupt grep index: doc_id overflow");
        doc += gap;
      }
      require(doc < num_files, "Corrupt grep index: doc_id out of range");
      ++seen_cnt;
      while (ci < cur.size() && cur[ci] < doc) ++ci;
      if (ci < cur.size() && cur[ci] == doc) {
        out.push_back(doc);
        ++ci;
      }
    }
    require(seen_cnt == entry.df, "Corrupt grep index: df mismatch");
    cur.swap(out);
  }

  const uint8_t* bitmap_ptr(size_t dict_idx) const noexcept {
    return v2_postings + v2_dict[dict_idx].offset;
  }

  inline uint64_t load_bm_word(const uint8_t* bm, uint32_t word_idx) const noexcept {
    uint64_t w = 0;
    std::memcpy(&w, bm + static_cast<size_t>(word_idx) * 8u, 8);
    return w;
  }

  void filter_by_v2_bitmap(std::vector<uint32_t>& cur, size_t dict_idx) const noexcept {
    const uint8_t* bm = bitmap_ptr(dict_idx);
    size_t write = 0;
    for (uint32_t doc : cur) {
      const uint64_t w = load_bm_word(bm, doc >> 6);
      if ((w >> (doc & 63u)) & 1ULL) cur[write++] = doc;
    }
    cur.resize(write);
  }

  void extract_bitmap_docs(const std::vector<uint64_t>& words, std::vector<uint32_t>& out) const {
    out.clear();
    for (uint32_t wi = 0; wi < bitmap_words; ++wi) {
      uint64_t w = words[wi];
      while (w != 0) {
        const unsigned bit = static_cast<unsigned>(__builtin_ctzll(w));
        const uint32_t doc = (wi << 6) | bit;
        if (doc < num_files) out.push_back(doc);
        w &= (w - 1ULL);
      }
    }
  }

  std::vector<uint32_t> all_docs() const {
    std::vector<uint32_t> out(num_files);
    for (uint32_t i = 0; i < num_files; ++i) out[i] = i;
    return out;
  }

  std::vector<uint32_t> literal_candidates(std::string_view pattern) const {
    if (pattern.size() < 3) return all_docs();

    std::vector<uint32_t> qtrigs;
    qtrigs.reserve(pattern.size() - 2);
    for (size_t i = 0; i + 2 < pattern.size(); ++i) {
      qtrigs.push_back(pack_trigram_lower(static_cast<uint8_t>(pattern[i]),
                                          static_cast<uint8_t>(pattern[i + 1]),
                                          static_cast<uint8_t>(pattern[i + 2])));
    }
    std::sort(qtrigs.begin(), qtrigs.end());
    qtrigs.erase(std::unique(qtrigs.begin(), qtrigs.end()), qtrigs.end());

    if (!v2) {
      struct Slice {
        const uint32_t* ptr;
        size_t len;
      };
      std::vector<Slice> slices;
      slices.reserve(qtrigs.size());
      for (uint32_t tk : qtrigs) {
        const int64_t idx = lookup_v1(tk);
        if (idx < 0) return {};
        const uint32_t s = v1_post_offs[idx];
        const uint32_t e = v1_post_offs[idx + 1];
        slices.push_back({v1_postings + s, static_cast<size_t>(e - s)});
      }
      if (slices.empty()) return {};
      std::sort(slices.begin(), slices.end(),
                [](const Slice& a, const Slice& b) { return a.len < b.len; });
      for (const auto& sl : slices) {
        for (size_t k = 0; k < sl.len; ++k) {
          require(sl.ptr[k] < num_files, "Corrupt grep index: V1 doc_id out of range");
          if (k > 0) require(sl.ptr[k - 1] < sl.ptr[k], "Corrupt grep index: unsorted V1 postings");
        }
      }
      std::vector<uint32_t> cands(slices[0].ptr, slices[0].ptr + slices[0].len);
      for (size_t i = 1; i < slices.size() && !cands.empty(); ++i) {
        intersect_sorted_u32(cands, slices[i].ptr, slices[i].len);
      }
      return cands;
    }

    // V2 adaptive posting intersection: separate sparse varints and dense bitmaps!
    std::vector<size_t> sparse_idxs;
    std::vector<size_t> bitmap_idxs;
    sparse_idxs.reserve(qtrigs.size());
    bitmap_idxs.reserve(qtrigs.size());
    for (uint32_t tk : qtrigs) {
      const int64_t idx = lookup_v2(tk);
      if (idx < 0) return {};
      if ((v2_dict[idx].key_codec & 0xffu) == 1u) {
        bitmap_idxs.push_back(static_cast<size_t>(idx));
      } else {
        sparse_idxs.push_back(static_cast<size_t>(idx));
      }
    }

    std::vector<uint32_t> cands;
    if (!sparse_idxs.empty()) {
      std::sort(sparse_idxs.begin(), sparse_idxs.end(),
                [&](size_t a, size_t b) { return v2_dict[a].df < v2_dict[b].df; });
      decode_v2_varint(sparse_idxs[0], cands);
      // Apply O(1)-per-doc bitmap filters first!
      for (size_t bidx : bitmap_idxs) {
        if (cands.empty()) break;
        filter_by_v2_bitmap(cands, bidx);
      }
      // Then remaining sparse varint lists
      for (size_t i = 1; i < sparse_idxs.size() && !cands.empty(); ++i) {
        filter_by_v2_varint(cands, sparse_idxs[i]);
      }
      return cands;
    }

    if (bitmap_idxs.empty()) return {};

    // Pure dense bitmap intersection: wordwise uint64 AND directly over mmap!
    std::vector<uint64_t> acc(bitmap_words);
    const uint8_t* bm0 = bitmap_ptr(bitmap_idxs[0]);
    for (uint32_t wi = 0; wi < bitmap_words; ++wi) acc[wi] = load_bm_word(bm0, wi);
    for (size_t i = 1; i < bitmap_idxs.size(); ++i) {
      const uint8_t* bmi = bitmap_ptr(bitmap_idxs[i]);
      uint64_t any = 0;
      for (uint32_t wi = 0; wi < bitmap_words; ++wi) {
        acc[wi] &= load_bm_word(bmi, wi);
        any |= acc[wi];
      }
      if (any == 0) return {};
    }
    extract_bitmap_docs(acc, cands);
    return cands;
  }

  std::vector<uint32_t> evaluate(const TrigramQuery& q) const {
    if (q.kind == TrigramQuery::All) return all_docs();
    if (q.kind == TrigramQuery::Literal) return literal_candidates(q.literal);
    if (q.children.empty()) return all_docs();

    auto docs = evaluate(q.children.front());
    for (size_t i = 1; i < q.children.size(); ++i) {
      if (q.kind == TrigramQuery::And && docs.empty()) break;
      auto other = evaluate(q.children[i]);
      if (q.kind == TrigramQuery::And) {
        if (docs.size() > other.size()) docs.swap(other);
        intersect_sorted_u32(docs, other.data(), other.size());
      } else {
        std::vector<uint32_t> merged;
        merged.reserve(docs.size() + other.size());
        std::set_union(docs.begin(), docs.end(), other.begin(), other.end(), std::back_inserter(merged));
        docs.swap(merged);
      }
    }
    return docs;
  }

  // Line accelerator lookup (binary search over sorted la_entries by raw_trigram)
  int64_t lookup_line_accel(uint32_t raw_trig) const noexcept {
    if (!has_line_acc || la_num_trigrams == 0) return -1;
    size_t b = 0;
    size_t len = la_num_trigrams;
    while (len > 1) {
      const size_t half = len >> 1;
      b += (la_entries[b + half].raw_trigram <= raw_trig) ? half : 0;
      len -= half;
    }
    return (la_entries[b].raw_trigram == raw_trig) ? static_cast<int64_t>(b) : -1;
  }

  // Decode all global line_ids in [first_lid, end_lid) for accel entry `aidx` into `out` (1-based doc lines)
  void decode_line_range(uint32_t aidx, uint32_t first_lid, uint32_t end_lid,
                         std::vector<uint32_t>& out) const {
    require(aidx < la_num_trigrams, "Corrupt line accel: entry index out of bounds");
    const auto& e = la_entries[aidx];
    if (e.count == 0 || e.restart_count == 0 || first_lid >= end_lid) return;

    const LineRestart* rs = la_restarts + e.restart_begin;
    const uint32_t rcnt = e.restart_count;

    // Quick range reject: if first_lid is after the last line? We know rs[0].line_id is min line_id.
    if (end_lid <= rs[0].line_id) return;

    // Find last restart block whose starting line_id <= first_lid
    size_t rb = 0;
    size_t rlen = rcnt;
    while (rlen > 1) {
      const size_t half = rlen >> 1;
      rb += (rs[rb + half].line_id <= first_lid) ? half : 0;
      rlen -= half;
    }

    const uint8_t* const base = la_postings + e.payload_off;
    const uint8_t* const pend = la_postings + e.payload_end;
    const uint64_t payload_len = static_cast<uint64_t>(pend - base);
    require(rs[rb].byte_off <= payload_len, "Corrupt line accel restart offset");
    const uint8_t* p = base + rs[rb].byte_off;
    require(p <= pend, "Corrupt line accel restart offset");

    uint32_t cur_block = static_cast<uint32_t>(rb);
    uint32_t in_block = 0;
    uint32_t lid = 0;

    while (p < pend) {
      uint32_t gap = 0;
      require(read_uvarint(p, pend, gap) && gap >= 1u, "Corrupt line accel varint");
      if (in_block == 0) {
        lid = gap - 1u;
        require(lid == rs[cur_block].line_id, "Corrupt line accel: restart line_id mismatch");
      } else {
        require(gap <= std::numeric_limits<uint32_t>::max() - lid, "Corrupt line accel: line_id overflow");
        lid += gap;
      }
      require(lid < la_total_lines, "Corrupt line accel: line_id out of range");
      if (lid >= end_lid) break;
      if (lid >= first_lid) {
        out.push_back((lid - first_lid) + 1u);
      }
      ++in_block;
      if (in_block == la_restart_stride) {
        in_block = 0;
        ++cur_block;
        if (cur_block >= rcnt) break;
        require(rs[cur_block].byte_off <= payload_len, "Corrupt line accel restart offset");
        p = base + rs[cur_block].byte_off;
        require(p <= pend, "Corrupt line accel restart offset");
      }
    }
  }
};

// ============================================================================
// IndexReader Public Methods
// ============================================================================
IndexReader::IndexReader(const std::string& index_path) : impl_(std::make_unique<Impl>(index_path)) {}
IndexReader::~IndexReader() = default;
IndexReader::IndexReader(IndexReader&&) noexcept = default;
IndexReader& IndexReader::operator=(IndexReader&&) noexcept = default;

bool IndexReader::is_v2() const noexcept { return impl_->v2; }
bool IndexReader::snapshot() const noexcept { return impl_->is_snapshot; }
bool IndexReader::compressed_snapshot() const noexcept { return impl_->is_lz4; }
bool IndexReader::has_line_accel() const noexcept { return impl_->has_line_acc; }
uint32_t IndexReader::num_files() const noexcept { return impl_->num_files; }
uint32_t IndexReader::num_trigrams() const noexcept { return impl_->num_trigrams; }
uint64_t IndexReader::total_postings() const noexcept { return impl_->total_postings; }
bool IndexReader::paths_nul_terminated() const noexcept { return impl_->v2; }

std::string_view IndexReader::path(uint32_t doc) const noexcept {
  return impl_->get_path(doc);
}

ByteView IndexReader::text(uint32_t doc, DecodeScratch& scratch) const {
  require(impl_->is_snapshot && doc < impl_->num_files, "Snapshot text unavailable");
  const uint64_t s = impl_->snapshot_offs[doc];
  const uint64_t e = impl_->snapshot_offs[doc + 1];
  const size_t stored_len = static_cast<size_t>(e - s);
  if (!impl_->is_lz4) {
    return {impl_->raw + s, stored_len};
  }
  const size_t raw_len = impl_->raw_sizes[doc];
  if (stored_len == raw_len) {
    // Stored uncompressed (incompressible or < 16 bytes) -> zero-copy!
    return {impl_->raw + s, raw_len};
  }
  scratch.buf.resize(raw_len);
  lz4_decompress_block(impl_->raw + s, stored_len, scratch.buf.data(), raw_len);
  return {scratch.buf.data(), raw_len};
}

std::vector<uint32_t> IndexReader::literal_candidates(std::string_view pattern) const {
  return impl_->literal_candidates(pattern);
}

std::vector<uint32_t> IndexReader::evaluate(const TrigramQuery& q) const {
  return impl_->evaluate(q);
}

uint32_t IndexReader::doc_freq(uint32_t raw_trigram) const noexcept {
  try {
    if (impl_->v2) {
      const int64_t idx = impl_->lookup_v2(raw_trigram);
      return (idx >= 0) ? impl_->v2_dict[idx].df : 0u;
    }
    const int64_t idx = impl_->lookup_v1(raw_trigram);
    return (idx >= 0) ? (impl_->v1_post_offs[idx + 1] - impl_->v1_post_offs[idx]) : 0u;
  } catch (...) {
    return 0u;
  }
}

LineQueryPlan IndexReader::prepare_line_plan(std::string_view literal) const {
  LineQueryPlan plan;
  if (!impl_->has_line_acc || literal.size() < 3) return plan;

  for (size_t i = 0; i + 2 < literal.size(); ++i) {
    const uint32_t tk = pack_trigram_lower(static_cast<uint8_t>(literal[i]),
                                           static_cast<uint8_t>(literal[i + 1]),
                                           static_cast<uint8_t>(literal[i + 2]));
    const int64_t aidx = impl_->lookup_line_accel(tk);
    if (aidx >= 0) plan.accel_indices.push_back(static_cast<uint32_t>(aidx));
  }
  if (plan.accel_indices.empty()) return plan;

  std::sort(plan.accel_indices.begin(), plan.accel_indices.end());
  plan.accel_indices.erase(std::unique(plan.accel_indices.begin(), plan.accel_indices.end()),
                           plan.accel_indices.end());
  std::sort(plan.accel_indices.begin(), plan.accel_indices.end(),
            [&](uint32_t a, uint32_t b) { return impl_->la_entries[a].count < impl_->la_entries[b].count; });
  plan.is_and = true;
  return plan;
}

LineQueryPlan IndexReader::prepare_line_plan(const TrigramQuery& q) const {
  LineQueryPlan plan;
  if (!impl_->has_line_acc) return plan;
  if (q.kind == TrigramQuery::All) return plan;
  if (q.kind == TrigramQuery::Literal) return prepare_line_plan(q.literal);

  if (q.kind == TrigramQuery::And) {
    for (const auto& ch : q.children) {
      auto sub = prepare_line_plan(ch);
      if (sub.active() && sub.is_and) {
        plan.accel_indices.insert(plan.accel_indices.end(),
                                  sub.accel_indices.begin(), sub.accel_indices.end());
      }
    }
    if (plan.accel_indices.empty()) return plan;
    std::sort(plan.accel_indices.begin(), plan.accel_indices.end());
    plan.accel_indices.erase(std::unique(plan.accel_indices.begin(), plan.accel_indices.end()),
                             plan.accel_indices.end());
    std::sort(plan.accel_indices.begin(), plan.accel_indices.end(),
              [&](uint32_t a, uint32_t b) { return impl_->la_entries[a].count < impl_->la_entries[b].count; });
    plan.is_and = true;
    return plan;
  }

  // TrigramQuery::Or: valid ONLY if EVERY branch yields an accelerated superset!
  if (q.kind == TrigramQuery::Or && !q.children.empty() && q.children.size() <= 8) {
    std::vector<uint32_t> union_idxs;
    for (const auto& ch : q.children) {
      auto sub = prepare_line_plan(ch);
      if (!sub.active()) return {};
      if (sub.is_and) {
        // Pick the single rarest required trigram for this branch
        union_idxs.push_back(sub.accel_indices.front());
      } else {
        union_idxs.insert(union_idxs.end(), sub.accel_indices.begin(), sub.accel_indices.end());
      }
    }
    if (union_idxs.size() > 8) return {};
    std::sort(union_idxs.begin(), union_idxs.end());
    union_idxs.erase(std::unique(union_idxs.begin(), union_idxs.end()), union_idxs.end());
    plan.accel_indices = std::move(union_idxs);
    plan.is_and = false;
    return plan;
  }
  return {};
}

bool IndexReader::collect_candidate_lines(const LineQueryPlan& plan,
                                          uint32_t doc,
                                          std::vector<uint32_t>& line_nos_out) const {
  if (!impl_->has_line_acc || !plan.active() || doc >= impl_->num_files) return false;
  line_nos_out.clear();
  const uint32_t first_lid = impl_->la_doc_first_line[doc];
  const uint32_t end_lid = impl_->la_doc_first_line[doc + 1];
  if (first_lid >= end_lid) return true;  // empty file -> 0 candidate lines

  if (plan.is_and) {
    impl_->decode_line_range(plan.accel_indices[0], first_lid, end_lid, line_nos_out);
    if (line_nos_out.size() > 16 && plan.accel_indices.size() >= 2) {
      std::vector<uint32_t> second;
      second.reserve(line_nos_out.size());
      impl_->decode_line_range(plan.accel_indices[1], first_lid, end_lid, second);
      intersect_sorted_u32(line_nos_out, second.data(), second.size());
    }
  } else {
    for (uint32_t aidx : plan.accel_indices) {
      impl_->decode_line_range(aidx, first_lid, end_lid, line_nos_out);
    }
    std::sort(line_nos_out.begin(), line_nos_out.end());
    line_nos_out.erase(std::unique(line_nos_out.begin(), line_nos_out.end()), line_nos_out.end());
  }
  return true;
}

ByteSpan IndexReader::line_bounds(uint32_t doc, uint32_t line_no_1based) const noexcept {
  if (!impl_->has_line_acc || doc >= impl_->num_files || line_no_1based == 0) return {0, 0};
  const uint32_t n_lines = impl_->la_doc_first_line[doc + 1] - impl_->la_doc_first_line[doc];
  if (line_no_1based > n_lines) return {0, 0};
  const uint32_t base = impl_->la_doc_first_line[doc] + doc;
  const uint32_t idx = base + (line_no_1based - 1u);
  return {impl_->la_line_starts[idx], impl_->la_line_starts[idx + 1] - 1u};
}

}  // namespace splm::fast::detail
