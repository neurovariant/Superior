#include "aot_policy.hpp"
#include "generated_policy_weights.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <limits>
#include <stdexcept>

#if defined(__aarch64__)
#include <arm_neon.h>
#elif defined(__AVX2__)
#include <immintrin.h>
#endif

namespace splm::grep_v2 {

namespace {

using Clock = std::chrono::steady_clock;

uint32_t bucket_log2_aot(uint64_t v) noexcept {
  if (v == 0) return 0;
  uint32_t b = 1;
  while (v > 1 && b < 30) {
    v >>= 1;
    ++b;
  }
  return b;
}

uint32_t bucket_rarity_aot(uint32_t r) noexcept {
  if (r <= 5) return 0;
  if (r <= 15) return 1;
  if (r <= 40) return 2;
  if (r <= 60) return 3;
  if (r <= 75) return 4;
  return 5;
}

uint32_t bucket_len_aot(uint32_t len) noexcept {
  if (len <= 1) return 1;
  if (len == 2) return 2;
  if (len == 3) return 3;
  if (len <= 6) return 4;
  if (len <= 12) return 8;
  if (len <= 24) return 16;
  return 32;
}

inline float silu_scalar(float x) noexcept {
  return x / (1.0f + std::exp(-x));
}

// Compute y[rows] = W[rows x cols] * x[cols] + b[rows], where cols is a multiple of 4.
inline void matvec_add(const float* __restrict W,
                       const float* __restrict x,
                       const float* __restrict b,
                       float* __restrict y,
                       size_t rows,
                       size_t cols) noexcept {
#if defined(__aarch64__)
  for (size_t r = 0; r < rows; ++r) {
    const float* row = W + r * cols;
    float32x4_t acc0 = vdupq_n_f32(0.0f);
    float32x4_t acc1 = vdupq_n_f32(0.0f);
    size_t c = 0;
    for (; c + 8 <= cols; c += 8) {
      acc0 = vfmaq_f32(acc0, vld1q_f32(row + c), vld1q_f32(x + c));
      acc1 = vfmaq_f32(acc1, vld1q_f32(row + c + 4), vld1q_f32(x + c + 4));
    }
    for (; c + 4 <= cols; c += 4) {
      acc0 = vfmaq_f32(acc0, vld1q_f32(row + c), vld1q_f32(x + c));
    }
    float sum = vaddvq_f32(vaddq_f32(acc0, acc1));
    for (; c < cols; ++c) sum += row[c] * x[c];
    y[r] = sum + b[r];
  }
#elif defined(__AVX2__)
  for (size_t r = 0; r < rows; ++r) {
    const float* row = W + r * cols;
    __m256 acc = _mm256_setzero_ps();
    size_t c = 0;
    for (; c + 8 <= cols; c += 8) {
      acc = _mm256_fmadd_ps(_mm256_loadu_ps(row + c), _mm256_loadu_ps(x + c), acc);
    }
    alignas(32) float tmp[8];
    _mm256_store_ps(tmp, acc);
    float sum = tmp[0] + tmp[1] + tmp[2] + tmp[3] + tmp[4] + tmp[5] + tmp[6] + tmp[7];
    for (; c < cols; ++c) sum += row[c] * x[c];
    y[r] = sum + b[r];
  }
#else
  for (size_t r = 0; r < rows; ++r) {
    const float* row = W + r * cols;
    float sum = b[r];
    for (size_t c = 0; c < cols; ++c) {
      sum += row[c] * x[c];
    }
    y[r] = sum;
  }
#endif
}

struct SplmPolHeader {
  char magic[8];
  uint32_t version;
  uint32_t feature_dim;
  uint32_t hidden_dim;
  uint32_t output_dim;
  uint8_t checksum[8];
};
static_assert(sizeof(SplmPolHeader) == 32, "SplmPolHeader must be 32 bytes");

}  // namespace

const AotPolicy& AotPolicy::embedded() noexcept {
  static const AotPolicy instance = []() {
    AotPolicy p;
    p.w1_ = aot_weights::kW1;
    p.b1_ = aot_weights::kB1;
    p.w2_ = aot_weights::kW2;
    p.b2_ = aot_weights::kB2;
    p.w3_ = aot_weights::kW3;
    p.b3_ = aot_weights::kB3;
    p.source_ = "embedded-aot-neon";
    p.sha256_ = aot_weights::kPolicySha256;
    p.held_out_test_oracle_pct_ = aot_weights::kHeldOutTestOraclePct;
    return p;
  }();
  return instance;
}

AotPolicy AotPolicy::from_raw_params(const std::vector<float>& params, std::string source_label) {
  if (params.size() != kTotalParams) {
    throw std::invalid_argument("AotPolicy::from_raw_params expected " +
                                std::to_string(kTotalParams) + " floats, got " +
                                std::to_string(params.size()));
  }
  AotPolicy p;
  p.owned_storage_ = params;
  const float* base = p.owned_storage_.data();
  size_t off = 0;
  p.w1_ = base + off; off += kW1Size;
  p.b1_ = base + off; off += kB1Size;
  p.w2_ = base + off; off += kW2Size;
  p.b2_ = base + off; off += kB2Size;
  p.w3_ = base + off; off += kW3Size;
  p.b3_ = base + off;
  p.source_ = std::move(source_label);
  p.sha256_ = "custom";
  return p;
}

AotPolicy AotPolicy::load_from_file(const std::string& path) {
  std::ifstream in(path, std::ios::binary | std::ios::ate);
  if (!in) {
    throw std::runtime_error("Cannot open AOT policy weights: " + path);
  }
  const std::streamsize file_size = in.tellg();
  const size_t expected_size = sizeof(SplmPolHeader) + kTotalParams * sizeof(float);
  if (file_size != static_cast<std::streamsize>(expected_size)) {
    throw std::runtime_error("Invalid .splmpol weight file size: " + path);
  }
  in.seekg(0, std::ios::beg);
  SplmPolHeader hdr{};
  if (!in.read(reinterpret_cast<char*>(&hdr), sizeof(hdr))) {
    throw std::runtime_error("Failed reading .splmpol header: " + path);
  }
  if (std::memcmp(hdr.magic, "SPLMPOL1", 8) != 0) {
    throw std::runtime_error("Invalid .splmpol magic header: " + path);
  }
  if (hdr.version != aot_weights::kPolicyVersion ||
      hdr.feature_dim != kFeatureDim ||
      hdr.hidden_dim != kHiddenDim ||
      hdr.output_dim != kOutputDim) {
    throw std::runtime_error("Incompatible .splmpol architecture dimensions: " + path);
  }
  std::vector<float> params(kTotalParams);
  if (!in.read(reinterpret_cast<char*>(params.data()),
               static_cast<std::streamsize>(kTotalParams * sizeof(float)))) {
    throw std::runtime_error("Failed reading .splmpol weights payload: " + path);
  }
  for (float v : params) {
    if (!std::isfinite(v)) {
      throw std::runtime_error("Non-finite weight detected in .splmpol file: " + path);
    }
  }
  AotPolicy p = from_raw_params(params, path);
  char hex[17];
  for (int i = 0; i < 8; ++i) {
    std::snprintf(hex + i * 2, 3, "%02x", hdr.checksum[i]);
  }
  p.sha256_ = std::string(hex, 16);
  return p;
}

void AotPolicy::extract_features(const GrepTelemetry& t, float out[kFeatureDim]) noexcept {
  std::memset(out, 0, sizeof(float) * kFeatureDim);

  const int mode_idx = std::clamp(static_cast<int>(t.mode), 0, 5);
  const int out_idx = std::clamp(static_cast<int>(t.out_mode), 0, 2);
  const uint32_t b_len = bucket_len_aot(t.needle_len);
  const uint32_t r1 = bucket_rarity_aot(t.rarity_1);
  const uint32_t r2 = bucket_rarity_aot(t.rarity_2);
  const uint32_t r3 = bucket_rarity_aot(t.rarity_3);
  const uint32_t rep = t.repeat_flag ? 1u : 0u;
  const uint32_t ns = std::min<uint32_t>(t.num_sparse, 9u);
  const uint32_t nb = std::min<uint32_t>(t.num_bitmap, 9u);

  const uint32_t df_ratio = (t.min_df > 0) ? (t.max_df / t.min_df) : 0u;
  const uint64_t est_kb = t.est_bytes >> 10;
  const uint64_t mkb = t.max_doc_bytes >> 10;
  const uint32_t la_pm = (t.line_accel_avail && t.la_total_lines > 0)
      ? static_cast<uint32_t>(std::min<uint64_t>(
            1000ULL, (static_cast<uint64_t>(t.la_min_lines) * 1000ULL) / t.la_total_lines))
      : 0u;

  const uint32_t b_min_df = bucket_log2_aot(t.min_df);
  const uint32_t b_df_ratio = bucket_log2_aot(df_ratio);
  const uint32_t b_est_kb = bucket_log2_aot(est_kb);
  const uint32_t b_mkb = bucket_log2_aot(mkb);
  const uint32_t b_num_files = bucket_log2_aot(t.num_files);
  const uint32_t b_la_pm = bucket_log2_aot(la_pm);

  out[mode_idx] = 1.0f;
  out[6 + out_idx] = 1.0f;
  out[9] = t.is_regex ? 1.0f : 0.0f;
  out[10] = t.case_insensitive ? 1.0f : 0.0f;
  out[11] = std::log2(static_cast<float>(std::max<uint32_t>(b_len, 1u))) / 5.0f;
  out[12] = static_cast<float>(r1) / 5.0f;
  out[13] = static_cast<float>(r2) / 5.0f;
  out[14] = static_cast<float>(r3) / 5.0f;
  out[15] = static_cast<float>(rep);
  out[16] = static_cast<float>(ns) / 9.0f;
  out[17] = static_cast<float>(nb) / 9.0f;
  out[18] = static_cast<float>(b_min_df) / 20.0f;
  out[19] = static_cast<float>(b_df_ratio) / 20.0f;
  out[20] = static_cast<float>(b_est_kb) / 20.0f;
  out[21] = static_cast<float>(b_mkb) / 20.0f;
  out[22] = static_cast<float>(b_num_files) / 20.0f;
  out[23] = t.line_accel_avail ? 1.0f : 0.0f;
  out[24] = static_cast<float>(b_la_pm) / 11.0f;
  out[25] = (!t.is_regex && !t.case_insensitive && b_len >= 3u) ? 1.0f : 0.0f;
  out[26] = (ns + nb == 0u) ? 1.0f : 0.0f;
  out[27] = (mode_idx == 0 || (b_est_kb >= 11u && b_num_files <= 2u)) ? 1.0f : 0.0f;
}

void AotPolicy::build_valid_mask(const GrepTelemetry& t, uint8_t mask[kOutputDim]) noexcept {
  std::memset(mask, 0, kOutputDim);
  const int m = std::clamp(static_cast<int>(t.mode), 0, 5);
  const uint32_t b_min_df = bucket_log2_aot(t.min_df);
  const uint32_t b_est_kb = bucket_log2_aot(t.est_bytes >> 10);

  if (m == 0) {
    // LiveFile: single-thread s0/s1/s2 or multi-thread s3 (ShardedIntraFile)
    mask[0 * 16 + 0 * 4 + 0] = 1;
    mask[1 * 16 + 0 * 4 + 0] = 1;
    mask[2 * 16 + 0 * 4 + 0] = 1;
    mask[3 * 16 + 0 * 4 + 1] = 1;
    mask[3 * 16 + 0 * 4 + 2] = 1;
    mask[3 * 16 + 0 * 4 + 3] = 1;
  } else if (m == 1) {
    // LiveDir: s0/s1/s2 across 1T..8T
    for (int s = 0; s < 3; ++s) {
      for (int th = 0; th < 4; ++th) {
        mask[s * 16 + 0 * 4 + th] = 1;
      }
    }
  } else {
    const int max_idx = (m == 5 && t.line_accel_avail) ? 4 : 3;
    const bool allow_shard = (b_min_df <= 1u && b_est_kb >= 10u);
    const int max_scan = allow_shard ? 4 : 3;
    for (int s = 0; s < max_scan; ++s) {
      for (int ix = 0; ix < max_idx; ++ix) {
        for (int th = 0; th < 4; ++th) {
          mask[s * 16 + ix * 4 + th] = 1;
        }
      }
    }
  }
}

void AotPolicy::forward_logits(const float features[kFeatureDim],
                               float logits_out[kOutputDim]) const noexcept {
  alignas(16) float h1[kHiddenDim];
  alignas(16) float h2[kHiddenDim];

  matvec_add(w1_, features, b1_, h1, kHiddenDim, kFeatureDim);
  for (size_t i = 0; i < kHiddenDim; ++i) {
    h1[i] = silu_scalar(h1[i]);
  }

  matvec_add(w2_, h1, b2_, h2, kHiddenDim, kHiddenDim);
  for (size_t i = 0; i < kHiddenDim; ++i) {
    h2[i] = h1[i] + silu_scalar(h2[i]);
  }

  matvec_add(w3_, h2, b3_, logits_out, kOutputDim, kHiddenDim);
}

GrepPlan AotPolicy::plan(const GrepTelemetry& telemetry) const noexcept {
  const auto t0 = Clock::now();
  alignas(16) float feat[kFeatureDim];
  alignas(16) float logits[kOutputDim];
  uint8_t mask[kOutputDim];

  extract_features(telemetry, feat);
  build_valid_mask(telemetry, mask);
  forward_logits(feat, logits);

  int best_k = 0;
  float best_score = -std::numeric_limits<float>::infinity();
  for (int k = 0; k < static_cast<int>(kOutputDim); ++k) {
    if (mask[k] && logits[k] > best_score) {
      best_score = logits[k];
      best_k = k;
    }
  }

  GrepPlan p;
  p.scan = static_cast<ScanSchedule>(best_k / 16);
  p.index = static_cast<IndexSchedule>((best_k % 16) / 4);
  p.threads = static_cast<ThreadSchedule>(best_k % 4);
  p.from_cache = false;
  p.plan_ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
  return p;
}

}  // namespace splm::grep_v2
