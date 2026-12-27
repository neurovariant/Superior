// splm_grep: Ultra-fast NEON/AVX2 + SPLMIDX2 Adaptive Trigram-Indexed Code Search CLI.
// Usage:
//   splm_grep [flags] <pattern> <path>                                 : unindexed streaming search
//   splm_grep index [--snapshot] [--compress] [--line-index] <dir> <o> : build SPLMIDX2 adaptive index
//   splm_grep -I <idx> [flags] <pattern>                               : indexed search (zero daemon/GC)

#include "splm/fast_grep.hpp"

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>
#include <sys/uio.h>
#include <unistd.h>
#include <vector>

#if defined(__APPLE__)
#include <mach-o/dyld.h>
#endif

#ifndef SUP_VERSION
#define SUP_VERSION "dev"
#endif

using namespace splm::fast;

namespace {

void writev_all(int fd, std::vector<struct iovec>& iovs) {
  size_t idx = 0;
  while (idx < iovs.size()) {
    const int cnt = static_cast<int>(std::min<size_t>(iovs.size() - idx, 512));
    ssize_t n = ::writev(fd, iovs.data() + idx, cnt);
    if (n < 0) {
      if (errno == EINTR) continue;
      throw std::runtime_error("Session write failed");
    }
    if (n == 0) throw std::runtime_error("Session write failed");
    size_t written = static_cast<size_t>(n);
    while (written > 0 && idx < iovs.size()) {
      if (written >= iovs[idx].iov_len) {
        written -= iovs[idx].iov_len;
        ++idx;
      } else {
        iovs[idx].iov_base = static_cast<char*>(iovs[idx].iov_base) + written;
        iovs[idx].iov_len -= written;
        written = 0;
      }
    }
  }
}

int run_session(const GrepOptions& opts, bool cache) {
  GrepSession session(opts.index_path);
  std::ios::sync_with_stdio(false);
  std::cin.tie(nullptr);
  std::string pattern;
  std::vector<std::string> chunks;
  std::vector<struct iovec> iovs;
  iovs.reserve(16);

  // The mapping and search options are immutable for the entire session.
  struct Entry {
    std::string key, data;
  };
  std::deque<Entry> recent;
  size_t used = 0;
  constexpr size_t budget = 16 * 1024 * 1024;

  auto send_one = [&](const std::string& payload) {
    char hdr[32];
    char* end = std::to_chars(hdr, hdr + sizeof(hdr) - 1, payload.size()).ptr;
    *end++ = '\n';
    iovs.clear();
    iovs.push_back({hdr, static_cast<size_t>(end - hdr)});
    if (!payload.empty()) {
      iovs.push_back({const_cast<char*>(payload.data()), payload.size()});
    }
    writev_all(STDOUT_FILENO, iovs);
  };

  while (std::getline(std::cin, pattern)) {
    auto hit = std::find_if(recent.begin(), recent.end(),
                            [&](const Entry& e) { return e.key == pattern; });
    if (hit != recent.end()) {
      send_one(hit->data);
      continue;
    }
    session.search_formatted(pattern, opts, chunks);
    size_t size = 0;
    for (const auto& chunk : chunks) size += chunk.size();

    char hdr[32];
    char* end = std::to_chars(hdr, hdr + sizeof(hdr) - 1, size).ptr;
    *end++ = '\n';
    iovs.clear();
    iovs.push_back({hdr, static_cast<size_t>(end - hdr)});
    for (const auto& chunk : chunks) {
      if (!chunk.empty()) {
        iovs.push_back({const_cast<char*>(chunk.data()), chunk.size()});
      }
    }
    writev_all(STDOUT_FILENO, iovs);

    const size_t bytes = pattern.size() + size;
    if (cache && bytes <= budget) {
      while (recent.size() >= 128 || used + bytes > budget) {
        used -= recent.front().key.size() + recent.front().data.size();
        recent.pop_front();
      }
      auto& entry = recent.emplace_back();
      entry.key = pattern;
      entry.data.reserve(size);
      for (const auto& chunk : chunks) entry.data += chunk;
      used += bytes;
    }
  }
  return std::cin.eof() ? 0 : 2;
}

void usage(const char* argv0) {
  std::fprintf(stderr,
               "sup (Superior) - NEON/AVX2, AOT Trigram, Metal GPU & Layered Code Search\n"
               "Usage:\n"
               "  %s [-E|--regex|-P|--pcre2] [-i] [-c] [-l] [--no-ignore] [-j N] [-I <index>] <pattern> [path]\n"
               "  %s --files [--no-ignore] [-j N] [path | -I <index>]\n"
               "  %s index [--snapshot] [--compress] [--line-index] [--no-ignore] [-j N] <dir> <output.idx>\n"
               "  %s aot [args...]          Run AOT neural-planned snapshot engine (sup-aot)\n"
               "  %s gpu [args...]          Run Apple Silicon Metal GPU scanner (sup-metal, macOS)\n"
               "  %s serve [args...]        Run multi-version layered HTTP search daemon (supd)\n"
               "  %s --session [--cache] [-c|-l] [-E|--regex|-P|--pcre2] [-i] [-j N] -I <snapshot>\n"
               "  %s --batch-count [-E|--regex|-P|--pcre2] [-i] [-j N] (<path> | -I <index>) <pattern>...\n"
               "  %s -V, --version          Print version information\n"
               "  %s -h, --help             Print this help message\n",
               argv0, argv0, argv0, argv0, argv0, argv0, argv0, argv0, argv0, argv0);
}

std::filesystem::path resolve_self_exe(const char* argv0) {
  std::error_code ec;
#if defined(__APPLE__)
  uint32_t size = 0;
  _NSGetExecutablePath(nullptr, &size);
  if (size > 0) {
    std::string buf(size, '\0');
    if (_NSGetExecutablePath(buf.data(), &size) == 0) {
      std::filesystem::path p(buf.c_str());
      auto canon = std::filesystem::weakly_canonical(p, ec);
      return ec ? p : canon;
    }
  }
#elif defined(__linux__)
  auto link_target = std::filesystem::read_symlink("/proc/self/exe", ec);
  if (!ec && !link_target.empty()) {
    auto canon = std::filesystem::weakly_canonical(link_target, ec);
    return ec ? link_target : canon;
  }
#endif
  std::filesystem::path fallback(argv0 ? argv0 : "");
  if (fallback.has_parent_path()) {
    auto canon = std::filesystem::weakly_canonical(fallback, ec);
    if (!ec) return canon;
  }
  return fallback;
}

int exec_sibling(const char* argv0, const char* sibling, int argc, char** argv) {
  std::vector<std::filesystem::path> candidates;
  const std::filesystem::path real_exe = resolve_self_exe(argv0);
  if (real_exe.has_parent_path()) {
    candidates.push_back(real_exe.parent_path() / sibling);
  }
  const std::filesystem::path raw_exe(argv0 ? argv0 : "");
  if (raw_exe.has_parent_path()) {
    const std::filesystem::path raw_target = raw_exe.parent_path() / sibling;
    if (candidates.empty() || raw_target != candidates.front()) {
      candidates.push_back(raw_target);
    }
  }

  std::vector<char*> args;
  args.reserve(static_cast<size_t>(argc));
  args.push_back(nullptr);
  for (int i = 2; i < argc; ++i) args.push_back(argv[i]);
  args.push_back(nullptr);

  for (const auto& candidate : candidates) {
    std::string prog = candidate.string();
    args[0] = prog.data();
    ::execv(prog.c_str(), args.data());
  }

  std::string prog(sibling);
  args[0] = prog.data();
  ::execvp(sibling, args.data());
  if (std::strcmp(sibling, "supd") == 0 && errno == ENOENT) {
    std::fprintf(stderr,
                 "sup serve: 'supd' is not installed beside 'sup' or on PATH.\n"
                 "Portable CLI release archives ship 'sup' and 'sup-aot' (plus 'sup-metal' on macOS).\n"
                 "Install 'supd' via Docker, Homebrew, or source: https://github.com/neurovariant/Superior#install\n");
    return 127;
  }
  std::fprintf(stderr, "sup: failed to launch '%s': %s\n", sibling, std::strerror(errno));
  return 127;
}

}  // namespace

