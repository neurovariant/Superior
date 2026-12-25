#include "splm/server/blob_store.hpp"

#include <algorithm>
#include <bit>
#include <cctype>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <exception>
#include <fcntl.h>
#include <iterator>
#include <stdexcept>
#include <sys/mman.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <zstd.h>

namespace splm::server {
namespace {

constexpr char kBlobMetaMagic[8] = {'S', 'P', 'L', 'M', 'B', 'L', 'B', '1'};
constexpr char kBlobSegMagic[8] = {'S', 'P', 'L', 'M', 'S', 'E', 'G', '1'};
constexpr char kTrigramMagic[8] = {'S', 'P', 'L', 'M', 'T', 'R', 'G', '1'};
constexpr uint32_t kFormatVersion = 1;
constexpr uint32_t kSegFlagZstd = 1u << 0u;

constexpr size_t kMetaHeaderBytes = 64;
constexpr size_t kMetaBlobEntryBytes = 56;
constexpr size_t kMetaSymbolEntryBytes = 16;

constexpr size_t kTrigramHeaderBytes = 48;
constexpr size_t kTrigramDirEntryBytes = 16;
constexpr uint32_t kPostingFlagBitset = 1u << 31u;
constexpr uint32_t kPostingFreqMask = 0x7FFFFFFFu;

constexpr uint64_t kXxhPrime1 = 11400714785074694791ULL;
constexpr uint64_t kXxhPrime2 = 14029467366897019727ULL;
constexpr uint64_t kXxhPrime3 = 1609587929392839161ULL;
constexpr uint64_t kXxhPrime4 = 9650029242287828579ULL;
constexpr uint64_t kXxhPrime5 = 2870177450012600261ULL;
constexpr uint64_t kChecksumSeed = 0x53504C4D32303236ULL;

inline uint16_t read_le16(const uint8_t* p) noexcept {
  uint16_t v = 0;
  std::memcpy(&v, p, sizeof(v));
  return v;
}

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

inline void write_le16(uint8_t* p, uint16_t v) noexcept {
  std::memcpy(p, &v, sizeof(v));
}

inline void write_le32(uint8_t* p, uint32_t v) noexcept {
  std::memcpy(p, &v, sizeof(v));
}

inline void write_le64(uint8_t* p, uint64_t v) noexcept {
  std::memcpy(p, &v, sizeof(v));
}

inline void append_le16(std::vector<uint8_t>& buf, uint16_t v) {
  const size_t pos = buf.size();
  buf.resize(pos + sizeof(v));
  write_le16(buf.data() + pos, v);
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
    if (shift >= 35u) {
      return false;
    }
  }
  return false;
}

inline uint64_t xxh64_round(uint64_t acc, uint64_t input) noexcept {
  acc += input * kXxhPrime2;
  acc = std::rotl(acc, 31);
  acc *= kXxhPrime1;
  return acc;
}

inline uint64_t xxh64_merge_round(uint64_t acc, uint64_t val) noexcept {
  val = xxh64_round(0, val);
  acc ^= val;
  acc = acc * kXxhPrime1 + kXxhPrime4;
  return acc;
}

inline bool should_use_bitset(uint32_t doc_freq, uint32_t num_blobs) noexcept {
  return num_blobs >= 64u &&
         static_cast<uint64_t>(doc_freq) * 8ULL >=
             static_cast<uint64_t>(num_blobs);
}

inline uint32_t bitset_word_count(uint32_t num_blobs) noexcept {
  return (num_blobs + 63u) / 64u;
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
    throw std::runtime_error("negative file size for " + path.string());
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

class MmapFile {
 public:
  MmapFile() = default;
  ~MmapFile() { reset(); }

  MmapFile(const MmapFile&) = delete;
  MmapFile& operator=(const MmapFile&) = delete;

  MmapFile(MmapFile&& other) noexcept
      : data_(other.data_), size_(other.size_) {
    other.data_ = nullptr;
    other.size_ = 0;
  }

  MmapFile& operator=(MmapFile&& other) noexcept {
    if (this != &other) {
      reset();
      data_ = other.data_;
      size_ = other.size_;
      other.data_ = nullptr;
      other.size_ = 0;
    }
    return *this;
  }

  void open_readonly(const std::filesystem::path& path) {
    reset();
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
      throw std::runtime_error("invalid negative size for " + path.string());
    }
    const size_t sz = static_cast<size_t>(st.st_size);
    if (sz == 0) {
      ::close(fd);
      return;
    }
    void* p = ::mmap(nullptr, sz, PROT_READ, MAP_SHARED, fd, 0);
    const int err = errno;
    ::close(fd);
    if (p == MAP_FAILED) {
      throw std::runtime_error("mmap(" + path.string() +
                               ") failed: " + std::strerror(err));
    }
    data_ = static_cast<const uint8_t*>(p);
    size_ = sz;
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

struct PackedSymbol {
  uint32_t name_offset = 0;
  uint16_t name_len = 0;
  SymbolKind kind = SymbolKind::Function;
  uint32_t line = 0;
  uint32_t col = 0;
};

struct ThreadZstdDCtx {
  ZSTD_DCtx* ctx = nullptr;
  ThreadZstdDCtx() : ctx(ZSTD_createDCtx()) {}
  ~ThreadZstdDCtx() {
    if (ctx != nullptr) {
      ZSTD_freeDCtx(ctx);
    }
  }
  ThreadZstdDCtx(const ThreadZstdDCtx&) = delete;
  ThreadZstdDCtx& operator=(const ThreadZstdDCtx&) = delete;
};

struct ZstdCCtxGuard {
  ZSTD_CCtx* ctx = nullptr;
  ZstdCCtxGuard() : ctx(ZSTD_createCCtx()) {}
  ~ZstdCCtxGuard() {
    if (ctx != nullptr) {
      ZSTD_freeCCtx(ctx);
    }
  }
  ZstdCCtxGuard(const ZstdCCtxGuard&) = delete;
  ZstdCCtxGuard& operator=(const ZstdCCtxGuard&) = delete;
};

struct TrigramDirEntry {
  uint32_t trigram = 0;
  uint32_t doc_freq = 0;
  bool is_bitset = false;
  uint64_t offset = 0;
  uint64_t byte_len = 0;
};

inline TrigramDirEntry read_dir_entry(const uint8_t* dir_base,
                                      uint32_t idx,
                                      uint32_t num_trigrams,
                                      uint64_t postings_bytes) noexcept {
  const uint8_t* p = dir_base + static_cast<size_t>(idx) * kTrigramDirEntryBytes;
  TrigramDirEntry e;
  e.trigram = read_le32(p);
  const uint32_t df_flags = read_le32(p + 4);
  e.is_bitset = (df_flags & kPostingFlagBitset) != 0u;
  e.doc_freq = df_flags & kPostingFreqMask;
  e.offset = read_le64(p + 8);
  const uint64_t next_off =
      (idx + 1u < num_trigrams)
          ? read_le64(dir_base +
                      static_cast<size_t>(idx + 1u) * kTrigramDirEntryBytes + 8)
          : postings_bytes;
  e.byte_len = next_off - e.offset;
  return e;
}

std::optional<TrigramDirEntry> lookup_trigram(const uint8_t* dir_base,
                                              uint32_t num_trigrams,
                                              uint64_t postings_bytes,
                                              uint32_t trigram) noexcept {
  uint32_t lo = 0;
  uint32_t hi = num_trigrams;
  while (lo < hi) {
    const uint32_t mid = lo + (hi - lo) / 2u;
    const uint32_t mid_t =
        read_le32(dir_base + static_cast<size_t>(mid) * kTrigramDirEntryBytes);
    if (mid_t < trigram) {
      lo = mid + 1u;
    } else if (mid_t > trigram) {
      hi = mid;
    } else {
      return read_dir_entry(dir_base, mid, num_trigrams, postings_bytes);
    }
  }
  return std::nullopt;
}

void decode_posting_list(const TrigramDirEntry& e,
                         const uint8_t* postings_base,
                         uint32_t num_blobs,
                         std::vector<BlobId>& out) {
  out.clear();
  out.reserve(e.doc_freq);
  const uint8_t* p = postings_base + e.offset;
  if (e.is_bitset) {
    const uint32_t nwords = bitset_word_count(num_blobs);
    for (uint32_t w = 0; w < nwords; ++w) {
      uint64_t word = read_le64(p + static_cast<size_t>(w) * 8u);
      while (word != 0ULL) {
        const unsigned bit = static_cast<unsigned>(std::countr_zero(word));
        const uint32_t id = (w << 6u) + bit;
        if (id < num_blobs) {
          out.push_back(id);
        }
        word &= (word - 1ULL);
      }
    }
  } else {
    size_t pos = 0;
    const size_t len = static_cast<size_t>(e.byte_len);
    uint32_t prev = 0;
    for (uint32_t i = 0; i < e.doc_freq; ++i) {
      uint32_t delta = 0;
      if (!read_varint(p, len, pos, delta)) {
        throw std::runtime_error("corrupt delta-varint posting list");
      }
      const uint32_t id = (i == 0u) ? delta : (prev + delta + 1u);
      if (id >= num_blobs) {
        throw std::runtime_error("posting id out of range");
      }
      out.push_back(id);
      prev = id;
    }
  }
}

void encode_posting_list(const std::vector<BlobId>& ids,
                         uint32_t num_blobs,
                         bool& out_is_bitset,
                         std::vector<uint8_t>& postings_buf) {
  const uint32_t df = static_cast<uint32_t>(ids.size());
  out_is_bitset = should_use_bitset(df, num_blobs);
  if (out_is_bitset) {
    const uint32_t nwords = bitset_word_count(num_blobs);
    const size_t start = postings_buf.size();
    postings_buf.resize(start + static_cast<size_t>(nwords) * 8u, 0u);
    uint8_t* dst = postings_buf.data() + start;
    for (const BlobId id : ids) {
      const size_t w = static_cast<size_t>(id >> 6u);
      const uint64_t cur = read_le64(dst + w * 8u);
      write_le64(dst + w * 8u, cur | (1ULL << (id & 63u)));
    }
  } else {
    uint32_t prev = 0;
    for (size_t i = 0; i < ids.size(); ++i) {
      const uint32_t delta = (i == 0u) ? ids[i] : (ids[i] - prev - 1u);
      append_varint(postings_buf, delta);
      prev = ids[i];
    }
  }
}

// ============================================================================
// Fast Multi-Language Symbol Extractor (C/C++/Go/Python/Rust/JS/TS)
// ============================================================================

inline bool is_ident_start(char c) noexcept {
  const unsigned char u = static_cast<unsigned char>(c);
  return (u >= 'A' && u <= 'Z') || (u >= 'a' && u <= 'z') || u == '_' ||
         u == '$';
}

inline bool is_ident_char(char c) noexcept {
  const unsigned char u = static_cast<unsigned char>(c);
  return (u >= 'A' && u <= 'Z') || (u >= 'a' && u <= 'z') ||
         (u >= '0' && u <= '9') || u == '_' || u == '$';
}

inline bool is_space_char(char c) noexcept {
  return c == ' ' || c == '\t' || c == '\r';
}

bool is_c_control_keyword(std::string_view w) noexcept {
  static constexpr std::string_view kKeywords[] = {
      "if",        "for",      "while",    "switch",   "catch",
      "return",    "sizeof",   "typeof",   "alignof",  "decltype",
      "else",      "do",       "case",     "default",  "delete",
      "new",       "throw",    "goto",     "break",    "continue",
      "static_assert",         "assert",   "defined",  "__attribute__",
      "__typeof__",            "__typeof", "elif",     "except",
      "print",     "match",    "loop",     "unsafe",   "async",
      "await",
  };
  for (std::string_view kw : kKeywords) {
    if (w == kw) return true;
  }
  return false;
}

std::string_view read_ident_at(std::string_view line,
                               size_t pos,
                               size_t& end_out) noexcept {
  if (pos >= line.size() || !is_ident_start(line[pos])) {
    end_out = pos;
    return {};
  }
  size_t i = pos + 1;
  while (i < line.size() && is_ident_char(line[i])) {
    ++i;
  }
  end_out = i;
  return line.substr(pos, i - pos);
}

size_t skip_spaces(std::string_view line, size_t pos) noexcept {
  while (pos < line.size() && is_space_char(line[pos])) {
    ++pos;
  }
  return pos;
}

bool starts_with_word(std::string_view s,
                      size_t pos,
                      std::string_view word,
                      size_t& after) noexcept {
  if (pos + word.size() > s.size()) return false;
  if (s.substr(pos, word.size()) != word) return false;
  if (pos + word.size() < s.size() && is_ident_char(s[pos + word.size()])) {
    return false;
  }
  after = pos + word.size();
  return true;
}

std::string strip_line_comments(std::string_view line, bool& in_block_comment) {
  std::string out;
  out.reserve(line.size());
  bool in_string = false;
  char quote = 0;
  size_t i = 0;
  while (i < line.size()) {
    if (in_block_comment) {
      if (i + 1 < line.size() && line[i] == '*' && line[i + 1] == '/') {
        in_block_comment = false;
        out.push_back(' ');
        out.push_back(' ');
        i += 2;
      } else {
        out.push_back(' ');
        ++i;
      }
      continue;
    }
    if (in_string) {
      if (line[i] == '\\' && i + 1 < line.size()) {
        out.push_back(' ');
        out.push_back(' ');
        i += 2;
        continue;
      }
      if (line[i] == quote) {
        in_string = false;
      }
      out.push_back(' ');
      ++i;
      continue;
    }
    if (line[i] == '"' || line[i] == '\'') {
      in_string = true;
      quote = line[i];
      out.push_back(line[i]);
      ++i;
      continue;
    }
    if (i + 1 < line.size() && line[i] == '/' && line[i + 1] == '/') {
      break;
    }
    if (i + 1 < line.size() && line[i] == '/' && line[i + 1] == '*') {
      in_block_comment = true;
      out.push_back(' ');
      out.push_back(' ');
      i += 2;
      continue;
    }
    out.push_back(line[i]);
    ++i;
  }
  return out;
}

void add_symbol(std::vector<SymbolDef>& out,
                std::string_view name,
                SymbolKind kind,
                uint32_t line_no,
                size_t col_0based) {
  if (name.empty() || name.size() > 256u || is_c_control_keyword(name)) {
    return;
  }
  if (!out.empty() && out.back().line == line_no && out.back().name == name) {
    return;
  }
  SymbolDef sym;
  sym.name.assign(name.data(), name.size());
  sym.kind = kind;
  sym.line = line_no;
  sym.col = static_cast<uint32_t>(col_0based + 1u);
  out.push_back(std::move(sym));
}

}  // namespace

size_t BlobShaHash::operator()(const BlobSha& sha) const noexcept {
  uint64_t h0 = 0;
  uint64_t h1 = 0;
  std::memcpy(&h0, sha.data(), 8);
  std::memcpy(&h1, sha.data() + 8, 8);
  return static_cast<size_t>(h0 ^ (h1 * 0x9E3779B97F4A7C15ULL));
}

std::string sha_to_hex(const BlobSha& sha) {
  static constexpr char kHex[] = "0123456789abcdef";
  std::string out(40, '0');
  for (size_t i = 0; i < 20; ++i) {
    out[i * 2] = kHex[sha[i] >> 4u];
    out[i * 2 + 1] = kHex[sha[i] & 0x0Fu];
  }
  return out;
}

bool hex_to_sha(std::string_view hex, BlobSha& out) noexcept {
  if (hex.size() != 40u) return false;
  auto hex_val = [](char c) noexcept -> int {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
  };
  for (size_t i = 0; i < 20u; ++i) {
    const int hi = hex_val(hex[i * 2]);
    const int lo = hex_val(hex[i * 2 + 1]);
    if (hi < 0 || lo < 0) return false;
    out[i] = static_cast<uint8_t>((hi << 4) | lo);
  }
  return true;
}

uint64_t checksum64(const void* data, size_t len) noexcept {
  const auto* p = static_cast<const uint8_t*>(data);
  size_t i = 0;
  uint64_t h64 = 0;

  if (len >= 32u) {
    uint64_t v1 = kChecksumSeed + kXxhPrime1 + kXxhPrime2;
    uint64_t v2 = kChecksumSeed + kXxhPrime2;
    uint64_t v3 = kChecksumSeed;
    uint64_t v4 = kChecksumSeed - kXxhPrime1;

    while (i + 32u <= len) {
      v1 = xxh64_round(v1, read_le64(p + i));
      i += 8u;
      v2 = xxh64_round(v2, read_le64(p + i));
      i += 8u;
      v3 = xxh64_round(v3, read_le64(p + i));
      i += 8u;
      v4 = xxh64_round(v4, read_le64(p + i));
      i += 8u;
    }

    h64 = std::rotl(v1, 1) + std::rotl(v2, 7) + std::rotl(v3, 12) +
          std::rotl(v4, 18);
    h64 = xxh64_merge_round(h64, v1);
    h64 = xxh64_merge_round(h64, v2);
    h64 = xxh64_merge_round(h64, v3);
    h64 = xxh64_merge_round(h64, v4);
  } else {
    h64 = kChecksumSeed + kXxhPrime5;
  }

  h64 += static_cast<uint64_t>(len);

  while (i + 8u <= len) {
    const uint64_t k1 = xxh64_round(0, read_le64(p + i));
    h64 ^= k1;
    h64 = std::rotl(h64, 27) * kXxhPrime1 + kXxhPrime4;
    i += 8u;
  }
  if (i + 4u <= len) {
    h64 ^= static_cast<uint64_t>(read_le32(p + i)) * kXxhPrime1;
    h64 = std::rotl(h64, 23) * kXxhPrime2 + kXxhPrime3;
    i += 4u;
  }
  while (i < len) {
    h64 ^= static_cast<uint64_t>(p[i]) * kXxhPrime5;
    h64 = std::rotl(h64, 11) * kXxhPrime1;
    ++i;
  }

  h64 ^= h64 >> 33;
  h64 *= kXxhPrime2;
  h64 ^= h64 >> 29;
  h64 *= kXxhPrime3;
  h64 ^= h64 >> 32;
  return h64;
}

void fsync_directory(const std::filesystem::path& dir) {
  const int dir_fd = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY);
  if (dir_fd < 0) {
    throw std::runtime_error("open directory(" + dir.string() +
                             ") failed: " + std::strerror(errno));
  }
  if (::fsync(dir_fd) != 0) {
    const int err = errno;
    ::close(dir_fd);
    throw std::runtime_error("fsync directory(" + dir.string() +
                             ") failed: " + std::strerror(err));
  }
  ::close(dir_fd);
}

void atomic_write_file(const std::filesystem::path& target,
                       const void* data,
                       size_t size) {
  static std::atomic<uint64_t> tmp_seq{0};
  const std::filesystem::path parent =
      target.has_parent_path() ? target.parent_path() : std::filesystem::path(".");
  std::filesystem::create_directories(parent);

  const uint64_t seq = tmp_seq.fetch_add(1, std::memory_order_relaxed);
  const std::filesystem::path tmp =
      parent / (target.filename().string() + ".tmp." +
                std::to_string(::getpid()) + "." + std::to_string(seq));

  const int fd =
      ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL, static_cast<mode_t>(0644));
  if (fd < 0) {
    throw std::runtime_error("open temp file(" + tmp.string() +
                             ") failed: " + std::strerror(errno));
  }

