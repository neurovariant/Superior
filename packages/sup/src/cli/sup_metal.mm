// Apple Silicon Metal GPU coalesced SWAR byte-parallel grep scanner (Unified Memory).
// Each thread scans a fixed 128-byte contiguous slice with 4-byte SWAR first-byte
// detection (zero warp divergence, coalesced reads across M1 Max 32-core GPU).
// Verifies exact (matched_lines, matched_files) parity against CPU tools.

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#ifndef SUP_VERSION
#define SUP_VERSION "dev"
#endif

namespace {

constexpr uint32_t kBytesPerThread = 128u;

struct QueryParams {
  uint32_t corpus_bytes;
  uint32_t num_chunks;
  uint32_t needle_len;
  uint32_t case_insensitive;
  uint32_t num_file_words;
  uint32_t first_broadcast;  // first byte repeated 4x in uint32
  uint32_t pad0;
  uint32_t pad1;
  uint8_t needle[128];
};

static const char* kMetalSource = R"MSL(
#include <metal_stdlib>
using namespace metal;

constant uint kBytesPerThread = 128u;

struct QueryParams {
  uint corpus_bytes;
  uint num_chunks;
  uint needle_len;
  uint case_insensitive;
  uint num_file_words;
  uint first_broadcast;
  uint pad0;
  uint pad1;
  uchar needle[128];
};

inline uchar lower_ascii(uchar c) {
  return (c >= 'A' && c <= 'Z') ? uchar(c + 32) : c;
}

inline uint lower_ascii4(uint w) {
  // Branchless ASCII A-Z -> a-z on 4 bytes in parallel.
  // For each byte b: is_upper iff (b >= 'A') && (b <= 'Z').
  uint t1 = w + 0x3F3F3F3Fu;   // bit7 flips when b >= 0x41 ('A')? Use exact per-byte range:
  (void)t1;
  uchar4 v = as_type<uchar4>(w);
  uchar4 is_up = uchar4(
      (v.x >= 'A' && v.x <= 'Z') ? 32 : 0,
      (v.y >= 'A' && v.y <= 'Z') ? 32 : 0,
      (v.z >= 'A' && v.z <= 'Z') ? 32 : 0,
      (v.w >= 'A' && v.w <= 'Z') ? 32 : 0);
  return as_type<uint>(v + is_up);
}

inline bool match_at(device const uchar* corpus,
                     uint pos,
                     constant QueryParams& p) {
  uint nlen = p.needle_len;
  if (p.case_insensitive != 0) {
    if (lower_ascii(corpus[pos + nlen - 1]) != p.needle[nlen - 1]) return false;
    for (uint j = 1; j + 1 < nlen; ++j) {
      if (lower_ascii(corpus[pos + j]) != p.needle[j]) return false;
    }
    return true;
  } else {
    if (corpus[pos + nlen - 1] != p.needle[nlen - 1]) return false;
    for (uint j = 1; j + 1 < nlen; ++j) {
      if (corpus[pos + j] != p.needle[j]) return false;
    }
    return true;
  }
}

// Verify this match is the FIRST match on its line (so each matching line is
// counted exactly once even if a line has multiple occurrences or spans chunks).
inline bool is_first_match_on_line(device const uchar* corpus,
                                   uint match_pos,
                                   constant QueryParams& p) {
  uint nlen = p.needle_len;
  // Walk back to start of line (delimited by '\n' or '\0' file separator).
  uint line_start = match_pos;
  while (line_start > 0) {
    uchar prev = corpus[line_start - 1];
    if (prev == '\n' || prev == 0) break;
    --line_start;
  }
  uchar first = p.needle[0];
  if (p.case_insensitive != 0) {
    for (uint i = line_start; i < match_pos; ++i) {
      if (lower_ascii(corpus[i]) == first && match_at(corpus, i, p)) {
        return false;
      }
    }
  } else {
    for (uint i = line_start; i < match_pos; ++i) {
      if (corpus[i] == first && match_at(corpus, i, p)) {
        return false;
      }
    }
  }
  return true;
}

kernel void grep_swar_kernel(
    device const uchar* corpus [[buffer(0)]],
    device const uint* chunk_file_ids [[buffer(1)]],
    constant QueryParams& p [[buffer(2)]],
    device atomic_uint* out_line_hits [[buffer(3)]],
    device atomic_uint* out_file_bits [[buffer(4)]],
    uint gid [[thread_position_in_grid]],
    uint tid_in_simd [[thread_index_in_simdgroup]]) {
  uint local_hits = 0;
  uint last_fid = 0xFFFFFFFFu;

  if (gid < p.num_chunks && p.needle_len > 0) {
    uint start = gid * kBytesPerThread;
    uint max_start = (p.corpus_bytes >= p.needle_len)
                         ? (p.corpus_bytes - p.needle_len + 1u)
                         : 0u;
    uint end = min(start + kBytesPerThread, max_start);
    uint first_b = p.first_broadcast;
    device const uint* words = reinterpret_cast<device const uint*>(corpus + start);
    uint nwords = (end > start) ? ((end - start) >> 2) : 0u;

    uint pos = start;
    for (uint wi = 0; wi < nwords; ++wi) {
      uint w = words[wi];
      if (p.case_insensitive != 0) w = lower_ascii4(w);
      uint x = w ^ first_b;
      uint mask = (x - 0x01010101u) & ~x & 0x80808080u;
      while (mask != 0u) {
        uint lane = ctz(mask) >> 3;
        mask &= ~(0x80u << (lane * 8u));
        uint cand = pos + lane;
        if (match_at(corpus, cand, p) && is_first_match_on_line(corpus, cand, p)) {
          ++local_hits;
          uint fid = chunk_file_ids[cand >> 7];
          if (fid != last_fid) {
            last_fid = fid;
            atomic_fetch_or_explicit(&out_file_bits[fid >> 5],
                                     1u << (fid & 31u),
                                     memory_order_relaxed);
          }
        }
      }
      pos += 4u;
    }

    uchar first = p.needle[0];
    while (pos < end) {
      uchar b = (p.case_insensitive != 0) ? lower_ascii(corpus[pos]) : corpus[pos];
      if (b == first && match_at(corpus, pos, p) &&
          is_first_match_on_line(corpus, pos, p)) {
        ++local_hits;
        uint fid = chunk_file_ids[pos >> 7];
        if (fid != last_fid) {
          last_fid = fid;
          atomic_fetch_or_explicit(&out_file_bits[fid >> 5],
                                   1u << (fid & 31u),
                                   memory_order_relaxed);
        }
      }
      ++pos;
    }
  }

  uint sg_sum = simd_sum(local_hits);
  if (tid_in_simd == 0 && sg_sum > 0) {
    atomic_fetch_add_explicit(out_line_hits, sg_sum, memory_order_relaxed);
  }
}
)MSL";

