#pragma once

#include <string>

namespace splm::cli {

// Hold the lock until the CLI has finished reading the chosen generation.
class AutoIndex {
 public:
  AutoIndex() = default;
  ~AutoIndex();
  AutoIndex(const AutoIndex&) = delete;
  AutoIndex& operator=(const AutoIndex&) = delete;

  // An empty path requests a live scan, including when the cache is busy.
  std::string acquire(const std::string& root, bool hidden, int threads,
                      bool require_git, bool explain);

 private:
  int lock_ = -1;
};

}  // namespace splm::cli