  try {
    if (size > 0) {
      write_all_fd(fd, static_cast<const uint8_t*>(data), size,
                   "atomic_write_file");
    }
    if (::fsync(fd) != 0) {
      throw std::runtime_error("fsync(" + tmp.string() +
                               ") failed: " + std::strerror(errno));
    }
  } catch (...) {
    ::close(fd);
    ::unlink(tmp.c_str());
    throw;
  }

  if (::close(fd) != 0) {
    const int err = errno;
    ::unlink(tmp.c_str());
    throw std::runtime_error("close(" + tmp.string() +
                             ") failed: " + std::strerror(err));
  }

  if (::rename(tmp.c_str(), target.c_str()) != 0) {
    const int err = errno;
    ::unlink(tmp.c_str());
    throw std::runtime_error("rename(" + tmp.string() + " -> " +
                             target.string() +
                             ") failed: " + std::strerror(err));
  }

  fsync_directory(parent);
}

void extract_unique_trigrams(std::string_view text, std::vector<uint32_t>& out) {
  out.clear();
  if (text.size() < 3u) return;

  const auto* p = reinterpret_cast<const uint8_t*>(text.data());
  const size_t n = text.size() - 2u;

  if (n <= 4096u) {
    out.resize(n);
    for (size_t i = 0; i < n; ++i) {
      out[i] = pack_trigram(p[i], p[i + 1], p[i + 2]);
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return;
  }

  // O(N) flat bitset deduplication for large / high-trigram files.
  // Never skips or caps trigrams regardless of unique count.
  thread_local std::vector<uint64_t> seen(1u << 18u, 0ULL);  // 2^24 bits = 2 MiB
  out.reserve(std::min<size_t>(n, 65536u));
  for (size_t i = 0; i < n; ++i) {
    const uint32_t t = pack_trigram(p[i], p[i + 1], p[i + 2]);
    const uint32_t word_idx = t >> 6u;
    const uint64_t mask = 1ULL << (t & 63u);
    if ((seen[word_idx] & mask) == 0ULL) {
      seen[word_idx] |= mask;
      out.push_back(t);
    }
  }
  for (const uint32_t t : out) {
    seen[t >> 6u] = 0ULL;
  }
  std::sort(out.begin(), out.end());
}

void extract_symbols(std::string_view content, std::vector<SymbolDef>& out) {
  out.clear();
  if (content.empty()) return;

  bool in_block_comment = false;
  uint32_t line_no = 0;
  size_t pos = 0;

  while (pos < content.size()) {
    ++line_no;
    size_t nl = content.find('\n', pos);
    const size_t line_end = (nl == std::string_view::npos) ? content.size() : nl;
    const std::string_view raw_line = content.substr(pos, line_end - pos);
    pos = (nl == std::string_view::npos) ? content.size() : (nl + 1u);

    const std::string clean_storage =
        strip_line_comments(raw_line, in_block_comment);
    std::string_view line(clean_storage);
    const size_t first = skip_spaces(line, 0);
    if (first >= line.size()) continue;

    // 1. Preprocessor macros (#define NAME)
    if (line[first] == '#') {
      size_t p = skip_spaces(line, first + 1u);
      size_t after = 0;
      if (starts_with_word(line, p, "define", after)) {
        p = skip_spaces(line, after);
        size_t name_end = 0;
        const std::string_view name = read_ident_at(line, p, name_end);
        add_symbol(out, name, SymbolKind::Macro, line_no, p);
      }
      continue;
    }

    // 2. Python: [async] def name(  |  class Name
    {
      size_t p = first;
      size_t after = 0;
      if (starts_with_word(line, p, "async", after)) {
        p = skip_spaces(line, after);
      }
      if (starts_with_word(line, p, "def", after)) {
        p = skip_spaces(line, after);
        size_t name_end = 0;
        const std::string_view name = read_ident_at(line, p, name_end);
        const size_t after_name = skip_spaces(line, name_end);
        if (!name.empty() && after_name < line.size() &&
            line[after_name] == '(') {
          add_symbol(out, name, SymbolKind::Function, line_no, p);
          continue;
        }
      }
    }

    // 3. Go: func [(recv)] Name(
    {
      size_t after = 0;
      if (starts_with_word(line, first, "func", after)) {
        size_t p = skip_spaces(line, after);
        if (p < line.size() && line[p] == '(') {
          const size_t close = line.find(')', p + 1u);
          if (close != std::string_view::npos) {
            p = skip_spaces(line, close + 1u);
          }
        }
        size_t name_end = 0;
        const std::string_view name = read_ident_at(line, p, name_end);
        if (!name.empty()) {
          add_symbol(out, name, SymbolKind::Function, line_no, p);
          continue;
        }
      }
    }

    // 4. Rust: macro_rules! name  |  [pub[(...)]] [async|unsafe|const] fn name
    {
      size_t after = 0;
      if (starts_with_word(line, first, "macro_rules", after)) {
        if (after < line.size() && line[after] == '!') {
          const size_t p = skip_spaces(line, after + 1u);
          size_t name_end = 0;
          const std::string_view name = read_ident_at(line, p, name_end);
          add_symbol(out, name, SymbolKind::Macro, line_no, p);
          continue;
        }
      }

      size_t p = first;
      bool matched_prefix = true;
      while (matched_prefix) {
        matched_prefix = false;
        if (starts_with_word(line, p, "pub", after)) {
          p = skip_spaces(line, after);
          if (p < line.size() && line[p] == '(') {
            const size_t close = line.find(')', p + 1u);
            if (close != std::string_view::npos) {
              p = skip_spaces(line, close + 1u);
            }
          }
          matched_prefix = true;
        } else if (starts_with_word(line, p, "export", after) ||
                   starts_with_word(line, p, "default", after) ||
                   starts_with_word(line, p, "async", after) ||
                   starts_with_word(line, p, "unsafe", after) ||
                   starts_with_word(line, p, "abstract", after) ||
                   starts_with_word(line, p, "declare", after) ||
                   starts_with_word(line, p, "const", after)) {
          p = skip_spaces(line, after);
          matched_prefix = true;
        }
      }

      if (starts_with_word(line, p, "fn", after)) {
        const size_t np = skip_spaces(line, after);
        size_t name_end = 0;
        const std::string_view name = read_ident_at(line, np, name_end);
        add_symbol(out, name, SymbolKind::Function, line_no, np);
        continue;
      }
      if (starts_with_word(line, p, "function", after)) {
        size_t np = skip_spaces(line, after);
        if (np < line.size() && line[np] == '*') {
          np = skip_spaces(line, np + 1u);
        }
        size_t name_end = 0;
        const std::string_view name = read_ident_at(line, np, name_end);
        add_symbol(out, name, SymbolKind::Function, line_no, np);
        continue;
      }
      if (starts_with_word(line, p, "trait", after) ||
          starts_with_word(line, p, "interface", after) ||
          starts_with_word(line, p, "namespace", after) ||
          starts_with_word(line, p, "type", after)) {
        const size_t np = skip_spaces(line, after);
        size_t name_end = 0;
        const std::string_view name = read_ident_at(line, np, name_end);
        const size_t post = skip_spaces(line, name_end);
        if (!name.empty() &&
            (post < line.size() &&
             (line[post] == '{' || line[post] == '=' || line[post] == ':' ||
              line[post] == '<' || is_ident_start(line[post])))) {
          add_symbol(out, name, SymbolKind::Type, line_no, np);
          continue;
        }
      }
      if (starts_with_word(line, p, "class", after) ||
          starts_with_word(line, p, "struct", after) ||
          starts_with_word(line, p, "enum", after) ||
          starts_with_word(line, p, "union", after)) {
        size_t np = skip_spaces(line, after);
        if (starts_with_word(line, np, "class", after) ||
            starts_with_word(line, np, "struct", after)) {
          np = skip_spaces(line, after);
        }
        size_t name_end = 0;
        const std::string_view name = read_ident_at(line, np, name_end);
        const size_t post = skip_spaces(line, name_end);
        // Skip C/C++ forward declarations (`struct Foo;`) and variable decls
        // (`struct Foo x;`).
        if (!name.empty() && post < line.size() &&
            (line[post] == '{' || line[post] == ':' || line[post] == '(' ||
             line[post] == '<' ||
             starts_with_word(line, post, "extends", after) ||
             starts_with_word(line, post, "implements", after) ||
             starts_with_word(line, post, "final", after))) {
          add_symbol(out, name, SymbolKind::Type, line_no, np);
          continue;
        }
      }
      if (starts_with_word(line, p, "using", after)) {
        const size_t np = skip_spaces(line, after);
        size_t name_end = 0;
        const std::string_view name = read_ident_at(line, np, name_end);
        const size_t post = skip_spaces(line, name_end);
        if (!name.empty() && post < line.size() && line[post] == '=') {
          add_symbol(out, name, SymbolKind::Type, line_no, np);
          continue;
        }
      }
    }

    // 5. JS/TS arrow / function-expr: [export] const|let|var name = ... => | function
    {
      size_t p = first;
      size_t after = 0;
      if (starts_with_word(line, p, "export", after)) {
        p = skip_spaces(line, after);
      }
      if (starts_with_word(line, p, "const", after) ||
          starts_with_word(line, p, "let", after) ||
          starts_with_word(line, p, "var", after)) {
        const size_t np = skip_spaces(line, after);
        size_t name_end = 0;
        const std::string_view name = read_ident_at(line, np, name_end);
        const size_t eq = line.find('=', name_end);
        if (!name.empty() && eq != std::string_view::npos &&
            (line.find("=>", eq + 1u) != std::string_view::npos ||
             line.find("function", eq + 1u) != std::string_view::npos)) {
          add_symbol(out, name, SymbolKind::Function, line_no, np);
          continue;
        }
      }
    }

    // 6. C/C++ typedef ... Name;
    {
      size_t after = 0;
      if (starts_with_word(line, first, "typedef", after)) {
        const size_t semi = line.rfind(';');
        if (semi != std::string_view::npos && semi > after) {
          size_t end_i = semi;
          while (end_i > after && is_space_char(line[end_i - 1u])) {
            --end_i;
          }
          size_t start_i = end_i;
          while (start_i > after && is_ident_char(line[start_i - 1u])) {
            --start_i;
          }
          if (start_i < end_i && is_ident_start(line[start_i])) {
            add_symbol(out, line.substr(start_i, end_i - start_i),
                       SymbolKind::Type, line_no, start_i);
            continue;
          }
        }
      }
    }

    // 7. C/C++ function definitions: `[prefix] [Class::]name(args) [const] {`
    //    or top-level `name(args)` with no trailing `;` or `=`.
    {
      // Skip lines that look like statements or declarations ending in `;`.
      size_t trimmed_end = line.size();
      while (trimmed_end > first && is_space_char(line[trimmed_end - 1u])) {
        --trimmed_end;
      }
      if (trimmed_end <= first) continue;
      const char last_ch = line[trimmed_end - 1u];
      if (last_ch == ';' || last_ch == ',' || last_ch == '\\') continue;

      const size_t lparen = line.find('(', first);
      if (lparen == std::string_view::npos || lparen == first) continue;
      if (line.find('=', first) < lparen) continue;

      // Require either `{` on this line OR definition starting at column 0.
      const bool has_brace =
          (line.find('{', lparen) != std::string_view::npos);
      if (!has_brace && first > 0) continue;

      size_t name_end = lparen;
      while (name_end > first && is_space_char(line[name_end - 1u])) {
        --name_end;
      }
      size_t name_start = name_end;
      while (name_start > first && is_ident_char(line[name_start - 1u])) {
        --name_start;
      }
      if (name_start < name_end && is_ident_start(line[name_start])) {
        const std::string_view name =
            line.substr(name_start, name_end - name_start);
        // Reject member-call expressions (`foo.bar(...)` or `foo->bar(...)`).
        if (name_start > first) {
          const char prev_c = line[name_start - 1u];
          if (prev_c == '.' || prev_c == '>') continue;
        }
        add_symbol(out, name, SymbolKind::Function, line_no, name_start);
      }
    }
  }
}

// ============================================================================
// BlobStore Implementation
// ============================================================================

struct BlobStore::MetaSegment {
  uint32_t base_id = 0;
  std::vector<BlobMeta> blobs;
  std::vector<PackedSymbol> symbols;
  std::string sym_strings;
};

struct BlobStore::Snapshot {
  std::shared_ptr<const MmapFile> data_mmap;
  std::shared_ptr<const MmapFile> trigrams_mmap;
  std::vector<std::shared_ptr<const MetaSegment>> segments;
  std::vector<uint32_t> segment_ends;
  uint32_t total_blobs = 0;
  uint32_t trigram_num_blobs = 0;

  uint32_t num_trigrams = 0;
  const uint8_t* trigram_dir = nullptr;
  const uint8_t* trigram_postings = nullptr;
  uint64_t postings_bytes = 0;

  const MetaSegment* find_segment(BlobId id) const noexcept {
    if (id >= total_blobs || segment_ends.empty()) return nullptr;
    auto it = std::upper_bound(segment_ends.begin(), segment_ends.end(), id);
    if (it == segment_ends.end()) return nullptr;
    const size_t idx = static_cast<size_t>(it - segment_ends.begin());
    return segments[idx].get();
  }
};

namespace {

void pack_meta_body(const std::vector<BlobMeta>& blobs,
                    const std::vector<PackedSymbol>& symbols,
                    const std::string& sym_strings,
                    std::vector<uint8_t>& body) {
  const size_t body_bytes = blobs.size() * kMetaBlobEntryBytes +
                            symbols.size() * kMetaSymbolEntryBytes +
                            sym_strings.size();
  body.reserve(body.size() + body_bytes);
  for (const BlobMeta& b : blobs) {
    body.insert(body.end(), b.sha.begin(), b.sha.end());
    append_le32(body, b.raw_size);
    append_le64(body, b.data_offset);
    append_le32(body, b.stored_size);
    append_le32(body, b.flags);
    append_le64(body, b.payload_hash64);
    append_le32(body, b.sym_offset);
    append_le32(body, b.sym_count);
  }
  for (const PackedSymbol& s : symbols) {
    append_le32(body, s.name_offset);
    append_le16(body, s.name_len);
    body.push_back(static_cast<uint8_t>(s.kind));
    body.push_back(0u);
    append_le32(body, s.line);
    append_le32(body, s.col);
  }
  if (!sym_strings.empty()) {
    const auto* sp = reinterpret_cast<const uint8_t*>(sym_strings.data());
    body.insert(body.end(), sp, sp + sym_strings.size());
  }
}

void serialize_meta_file(const std::filesystem::path& meta_path,
                         const std::vector<BlobMeta>& blobs,
                         uint64_t data_valid_bytes,
                         const std::vector<PackedSymbol>& symbols,
                         const std::string& sym_strings) {
  const size_t total_bytes =
      kMetaHeaderBytes + blobs.size() * kMetaBlobEntryBytes +
      symbols.size() * kMetaSymbolEntryBytes + sym_strings.size();
  std::vector<uint8_t> buf;
  buf.reserve(total_bytes);

  // Header (64 bytes, checksum64 initially zeroed).
  buf.insert(buf.end(), kBlobMetaMagic, kBlobMetaMagic + 8);
  append_le32(buf, kFormatVersion);
  append_le32(buf, 0u);  // flags
  append_le32(buf, static_cast<uint32_t>(blobs.size()));
  append_le32(buf, static_cast<uint32_t>(symbols.size()));
  append_le64(buf, data_valid_bytes);
  append_le64(buf, static_cast<uint64_t>(sym_strings.size()));
  append_le64(buf, 0ULL);  // reserved0
  append_le64(buf, 0ULL);  // reserved1
  append_le64(buf, 0ULL);  // checksum64 placeholder at offset 56

  pack_meta_body(blobs, symbols, sym_strings, buf);

  const uint64_t csum = checksum64(buf.data(), buf.size());
  write_le64(buf.data() + 56u, csum);

  atomic_write_file(meta_path, buf.data(), buf.size());
}

std::string format_seg_filename(uint64_t seq) {
  std::string s = std::to_string(seq);
  if (s.size() < 6u) {
    s.insert(0, 6u - s.size(), '0');
  }
  return "meta_" + s + ".seg";
}

bool parse_seg_filename(std::string_view fname, uint64_t& seq_out) noexcept {
  if (fname.size() < 10u || !fname.starts_with("meta_") ||
      !fname.ends_with(".seg")) {
    return false;
  }
  const std::string_view digits = fname.substr(5u, fname.size() - 9u);
  if (digits.empty()) return false;
  uint64_t val = 0;
  for (char c : digits) {
    if (c < '0' || c > '9') return false;
    val = val * 10ULL + static_cast<uint64_t>(c - '0');
  }
  if (val == 0ULL) return false;
  seq_out = val;
  return true;
}

void serialize_meta_segment(const std::filesystem::path& seg_path,
                            uint32_t base_blob_id,
                            const std::vector<BlobMeta>& blobs,
                            uint64_t data_valid_bytes,
                            const std::vector<PackedSymbol>& symbols,
                            const std::string& sym_strings,
                            int zstd_level) {
  std::vector<uint8_t> raw_body;
  pack_meta_body(blobs, symbols, sym_strings, raw_body);

  uint32_t flags = 0u;
  std::vector<uint8_t> stored_body;
  if (!raw_body.empty()) {
    ZstdCCtxGuard cctx;
    if (cctx.ctx != nullptr) {
      const size_t bound = ZSTD_compressBound(raw_body.size());
      std::vector<uint8_t> comp(bound);
      const size_t csz = ZSTD_compressCCtx(
          cctx.ctx, comp.data(), bound, raw_body.data(), raw_body.size(),
          zstd_level);
      if (!ZSTD_isError(csz) && csz < raw_body.size()) {
        flags |= kSegFlagZstd;
        comp.resize(csz);
        stored_body = std::move(comp);
      }
    }
  }
  if ((flags & kSegFlagZstd) == 0u) {
    stored_body = raw_body;
  }

  std::vector<uint8_t> buf;
  buf.reserve(kMetaHeaderBytes + stored_body.size());
  buf.insert(buf.end(), kBlobSegMagic, kBlobSegMagic + 8);
  append_le32(buf, kFormatVersion);
  append_le32(buf, flags);
  append_le32(buf, base_blob_id);
  append_le32(buf, static_cast<uint32_t>(blobs.size()));
  append_le32(buf, static_cast<uint32_t>(symbols.size()));
  append_le32(buf, static_cast<uint32_t>(raw_body.size()));
  append_le64(buf, data_valid_bytes);
  append_le64(buf, static_cast<uint64_t>(sym_strings.size()));
  append_le64(buf, static_cast<uint64_t>(stored_body.size()));
  append_le64(buf, 0ULL);  // checksum64 placeholder at offset 56

  buf.insert(buf.end(), stored_body.begin(), stored_body.end());

  const uint64_t csum = checksum64(buf.data(), buf.size());
  write_le64(buf.data() + 56u, csum);

  atomic_write_file(seg_path, buf.data(), buf.size());
}

void serialize_trigrams_file(const std::filesystem::path& trigrams_path,
                             uint32_t num_blobs,
                             const std::vector<TrigramDirEntry>& dir,
                             const std::vector<uint8_t>& postings_buf) {
  const size_t total_bytes = kTrigramHeaderBytes +
                             dir.size() * kTrigramDirEntryBytes +
                             postings_buf.size();
  std::vector<uint8_t> buf;
  buf.reserve(total_bytes);

  // Header (48 bytes, checksum64 at offset 40).
  buf.insert(buf.end(), kTrigramMagic, kTrigramMagic + 8);
  append_le32(buf, kFormatVersion);
  append_le32(buf, 0u);  // flags
  append_le32(buf, num_blobs);
  append_le32(buf, static_cast<uint32_t>(dir.size()));
  append_le64(buf, static_cast<uint64_t>(postings_buf.size()));
  append_le64(buf, 0ULL);  // reserved
  append_le64(buf, 0ULL);  // checksum64 placeholder at offset 40

  for (const TrigramDirEntry& e : dir) {
    append_le32(buf, e.trigram);
    const uint32_t df_flags =
        (e.doc_freq & kPostingFreqMask) | (e.is_bitset ? kPostingFlagBitset : 0u);
    append_le32(buf, df_flags);
    append_le64(buf, e.offset);
  }

  if (!postings_buf.empty()) {
    buf.insert(buf.end(), postings_buf.begin(), postings_buf.end());
  }

  const uint64_t csum = checksum64(buf.data(), buf.size());
  write_le64(buf.data() + 40u, csum);

  atomic_write_file(trigrams_path, buf.data(), buf.size());
}

}  // namespace

std::unique_ptr<BlobStore> BlobStore::open(
    const std::filesystem::path& data_dir,
    BlobStoreOptions opts) {
  if (opts.num_threads == 0) {
    const unsigned hc = std::thread::hardware_concurrency();
    opts.num_threads = (hc == 0) ? 4u : hc;
  }
  auto store = std::unique_ptr<BlobStore>(new BlobStore(data_dir, opts));
  store->init_or_load();
  return store;
}

struct BlobStore::ReadCache {
  static constexpr size_t kNumShards = 16u;
  static constexpr size_t kMaxShardBytes = 2u * 1024u * 1024u;  // 32 MiB hard total cap

  struct alignas(64) Shard {
    std::mutex mu;
    std::deque<std::pair<BlobId, std::shared_ptr<const std::string>>> entries;
    size_t total_bytes = 0;
  };

  std::array<Shard, kNumShards> shards;

  std::shared_ptr<const std::string> get(BlobId id) {
    Shard& sh = shards[static_cast<size_t>(id) & (kNumShards - 1u)];
    std::lock_guard<std::mutex> lk(sh.mu);
    for (const auto& [k, v] : sh.entries) {
      if (k == id) return v;
    }
    return nullptr;
  }

  void put(BlobId id, const std::shared_ptr<const std::string>& data) {
    if (!data || data->size() > kMaxShardBytes) return;
    Shard& sh = shards[static_cast<size_t>(id) & (kNumShards - 1u)];
    std::lock_guard<std::mutex> lk(sh.mu);
    for (const auto& [k, v] : sh.entries) {
      if (k == id) return;
    }
    while (!sh.entries.empty() &&
           sh.total_bytes + data->size() > kMaxShardBytes) {
      sh.total_bytes -= sh.entries.front().second->size();
      sh.entries.pop_front();
    }
    sh.total_bytes += data->size();
    sh.entries.emplace_back(id, data);
  }
};

BlobStore::BlobStore(std::filesystem::path data_dir, BlobStoreOptions opts)
    : data_dir_(std::move(data_dir)),
      blobs_dir_(data_dir_ / "blobs"),
      opts_(opts),
      read_cache_(std::make_unique<ReadCache>()) {}

BlobStore::~BlobStore() = default;

std::shared_ptr<const BlobStore::Snapshot> BlobStore::load_snapshot()
    const noexcept {
  std::shared_lock<std::shared_mutex> lock(snap_mutex_);
  return active_snapshot_;
}

void BlobStore::publish_snapshot(std::shared_ptr<const Snapshot> snap) {
  std::unique_lock<std::shared_mutex> lock(snap_mutex_);
  active_snapshot_ = std::move(snap);
}

void BlobStore::init_or_load() {
  std::filesystem::create_directories(blobs_dir_);

  const std::filesystem::path data_path = blobs_dir_ / "blobs.data";
  const std::filesystem::path meta_path = blobs_dir_ / "blobs.meta";
  const std::filesystem::path trig_path = blobs_dir_ / "trigrams.idx";

  const bool has_data = std::filesystem::exists(data_path);
  const bool has_meta = std::filesystem::exists(meta_path);
  const bool has_trig = std::filesystem::exists(trig_path);

  if (!has_data && !has_meta && !has_trig) {
    // Initialize fresh empty store durably.
    atomic_write_file(data_path, nullptr, 0);
    serialize_meta_file(meta_path, {}, 0, {}, {});
    serialize_trigrams_file(trig_path, 0, {}, {});
  } else if (!has_data || !has_meta || !has_trig) {
    throw std::runtime_error(
        "BlobStore corrupted: missing required store file(s) in " +
        blobs_dir_.string());
  }

  auto parse_segment_body = [](const uint8_t* body, size_t body_len,
                               uint32_t base_id, uint32_t num_blobs,
                               uint32_t num_symbols, uint64_t sym_string_bytes,
                               const char* label) {
    const uint64_t expected_body =
        static_cast<uint64_t>(num_blobs) * kMetaBlobEntryBytes +
        static_cast<uint64_t>(num_symbols) * kMetaSymbolEntryBytes +
        sym_string_bytes;
    if (body_len != expected_body) {
      throw std::runtime_error(std::string("BlobStore corrupted: ") + label +
                               " body size mismatch");
    }
    auto seg = std::make_shared<MetaSegment>();
    seg->base_id = base_id;
    seg->blobs.resize(num_blobs);
    seg->symbols.resize(num_symbols);

    size_t off = 0;
    for (uint32_t i = 0; i < num_blobs; ++i) {
      const uint8_t* p = body + off;
      BlobMeta& b = seg->blobs[i];
      std::memcpy(b.sha.data(), p, 20);
      b.raw_size = read_le32(p + 20);
      b.data_offset = read_le64(p + 24);
      b.stored_size = read_le32(p + 32);
      b.flags = read_le32(p + 36);
      b.payload_hash64 = read_le64(p + 40);
      b.sym_offset = read_le32(p + 48);
      b.sym_count = read_le32(p + 52);
      off += kMetaBlobEntryBytes;
      if (b.sym_offset > num_symbols ||
          b.sym_count > num_symbols - b.sym_offset) {
        throw std::runtime_error(std::string("BlobStore corrupted: ") + label +
                                 " blob symbol slice out of bounds");
      }
    }
    for (uint32_t i = 0; i < num_symbols; ++i) {
      const uint8_t* p = body + off;
      PackedSymbol& s = seg->symbols[i];
      s.name_offset = read_le32(p);
      s.name_len = read_le16(p + 4);
      s.kind = static_cast<SymbolKind>(p[6]);
      s.line = read_le32(p + 8);
      s.col = read_le32(p + 12);
      off += kMetaSymbolEntryBytes;
      if (static_cast<uint64_t>(s.name_offset) + s.name_len > sym_string_bytes) {
        throw std::runtime_error(std::string("BlobStore corrupted: ") + label +
                                 " symbol string slice out of bounds");
      }
    }
    seg->sym_strings.assign(reinterpret_cast<const char*>(body + off),
                            static_cast<size_t>(sym_string_bytes));
    return seg;
  };

  auto snap = std::make_shared<Snapshot>();

  // 1. Read & verify base blobs.meta.
  uint64_t data_valid_bytes = 0;
  uint32_t total_blobs = 0;
  {
    std::vector<uint8_t> meta_buf;
    read_whole_file(meta_path, meta_buf);
    if (meta_buf.size() < kMetaHeaderBytes) {
      throw std::runtime_error(
          "BlobStore corrupted: blobs.meta truncated header");
    }
    if (std::memcmp(meta_buf.data(), kBlobMetaMagic, 8) != 0) {
      throw std::runtime_error("BlobStore corrupted: invalid blobs.meta magic");
    }
    if (read_le32(meta_buf.data() + 8) != kFormatVersion) {
      throw std::runtime_error(
          "BlobStore corrupted: unsupported blobs.meta version");
    }
    const uint32_t num_blobs = read_le32(meta_buf.data() + 16);
    const uint32_t num_symbols = read_le32(meta_buf.data() + 20);
    data_valid_bytes = read_le64(meta_buf.data() + 24);
    const uint64_t sym_string_bytes = read_le64(meta_buf.data() + 32);
    const uint64_t stored_meta_csum = read_le64(meta_buf.data() + 56);

    const uint64_t expected_meta_size =
        static_cast<uint64_t>(kMetaHeaderBytes) +
        static_cast<uint64_t>(num_blobs) * kMetaBlobEntryBytes +
        static_cast<uint64_t>(num_symbols) * kMetaSymbolEntryBytes +
        sym_string_bytes;
    if (meta_buf.size() != expected_meta_size) {
      throw std::runtime_error("BlobStore corrupted: blobs.meta size mismatch");
    }
    write_le64(meta_buf.data() + 56, 0ULL);
    if (checksum64(meta_buf.data(), meta_buf.size()) != stored_meta_csum) {
      throw std::runtime_error(
          "BlobStore corrupted: blobs.meta checksum mismatch");
    }

    if (num_blobs > 0u) {
      auto seg0 = parse_segment_body(meta_buf.data() + kMetaHeaderBytes,
                                     meta_buf.size() - kMetaHeaderBytes, 0u,
                                     num_blobs, num_symbols, sym_string_bytes,
                                     "blobs.meta");
      total_blobs = num_blobs;
      snap->segments.push_back(std::move(seg0));
      snap->segment_ends.push_back(total_blobs);
    }
  }

  // 2. Discover & verify any incremental meta_NNNNNN.seg files (ignoring .tmp.*).
  std::vector<std::pair<uint64_t, std::filesystem::path>> seg_files;
  for (const auto& entry : std::filesystem::directory_iterator(blobs_dir_)) {
    if (!entry.is_regular_file()) continue;
    const std::string fname = entry.path().filename().string();
    uint64_t seq = 0;
    if (parse_seg_filename(fname, seq)) {
      seg_files.emplace_back(seq, entry.path());
    }
  }
  std::sort(seg_files.begin(), seg_files.end(),
            [](const auto& a, const auto& b) { return a.first < b.first; });

  uint64_t expected_seq = 1;
  thread_local ThreadZstdDCtx tl_dctx;
  for (const auto& [seq, seg_path] : seg_files) {
    if (seq != expected_seq) {
      throw std::runtime_error(
          "BlobStore corrupted: missing incremental metadata segment seq=" +
          std::to_string(expected_seq));
    }
    ++expected_seq;

    std::vector<uint8_t> seg_buf;
    read_whole_file(seg_path, seg_buf);
    if (seg_buf.size() < kMetaHeaderBytes) {
      throw std::runtime_error("BlobStore corrupted: segment header truncated");
    }
    if (std::memcmp(seg_buf.data(), kBlobSegMagic, 8) != 0) {
      throw std::runtime_error("BlobStore corrupted: invalid segment magic");
    }
    if (read_le32(seg_buf.data() + 8) != kFormatVersion) {
      throw std::runtime_error("BlobStore corrupted: unsupported segment version");
    }
    const uint32_t flags = read_le32(seg_buf.data() + 12);
    const uint32_t base_blob_id = read_le32(seg_buf.data() + 16);
    const uint32_t num_blobs = read_le32(seg_buf.data() + 20);
    const uint32_t num_symbols = read_le32(seg_buf.data() + 24);
    const uint32_t raw_body_bytes = read_le32(seg_buf.data() + 28);
    const uint64_t seg_data_valid = read_le64(seg_buf.data() + 32);
    const uint64_t sym_string_bytes = read_le64(seg_buf.data() + 40);
    const uint64_t stored_body_bytes = read_le64(seg_buf.data() + 48);
    const uint64_t stored_csum = read_le64(seg_buf.data() + 56);

    if (seg_buf.size() != kMetaHeaderBytes + stored_body_bytes) {
      throw std::runtime_error("BlobStore corrupted: segment size mismatch");
    }
    write_le64(seg_buf.data() + 56, 0ULL);
    if (checksum64(seg_buf.data(), seg_buf.size()) != stored_csum) {
      throw std::runtime_error("BlobStore corrupted: segment checksum mismatch");
    }
    if (base_blob_id != total_blobs) {
      throw std::runtime_error(
          "BlobStore corrupted: segment base_blob_id mismatch");
    }
    if (seg_data_valid < data_valid_bytes) {
      throw std::runtime_error(
          "BlobStore corrupted: segment data_valid_bytes regressed");
    }

    const uint8_t* body_ptr = seg_buf.data() + kMetaHeaderBytes;
    size_t body_len = static_cast<size_t>(stored_body_bytes);
    std::vector<uint8_t> decomp;
    if ((flags & kSegFlagZstd) != 0u) {
      if (tl_dctx.ctx == nullptr) {
        throw std::runtime_error("ZSTD_createDCtx failed");
      }
      decomp.resize(raw_body_bytes);
      const size_t rc = ZSTD_decompressDCtx(
          tl_dctx.ctx, decomp.data(), raw_body_bytes, body_ptr, body_len);
      if (ZSTD_isError(rc) || rc != raw_body_bytes) {
        throw std::runtime_error(
            "BlobStore corrupted: segment zstd decompression failed");
      }
      body_ptr = decomp.data();
      body_len = decomp.size();
    } else if (body_len != raw_body_bytes) {
      throw std::runtime_error(
          "BlobStore corrupted: uncompressed segment body size mismatch");
    }

    auto seg = parse_segment_body(body_ptr, body_len, base_blob_id, num_blobs,
                                  num_symbols, sym_string_bytes,
                                  seg_path.filename().c_str());
    data_valid_bytes = seg_data_valid;
    total_blobs += num_blobs;
    snap->segments.push_back(std::move(seg));
    snap->segment_ends.push_back(total_blobs);
  }
  next_seg_seq_ = expected_seq;
  snap->total_blobs = total_blobs;

  // 3. Open blobs.data and verify every committed blob payload checksum.
  auto data_mm = std::make_shared<MmapFile>();
  data_mm->open_readonly(data_path);
  if (data_mm->size() < data_valid_bytes) {
    throw std::runtime_error("BlobStore corrupted: blobs.data truncated");
  }
  snap->data_mmap = data_mm;

  {
    std::unique_lock<std::shared_mutex> sha_lock(sha_mutex_);
    sha_to_id_.clear();
    sha_to_id_.reserve(total_blobs);
    for (const auto& seg : snap->segments) {
      for (uint32_t i = 0; i < seg->blobs.size(); ++i) {
        const BlobMeta& b = seg->blobs[i];
        if (b.data_offset > data_valid_bytes ||
            b.stored_size > data_valid_bytes - b.data_offset) {
          throw std::runtime_error(
              "BlobStore corrupted: blob data offset/size out of bounds");
        }
        const uint8_t* payload_ptr =
            (b.stored_size == 0) ? nullptr : (data_mm->data() + b.data_offset);
        if (checksum64(payload_ptr, b.stored_size) != b.payload_hash64) {
          throw std::runtime_error(
              "BlobStore corrupted: blobs.data payload checksum mismatch");
        }
        if (!sha_to_id_.emplace(b.sha, seg->base_id + i).second) {
          throw std::runtime_error("BlobStore corrupted: duplicate blob SHA");
        }
      }
    }
  }

  // 4. Open & strictly verify trigrams.idx.
  auto trig_mm = std::make_shared<MmapFile>();
  trig_mm->open_readonly(trig_path);
  const size_t trig_sz = trig_mm->size();
  if (trig_sz < kTrigramHeaderBytes) {
    throw std::runtime_error(
        "BlobStore corrupted: trigrams.idx truncated header");
  }
  const uint8_t* tb = trig_mm->data();
  if (std::memcmp(tb, kTrigramMagic, 8) != 0) {
    throw std::runtime_error("BlobStore corrupted: invalid trigrams.idx magic");
  }
  if (read_le32(tb + 8) != kFormatVersion) {
    throw std::runtime_error(
        "BlobStore corrupted: unsupported trigrams.idx version");
  }
  const uint32_t trig_num_blobs = read_le32(tb + 16);
  const uint32_t num_trigrams = read_le32(tb + 20);
  const uint64_t postings_bytes = read_le64(tb + 24);
  const uint64_t stored_trig_csum = read_le64(tb + 40);

  if (trig_num_blobs > total_blobs) {
    throw std::runtime_error(
        "BlobStore corrupted: trigrams.idx blob count exceeds store");
  }
  const uint64_t expected_trig_size =
      static_cast<uint64_t>(kTrigramHeaderBytes) +
      static_cast<uint64_t>(num_trigrams) * kTrigramDirEntryBytes +
      postings_bytes;
  if (trig_sz != expected_trig_size) {
    throw std::runtime_error(
        "BlobStore corrupted: trigrams.idx size mismatch");
  }

  // Verify 64-bit checksum over trigrams.idx without mutating read-only mmap.
  {
    std::vector<uint8_t> tmp_copy(tb, tb + trig_sz);
    write_le64(tmp_copy.data() + 40u, 0ULL);
    if (checksum64(tmp_copy.data(), tmp_copy.size()) != stored_trig_csum) {
      throw std::runtime_error(
          "BlobStore corrupted: trigrams.idx checksum mismatch");
    }
  }

  const uint8_t* dir_base = tb + kTrigramHeaderBytes;
  const uint64_t expected_bitset_bytes =
      static_cast<uint64_t>(bitset_word_count(trig_num_blobs)) * 8ULL;
  uint32_t prev_trigram = 0;
  uint64_t prev_off = 0;
  for (uint32_t i = 0; i < num_trigrams; ++i) {
    const TrigramDirEntry e =
        read_dir_entry(dir_base, i, num_trigrams, postings_bytes);
    if (e.trigram >= (1u << 24u)) {
      throw std::runtime_error(
          "BlobStore corrupted: trigram out of 24-bit range");
    }
    if (i > 0u && e.trigram <= prev_trigram) {
      throw std::runtime_error(
          "BlobStore corrupted: trigram directory not strictly sorted");
    }
    if (e.doc_freq == 0u || e.doc_freq > trig_num_blobs) {
      throw std::runtime_error("BlobStore corrupted: invalid trigram doc_freq");
    }
    if (e.offset < prev_off || e.offset > postings_bytes) {
      throw std::runtime_error(
          "BlobStore corrupted: trigram posting offsets non-monotonic");
    }
    const uint64_t next_off =
        (i + 1u < num_trigrams)
            ? read_le64(dir_base +
                        static_cast<size_t>(i + 1u) * kTrigramDirEntryBytes + 8)
            : postings_bytes;
    if (next_off < e.offset || next_off > postings_bytes) {
      throw std::runtime_error(
          "BlobStore corrupted: posting slice out of bounds");
    }
    const uint64_t blen = next_off - e.offset;
    if (e.is_bitset) {
      if (blen != expected_bitset_bytes) {
        throw std::runtime_error(
            "BlobStore corrupted: bitset posting byte length mismatch");
      }
    } else if (blen == 0) {
      throw std::runtime_error(
          "BlobStore corrupted: empty delta-varint posting list");
    }
    prev_trigram = e.trigram;
    prev_off = next_off;
  }

  snap->trigrams_mmap = trig_mm;
  snap->trigram_num_blobs = trig_num_blobs;
  snap->num_trigrams = num_trigrams;
  snap->trigram_dir = dir_base;
  snap->trigram_postings =
      dir_base + static_cast<size_t>(num_trigrams) * kTrigramDirEntryBytes;
  snap->postings_bytes = postings_bytes;

  committed_data_bytes_ = data_valid_bytes;
  publish_snapshot(std::move(snap));
}

uint32_t BlobStore::blob_count() const noexcept {
  auto snap = load_snapshot();
  return snap ? snap->total_blobs : 0u;
}

uint32_t BlobStore::trigram_count() const noexcept {
  auto snap = load_snapshot();
  return snap ? snap->num_trigrams : 0u;
}

std::optional<BlobId> BlobStore::find_blob(const BlobSha& sha) const noexcept {
  std::shared_lock<std::shared_mutex> lock(sha_mutex_);
  auto it = sha_to_id_.find(sha);
  if (it != sha_to_id_.end()) {
    return it->second;
  }
  return std::nullopt;
}

BlobMeta BlobStore::blob_meta(BlobId id) const {
  auto snap = load_snapshot();
  const MetaSegment* seg = snap ? snap->find_segment(id) : nullptr;
  if (!seg) {
    throw std::out_of_range("BlobStore::blob_meta: BlobId out of range");
  }
  return seg->blobs[id - seg->base_id];
}

std::vector<SymbolDef> BlobStore::blob_symbols(BlobId id) const {
  auto snap = load_snapshot();
  const MetaSegment* seg = snap ? snap->find_segment(id) : nullptr;
  if (!seg) {
    throw std::out_of_range("BlobStore::blob_symbols: BlobId out of range");
  }
  const BlobMeta& b = seg->blobs[id - seg->base_id];
  std::vector<SymbolDef> res;
  res.reserve(b.sym_count);
  for (uint32_t i = 0; i < b.sym_count; ++i) {
    const PackedSymbol& ps = seg->symbols[b.sym_offset + i];
    SymbolDef sym;
    sym.name.assign(seg->sym_strings.data() + ps.name_offset, ps.name_len);
    sym.kind = ps.kind;
    sym.line = ps.line;
    sym.col = ps.col;
    res.push_back(std::move(sym));
  }
  return res;
}

std::shared_ptr<const std::string> BlobStore::read_blob_cached(
    BlobId id,
    bool* cache_hit_out) const {
  if (read_cache_) {
    if (auto hit = read_cache_->get(id)) {
      if (cache_hit_out != nullptr) *cache_hit_out = true;
      return hit;
    }
  }
  if (cache_hit_out != nullptr) *cache_hit_out = false;
  auto buf = std::make_shared<std::string>();
  if (!read_blob(id, *buf)) {
    return nullptr;
  }
  if (read_cache_) {
    read_cache_->put(id, buf);
  }
  return buf;
}

bool BlobStore::read_blob(BlobId id, std::string& out) const {
  auto snap = load_snapshot();
  const MetaSegment* seg = snap ? snap->find_segment(id) : nullptr;
  if (!seg || !snap->data_mmap) return false;

  const BlobMeta& b = seg->blobs[id - seg->base_id];
  if (b.raw_size == 0u) {
    out.clear();
    return true;
  }

  const uint8_t* src = snap->data_mmap->data() + b.data_offset;
  out.resize(b.raw_size);

  if ((b.flags & kBlobFlagZstd) == 0u) {
    if (b.stored_size != b.raw_size) return false;
    std::memcpy(out.data(), src, b.raw_size);
    return true;
  }

  thread_local ThreadZstdDCtx tl_dctx;
  if (tl_dctx.ctx == nullptr) return false;
  const size_t rc = ZSTD_decompressDCtx(tl_dctx.ctx, out.data(), b.raw_size,
                                        src, b.stored_size);
  if (ZSTD_isError(rc) || rc != b.raw_size) {
    out.clear();
    return false;
  }
  return true;
}

std::vector<BlobId> BlobStore::query_trigrams_and(
    std::span<const uint32_t> trigrams) const {
  auto snap = load_snapshot();
  if (!snap) return {};
  const uint32_t num_blobs = snap->trigram_num_blobs;
  if (num_blobs == 0u) return {};

  if (trigrams.empty()) {
    std::vector<BlobId> all(num_blobs);
    for (uint32_t i = 0; i < num_blobs; ++i) all[i] = i;
    return all;
  }

  std::vector<uint32_t> uniq(trigrams.begin(), trigrams.end());
  std::sort(uniq.begin(), uniq.end());
  uniq.erase(std::unique(uniq.begin(), uniq.end()), uniq.end());

  std::vector<TrigramDirEntry> entries;
  entries.reserve(uniq.size());
  for (const uint32_t t : uniq) {
    auto found = lookup_trigram(snap->trigram_dir, snap->num_trigrams,
                                snap->postings_bytes, t);
    if (!found.has_value()) {
      return {};
    }
    entries.push_back(*found);
  }

  // Intersect rarest posting list first.
  std::sort(entries.begin(), entries.end(),
            [](const TrigramDirEntry& a, const TrigramDirEntry& b) {
              return a.doc_freq < b.doc_freq;
            });

  std::vector<BlobId> candidates;
  decode_posting_list(entries[0], snap->trigram_postings, num_blobs, candidates);

  std::vector<BlobId> rhs;
  std::vector<BlobId> merged;
  for (size_t i = 1; i < entries.size() && !candidates.empty(); ++i) {
    const TrigramDirEntry& e = entries[i];
    if (e.is_bitset) {
      const uint8_t* bits = snap->trigram_postings + e.offset;
      size_t write_idx = 0;
      for (const BlobId id : candidates) {
        const uint64_t word = read_le64(bits + static_cast<size_t>(id >> 6u) * 8u);
        if ((word & (1ULL << (id & 63u))) != 0ULL) {
          candidates[write_idx++] = id;
        }
      }
      candidates.resize(write_idx);
    } else {
      decode_posting_list(e, snap->trigram_postings, num_blobs, rhs);
      merged.clear();
      merged.reserve(std::min(candidates.size(), rhs.size()));
      std::set_intersection(candidates.begin(), candidates.end(), rhs.begin(),
                            rhs.end(), std::back_inserter(merged));
      candidates.swap(merged);
    }
  }
  return candidates;
}

std::vector<BlobId> BlobStore::query_trigrams_or(
    std::span<const uint32_t> trigrams) const {
  auto snap = load_snapshot();
  if (!snap || trigrams.empty()) return {};
  const uint32_t num_blobs = snap->trigram_num_blobs;
  if (num_blobs == 0u) return {};

  std::vector<uint32_t> uniq(trigrams.begin(), trigrams.end());
  std::sort(uniq.begin(), uniq.end());
  uniq.erase(std::unique(uniq.begin(), uniq.end()), uniq.end());

  std::vector<TrigramDirEntry> entries;
  entries.reserve(uniq.size());
  uint64_t total_df = 0;
  bool any_bitset = false;
  for (const uint32_t t : uniq) {
    auto found = lookup_trigram(snap->trigram_dir, snap->num_trigrams,
                                snap->postings_bytes, t);
    if (found.has_value()) {
      total_df += found->doc_freq;
      any_bitset = any_bitset || found->is_bitset;
      entries.push_back(*found);
    }
  }
  if (entries.empty()) return {};

  if (any_bitset || total_df * 4ULL >= static_cast<uint64_t>(num_blobs)) {
    const uint32_t nwords = bitset_word_count(num_blobs);
    std::vector<uint64_t> bits(nwords, 0ULL);
    std::vector<BlobId> tmp;
    for (const TrigramDirEntry& e : entries) {
      if (e.is_bitset) {
        const uint8_t* p = snap->trigram_postings + e.offset;
        for (uint32_t w = 0; w < nwords; ++w) {
          bits[w] |= read_le64(p + static_cast<size_t>(w) * 8u);
        }
      } else {
        decode_posting_list(e, snap->trigram_postings, num_blobs, tmp);
        for (const BlobId id : tmp) {
          bits[id >> 6u] |= (1ULL << (id & 63u));
        }
      }
    }
    std::vector<BlobId> result;
    for (uint32_t w = 0; w < nwords; ++w) {
      uint64_t word = bits[w];
      while (word != 0ULL) {
        const unsigned bit = static_cast<unsigned>(std::countr_zero(word));
        const uint32_t id = (w << 6u) + bit;
        if (id < num_blobs) result.push_back(id);
        word &= (word - 1ULL);
      }
    }
    return result;
  }

  std::vector<BlobId> result;
  result.reserve(static_cast<size_t>(total_df));
  std::vector<BlobId> tmp;
  for (const TrigramDirEntry& e : entries) {
    decode_posting_list(e, snap->trigram_postings, num_blobs, tmp);
    result.insert(result.end(), tmp.begin(), tmp.end());
  }
  std::sort(result.begin(), result.end());
  result.erase(std::unique(result.begin(), result.end()), result.end());
  return result;
}

IngestResult BlobStore::ingest_blobs(std::span<const BlobIngestItem> items,
                                     BlobIngestOptions ingest_opts) {
  IngestResult res;
  res.ids.resize(items.size(), kInvalidBlobId);
  if (items.empty()) return res;

  std::lock_guard<std::mutex> lock(write_mutex_);

  auto prev = load_snapshot();
  const uint32_t old_num_blobs = prev ? prev->total_blobs : 0u;

  // Deduplicate against already stored blobs AND within this batch.
  struct PendingBlob {
    size_t item_index = 0;
    BlobId assigned_id = 0;
  };
  std::vector<PendingBlob> pending;
  pending.reserve(items.size());

  std::unordered_map<BlobSha, BlobId, BlobShaHash> batch_new_shas;
  batch_new_shas.reserve(items.size());

  uint32_t next_id = old_num_blobs;
  {
    std::shared_lock<std::shared_mutex> sha_lock(sha_mutex_);
    for (size_t i = 0; i < items.size(); ++i) {
      const BlobSha& sha = items[i].sha;
      auto it = sha_to_id_.find(sha);
      if (it != sha_to_id_.end()) {
        res.ids[i] = it->second;
        ++res.reused_count;
        continue;
      }
      auto bit = batch_new_shas.find(sha);
      if (bit != batch_new_shas.end()) {
        res.ids[i] = bit->second;
        ++res.reused_count;
        continue;
      }
      const BlobId assigned = next_id++;
      batch_new_shas.emplace(sha, assigned);
      res.ids[i] = assigned;
      pending.push_back(PendingBlob{i, assigned});
    }
  }

  if (pending.empty()) {
    return res;
  }

  struct ProcessedBlob {
    BlobSha sha{};
    BlobId id = 0;
    uint32_t raw_size = 0;
    uint32_t flags = 0;
    uint64_t payload_hash64 = 0;
    std::vector<uint8_t> stored_payload;
    std::vector<uint32_t> trigrams;
    std::vector<SymbolDef> symbols;
  };

  std::vector<ProcessedBlob> processed(pending.size());
  const uint32_t worker_count = std::min<uint32_t>(
      opts_.num_threads, static_cast<uint32_t>(pending.size()));
  std::atomic<size_t> cursor{0};
  std::exception_ptr worker_err = nullptr;
  std::mutex err_mu;

  auto worker_fn = [&]() {
    try {
      ZstdCCtxGuard cctx;
      if (cctx.ctx == nullptr) {
        throw std::runtime_error("ZSTD_createCCtx failed");
      }
      std::vector<uint8_t> comp_buf;
      while (true) {
        const size_t idx = cursor.fetch_add(1, std::memory_order_relaxed);
        if (idx >= pending.size()) break;

        const BlobIngestItem& item = items[pending[idx].item_index];
        ProcessedBlob& pb = processed[idx];
        pb.sha = item.sha;
        pb.id = pending[idx].assigned_id;
        pb.raw_size = static_cast<uint32_t>(item.content.size());

        // 1. Compress with zstd (store raw if zstd does not shrink).
        if (pb.raw_size > 0u) {
          const size_t bound = ZSTD_compressBound(pb.raw_size);
          if (comp_buf.size() < bound) comp_buf.resize(bound);
          const size_t csz = ZSTD_compressCCtx(
              cctx.ctx, comp_buf.data(), bound, item.content.data(), pb.raw_size,
              opts_.zstd_level);
          if (!ZSTD_isError(csz) && csz < pb.raw_size) {
            pb.flags = kBlobFlagZstd;
            pb.stored_payload.assign(comp_buf.data(), comp_buf.data() + csz);
          } else {
            pb.flags = 0u;
            const auto* raw_p =
                reinterpret_cast<const uint8_t*>(item.content.data());
            pb.stored_payload.assign(raw_p, raw_p + pb.raw_size);
          }
          pb.payload_hash64 =
              checksum64(pb.stored_payload.data(), pb.stored_payload.size());
        } else {
          pb.flags = 0u;
          pb.payload_hash64 = checksum64(nullptr, 0);
        }

        // 2. Extract global trigrams only when updating global trigrams.idx.
        if (ingest_opts.update_global_trigrams) {
          extract_unique_trigrams(item.content, pb.trigrams);
        }

        // 3. Extract multi-language symbols.
        if (ingest_opts.extract_symbols) {
          extract_symbols(item.content, pb.symbols);
        }
      }
    } catch (...) {
      std::lock_guard<std::mutex> g(err_mu);
      if (!worker_err) worker_err = std::current_exception();
    }
  };

  if (worker_count <= 1u) {
    worker_fn();
  } else {
    std::vector<std::thread> threads;
    threads.reserve(worker_count);
    for (uint32_t t = 0; t < worker_count; ++t) {
      threads.emplace_back(worker_fn);
    }
    for (auto& th : threads) th.join();
  }
  if (worker_err) {
    std::rethrow_exception(worker_err);
  }

  // Assemble ONLY the new MetaSegment (strictly O(new_blobs) in CPU & RAM!).
  const uint32_t new_num_blobs =
      old_num_blobs + static_cast<uint32_t>(processed.size());
  auto new_seg = std::make_shared<MetaSegment>();
  new_seg->base_id = old_num_blobs;
  new_seg->blobs.reserve(processed.size());

  std::vector<uint8_t> append_bytes;
  uint64_t new_data_size = committed_data_bytes_;
  size_t total_append = 0;
  for (const auto& pb : processed) total_append += pb.stored_payload.size();
  append_bytes.reserve(total_append);

  for (const auto& pb : processed) {
    BlobMeta meta;
    meta.sha = pb.sha;
    meta.data_offset = new_data_size;
    meta.stored_size = static_cast<uint32_t>(pb.stored_payload.size());
    meta.raw_size = pb.raw_size;
    meta.flags = pb.flags;
    meta.payload_hash64 = pb.payload_hash64;
    meta.sym_offset = static_cast<uint32_t>(new_seg->symbols.size());
    meta.sym_count = static_cast<uint32_t>(pb.symbols.size());

    for (const SymbolDef& sym : pb.symbols) {
      PackedSymbol ps;
      ps.name_offset = static_cast<uint32_t>(new_seg->sym_strings.size());
      ps.name_len = static_cast<uint16_t>(std::min<size_t>(
          sym.name.size(), std::numeric_limits<uint16_t>::max()));
      ps.kind = sym.kind;
      ps.line = sym.line;
      ps.col = sym.col;
      new_seg->sym_strings.append(sym.name.data(), ps.name_len);
      new_seg->symbols.push_back(ps);
    }

    append_bytes.insert(append_bytes.end(), pb.stored_payload.begin(),
                        pb.stored_payload.end());
    new_data_size += meta.stored_size;
    res.raw_bytes_ingested += meta.raw_size;
    res.stored_bytes_ingested += meta.stored_size;
    ++res.ingested_count;
    new_seg->blobs.push_back(meta);
  }

  // 1. Durably append new payloads to blobs.data (truncating uncommitted tail).
  const std::filesystem::path data_path = blobs_dir_ / "blobs.data";
  {
    const int fd = ::open(data_path.c_str(), O_RDWR | O_CREAT,
                          static_cast<mode_t>(0644));
    if (fd < 0) {
      throw std::runtime_error("open(" + data_path.string() +
                               ") failed: " + std::strerror(errno));
    }
    try {
      if (::ftruncate(fd, static_cast<off_t>(committed_data_bytes_)) != 0) {
        throw std::runtime_error("ftruncate(" + data_path.string() +
                                 ") failed: " + std::strerror(errno));
      }
      if (::lseek(fd, static_cast<off_t>(committed_data_bytes_), SEEK_SET) < 0) {
        throw std::runtime_error("lseek(" + data_path.string() +
                                 ") failed: " + std::strerror(errno));
      }
      if (!append_bytes.empty()) {
        write_all_fd(fd, append_bytes.data(), append_bytes.size(),
                     "blobs.data append");
      }
      if (::fsync(fd) != 0) {
        throw std::runtime_error("fsync(" + data_path.string() +
                                 ") failed: " + std::strerror(errno));
      }
    } catch (...) {
      ::close(fd);
      throw;
    }
    ::close(fd);
  }

  // 2. Durably persist ONLY the new metadata (base blobs.meta on first ingest,
  //    or an incremental atomic zstd-compressed meta_NNNNNN.seg thereafter).
  if (old_num_blobs == 0u && next_seg_seq_ == 1u) {
    const std::filesystem::path meta_path = blobs_dir_ / "blobs.meta";
    serialize_meta_file(meta_path, new_seg->blobs, new_data_size,
                        new_seg->symbols, new_seg->sym_strings);
  } else {
    const std::filesystem::path seg_path =
        blobs_dir_ / format_seg_filename(next_seg_seq_);
    serialize_meta_segment(seg_path, old_num_blobs, new_seg->blobs,
                           new_data_size, new_seg->symbols,
                           new_seg->sym_strings, opts_.zstd_level);
    ++next_seg_seq_;
  }

  // 3. Build new Snapshot (sharing existing MetaSegments & mmaps with O(1) cost).
  auto snap = std::make_shared<Snapshot>();
  auto new_data_mm = std::make_shared<MmapFile>();
  new_data_mm->open_readonly(data_path);
  snap->data_mmap = std::move(new_data_mm);

  if (prev) {
    snap->segments = prev->segments;
    snap->segment_ends = prev->segment_ends;
  }
  snap->segments.push_back(new_seg);
  snap->segment_ends.push_back(new_num_blobs);
  snap->total_blobs = new_num_blobs;

  if (ingest_opts.update_global_trigrams) {
    // Build sorted new trigram -> BlobIds pairs from the new batch.
    size_t total_new_postings = 0;
    for (const auto& pb : processed) total_new_postings += pb.trigrams.size();
    std::vector<std::pair<uint32_t, BlobId>> new_pairs;
    new_pairs.reserve(total_new_postings);
    for (const auto& pb : processed) {
      for (const uint32_t t : pb.trigrams) {
        new_pairs.emplace_back(t, pb.id);
      }
    }
    std::sort(new_pairs.begin(), new_pairs.end());

    const uint32_t old_trig_blobs = prev ? prev->trigram_num_blobs : 0u;
    const uint32_t old_num_trigrams = prev ? prev->num_trigrams : 0u;
    const uint32_t old_bitset_words = bitset_word_count(old_trig_blobs);
    const uint32_t new_bitset_words = bitset_word_count(new_num_blobs);

    std::vector<TrigramDirEntry> merged_dir;
    merged_dir.reserve(old_num_trigrams + new_pairs.size() / 4u + 64u);
    std::vector<uint8_t> merged_postings;
    merged_postings.reserve(
        (prev ? static_cast<size_t>(prev->postings_bytes) : 0u) +
        total_new_postings * 2u);

    uint32_t oi = 0;
    size_t ni = 0;
    std::vector<BlobId> scratch_ids;
    while (oi < old_num_trigrams || ni < new_pairs.size()) {
      const uint32_t old_t =
          (oi < old_num_trigrams)
              ? read_le32(prev->trigram_dir +
                          static_cast<size_t>(oi) * kTrigramDirEntryBytes)
              : std::numeric_limits<uint32_t>::max();
      const uint32_t new_t = (ni < new_pairs.size())
                                 ? new_pairs[ni].first
                                 : std::numeric_limits<uint32_t>::max();

      if (old_t < new_t) {
        const TrigramDirEntry oe = read_dir_entry(
            prev->trigram_dir, oi, old_num_trigrams, prev->postings_bytes);
        const bool want_bitset = should_use_bitset(oe.doc_freq, new_num_blobs);
        TrigramDirEntry me;
        me.trigram = oe.trigram;
        me.doc_freq = oe.doc_freq;
        me.is_bitset = want_bitset;
        me.offset = merged_postings.size();
        if (!oe.is_bitset && !want_bitset) {
          const uint8_t* src = prev->trigram_postings + oe.offset;
          merged_postings.insert(merged_postings.end(), src, src + oe.byte_len);
        } else if (oe.is_bitset && want_bitset &&
                   old_bitset_words == new_bitset_words) {
          const uint8_t* src = prev->trigram_postings + oe.offset;
          merged_postings.insert(merged_postings.end(), src, src + oe.byte_len);
        } else if (oe.is_bitset && want_bitset &&
                   new_bitset_words > old_bitset_words) {
          const uint8_t* src = prev->trigram_postings + oe.offset;
          merged_postings.insert(merged_postings.end(), src, src + oe.byte_len);
          merged_postings.resize(
              merged_postings.size() +
                  static_cast<size_t>(new_bitset_words - old_bitset_words) * 8u,
              0u);
        } else {
          decode_posting_list(oe, prev->trigram_postings, old_trig_blobs,
                              scratch_ids);
          encode_posting_list(scratch_ids, new_num_blobs, me.is_bitset,
                              merged_postings);
        }
        merged_dir.push_back(me);
        ++oi;
      } else if (new_t < old_t) {
        scratch_ids.clear();
        while (ni < new_pairs.size() && new_pairs[ni].first == new_t) {
          scratch_ids.push_back(new_pairs[ni].second);
          ++ni;
        }
        TrigramDirEntry me;
        me.trigram = new_t;
        me.doc_freq = static_cast<uint32_t>(scratch_ids.size());
        me.offset = merged_postings.size();
        encode_posting_list(scratch_ids, new_num_blobs, me.is_bitset,
                            merged_postings);
        merged_dir.push_back(me);
      } else {
        const TrigramDirEntry oe = read_dir_entry(
            prev->trigram_dir, oi, old_num_trigrams, prev->postings_bytes);
        decode_posting_list(oe, prev->trigram_postings, old_trig_blobs,
                            scratch_ids);
        while (ni < new_pairs.size() && new_pairs[ni].first == new_t) {
          scratch_ids.push_back(new_pairs[ni].second);
          ++ni;
        }
        TrigramDirEntry me;
        me.trigram = new_t;
        me.doc_freq = static_cast<uint32_t>(scratch_ids.size());
        me.offset = merged_postings.size();
        encode_posting_list(scratch_ids, new_num_blobs, me.is_bitset,
                            merged_postings);
        merged_dir.push_back(me);
        ++oi;
      }
    }

    const std::filesystem::path trig_path = blobs_dir_ / "trigrams.idx";
    serialize_trigrams_file(trig_path, new_num_blobs, merged_dir,
                            merged_postings);

    auto new_trig_mm = std::make_shared<MmapFile>();
    new_trig_mm->open_readonly(trig_path);
    const uint8_t* tb = new_trig_mm->data();
    snap->trigrams_mmap = std::move(new_trig_mm);
    snap->trigram_num_blobs = new_num_blobs;
    snap->num_trigrams = static_cast<uint32_t>(merged_dir.size());
    snap->trigram_dir = tb + kTrigramHeaderBytes;
    snap->trigram_postings =
        snap->trigram_dir +
        static_cast<size_t>(snap->num_trigrams) * kTrigramDirEntryBytes;
    snap->postings_bytes = merged_postings.size();
  } else if (prev) {
    // O(1): keep existing global trigrams.idx untouched.
    snap->trigrams_mmap = prev->trigrams_mmap;
    snap->trigram_num_blobs = prev->trigram_num_blobs;
    snap->num_trigrams = prev->num_trigrams;
    snap->trigram_dir = prev->trigram_dir;
    snap->trigram_postings = prev->trigram_postings;
    snap->postings_bytes = prev->postings_bytes;
  }

  {
    std::unique_lock<std::shared_mutex> sha_lock(sha_mutex_);
    for (const auto& pb : processed) {
      sha_to_id_.emplace(pb.sha, pb.id);
    }
  }
  committed_data_bytes_ = new_data_size;
  publish_snapshot(std::move(snap));

  return res;
}

uint64_t BlobStore::total_disk_bytes() const {
  uint64_t total = 0;
  std::error_code ec;
  for (const auto& entry :
       std::filesystem::directory_iterator(blobs_dir_, ec)) {
    if (entry.is_regular_file(ec)) {
      total += entry.file_size(ec);
    }
  }
  return total;
}

uint64_t BlobStore::mapped_bytes() const noexcept {
  auto snap = load_snapshot();
  if (!snap) return 0u;
  uint64_t total = 0u;
  if (snap->data_mmap) total += snap->data_mmap->size();
  if (snap->trigrams_mmap) total += snap->trigrams_mmap->size();
  return total;
}

}  // namespace splm::server