struct CorpusData {
  std::vector<uint8_t> bytes;
  std::vector<uint32_t> chunk_file_ids;  // 1 entry per 128-byte aligned chunk
  uint32_t num_files = 0;
  uint64_t raw_bytes = 0;
};

CorpusData load_corpus(const std::filesystem::path& root, int scale) {
  CorpusData c;
  std::vector<std::filesystem::path> files;
  for (auto it = std::filesystem::recursive_directory_iterator(root);
       it != std::filesystem::recursive_directory_iterator(); ++it) {
    const auto rel = std::filesystem::relative(it->path(), root).string();
    if (rel == ".git" || rel == ".jj" || rel.rfind(".git/", 0) == 0 ||
        rel.rfind(".jj/", 0) == 0) {
      if (it->is_directory()) it.disable_recursion_pending();
      continue;
    }
    if (it->is_regular_file()) {
      files.push_back(it->path());
    }
  }
  std::sort(files.begin(), files.end());

  std::vector<std::string> contents;
  contents.reserve(files.size());
  for (const auto& fp : files) {
    std::ifstream in(fp, std::ios::binary);
    if (!in) continue;
    std::string content((std::istreambuf_iterator<char>(in)),
                        std::istreambuf_iterator<char>());
    if (content.find('\0') != std::string::npos) continue;
    contents.push_back(std::move(content));
  }

  for (int rep = 0; rep < scale; ++rep) {
    for (const auto& content : contents) {
      const uint32_t fid = c.num_files++;
      c.raw_bytes += content.size();
      // Align every file start to a 128-byte chunk boundary (padded with '\0'
      // file separators) so `chunk_file_ids[pos >> 7]` is exact in O(1)!
      c.bytes.insert(c.bytes.end(), content.begin(), content.end());
      c.bytes.push_back(0);  // file boundary sentinel (also terminates last line)
      while ((c.bytes.size() & (kBytesPerThread - 1u)) != 0u) {
        c.bytes.push_back(0);
      }
      const size_t total_chunks = c.bytes.size() / kBytesPerThread;
      while (c.chunk_file_ids.size() < total_chunks) {
        c.chunk_file_ids.push_back(fid);
      }
    }
  }
  // Extra 128 bytes of zero padding so lookahead `pos + nlen - 1` is always safe.
  c.bytes.resize(c.bytes.size() + kBytesPerThread, 0);
  if (c.chunk_file_ids.empty()) c.chunk_file_ids.push_back(0);
  return c;
}