int main(int argc, char** argv) try {
  if (argc < 2) {
    usage(argv[0]);
    return 1;
  }

  const std::string cmd1 = argv[1];
  if (cmd1 == "serve" || cmd1 == "daemon") {
    return exec_sibling(argv[0], "supd", argc, argv);
  }
  if (cmd1 == "aot") {
    return exec_sibling(argv[0], "sup-aot", argc, argv);
  }
  if (cmd1 == "gpu" || cmd1 == "--gpu") {
#if defined(__APPLE__)
    return exec_sibling(argv[0], "sup-metal", argc, argv);
#else
    std::fprintf(stderr, "sup gpu: Apple Silicon Metal GPU scanner is only available on macOS\n");
    return 2;
#endif
  }

  if (cmd1 == "index") {
    GrepOptions opts;
    std::vector<std::string> pos;
    for (int i = 2; i < argc; ++i) {
      std::string a = argv[i];
      if (a == "--snapshot") opts.snapshot = true;
      else if (a == "--compress") opts.compress_snapshot = true;
      else if (a == "--line-index") opts.line_index = true;
      else if (a == "--no-ignore") { opts.skip_hidden = false; opts.no_ignore = true; }
      else if (a == "-j" && i + 1 < argc) opts.threads = std::stoi(argv[++i]);
      else pos.push_back(a);
    }
    if (pos.size() < 2) {
      usage(argv[0]);
      return 1;
    }
    auto st = build_trigram_index(pos[0], pos[1], opts);
    std::printf("Indexed %zu files (%.1f MB) -> %s (%.1f MB, %zu unique trigrams, %zu postings) in %.1f ms\n",
                st.files_indexed, static_cast<double>(st.bytes_indexed) / (1024.0 * 1024.0),
                pos[1].c_str(), static_cast<double>(st.index_bytes) / (1024.0 * 1024.0),
                st.unique_trigrams, st.total_postings, st.elapsed_ms);
    return 0;
  }

  GrepOptions opts;
  bool stats_only = false, batch = false, session = false, cache = false, list_files = false;
  std::vector<std::string> pos;
  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    if (a == "--session") session = true;
    else if (a == "--cache") cache = true;
    else if (a == "--batch-count") batch = true;
    else if (a == "--files") list_files = true;
    else if (a == "--") {
      while (++i < argc) pos.emplace_back(argv[i]);
      break;
    }
    else if (a == "-E" || a == "--regex") opts.regex = true;
    else if (a == "-P" || a == "--pcre2") { opts.regex = true; opts.pcre = true; }
    else if (a == "-i") opts.case_insensitive = true;
    else if (a == "-c") opts.count_only = true;
    else if (a == "-l") opts.files_only = true;
    else if (a == "--no-ignore") { opts.skip_hidden = false; opts.no_ignore = true; }
    else if (a == "--stats") stats_only = true;
    else if (a == "-j" && i + 1 < argc) opts.threads = std::stoi(argv[++i]);
    else if (a == "-I" && i + 1 < argc) opts.index_path = argv[++i];
    else if (a == "-V" || a == "--version") { std::printf("sup %s\n", SUP_VERSION); return 0; }
    else if (a == "-h" || a == "--help") { usage(argv[0]); return 0; }
    else pos.push_back(a);
  }

  if (list_files) {
    if (session || batch || cache || opts.count_only || opts.files_only ||
        (!opts.index_path.empty() && !pos.empty()) || pos.size() > 1) {
      throw std::invalid_argument("Use --files [--no-ignore] [-j N] [path | -I <index>]");
    }
    const std::string path = pos.empty() ? "." : pos[0];
    if (opts.index_path.empty()) {
      std::error_code ec;
      if (!std::filesystem::exists(path, ec)) {
        std::fprintf(stderr, "sup: %s: No such file or directory\n", path.c_str());
        return 2;
      }
    }
    size_t count = 0;
    if (stats_only) {
      count = opts.index_path.empty()
          ? list_files_streaming(path, opts, nullptr)
          : list_files_indexed(opts.index_path, nullptr);
      std::printf("files=%zu\n", count);
    } else {
      count = opts.index_path.empty()
          ? list_files_streaming_to_fd(path, opts, STDOUT_FILENO)
          : list_files_indexed_to_fd(opts.index_path, STDOUT_FILENO);
    }
    return count > 0 ? 0 : 1;
  }

  if (session) {
    if (opts.index_path.empty() || !pos.empty() || batch || stats_only ||
        (opts.files_only && opts.count_only) || !opts.skip_hidden)
      throw std::invalid_argument("Use --session [--cache] [-c|-l] [-E|--regex|-P|--pcre2] [-i] [-j N] -I <snapshot>");
    return run_session(opts, cache);
  }
  if (cache) throw std::invalid_argument("--cache requires --session");
  if (pos.empty()) {
    usage(argv[0]);
    return 1;
  }
  if (batch) {
    if ((opts.index_path.empty() && pos.size() < 2) || opts.files_only || stats_only)
      throw std::invalid_argument("--batch-count requires a path or index and one or more patterns");
    if (opts.index_path.empty()) {
      std::error_code ec;
      if (!std::filesystem::exists(pos.front(), ec)) {
        std::fprintf(stderr, "sup: %s: No such file or directory\n", pos.front().c_str());
        return 2;
      }
    }
    auto counts = opts.index_path.empty()
        ? grep_counts_streaming(pos.front(), {pos.begin() + 1, pos.end()}, opts)
        : grep_counts_indexed(opts.index_path, pos, opts);
    bool any = false;
    for (size_t count : counts) {
      std::printf("%zu\n", count);
      any |= count != 0;
    }
    return any ? 0 : 1;
  }
  const std::string pattern = pos[0];
  const std::string path = (pos.size() >= 2) ? pos[1] : ".";
  if (opts.index_path.empty()) {
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) {
      std::fprintf(stderr, "sup: %s: No such file or directory\n", path.c_str());
      return 2;
    }
  }

  const bool stream_output = (!opts.count_only && !stats_only);
  GrepStats st{};
  if (stream_output) {
    st = opts.index_path.empty()
        ? grep_directory_streaming_to_fd(path, pattern, opts, STDOUT_FILENO)
        : grep_directory_indexed_to_fd(opts.index_path, pattern, opts, STDOUT_FILENO);
  } else {
    st = opts.index_path.empty()
        ? grep_directory_streaming(path, pattern, opts, nullptr)
        : grep_directory_indexed(opts.index_path, pattern, opts, nullptr);
  }

  if (stats_only) {
    std::printf("matches=%zu files_matched=%zu files_scanned=%zu bytes=%.1fMB elapsed=%.2fms\n",
                st.lines_matched, st.files_matched, st.files_scanned,
                static_cast<double>(st.bytes_scanned) / (1024.0 * 1024.0), st.elapsed_ms);
    return st.lines_matched > 0 ? 0 : 1;
  }

  if (opts.count_only) {
    std::printf("%zu\n", st.lines_matched);
    return st.lines_matched > 0 ? 0 : 1;
  }

  return st.lines_matched > 0 ? 0 : 1;
}
catch (const std::exception& e) {
  std::fprintf(stderr, "sup: %s\n", e.what());
  return 2;
}
