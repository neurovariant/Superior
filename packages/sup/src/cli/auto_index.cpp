#include "auto_index.hpp"
#include "../fast/grep_index.hpp"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <cstdint>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace splm::cli {
namespace {
namespace fs = std::filesystem;

bool in_worktree(fs::path dir) {
  for (;;) {
    if (fs::exists(dir / ".git")) return true;
    if (dir == dir.root_path()) return false;
    dir = dir.parent_path();
  }
}

fs::path cache_dir(const fs::path& root) {
  const char* base = std::getenv("XDG_CACHE_HOME");
  fs::path path;
  if (base && *base) path = base;
  else if (const char* home = std::getenv("HOME")) {
#ifdef __APPLE__
    path = fs::path(home) / "Library/Caches";
#else
    path = fs::path(home) / ".cache";
#endif
  }
  if (!path.is_absolute()) return {};
  path = fs::weakly_canonical(path);
  for (auto dir = path;; dir = dir.parent_path()) {
    if (dir == root) return {};
    if (dir == dir.root_path()) break;
  }
  fs::create_directories(path);
  path /= "superior-cli-v1";
  ::mkdir(path.c_str(), 0700);
  struct stat st{};
  if (::lstat(path.c_str(), &st) || !S_ISDIR(st.st_mode) ||
      st.st_uid != ::geteuid() || (st.st_mode & 0077)) return {};
  return path;
}

void append_stat(std::string& bytes, const struct stat& st) {
  auto append = [&](auto value) {
    bytes.append(reinterpret_cast<const char*>(&value), sizeof(value));
  };
  append(st.st_dev);
  append(st.st_ino);
  append(st.st_size);
#ifdef __APPLE__
  append(st.st_mtimespec.tv_sec);
  append(st.st_mtimespec.tv_nsec);
  append(st.st_ctimespec.tv_sec);
  append(st.st_ctimespec.tv_nsec);
#else
  append(st.st_mtim.tv_sec);
  append(st.st_mtim.tv_nsec);
  append(st.st_ctim.tv_sec);
  append(st.st_ctim.tv_nsec);
#endif
}

uint64_t index_generation(const struct stat& st) {
  std::string bytes;
  append_stat(bytes, st);
  return fast::detail::compute_index_checksum64(
      reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size());
}

// Include ctime so a same-size edit with restored mtime still invalidates the index.
uint64_t fingerprint(const std::string& root, const fast::GrepOptions& opts) {
  std::string bytes;
  uint64_t total = 0;
  for (const auto& file : fast::detail::index_inputs(root, opts)) {
    struct stat st{};
    if (::lstat(file.c_str(), &st) || !S_ISREG(st.st_mode) || st.st_size < 0 ||
        static_cast<uint64_t>(st.st_size) > fast::detail::kMaxIndexFileBytes ||
        (total += st.st_size) > (512ULL << 20))
      throw std::runtime_error("input changed or exceeds automatic index budget");
    bytes.append(file).push_back('\0');
    append_stat(bytes, st);
  }
  return fast::detail::compute_index_checksum64(
      reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size());
}
}  // namespace

AutoIndex::~AutoIndex() {
  if (lock_ >= 0) ::close(lock_);
}

std::string AutoIndex::acquire(const std::string& root, bool hidden, int threads,
                               bool require_git, bool explain) try {
  const auto canonical = fs::canonical(root);
  if (!fs::is_directory(canonical) || (require_git && !in_worktree(canonical))) return {};
  const auto dir = cache_dir(canonical);
  if (dir.empty()) return {};

  // SPLMIDX2 stores the spelling of the search root in its document paths.
  const std::string key = canonical.string() + '\0' + root + '\0' + SUP_VERSION + (hidden ? "+" : "-");
  const auto hash = fast::detail::compute_index_checksum64(
      reinterpret_cast<const uint8_t*>(key.data()), key.size());
  const auto prefix = (dir / std::to_string(hash)).string();
  const auto index = prefix + ".idx";
  const auto stamp = prefix + ".stamp";
  lock_ = ::open((prefix + ".lock").c_str(), O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
  if (lock_ < 0 || ::flock(lock_, LOCK_EX | LOCK_NB)) return {};

  fast::GrepOptions opts;
  opts.skip_hidden = !hidden;
  opts.threads = threads;
  const auto before = fingerprint(root, opts);
  uint64_t saved = 0;
  struct stat st{};
  uint64_t generation = 0;
  if (std::ifstream(stamp) >> saved >> generation && saved == before &&
      !::lstat(index.c_str(), &st) && S_ISREG(st.st_mode) && generation == index_generation(st)) {
    if (explain) std::fprintf(stderr, "[sup] auto-index=hit\n");
    return index;
  }
  // An interrupted build must never leave a valid stamp for a different generation.
  fs::remove(stamp);
  fast::detail::build_index_v2(root, index, opts, true);
  if (before != fingerprint(root, opts) || ::lstat(index.c_str(), &st)) return {};
  std::ofstream out(stamp);
  out << before << ' ' << index_generation(st) << '\n';
  out.close();
  if (!out) return {};
  if (explain) std::fprintf(stderr, "[sup] auto-index=built\n");
  return index;
} catch (const std::exception& e) {
  if (explain) std::fprintf(stderr, "[sup] auto-index unavailable (%s)\n", e.what());
  return {};
}

}  // namespace splm::cli