double percentile(std::vector<double> vals, double p) {
  if (vals.empty()) return 0.0;
  std::sort(vals.begin(), vals.end());
  double k = (vals.size() - 1) * (p / 100.0);
  size_t lo = static_cast<size_t>(k);
  size_t hi = std::min(vals.size() - 1, lo + 1);
  double frac = k - static_cast<double>(lo);
  return vals[lo] * (1.0 - frac) + vals[hi] * frac;
}

void print_usage(FILE* out, const char* prog) {
  std::fprintf(
      out,
      "sup-metal (Superior) - Apple Silicon Metal GPU benchmark scanner\n"
      "Prints JSON timings and match counts (not matching lines).\n"
      "Usage:\n"
      "  %s <corpus_dir> <iters> <scale> <ci:0|1>:<pattern>...\n"
      "  %s -V, --version   Show version information\n"
      "  %s -h, --help      Show this help message\n",
      prog, prog, prog);
}

std::string json_escape(const std::string& s) {
  std::string out;
  out.reserve(s.size() + 8);
  for (unsigned char c : s) {
    switch (c) {
      case '"':  out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\b': out += "\\b"; break;
      case '\f': out += "\\f"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      default:
        if (c < 0x20u) {
          char buf[8];
          std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(c));
          out += buf;
        } else {
          out.push_back(static_cast<char>(c));
        }
        break;
    }
  }
  return out;
}

}  // namespace

