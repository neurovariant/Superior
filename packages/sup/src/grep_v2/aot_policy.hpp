#pragma once

#include "splm/grep_v2.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace splm::grep_v2 {

// Pure C++23 AOT-Compiled Neural Schedule Policy (Zero MLX / Zero Heap Hot Path).
// Executes the MLX-trained 28 -> 48 -> 48 -> 64 residual SiLU network in ARM64 NEON /
// x86_64 AVX2 (~0.4 us per query) using either embedded constexpr weights or a runtime
// .splmpol binary loaded via --policy-weights.
class AotPolicy {
 public:
  static constexpr size_t kFeatureDim = 28;
  static constexpr size_t kHiddenDim = 48;
  static constexpr size_t kOutputDim = 64;
  static constexpr size_t kW1Size = kHiddenDim * kFeatureDim;
  static constexpr size_t kB1Size = kHiddenDim;
  static constexpr size_t kW2Size = kHiddenDim * kHiddenDim;
  static constexpr size_t kB2Size = kHiddenDim;
  static constexpr size_t kW3Size = kOutputDim * kHiddenDim;
  static constexpr size_t kB3Size = kOutputDim;
  static constexpr size_t kTotalParams =
      kW1Size + kB1Size + kW2Size + kB2Size + kW3Size + kB3Size;

  // Returns process-wide default embedded AOT policy (compiled by scripts/splm_compile_policy.py).
  static const AotPolicy& embedded() noexcept;

  // Load a .splmpol binary weight file (strictly validates magic, version, dims, and file size).
  static AotPolicy load_from_file(const std::string& path);

  // Build a policy from raw FP32 parameter vector of length kTotalParams (for tests/interventions).
  static AotPolicy from_raw_params(const std::vector<float>& params, std::string source_label = "custom");

  // Deterministic feature extraction identical to scripts/splm_compile_policy.py.
  static void extract_features(const GrepTelemetry& telemetry, float out[kFeatureDim]) noexcept;

  // Deterministic valid-schedule mask identical to scripts/splm_compile_policy.py.
  static void build_valid_mask(const GrepTelemetry& telemetry, uint8_t mask[kOutputDim]) noexcept;

  // Run the AOT neural forward pass and return raw 64 joint schedule logits (zero allocations).
  void forward_logits(const float features[kFeatureDim], float logits_out[kOutputDim]) const noexcept;

  // Select optimal (ScanSchedule, IndexSchedule, ThreadSchedule) via live AOT neural inference.
  GrepPlan plan(const GrepTelemetry& telemetry) const noexcept;

  size_t param_count() const noexcept { return kTotalParams; }
  const std::string& source() const noexcept { return source_; }
  const std::string& sha256() const noexcept { return sha256_; }
  double held_out_test_oracle_pct() const noexcept { return held_out_test_oracle_pct_; }

 private:
  AotPolicy() = default;

  const float* w1_ = nullptr;
  const float* b1_ = nullptr;
  const float* w2_ = nullptr;
  const float* b2_ = nullptr;
  const float* w3_ = nullptr;
  const float* b3_ = nullptr;

  // Owning storage used only when loaded from .splmpol or custom params (empty for embedded).
  alignas(16) std::vector<float> owned_storage_;
  std::string source_;
  std::string sha256_;
  double held_out_test_oracle_pct_ = 0.0;
};

}  // namespace splm::grep_v2
