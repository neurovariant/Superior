#include "index_v2.hpp"

#include "../fast/grep_index.hpp"
#include "splm/fast_kernels.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <stdexcept>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#if defined(__ARM_NEON) || defined(__aarch64__)
#include <arm_neon.h>
#define SPLM_IDX_HAS_NEON 1
#else
#define SPLM_IDX_HAS_NEON 0
#endif

namespace splm::grep_v2::detail {

namespace {

constexpr uint32_t kIndexFlagSnapshot = 1u << 0;
constexpr uint32_t kIndexFlagLz4Snapshot = 1u << 1;
constexpr uint32_t kIndexFlagLineAccel = 1u << 2;
constexpr uint32_t kIndexFlagChecksum = 1u << 4;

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

inline uint64_t align8(uint64_t v) noexcept { return (v + 7ULL) & ~7ULL; }

inline void require(bool ok, const char* msg = "Corrupt grep index") {
  if (!ok) throw std::runtime_error(msg);
}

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

struct alignas(8) HeaderV2 {
  char magic[8];
  uint32_t flags;
  uint32_t header_bytes;
  uint32_t num_files;
  uint32_t num_trigrams;
  uint64_t total_postings;
  uint64_t paths_off;
  uint64_t paths_bytes;
  uint64_t path_offs_off;
  uint64_t dict_off;
  uint64_t postings_off;
  uint64_t postings_bytes;
  uint64_t snapshot_offs_off;
  uint64_t raw_sizes_off;
  uint64_t line_accel_off;
  uint64_t file_bytes;
};
static_assert(sizeof(HeaderV2) == 112);

struct alignas(8) DictionaryEntry {
  uint32_t key_codec;
  uint32_t df;
  uint64_t offset;
};
static_assert(sizeof(DictionaryEntry) == 16);

struct alignas(8) LineAccelHeader {
  uint32_t num_trigrams;
  uint32_t restart_stride;
  uint32_t total_lines;
  uint32_t total_restarts;
  uint64_t doc_first_line_off;
  uint64_t line_starts_off;
  uint64_t entries_off;
  uint64_t restarts_off;
  uint64_t postings_off;
  uint64_t postings_bytes;
};
static_assert(sizeof(LineAccelHeader) == 64);

struct alignas(8) LineAccelEntry {
  uint32_t raw_trigram;
  uint32_t count;
  uint32_t restart_begin;
  uint32_t restart_count;
  uint64_t payload_off;
  uint64_t payload_end;
};
static_assert(sizeof(LineAccelEntry) == 32);

struct alignas(8) LineRestart {
  uint32_t line_id;
  uint32_t byte_off;
};
static_assert(sizeof(LineRestart) == 8);

inline bool read_uvarint(const uint8_t*& p, const uint8_t* end, uint32_t& out) noexcept {
  uint32_t val = 0;
  unsigned shift = 0;
  while (p < end) {
    const uint8_t byte = *p++;
    if (shift == 28 && (byte & 0xf0u) != 0) return false;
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

inline uint16_t load_u16_le(const uint8_t* p) noexcept {
  uint16_t v = 0;
  std::memcpy(&v, p, 2);
  return v;
}

void lz4_decompress_block(const uint8_t* src, size_t src_len, uint8_t* dst, size_t dst_len) {
  const uint8_t* ip = src;
  const uint8_t* const iend = src + src_len;
  uint8_t* op = dst;
  uint8_t* const oend = dst + dst_len;

  while (ip < iend) {
    const uint8_t token = *ip++;
    size_t lit_len = static_cast<size_t>(token >> 4);
    if (lit_len == 15) {
      uint8_t s = 0;
      do {
        require(ip < iend, "Corrupt LZ4 stream: truncated literal length");
        s = *ip++;
        lit_len += s;
      } while (s == 255);
    }
    require(lit_len <= static_cast<size_t>(iend - ip) && lit_len <= static_cast<size_t>(oend - op),
            "Corrupt LZ4 stream: literal out of bounds");
    if (lit_len) {
      std::memcpy(op, ip, lit_len);
      ip += lit_len;
      op += lit_len;
    }
    if (ip == iend) break;

    require(static_cast<size_t>(iend - ip) >= 2, "Corrupt LZ4 stream: missing offset");
    const uint16_t offset = load_u16_le(ip);
    ip += 2;
    require(offset > 0 && offset <= static_cast<size_t>(op - dst),
            "Corrupt LZ4 stream: invalid match offset");

    size_t match_len = static_cast<size_t>(token & 0x0fu) + 4u;
    if ((token & 0x0fu) == 15u) {
      uint8_t s = 0;
      do {
        require(ip < iend, "Corrupt LZ4 stream: truncated match length");
        s = *ip++;
        match_len += s;
      } while (s == 255);
    }
    require(match_len <= static_cast<size_t>(oend - op),
            "Corrupt LZ4 stream: match overflows output");

    const uint8_t* match = op - offset;
    if (offset >= 8) {
      while (match_len >= 8) {
        std::memcpy(op, match, 8);
        op += 8;
        match += 8;
        match_len -= 8;
      }
      while (match_len--) *op++ = *match++;
    } else {
      while (match_len--) *op++ = *match++;
    }
  }
  require(op == oend, "Corrupt LZ4 stream: decoded size mismatch");
}

// Linear sorted intersection (used by SparseVarintBitmap)
void intersect_sorted_linear(std::vector<uint32_t>& a, const uint32_t* b, size_t nb) noexcept {
  size_t ia = 0, ib = 0, out = 0;
  const size_t na = a.size();
  while (ia < na && ib < nb) {
    if (a[ia] < b[ib]) ++ia;
    else if (a[ia] > b[ib]) ++ib;
    else {
      a[out++] = a[ia];
      ++ia;
      ++ib;
    }
  }
  a.resize(out);
}

// Exponential galloping sorted intersection (used by GallopingSkip)
void intersect_sorted_gallop(std::vector<uint32_t>& a, const uint32_t* b, size_t nb) noexcept {
  if (a.empty() || nb == 0) {
    a.clear();
    return;
  }
  if (a.size() * 8 >= nb) {
    intersect_sorted_linear(a, b, nb);
    return;
  }
  size_t out = 0;
  size_t ib = 0;
  for (size_t ia = 0; ia < a.size() && ib < nb; ++ia) {
    const uint32_t target = a[ia];
    if (b[ib] < target) {
      // Exponential gallop forward in b
      size_t step = 1;
      size_t lo = ib;
      while (lo + step < nb && b[lo + step] < target) {
        lo += step;
        step <<= 1;
      }
      size_t hi = std::min(nb, lo + step + 1);
      // Branchless binary search in [lo, hi)
      size_t len = hi - lo;
      while (len > 1) {
        const size_t half = len >> 1;
        lo += (b[lo + half] < target) ? half : 0;
        len -= half;
      }
      ib = (b[lo] < target) ? (lo + 1) : lo;
    }
    if (ib < nb && b[ib] == target) {
      a[out++] = target;
      ++ib;
    }
  }
  a.resize(out);
}

// Fast sorted union leveraging splm::fast::merge_sorted_dispatch + linear dedup
void union_sorted_fast(std::vector<uint32_t>& a, const std::vector<uint32_t>& b) {
  if (b.empty()) return;
  if (a.empty()) {
    a = b;
    return;
  }
  std::vector<uint32_t> merged(a.size() + b.size());
  // Use splm::fast two-pointer / branchless merge kernel (schedule 1 = branchless/two-pointer)
  splm::fast::merge_sorted_dispatch(1, a.data(), a.size(), b.data(), b.size(), merged.data());
  size_t out = 0;
  for (size_t i = 0; i < merged.size(); ++i) {
    if (out == 0 || merged[i] != merged[out - 1]) merged[out++] = merged[i];
  }
  merged.resize(out);
  a.swap(merged);
}

void fill_pattern_rarity(std::string_view pat, bool ci, GrepTelemetry& t) noexcept {
  t.needle_len = static_cast<uint32_t>(pat.size());
  if (pat.empty()) return;
  size_t o1 = 0, o2 = 0, o3 = 0;
  const auto* ptr = reinterpret_cast<const uint8_t*>(pat.data());
  pick_anchors_3(ptr, pat.size(), o1, o2, o3);
  auto adj = [&](uint8_t c) noexcept -> uint32_t {
    if (ci && c >= 'A' && c <= 'Z') c = static_cast<uint8_t>(c | 0x20u);
    return byte_rarity_score(c);
  };
  t.rarity_1 = adj(ptr[o1]);
  t.rarity_2 = (pat.size() >= 2) ? adj(ptr[o2]) : t.rarity_1;
  t.rarity_3 = (pat.size() >= 3) ? adj(ptr[o3]) : t.rarity_2;
  uint32_t rep = 0;
  if (pat.size() >= 2 && ptr[o1] == ptr[o2]) rep = 1;
  if (t.rarity_1 <= 15 && t.rarity_2 <= 15) rep = 1;
  t.repeat_flag = rep;
}

}  // namespace

struct IndexV2Reader::Impl {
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
  uint64_t avg_doc_bytes_est = 0;
  uint64_t max_doc_bytes_est = 0;

  const char* paths_blob = nullptr;
  uint64_t paths_bytes = 0;
  const uint32_t* path_offs = nullptr;

  const uint32_t* v1_trig_keys = nullptr;
  const uint32_t* v1_post_offs = nullptr;
  const uint32_t* v1_postings = nullptr;

  const DictionaryEntry* v2_dict = nullptr;
  const uint8_t* v2_postings = nullptr;
  uint64_t v2_postings_bytes = 0;
  uint32_t bitmap_words = 0;
  size_t bitmap_bytes = 0;

  const uint64_t* snapshot_offs = nullptr;
  const uint32_t* raw_sizes = nullptr;
  uint64_t snapshot_min_off = 0;
  uint64_t snapshot_max_off = 0;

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

  uint64_t payload_end = 0;

  void check_table(uint64_t offset, uint64_t count, size_t width) const {
    require(offset <= payload_end && (offset % width) == 0 && count <= (payload_end - offset) / width);
  }

  explicit Impl(const std::string& index_path) {
    int ifd = ::open(index_path.c_str(), O_RDONLY | O_CLOEXEC);
    if (ifd < 0) throw std::runtime_error("Cannot open trigram index: " + index_path);
    struct stat ist{};
    if (::fstat(ifd, &ist) != 0 || ist.st_size < static_cast<off_t>(sizeof(HeaderV1))) {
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

    check_table(hdr->paths_off, hdr->paths_bytes, 1);
    check_table(hdr->path_offs_off, static_cast<uint64_t>(num_files) + 1ULL, 4);
    check_table(hdr->trig_keys_off, num_trigrams, 4);
    check_table(hdr->post_offs_off, static_cast<uint64_t>(num_trigrams) + 1ULL, 4);
    check_table(hdr->postings_off, total_postings, 4);

    paths_blob = reinterpret_cast<const char*>(raw + hdr->paths_off);
    paths_bytes = hdr->paths_bytes;
    path_offs = reinterpret_cast<const uint32_t*>(raw + hdr->path_offs_off);
    v1_trig_keys = reinterpret_cast<const uint32_t*>(raw + hdr->trig_keys_off);
    v1_post_offs = reinterpret_cast<const uint32_t*>(raw + hdr->post_offs_off);
    v1_postings = reinterpret_cast<const uint32_t*>(raw + hdr->postings_off);

    require(path_offs[0] == 0 && path_offs[num_files] == paths_bytes);

    if (is_snapshot) {
      const uint64_t table = align8(hdr->postings_off + total_postings * 4ULL);
      check_table(table, static_cast<uint64_t>(num_files) + 1ULL, 8);
      snapshot_offs = reinterpret_cast<const uint64_t*>(raw + table);
      const uint64_t data_start = table + (static_cast<uint64_t>(num_files) + 1ULL) * 8ULL;
      snapshot_min_off = data_start;
      snapshot_max_off = file_size;
      require(snapshot_offs[0] == data_start && snapshot_offs[num_files] == file_size);
      if (num_files > 0) {
        avg_doc_bytes_est = std::max<uint64_t>(1, (snapshot_offs[num_files] - snapshot_offs[0]) / num_files);
        uint64_t mx = 0;
        const uint32_t step = std::max<uint32_t>(1, num_files / 16u);
        for (uint32_t i = 0; i < num_files; i += step) {
          require(snapshot_offs[i] <= snapshot_offs[i + 1] && snapshot_offs[i + 1] <= file_size);
          mx = std::max(mx, snapshot_offs[i + 1] - snapshot_offs[i]);
        }
        max_doc_bytes_est = std::max(mx, avg_doc_bytes_est);
      }
    }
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
      uint64_t expected_csum = 0;
      std::memcpy(&expected_csum, raw + payload_end, sizeof(expected_csum));
      const uint64_t actual_csum =
          splm::fast::detail::compute_index_checksum64(raw, static_cast<size_t>(payload_end));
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
    bitmap_words = (static_cast<uint64_t>(num_files) + 63u) / 64u;
    bitmap_bytes = static_cast<size_t>(bitmap_words) * sizeof(uint64_t);

    check_table(hdr->paths_off, hdr->paths_bytes, 1);
    check_table(hdr->path_offs_off, static_cast<uint64_t>(num_files) + 1ULL, 4);
    check_table(hdr->dict_off, static_cast<uint64_t>(num_trigrams) + 1ULL, 8);
    require(static_cast<uint64_t>(num_trigrams) + 1ULL <= (payload_end - hdr->dict_off) / sizeof(DictionaryEntry));
    check_table(hdr->postings_off, hdr->postings_bytes, 1);

    paths_blob = reinterpret_cast<const char*>(raw + hdr->paths_off);
    paths_bytes = hdr->paths_bytes;
    path_offs = reinterpret_cast<const uint32_t*>(raw + hdr->path_offs_off);
    v2_dict = reinterpret_cast<const DictionaryEntry*>(raw + hdr->dict_off);
    v2_postings = raw + hdr->postings_off;
    v2_postings_bytes = hdr->postings_bytes;

    // O(1) sentinel validation at open; per-doc path bounds are checked lazily in get_path(doc).
    require(path_offs[0] == 0 && path_offs[num_files] == paths_bytes);
    if (num_files > 0) {
      require(paths_bytes > 0 && paths_blob[paths_bytes - 1] == '\0');
    }
    require(v2_dict[num_trigrams].offset == v2_postings_bytes);

    if (is_snapshot) {
      if (is_lz4) {
        check_table(hdr->raw_sizes_off, num_files, 4);
        raw_sizes = reinterpret_cast<const uint32_t*>(raw + hdr->raw_sizes_off);
      }
      check_table(hdr->snapshot_offs_off, static_cast<uint64_t>(num_files) + 1ULL, 8);
      snapshot_offs = reinterpret_cast<const uint64_t*>(raw + hdr->snapshot_offs_off);
      snapshot_min_off = align8(hdr->snapshot_offs_off + (static_cast<uint64_t>(num_files) + 1ULL) * 8ULL);
      snapshot_max_off = has_line_acc ? hdr->line_accel_off : payload_end;
      require(snapshot_offs[0] >= snapshot_min_off && snapshot_offs[num_files] <= snapshot_max_off &&
              snapshot_offs[0] <= snapshot_offs[num_files]);

      // O(1) size estimates via exact total + 16-doc uniform stride sample (avoids faulting all doc pages).
      if (num_files > 0) {
        const uint32_t step = std::max<uint32_t>(1, num_files / 16u);
        uint64_t sample_sum = 0;
        uint64_t sample_cnt = 0;
        uint64_t mx = 0;
        for (uint32_t i = 0; i < num_files; i += step) {
          require(snapshot_offs[i] <= snapshot_offs[i + 1] && snapshot_offs[i + 1] <= snapshot_max_off);
          const uint64_t stored_sz = snapshot_offs[i + 1] - snapshot_offs[i];
          if (is_lz4) {
            require(stored_sz <= raw_sizes[i]);
            sample_sum += raw_sizes[i];
            mx = std::max<uint64_t>(mx, raw_sizes[i]);
          } else {
            sample_sum += stored_sz;
            mx = std::max<uint64_t>(mx, stored_sz);
          }
          ++sample_cnt;
        }
        if (is_lz4) {
          avg_doc_bytes_est = std::max<uint64_t>(1, sample_sum / std::max<uint64_t>(1, sample_cnt));
        } else {
          avg_doc_bytes_est = std::max<uint64_t>(1, (snapshot_offs[num_files] - snapshot_offs[0]) / num_files);
        }
        max_doc_bytes_est = std::max(mx, avg_doc_bytes_est);
      }
    }

    if (has_line_acc) {
      check_table(hdr->line_accel_off, sizeof(LineAccelHeader) / 8, 8);
      const auto* lh = reinterpret_cast<const LineAccelHeader*>(raw + hdr->line_accel_off);
      require(lh->restart_stride > 0 && (lh->restart_stride & (lh->restart_stride - 1u)) == 0);
      la_num_trigrams = lh->num_trigrams;
      la_restart_stride = lh->restart_stride;
      la_total_lines = lh->total_lines;
      la_total_restarts = lh->total_restarts;

      check_table(lh->doc_first_line_off, static_cast<uint64_t>(num_files) + 1ULL, 4);
      check_table(lh->line_starts_off, static_cast<uint64_t>(la_total_lines) + num_files, 4);
      require(lh->entries_off <= payload_end && (lh->entries_off % 8) == 0 &&
              static_cast<uint64_t>(la_num_trigrams) <= (payload_end - lh->entries_off) / sizeof(LineAccelEntry));
      require(lh->restarts_off <= payload_end && (lh->restarts_off % 8) == 0 &&
              static_cast<uint64_t>(la_total_restarts) <= (payload_end - lh->restarts_off) / sizeof(LineRestart));
      check_table(lh->postings_off, lh->postings_bytes, 1);

      la_doc_first_line = reinterpret_cast<const uint32_t*>(raw + lh->doc_first_line_off);
      la_line_starts = reinterpret_cast<const uint32_t*>(raw + lh->line_starts_off);
      la_entries = reinterpret_cast<const LineAccelEntry*>(raw + lh->entries_off);
      la_restarts = reinterpret_cast<const LineRestart*>(raw + lh->restarts_off);
      la_postings = raw + lh->postings_off;
      la_postings_bytes = lh->postings_bytes;

      // O(1) sentinel checks at open; per-trigram & per-doc bounds checked lazily on lookup/access.
      require(la_doc_first_line[0] == 0 && la_doc_first_line[num_files] == la_total_lines);
    }
  }

  std::string_view get_path(uint32_t doc) const {
    require(doc < num_files, "Corrupt grep index: doc out of range");
    const uint32_t s = path_offs[doc];
    const uint32_t e = path_offs[doc + 1];
    require(s < e && e <= paths_bytes, "Corrupt grep index: bad path offsets");
    if (v2) {
      require(paths_blob[e - 1] == '\0', "Corrupt grep index: missing NUL terminator");
      return {paths_blob + s, static_cast<size_t>(e - s - 1)};
    }
    return {paths_blob + s, static_cast<size_t>(e - s)};
  }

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
    require(v2_dict[b].df <= num_files, "Corrupt grep index: invalid df");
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

  int64_t lookup_line_accel(uint32_t raw_trig) const {
    if (!has_line_acc || la_num_trigrams == 0) return -1;
    size_t b = 0;
    size_t len = la_num_trigrams;
    while (len > 1) {
      const size_t half = len >> 1;
      b += (la_entries[b + half].raw_trigram <= raw_trig) ? half : 0;
      len -= half;
    }
    if (la_entries[b].raw_trigram != raw_trig) return -1;
    const auto& e = la_entries[b];
    require(e.payload_off <= e.payload_end && e.payload_end <= la_postings_bytes,
            "Corrupt grep index: bad line accel payload bounds");
    require(static_cast<uint64_t>(e.restart_begin) + e.restart_count <= la_total_restarts,
            "Corrupt grep index: bad line accel restart bounds");
    return static_cast<int64_t>(b);
  }

  const uint8_t* bitmap_ptr(size_t dict_idx) const noexcept {
    return v2_postings + v2_dict[dict_idx].offset;
  }

  inline uint64_t load_bm_word(const uint8_t* bm, uint32_t word_idx) const noexcept {
    uint64_t w = 0;
    std::memcpy(&w, bm + static_cast<size_t>(word_idx) * 8u, 8);
    return w;
  }

  void decode_v2_varint(size_t dict_idx, std::vector<uint32_t>& out) const {
    const auto& entry = v2_dict[dict_idx];
    const uint8_t* p = v2_postings + entry.offset;
    const uint8_t* const end = v2_postings + v2_dict[dict_idx + 1].offset;
    out.clear();
    out.reserve(entry.df);
    uint32_t doc = 0;
    bool first = true;
    while (p < end) {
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

  // Linear merge filter against varint list (S0)
  void filter_by_v2_varint(std::vector<uint32_t>& cur, size_t dict_idx) const {
    if (cur.empty()) return;
    const auto& entry = v2_dict[dict_idx];
    const uint8_t* p = v2_postings + entry.offset;
    const uint8_t* const end = v2_postings + v2_dict[dict_idx + 1].offset;
    std::vector<uint32_t> out;
    out.reserve(std::min<size_t>(cur.size(), entry.df));
    size_t ci = 0;
    uint32_t doc = 0;
    uint32_t seen_cnt = 0;
    bool first = true;
    while (p < end) {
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

  // Early-exit upper-bounded varint filter (S2 GallopingSkip): stops decoding as soon as doc > cur.back().
  void filter_by_v2_varint_early_exit(std::vector<uint32_t>& cur, size_t dict_idx) const {
    if (cur.empty()) return;
    const auto& entry = v2_dict[dict_idx];
    const uint8_t* p = v2_postings + entry.offset;
    const uint8_t* const end = v2_postings + v2_dict[dict_idx + 1].offset;
    const uint32_t max_target = cur.back();
    size_t ci = 0;
    size_t write = 0;
    uint32_t doc = 0;
    bool first = true;
    while (p < end) {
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
      if (doc > max_target) break;  // Early exit: zero remaining matches possible.
      if (ci < cur.size() && cur[ci] < doc) {
        // Gallop over skipped candidates, then refine the small final interval.
        size_t step = 1;
        while (step < cur.size() - ci && cur[ci + step] < doc) step *= 2;
        const auto first = cur.begin() + ci + step / 2;
        const auto last = cur.begin() + std::min(cur.size(), ci + step + 1);
        ci = std::lower_bound(first, last, doc) - cur.begin();
      }
      if (ci >= cur.size()) break;
      if (cur[ci] == doc) {
        cur[write++] = doc;
        ++ci;
      }
    }
    cur.resize(write);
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

  // NEON 128-bit 4x unrolled wordwise bitmap AND (512 bits/iter) operating on stack or heap buffer
  bool and_bitmap_into_neon_ptr(uint64_t* dst, size_t dict_idx) const noexcept {
    const uint8_t* bm = bitmap_ptr(dict_idx);
    const uint32_t n = bitmap_words;
    uint32_t wi = 0;
    uint64_t any = 0;

#if SPLM_IDX_HAS_NEON
    uint64x2_t vany = vdupq_n_u64(0);
    while (wi + 8 <= n) {
      uint64x2_t a0 = vld1q_u64(dst + wi + 0);
      uint64x2_t a1 = vld1q_u64(dst + wi + 2);
      uint64x2_t a2 = vld1q_u64(dst + wi + 4);
      uint64x2_t a3 = vld1q_u64(dst + wi + 6);
      uint64x2_t b0 = vreinterpretq_u64_u8(vld1q_u8(bm + (wi + 0) * 8u));
      uint64x2_t b1 = vreinterpretq_u64_u8(vld1q_u8(bm + (wi + 2) * 8u));
      uint64x2_t b2 = vreinterpretq_u64_u8(vld1q_u8(bm + (wi + 4) * 8u));
      uint64x2_t b3 = vreinterpretq_u64_u8(vld1q_u8(bm + (wi + 6) * 8u));
      a0 = vandq_u64(a0, b0);
      a1 = vandq_u64(a1, b1);
      a2 = vandq_u64(a2, b2);
      a3 = vandq_u64(a3, b3);
      vst1q_u64(dst + wi + 0, a0);
      vst1q_u64(dst + wi + 2, a1);
      vst1q_u64(dst + wi + 4, a2);
      vst1q_u64(dst + wi + 6, a3);
      vany = vorrq_u64(vany, vorrq_u64(vorrq_u64(a0, a1), vorrq_u64(a2, a3)));
      wi += 8;
    }
    any |= vgetq_lane_u64(vany, 0) | vgetq_lane_u64(vany, 1);
#endif

    for (; wi < n; ++wi) {
      dst[wi] &= load_bm_word(bm, wi);
      any |= dst[wi];
    }
    return any != 0;
  }

  bool and_bitmap_into_neon(std::vector<uint64_t>& acc, size_t dict_idx) const noexcept {
    return and_bitmap_into_neon_ptr(acc.data(), dict_idx);
  }

  void extract_bitmap_docs_ptr(const uint64_t* words, std::vector<uint32_t>& out) const {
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

  void extract_bitmap_docs(const std::vector<uint64_t>& words, std::vector<uint32_t>& out) const {
    extract_bitmap_docs_ptr(words.data(), out);
  }

  std::vector<uint32_t> all_docs() const {
    std::vector<uint32_t> out(num_files);
    for (uint32_t i = 0; i < num_files; ++i) out[i] = i;
    return out;
  }

  // Distinct IndexSchedule execution for literal candidates
  std::vector<uint32_t> literal_candidates(std::string_view pattern, IndexSchedule sched) const {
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
      std::vector<uint32_t> cands(slices[0].ptr, slices[0].ptr + slices[0].len);
      for (uint32_t d : cands) require(d < num_files);
      for (size_t i = 1; i < slices.size() && !cands.empty(); ++i) {
        if (sched == IndexSchedule::GallopingSkip) {
          intersect_sorted_gallop(cands, slices[i].ptr, slices[i].len);
        } else {
          intersect_sorted_linear(cands, slices[i].ptr, slices[i].len);
        }
      }
      return cands;
    }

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

    // S1: WordwiseBitmapAnd — NEON 512-bit bitmap AND path (handles dense bitmaps and mixed bitmap+sparse!)
    if (sched == IndexSchedule::WordwiseBitmapAnd && !bitmap_idxs.empty()) {
      std::vector<uint64_t> acc(bitmap_words);
      const uint8_t* bm0 = bitmap_ptr(bitmap_idxs[0]);
      std::memcpy(acc.data(), bm0, bitmap_bytes);
      for (size_t i = 1; i < bitmap_idxs.size(); ++i) {
        if (!and_bitmap_into_neon(acc, bitmap_idxs[i])) return {};
      }
      std::vector<uint32_t> cands;
      if (!sparse_idxs.empty()) {
        std::sort(sparse_idxs.begin(), sparse_idxs.end(),
                  [&](size_t a, size_t b) { return v2_dict[a].df < v2_dict[b].df; });
        decode_v2_varint(sparse_idxs[0], cands);
        // Filter decoded sparse list directly through our NEON-intersected combined bitmap.
        size_t write = 0;
        for (uint32_t doc : cands) {
          if ((acc[doc >> 6] >> (doc & 63u)) & 1ULL) cands[write++] = doc;
        }
        cands.resize(write);
        for (size_t i = 1; i < sparse_idxs.size() && !cands.empty(); ++i) {
          filter_by_v2_varint_early_exit(cands, sparse_idxs[i]);
        }
      } else {
        extract_bitmap_docs(acc, cands);
      }
      return cands;
    }

    // S2: GallopingSkip — shortest sparse decode -> bitmap filter -> early-exit varint skip.
    if (!sparse_idxs.empty()) {
      std::sort(sparse_idxs.begin(), sparse_idxs.end(),
                [&](size_t a, size_t b) { return v2_dict[a].df < v2_dict[b].df; });
      std::vector<uint32_t> cands;
      decode_v2_varint(sparse_idxs[0], cands);
      for (size_t bidx : bitmap_idxs) {
        if (cands.empty()) break;
        filter_by_v2_bitmap(cands, bidx);
      }
      for (size_t i = 1; i < sparse_idxs.size() && !cands.empty(); ++i) {
        if (sched == IndexSchedule::GallopingSkip || sched == IndexSchedule::LineAccelJump) {
          filter_by_v2_varint_early_exit(cands, sparse_idxs[i]);
        } else {
          filter_by_v2_varint(cands, sparse_idxs[i]);
        }
      }
      return cands;
    }

    if (bitmap_idxs.empty()) return {};

    // Pure dense bitmap intersection (NEON accelerated)
    std::vector<uint64_t> acc(bitmap_words);
    std::memcpy(acc.data(), bitmap_ptr(bitmap_idxs[0]), bitmap_bytes);
    for (size_t i = 1; i < bitmap_idxs.size(); ++i) {
      if (!and_bitmap_into_neon(acc, bitmap_idxs[i])) return {};
    }
    std::vector<uint32_t> cands;
    extract_bitmap_docs(acc, cands);
    return cands;
  }

  // Zero-re-lookup, stack-allocated candidate evaluation from a pre-probed ProbedLiteral.
  void literal_candidates_probed(const ProbedLiteral& probed,
                                 std::string_view pattern,
                                 IndexSchedule sched,
                                 std::vector<uint32_t>& out) const {
    out.clear();
    if (probed.missing_trigram) return;
    if (probed.short_literal) {
      out.resize(num_files);
      for (uint32_t i = 0; i < num_files; ++i) out[i] = i;
      return;
    }
    if (probed.truncated || !probed.is_v2) {
      out = literal_candidates(pattern, sched);
      return;
    }

    std::array<uint32_t, ProbedLiteral::kMaxTrigs> sparse_idxs{};
    std::array<uint32_t, ProbedLiteral::kMaxTrigs> bitmap_idxs{};
    size_t n_sp = 0;
    size_t n_bm = 0;
    for (uint32_t i = 0; i < probed.num_dict; ++i) {
      const uint32_t idx = probed.dict_idxs[i];
      if ((v2_dict[idx].key_codec & 0xffu) == 1u) {
        bitmap_idxs[n_bm++] = idx;
      } else {
        sparse_idxs[n_sp++] = idx;
      }
    }

    // Stack-resident bitmap accumulator for corpora <= 16,384 files (zero heap alloc!)
    alignas(16) uint64_t stack_acc[256];
    std::vector<uint64_t> heap_acc;
    auto get_acc = [&]() -> uint64_t* {
      if (bitmap_words <= 256u) return stack_acc;
      heap_acc.resize(bitmap_words);
      return heap_acc.data();
    };

    if (sched == IndexSchedule::WordwiseBitmapAnd && n_bm > 0) {
      uint64_t* acc = get_acc();
      std::memcpy(acc, bitmap_ptr(bitmap_idxs[0]), bitmap_bytes);
      for (size_t i = 1; i < n_bm; ++i) {
        if (!and_bitmap_into_neon_ptr(acc, bitmap_idxs[i])) return;
      }
      if (n_sp > 0) {
        std::sort(sparse_idxs.begin(), sparse_idxs.begin() + n_sp,
                  [&](uint32_t a, uint32_t b) { return v2_dict[a].df < v2_dict[b].df; });
        decode_v2_varint(sparse_idxs[0], out);
        size_t write = 0;
        for (uint32_t doc : out) {
          if ((acc[doc >> 6] >> (doc & 63u)) & 1ULL) out[write++] = doc;
        }
        out.resize(write);
        for (size_t i = 1; i < n_sp && !out.empty(); ++i) {
          filter_by_v2_varint_early_exit(out, sparse_idxs[i]);
        }
      } else {
        extract_bitmap_docs_ptr(acc, out);
      }
      return;
    }

    if (n_sp > 0) {
      std::sort(sparse_idxs.begin(), sparse_idxs.begin() + n_sp,
                [&](uint32_t a, uint32_t b) { return v2_dict[a].df < v2_dict[b].df; });
      decode_v2_varint(sparse_idxs[0], out);
      for (size_t i = 0; i < n_bm && !out.empty(); ++i) {
        filter_by_v2_bitmap(out, bitmap_idxs[i]);
      }
      for (size_t i = 1; i < n_sp && !out.empty(); ++i) {
        if (sched == IndexSchedule::GallopingSkip || sched == IndexSchedule::LineAccelJump) {
          filter_by_v2_varint_early_exit(out, sparse_idxs[i]);
        } else {
          filter_by_v2_varint(out, sparse_idxs[i]);
        }
      }
      return;
    }

    if (n_bm == 0) return;
    uint64_t* acc = get_acc();
    std::memcpy(acc, bitmap_ptr(bitmap_idxs[0]), bitmap_bytes);
    for (size_t i = 1; i < n_bm; ++i) {
      if (!and_bitmap_into_neon_ptr(acc, bitmap_idxs[i])) return;
    }
    extract_bitmap_docs_ptr(acc, out);
  }

  std::vector<uint32_t> evaluate(const splm::fast::detail::TrigramQuery& q, IndexSchedule sched) const {
    using TQ = splm::fast::detail::TrigramQuery;
    if (q.kind == TQ::All) return all_docs();
    if (q.kind == TQ::Literal) return literal_candidates(q.literal, sched);
    if (q.children.empty()) return all_docs();

    auto docs = evaluate(q.children.front(), sched);
    for (size_t i = 1; i < q.children.size(); ++i) {
      if (q.kind == TQ::And && docs.empty()) break;
      auto other = evaluate(q.children[i], sched);
      if (q.kind == TQ::And) {
        if (docs.size() > other.size()) docs.swap(other);
        if (sched == IndexSchedule::GallopingSkip) {
          intersect_sorted_gallop(docs, other.data(), other.size());
        } else {
          intersect_sorted_linear(docs, other.data(), other.size());
        }
      } else {
        union_sorted_fast(docs, other);
      }
    }
    return docs;
  }

  void decode_line_range(uint32_t aidx, uint32_t first_lid, uint32_t end_lid,
                         std::vector<uint32_t>& out) const {
    const auto& e = la_entries[aidx];
    if (e.count == 0 || e.restart_count == 0 || first_lid >= end_lid) return;

    const LineRestart* rs = la_restarts + e.restart_begin;
    const uint32_t rcnt = e.restart_count;
    if (end_lid <= rs[0].line_id) return;

    size_t rb = 0;
    size_t rlen = rcnt;
    while (rlen > 1) {
      const size_t half = rlen >> 1;
      rb += (rs[rb + half].line_id <= first_lid) ? half : 0;
      rlen -= half;
    }

    const uint8_t* const base = la_postings + e.payload_off;
    const uint8_t* const pend = la_postings + e.payload_end;
    require(rs[rb].byte_off <= e.payload_end - e.payload_off, "Corrupt line accel restart offset");
    const uint8_t* p = base + rs[rb].byte_off;

    uint32_t cur_block = static_cast<uint32_t>(rb);
    uint32_t in_block = 0;
    uint32_t lid = 0;

    while (p < pend) {
      uint32_t gap = 0;
      require(read_uvarint(p, pend, gap) && gap >= 1u, "Corrupt line accel varint");
      if (in_block == 0) lid = gap - 1u;
      else {
        require(gap <= UINT32_MAX - lid, "Corrupt line accel gap");
        lid += gap;
      }
      if (lid >= end_lid) break;
      if (lid >= first_lid) out.push_back((lid - first_lid) + 1u);
      ++in_block;
      if (in_block == la_restart_stride) {
        in_block = 0;
        ++cur_block;
        if (cur_block >= rcnt) break;
        require(rs[cur_block].byte_off <= e.payload_end - e.payload_off, "Corrupt line accel restart offset");
        p = base + rs[cur_block].byte_off;
      }
    }
  }

  SearchMode search_mode() const noexcept {
    if (!is_snapshot) return SearchMode::IdxCompact;
    if (has_line_acc) return SearchMode::IdxSnapshotLine;
    if (is_lz4) return SearchMode::IdxSnapshotLz4;
    return SearchMode::IdxSnapshot;
  }

  void probe_literal_trigrams(std::string_view lit, GrepTelemetry& t, ProbedLiteral* probed = nullptr) const {
    if (probed) {
      probed->num_dict = 0;
      probed->num_la = 0;
      probed->short_literal = false;
      probed->missing_trigram = false;
      probed->is_v2 = v2;
      probed->truncated = false;
    }
    if (lit.size() < 3) {
      if (probed) probed->short_literal = true;
      t.min_df = num_files;
      t.max_df = num_files;
      t.est_bytes = static_cast<uint64_t>(num_files) * avg_doc_bytes_est;
      return;
    }

    std::array<uint32_t, 64> trigs{};
    size_t nt = 0;
    for (size_t i = 0; i + 2 < lit.size(); ++i) {
      const uint32_t tk = pack_trigram_lower(static_cast<uint8_t>(lit[i]),
                                             static_cast<uint8_t>(lit[i + 1]),
                                             static_cast<uint8_t>(lit[i + 2]));
      bool dup = false;
      for (size_t j = 0; j < nt; ++j) {
        if (trigs[j] == tk) {
          dup = true;
          break;
        }
      }
      if (!dup) {
        if (nt < trigs.size()) {
          trigs[nt++] = tk;
        } else {
          if (probed) probed->truncated = true;
          break;
        }
      }
    }

    t.num_trigrams = static_cast<uint32_t>(nt);
    uint32_t min_df = std::numeric_limits<uint32_t>::max();
    uint32_t max_df = 0;
    uint32_t n_sp = 0, n_bm = 0;
    uint32_t la_cnt = 0;
    uint32_t la_min = std::numeric_limits<uint32_t>::max();

    for (size_t i = 0; i < nt; ++i) {
      const uint32_t tk = trigs[i];
      if (v2) {
        const int64_t idx = lookup_v2(tk);
        if (idx < 0) {
          min_df = 0;
          if (probed) {
            probed->missing_trigram = true;
            // Short-circuit: missing trigram guarantees 0 candidate documents.
            t.num_sparse = n_sp;
            t.num_bitmap = n_bm;
            t.min_df = 0;
            t.max_df = max_df;
            t.est_bytes = 0;
            return;
          }
        } else {
          const auto& e = v2_dict[idx];
          if ((e.key_codec & 0xffu) == 1u) ++n_bm;
          else ++n_sp;
          min_df = std::min(min_df, e.df);
          max_df = std::max(max_df, e.df);
          if (probed) probed->dict_idxs[probed->num_dict++] = static_cast<uint32_t>(idx);
        }
      } else {
        const int64_t idx = lookup_v1(tk);
        if (idx < 0) {
          min_df = 0;
          if (probed) {
            probed->missing_trigram = true;
            t.min_df = 0;
            t.est_bytes = 0;
            return;
          }
        } else {
          const uint32_t df = v1_post_offs[idx + 1] - v1_post_offs[idx];
          ++n_sp;
          min_df = std::min(min_df, df);
          max_df = std::max(max_df, df);
          if (probed) probed->dict_idxs[probed->num_dict++] = static_cast<uint32_t>(idx);
        }
      }

      if (has_line_acc) {
        const int64_t aidx = lookup_line_accel(tk);
        if (aidx >= 0) {
          ++la_cnt;
          la_min = std::min(la_min, la_entries[aidx].count);
          if (probed) probed->la_idxs[probed->num_la++] = static_cast<uint32_t>(aidx);
        }
      }
    }

    t.num_sparse = n_sp;
    t.num_bitmap = n_bm;
    t.min_df = (min_df == std::numeric_limits<uint32_t>::max()) ? 0u : min_df;
    t.max_df = max_df;
    t.est_bytes = static_cast<uint64_t>(t.min_df) * avg_doc_bytes_est;
    if (la_cnt > 0) {
      t.line_accel_avail = true;
      t.la_num_trigs = la_cnt;
      t.la_min_lines = la_min;
    }
  }
};

IndexV2Reader::IndexV2Reader(const std::string& index_path)
    : impl_(std::make_unique<Impl>(index_path)) {}
IndexV2Reader::~IndexV2Reader() = default;
IndexV2Reader::IndexV2Reader(IndexV2Reader&&) noexcept = default;
IndexV2Reader& IndexV2Reader::operator=(IndexV2Reader&&) noexcept = default;

bool IndexV2Reader::is_v2() const noexcept { return impl_->v2; }
bool IndexV2Reader::snapshot() const noexcept { return impl_->is_snapshot; }
bool IndexV2Reader::compressed_snapshot() const noexcept { return impl_->is_lz4; }
bool IndexV2Reader::has_line_accel() const noexcept { return impl_->has_line_acc; }
uint32_t IndexV2Reader::num_files() const noexcept { return impl_->num_files; }
uint32_t IndexV2Reader::num_trigrams() const noexcept { return impl_->num_trigrams; }
uint64_t IndexV2Reader::total_postings() const noexcept { return impl_->total_postings; }
uint64_t IndexV2Reader::avg_doc_bytes() const noexcept { return impl_->avg_doc_bytes_est; }
uint64_t IndexV2Reader::max_doc_bytes() const noexcept { return impl_->max_doc_bytes_est; }
uint32_t IndexV2Reader::total_lines() const noexcept { return impl_->la_total_lines; }
bool IndexV2Reader::paths_nul_terminated() const noexcept { return impl_->v2; }

std::string_view IndexV2Reader::path(uint32_t doc) const {
  return impl_->get_path(doc);
}

std::string_view IndexV2Reader::paths_blob_view() const noexcept {
  return {impl_->paths_blob, static_cast<size_t>(impl_->paths_bytes)};
}

ByteView IndexV2Reader::text(uint32_t doc, DecodeScratch& scratch) const {
  require(impl_->is_snapshot && doc < impl_->num_files, "Snapshot text unavailable");
  const uint64_t s = impl_->snapshot_offs[doc];
  const uint64_t e = impl_->snapshot_offs[doc + 1];
  require(s >= impl_->snapshot_min_off && s <= e && e <= impl_->snapshot_max_off,
          "Corrupt grep index: snapshot doc bounds out of range");
  const size_t stored_len = static_cast<size_t>(e - s);
  if (!impl_->is_lz4) {
    return {impl_->raw + s, stored_len};
  }
  const size_t raw_len = impl_->raw_sizes[doc];
  require(stored_len <= raw_len, "Corrupt grep index: stored LZ4 size exceeds raw size");
  if (stored_len == raw_len) {
    return {impl_->raw + s, raw_len};
  }
  scratch.buf.resize(raw_len);
  lz4_decompress_block(impl_->raw + s, stored_len, scratch.buf.data(), raw_len);
  return {scratch.buf.data(), raw_len};
}

GrepTelemetry IndexV2Reader::probe_literal_telemetry(std::string_view pattern,
                                                     const GrepV2Options& opts,
                                                     ProbedLiteral* probed_out) const {
  GrepTelemetry t;
  t.mode = impl_->search_mode();
  t.out_mode = opts.files_only ? OutputMode::Files : (opts.count_only ? OutputMode::Count : OutputMode::Lines);
  t.is_regex = false;
  t.case_insensitive = opts.case_insensitive;
  t.num_files = impl_->num_files;
  t.max_doc_bytes = impl_->max_doc_bytes_est;
  t.la_total_lines = impl_->la_total_lines;
  fill_pattern_rarity(pattern, opts.case_insensitive, t);
  impl_->probe_literal_trigrams(pattern, t, probed_out);
  return t;
}

GrepTelemetry IndexV2Reader::probe_regex_telemetry(const splm::fast::detail::Regex& rx,
                                                   std::string_view raw_pattern,
                                                   const GrepV2Options& opts) const {
  GrepTelemetry t;
  t.mode = impl_->search_mode();
  t.out_mode = opts.files_only ? OutputMode::Files : (opts.count_only ? OutputMode::Count : OutputMode::Lines);
  t.is_regex = true;
  t.case_insensitive = opts.case_insensitive;
  t.num_files = impl_->num_files;
  t.max_doc_bytes = impl_->max_doc_bytes_est;
  t.la_total_lines = impl_->la_total_lines;

  const auto& anchors = rx.anchors();
  if (!anchors.empty()) {
    // Use the first anchor for rarity/length features
    fill_pattern_rarity(anchors.front(), opts.case_insensitive, t);
    // Probe union/intersection telemetry across anchors
    if (anchors.size() == 1) {
      impl_->probe_literal_trigrams(anchors.front(), t);
    } else {
      uint32_t sum_df = 0;
      uint32_t max_df = 0;
      uint32_t sum_sp = 0, sum_bm = 0, sum_tr = 0;
      for (const auto& anc : anchors) {
        GrepTelemetry sub;
        impl_->probe_literal_trigrams(anc, sub);
        sum_df = std::min<uint32_t>(impl_->num_files, sum_df + sub.min_df);
        max_df = std::max(max_df, sub.max_df);
        sum_sp += sub.num_sparse;
        sum_bm += sub.num_bitmap;
        sum_tr += sub.num_trigrams;
      }
      t.num_trigrams = sum_tr;
      t.num_sparse = sum_sp;
      t.num_bitmap = sum_bm;
      t.min_df = sum_df;
      t.max_df = max_df;
      t.est_bytes = static_cast<uint64_t>(t.min_df) * impl_->avg_doc_bytes_est;
    }
  } else {
    fill_pattern_rarity(raw_pattern, opts.case_insensitive, t);
    t.min_df = impl_->num_files;
    t.max_df = impl_->num_files;
    t.est_bytes = static_cast<uint64_t>(impl_->num_files) * impl_->avg_doc_bytes_est;
  }

  // Exact line-accel availability probe for regex TrigramQuery
  if (impl_->has_line_acc) {
    auto lp = prepare_line_plan(rx.query());
    if (lp.active()) {
      t.line_accel_avail = true;
      t.la_num_trigs = static_cast<uint32_t>(lp.accel_indices.size());
      if (lp.is_and) {
        t.la_min_lines = impl_->la_entries[lp.accel_indices.front()].count;
      } else {
        uint64_t sum = 0;
        for (uint32_t aidx : lp.accel_indices) sum += impl_->la_entries[aidx].count;
        t.la_min_lines = static_cast<uint32_t>(std::min<uint64_t>(sum, impl_->la_total_lines));
      }
    } else {
      t.line_accel_avail = false;
      t.la_num_trigs = 0;
      t.la_min_lines = 0;
    }
  }
  return t;
}

std::vector<uint32_t> IndexV2Reader::literal_candidates(std::string_view pattern,
                                                        IndexSchedule sched) const {
  return impl_->literal_candidates(pattern, sched);
}

void IndexV2Reader::literal_candidates_probed(const ProbedLiteral& probed,
                                              std::string_view pattern,
                                              IndexSchedule sched,
                                              std::vector<uint32_t>& out) const {
  impl_->literal_candidates_probed(probed, pattern, sched, out);
}

std::vector<uint32_t> IndexV2Reader::evaluate(const splm::fast::detail::TrigramQuery& q,
                                              IndexSchedule sched) const {
  return impl_->evaluate(q, sched);
}

void IndexV2Reader::prepare_line_plan_probed(const ProbedLiteral& probed, LineAccelPlan& out) const {
  out.accel_indices.clear();
  out.is_and = true;
  if (!impl_->has_line_acc || probed.num_la == 0) return;
  out.accel_indices.assign(probed.la_idxs.begin(), probed.la_idxs.begin() + probed.num_la);
  std::sort(out.accel_indices.begin(), out.accel_indices.end(),
            [&](uint32_t a, uint32_t b) { return impl_->la_entries[a].count < impl_->la_entries[b].count; });
}

LineAccelPlan IndexV2Reader::prepare_line_plan(std::string_view literal) const {
  LineAccelPlan plan;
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

LineAccelPlan IndexV2Reader::prepare_line_plan(const splm::fast::detail::TrigramQuery& q) const {
  using TQ = splm::fast::detail::TrigramQuery;
  LineAccelPlan plan;
  if (!impl_->has_line_acc || q.kind == TQ::All) return plan;
  if (q.kind == TQ::Literal) return prepare_line_plan(q.literal);

  if (q.kind == TQ::And) {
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

  if (q.kind == TQ::Or && !q.children.empty() && q.children.size() <= 8) {
    std::vector<uint32_t> union_idxs;
    for (const auto& ch : q.children) {
      auto sub = prepare_line_plan(ch);
      if (!sub.active()) return {};
      if (sub.is_and) {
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

bool IndexV2Reader::collect_candidate_lines(const LineAccelPlan& plan,
                                            uint32_t doc,
                                            std::vector<uint32_t>& line_nos_out,
                                            std::vector<uint32_t>* scratch_out) const {
  if (!impl_->has_line_acc || !plan.active() || doc >= impl_->num_files) return false;
  line_nos_out.clear();
  const uint32_t first_lid = impl_->la_doc_first_line[doc];
  const uint32_t end_lid = impl_->la_doc_first_line[doc + 1];
  require(first_lid <= end_lid && end_lid <= impl_->la_total_lines,
          "Corrupt grep index: invalid doc line range");
  if (first_lid == end_lid) return true;

  if (plan.is_and) {
    impl_->decode_line_range(plan.accel_indices[0], first_lid, end_lid, line_nos_out);
    if (line_nos_out.size() > 4 && plan.accel_indices.size() >= 2) {
      std::vector<uint32_t> local_second;
      auto& second = scratch_out ? *scratch_out : local_second;
      second.clear();
      if (second.capacity() < line_nos_out.size()) second.reserve(line_nos_out.size());
      impl_->decode_line_range(plan.accel_indices[1], first_lid, end_lid, second);
      intersect_sorted_gallop(line_nos_out, second.data(), second.size());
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

ByteSpan IndexV2Reader::line_bounds(uint32_t doc, uint32_t line_no_1based) const {
  require(impl_->has_line_acc && doc < impl_->num_files, "Corrupt grep index: invalid line_bounds doc");
  const uint32_t first_lid = impl_->la_doc_first_line[doc];
  const uint32_t end_lid = impl_->la_doc_first_line[doc + 1];
  require(first_lid < end_lid && end_lid <= impl_->la_total_lines &&
          line_no_1based >= 1u && line_no_1based <= (end_lid - first_lid),
          "Corrupt grep index: line number out of bounds");
  const size_t base = static_cast<size_t>(first_lid) + doc;
  const size_t idx = base + (line_no_1based - 1u);
  const uint32_t s = impl_->la_line_starts[idx];
  const uint32_t e = impl_->la_line_starts[idx + 1];
  require(e >= 1u && s <= e - 1u, "Corrupt grep index: bad line start offset");
  return {s, e - 1u};
}

}  // namespace splm::grep_v2::detail

namespace splm::grep_v2 {

IndexV2Stats build_trigram_index_v2(const std::string& root_dir,
                                    const std::string& index_path,
                                    const GrepV2Options& opts) {
  splm::fast::GrepOptions fopts;
  fopts.skip_hidden = opts.skip_hidden;
  fopts.skip_binary = opts.skip_binary;
  fopts.no_ignore = opts.no_ignore;
  fopts.globs = opts.globs;
  fopts.threads = opts.threads;
  fopts.snapshot = opts.snapshot;
  fopts.compress_snapshot = opts.compress_snapshot;
  fopts.line_index = opts.line_index;
  auto st = splm::fast::detail::build_index_v2(root_dir, index_path, fopts);
  return {st.files_indexed, st.bytes_indexed, st.unique_trigrams,
          st.total_postings, st.index_bytes, st.elapsed_ms};
}

}  // namespace splm::grep_v2