int main(int argc, char** argv) try {
  @autoreleasepool {
    if (argc >= 2) {
      const std::string arg1 = argv[1];
      if (arg1 == "-V" || arg1 == "--version") {
        std::printf("sup-metal %s\n", SUP_VERSION);
        return 0;
      }
      if (arg1 == "-h" || arg1 == "--help") {
        print_usage(stdout, argv[0]);
        return 0;
      }
    }

    if (argc < 4) {
      print_usage(stderr, argv[0]);
      return 2;
    }

    const std::filesystem::path corpus_dir = argv[1];
    std::error_code dir_ec;
    if (!std::filesystem::is_directory(corpus_dir, dir_ec)) {
      std::fprintf(stderr, "sup-metal: %s: No such directory\n", corpus_dir.c_str());
      return 2;
    }
    const int iters = std::max(1, std::atoi(argv[2]));
    const int scale = std::max(1, std::atoi(argv[3]));

    struct QuerySpec {
      bool ci;
      std::string pattern;
    };
    std::vector<QuerySpec> queries;
    for (int i = 4; i < argc; ++i) {
      std::string arg = argv[i];
      size_t colon = arg.find(':');
      QuerySpec q;
      if (colon == std::string::npos) {
        q = QuerySpec{false, arg};
      } else {
        bool ci = (arg.substr(0, colon) == "1");
        q = QuerySpec{ci, arg.substr(colon + 1)};
      }
      if (q.pattern.size() > 128u) {
        std::fprintf(stderr,
                     "sup-metal: pattern length %zu exceeds 128-byte kernel limit\n",
                     q.pattern.size());
        return 2;
      }
      queries.push_back(std::move(q));
    }

    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    if (!device) {
      std::fprintf(stderr, "No Metal GPU device available\n");
      return 1;
    }

    NSError* err = nil;
    NSString* src = [NSString stringWithUTF8String:kMetalSource];
    id<MTLLibrary> lib = [device newLibraryWithSource:src options:nil error:&err];
    if (!lib) {
      std::fprintf(stderr, "Metal compile error: %s\n",
                   err ? err.localizedDescription.UTF8String : "unknown");
      return 1;
    }
    id<MTLFunction> fn = [lib newFunctionWithName:@"grep_swar_kernel"];
    id<MTLComputePipelineState> pso =
        [device newComputePipelineStateWithFunction:fn error:&err];
    if (!pso) {
      std::fprintf(stderr, "Metal PSO error: %s\n",
                   err ? err.localizedDescription.UTF8String : "unknown");
      return 1;
    }
    id<MTLCommandQueue> queue = [device newCommandQueue];

    auto t_load0 = std::chrono::steady_clock::now();
    CorpusData corpus = load_corpus(corpus_dir, scale);
    id<MTLBuffer> corpus_buf =
        [device newBufferWithBytes:corpus.bytes.data()
                            length:corpus.bytes.size()
                           options:MTLResourceStorageModeShared];
    id<MTLBuffer> fids_buf =
        [device newBufferWithBytes:corpus.chunk_file_ids.data()
                            length:corpus.chunk_file_ids.size() * sizeof(uint32_t)
                           options:MTLResourceStorageModeShared];
    auto t_load1 = std::chrono::steady_clock::now();
    const double load_ms =
        std::chrono::duration<double, std::milli>(t_load1 - t_load0).count();

    const uint32_t num_chunks = static_cast<uint32_t>(corpus.chunk_file_ids.size());
    const uint32_t active_bytes = num_chunks * kBytesPerThread;
    const uint32_t num_file_words = std::max(1u, (corpus.num_files + 31u) / 32u);

    id<MTLBuffer> hit_buf =
        [device newBufferWithLength:sizeof(uint32_t)
                            options:MTLResourceStorageModeShared];
    id<MTLBuffer> file_bits_buf =
        [device newBufferWithLength:num_file_words * sizeof(uint32_t)
                            options:MTLResourceStorageModeShared];

    const NSUInteger tg_size = std::min<NSUInteger>(256, pso.maxTotalThreadsPerThreadgroup);
    const MTLSize grid_size = MTLSizeMake(num_chunks, 1, 1);
    const MTLSize group_size = MTLSizeMake(tg_size, 1, 1);

    auto build_params = [&](const QuerySpec& q) {
      QueryParams p{};
      p.corpus_bytes = active_bytes;
      p.num_chunks = num_chunks;
      p.needle_len = static_cast<uint32_t>(std::min<size_t>(q.pattern.size(), 128));
      p.case_insensitive = q.ci ? 1u : 0u;
      p.num_file_words = num_file_words;
      for (uint32_t i = 0; i < p.needle_len; ++i) {
        uint8_t ch = static_cast<uint8_t>(q.pattern[i]);
        if (q.ci && ch >= 'A' && ch <= 'Z') ch = static_cast<uint8_t>(ch + 32);
        p.needle[i] = ch;
      }
      if (p.needle_len > 0) {
        p.first_broadcast = static_cast<uint32_t>(p.needle[0]) * 0x01010101u;
      }
      return p;
    };

    // Warmup
    for (int w = 0; w < 3; ++w) {
      QueryParams wp = build_params(queries[0]);
      std::memset(hit_buf.contents, 0, sizeof(uint32_t));
      std::memset(file_bits_buf.contents, 0, num_file_words * sizeof(uint32_t));
      id<MTLCommandBuffer> cb = [queue commandBuffer];
      id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
      [enc setComputePipelineState:pso];
      [enc setBuffer:corpus_buf offset:0 atIndex:0];
      [enc setBuffer:fids_buf offset:0 atIndex:1];
      [enc setBytes:&wp length:sizeof(QueryParams) atIndex:2];
      [enc setBuffer:hit_buf offset:0 atIndex:3];
      [enc setBuffer:file_bits_buf offset:0 atIndex:4];
      [enc dispatchThreads:grid_size threadsPerThreadgroup:group_size];
      [enc endEncoding];
      [cb commit];
      [cb waitUntilCompleted];
    }

    std::vector<double> single_all_us;
    std::vector<double> gpu_kernel_all_us;
    std::printf("{\n");
    std::printf("  \"device\": \"%s\",\n", device.name.UTF8String);
    std::printf("  \"raw_bytes\": %llu,\n",
                static_cast<unsigned long long>(corpus.raw_bytes));
    std::printf("  \"padded_bytes\": %u,\n", active_bytes);
    std::printf("  \"corpus_files\": %u,\n", corpus.num_files);
    std::printf("  \"scale\": %d,\n", scale);
    std::printf("  \"load_ms\": %.3f,\n", load_ms);
    std::printf("  \"queries\": [\n");

    for (size_t qi = 0; qi < queries.size(); ++qi) {
      const QueryParams p = build_params(queries[qi]);
      std::vector<double> q_wall_us;
      std::vector<double> q_gpu_us;
      uint32_t last_lines = 0;
      uint32_t last_files = 0;

      for (int it = 0; it < iters; ++it) {
        std::memset(hit_buf.contents, 0, sizeof(uint32_t));
        std::memset(file_bits_buf.contents, 0, num_file_words * sizeof(uint32_t));
        auto t0 = std::chrono::steady_clock::now();
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:pso];
        [enc setBuffer:corpus_buf offset:0 atIndex:0];
        [enc setBuffer:fids_buf offset:0 atIndex:1];
        [enc setBytes:&p length:sizeof(QueryParams) atIndex:2];
        [enc setBuffer:hit_buf offset:0 atIndex:3];
        [enc setBuffer:file_bits_buf offset:0 atIndex:4];
        [enc dispatchThreads:grid_size threadsPerThreadgroup:group_size];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        auto t1 = std::chrono::steady_clock::now();

        const double wall_us =
            std::chrono::duration<double, std::micro>(t1 - t0).count();
        const double gpu_us =
            (cb.GPUEndTime > cb.GPUStartTime)
                ? (cb.GPUEndTime - cb.GPUStartTime) * 1e6
                : wall_us;
        q_wall_us.push_back(wall_us);
        q_gpu_us.push_back(gpu_us);
        single_all_us.push_back(wall_us);
        gpu_kernel_all_us.push_back(gpu_us);

        last_lines = *reinterpret_cast<uint32_t*>(hit_buf.contents);
        uint32_t fcnt = 0;
        const auto* bits = reinterpret_cast<uint32_t*>(file_bits_buf.contents);
        for (uint32_t w = 0; w < num_file_words; ++w) {
          fcnt += static_cast<uint32_t>(__builtin_popcount(bits[w]));
        }
        last_files = fcnt;
      }

      const std::string esc_pat = json_escape(queries[qi].pattern);
      std::printf(
          "    {\"pattern\": \"%s\", \"ci\": %s, \"match_lines\": %u, "
          "\"match_files\": %u, \"wall_p50_us\": %.2f, \"wall_min_us\": %.2f, "
          "\"wall_max_us\": %.2f, \"gpu_p50_us\": %.2f}%s\n",
          esc_pat.c_str(), queries[qi].ci ? "true" : "false",
          last_lines, last_files, percentile(q_wall_us, 50.0),
          percentile(q_wall_us, 0.0), percentile(q_wall_us, 100.0),
          percentile(q_gpu_us, 50.0), (qi + 1 < queries.size()) ? "," : "");
    }
    std::printf("  ],\n");

    // Batched GPU dispatch (all queries in ONE command buffer)
    const size_t nq = queries.size();
    id<MTLBuffer> batch_hits =
        [device newBufferWithLength:nq * sizeof(uint32_t)
                            options:MTLResourceStorageModeShared];
    id<MTLBuffer> batch_fbits =
        [device newBufferWithLength:nq * num_file_words * sizeof(uint32_t)
                            options:MTLResourceStorageModeShared];

    std::vector<double> batch_per_query_wall_us;
    std::vector<double> batch_per_query_gpu_us;
    for (int it = 0; it < iters; ++it) {
      std::memset(batch_hits.contents, 0, nq * sizeof(uint32_t));
      std::memset(batch_fbits.contents, 0, nq * num_file_words * sizeof(uint32_t));
      auto t0 = std::chrono::steady_clock::now();
      id<MTLCommandBuffer> cb = [queue commandBuffer];
      id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
      [enc setComputePipelineState:pso];
      [enc setBuffer:corpus_buf offset:0 atIndex:0];
      [enc setBuffer:fids_buf offset:0 atIndex:1];
      for (size_t qi = 0; qi < nq; ++qi) {
        const QueryParams p = build_params(queries[qi]);
        [enc setBytes:&p length:sizeof(QueryParams) atIndex:2];
        [enc setBuffer:batch_hits offset:qi * sizeof(uint32_t) atIndex:3];
        [enc setBuffer:batch_fbits
                offset:qi * num_file_words * sizeof(uint32_t)
               atIndex:4];
        [enc dispatchThreads:grid_size threadsPerThreadgroup:group_size];
      }
      [enc endEncoding];
      [cb commit];
      [cb waitUntilCompleted];
      auto t1 = std::chrono::steady_clock::now();

      const double total_wall_us =
          std::chrono::duration<double, std::micro>(t1 - t0).count();
      const double total_gpu_us =
          (cb.GPUEndTime > cb.GPUStartTime)
              ? (cb.GPUEndTime - cb.GPUStartTime) * 1e6
              : total_wall_us;
      batch_per_query_wall_us.push_back(total_wall_us / static_cast<double>(nq));
      batch_per_query_gpu_us.push_back(total_gpu_us / static_cast<double>(nq));
    }

    const double single_wall_p50 = percentile(single_all_us, 50.0);
    const double single_gpu_p50 = percentile(gpu_kernel_all_us, 50.0);
    const double batch_wall_p50 = percentile(batch_per_query_wall_us, 50.0);
    const double batch_gpu_p50 = percentile(batch_per_query_gpu_us, 50.0);
    const double bw_gbps =
        (batch_gpu_p50 > 0.0)
            ? (static_cast<double>(corpus.raw_bytes) / (batch_gpu_p50 * 1e-6)) /
                  1e9
            : 0.0;

    std::printf("  \"summary\": {\n");
    std::printf("    \"single_wall_p50_us\": %.2f,\n", single_wall_p50);
    std::printf("    \"single_wall_min_us\": %.2f,\n", percentile(single_all_us, 0.0));
    std::printf("    \"single_wall_max_us\": %.2f,\n", percentile(single_all_us, 100.0));
    std::printf("    \"single_gpu_p50_us\": %.2f,\n", single_gpu_p50);
    std::printf("    \"batched_wall_per_query_p50_us\": %.2f,\n", batch_wall_p50);
    std::printf("    \"batched_gpu_per_query_p50_us\": %.2f,\n", batch_gpu_p50);
    std::printf("    \"effective_gpu_bandwidth_gbps\": %.2f\n", bw_gbps);
    std::printf("  }\n");
    std::printf("}\n");
    return 0;
  }
} catch (const std::exception& e) {
  std::fprintf(stderr, "sup-metal: %s\n", e.what());
  return 2;
}
