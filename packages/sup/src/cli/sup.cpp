// sup (Superior): Ultra-fast NEON/AVX2 + SPLMIDX2 Adaptive Code Search CLI.
// Usage:
//   sup [flags] <pattern> [path...]                               : unindexed streaming search
//   sup --files [flags] [path... | -I <index>]                    : fast file listing
//   sup index [--snapshot] [--compress] [--line-index] <dir> <o>  : build SPLMIDX2 adaptive index
//   sup -I <idx> [flags] <pattern>                                : indexed search (zero daemon/GC)
//   sup mcp [workspace_root]                                      : native zero-dep MCP server

#include "splm/fast_grep.hpp"
#include "splm/fast/mini_json.hpp"
#include "splm/fast/path_filter.hpp"

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <chrono>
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
#include <unordered_map>
#include <vector>

#if defined(__APPLE__)
#include <mach-o/dyld.h>
#endif

#ifndef SUP_VERSION
#define SUP_VERSION "dev"
#endif

using namespace splm::fast;

namespace {

using Clock = std::chrono::steady_clock;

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

int parse_nonneg_int(const std::string& val, const char* flag) {
  int v = 0;
  auto [ptr, ec] = std::from_chars(val.data(), val.data() + val.size(), v);
  if (ec != std::errc{} || ptr != val.data() + val.size() || v < 0) {
    throw std::invalid_argument(std::string("Invalid non-negative integer for ") + flag + ": " + val);
  }
  return v;
}

size_t parse_nonneg_size(const std::string& val, const char* flag) {
  size_t v = 0;
  auto [ptr, ec] = std::from_chars(val.data(), val.data() + val.size(), v);
  if (ec != std::errc{} || ptr != val.data() + val.size()) {
    throw std::invalid_argument(std::string("Invalid non-negative integer for ") + flag + ": " + val);
  }
  return v;
}

const char* require_arg(int& i, int argc, char** argv, const char* flag) {
  if (i + 1 >= argc) {
    throw std::invalid_argument(std::string("Missing value for option ") + flag);
  }
  return argv[++i];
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
               "sup (Superior) - Code Search Built for AI Coding Agents (NEON/AVX2, AOT, Metal, MCP)\n"
               "Usage:\n"
               "  %s [flags] <pattern> [path...]\n"
               "  %s --files [-g <glob>] [--no-ignore] [-j N] [path... | -I <index>]\n"
               "  %s index [--snapshot] [--compress] [--line-index] [-g <glob>] [--no-ignore] [-j N] <dir> <output.idx>\n"
               "  %s mcp [workspace_root]   Run native zero-dependency stdio MCP server (sup-mcp)\n"
               "  %s aot [args...]          Run AOT neural-planned snapshot engine (sup-aot)\n"
               "  %s gpu [args...]          Run Apple Silicon Metal GPU scanner (sup-metal, macOS)\n"
               "  %s serve [args...]        Run multi-version layered HTTP search daemon (supd)\n"
               "  %s --session [--cache] [-c|-l] [-E|--regex|-P|--pcre2] [-i] [-j N] -I <snapshot>\n"
               "  %s --batch-count [-E|--regex|-P|--pcre2] [-i] [-j N] (<path> | -I <index>) <pattern>...\n"
               "  %s -V, --version          Print version information\n"
               "  %s -h, --help             Print this help message\n"
               "\nFlags:\n"
               "  -E, --regex               Regular expression pattern\n"
               "  -P, --pcre2               PCRE2 lookaround/backreference pattern (zero deps)\n"
               "  -i, --ignore-case         Case-insensitive search\n"
               "  -w, --word-regexp         Whole-word boundary matching\n"
               "  -n, --line-number         Show 1-based line numbers (always on; accepted for compatibility)\n"
               "  -g, --glob <glob>         Include/exclude glob (repeatable, prefix '!' to exclude)\n"
               "  -C, --context <N>         Show N lines before and after each match\n"
               "  -A, --after-context <N>   Show N lines after each match\n"
               "  -B, --before-context <N>  Show N lines before each match\n"
               "  -m, --max-count <N>       Stop matching a file after N matching lines\n"
               "  --max-per-file <N>        Cap emitted matches per file (still counts total matches)\n"
               "  --max-matches <N>         Cap total returned matches globally\n"
               "  --max-line-chars <N>      Truncate emitted lines at N bytes with '...'\n"
               "  -c, --count               Print global total matching line count across all files\n"
               "  --per-file                With -c, print sorted path:count per matching file instead of global total\n"
               "  -l, --files-with-matches  Print only filenames with >= 1 match\n"
               "  --json                    Emit structured JSON object (default max_matches=50, max_line_chars=300)\n"
               "  --no-ignore               Disable .gitignore filtering and search hidden files\n"
               "  -j <N>                    Number of worker threads\n"
               "  -I <index>                Search an SPLMIDX2 index/snapshot\n",
               argv0, argv0, argv0, argv0, argv0, argv0, argv0, argv0, argv0, argv0, argv0);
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
                 "Portable CLI release archives ship 'sup', 'sup-aot', and 'sup-mcp' (plus 'sup-metal' on macOS).\n"
                 "Install 'supd' via Docker, Homebrew, or source: https://github.com/neurovariant/Superior#install\n");
    return 127;
  }
  std::fprintf(stderr, "sup: failed to launch '%s': %s\n", sibling, std::strerror(errno));
  return 127;
}

std::vector<std::pair<std::string, size_t>> merge_and_sort_file_counts(
    const std::vector<std::pair<std::string, size_t>>& raw) {
  std::unordered_map<std::string, size_t> merged;
  merged.reserve(raw.size());
  for (const auto& kv : raw) {
    merged[kv.first] += kv.second;
  }
  std::vector<std::pair<std::string, size_t>> out;
  out.reserve(merged.size());
  for (auto& kv : merged) {
    out.emplace_back(kv.first, kv.second);
  }
  std::sort(out.begin(), out.end(), [](const auto& a, const auto& b) {
    if (a.second != b.second) return a.second > b.second;
    return a.first < b.first;
  });
  return out;
}

void print_json_output(const std::string& pattern,
                       const GrepStats& total,
                       const std::vector<std::pair<std::string, size_t>>& sorted_files,
                       std::vector<GrepMatch>& matches,
                       const GrepOptions& opts) {
  std::sort(matches.begin(), matches.end(), [](const GrepMatch& a, const GrepMatch& b) {
    if (a.path != b.path) return a.path < b.path;
    return a.line_no < b.line_no;
  });
  if (opts.max_matches > 0 && matches.size() > opts.max_matches) {
    matches.resize(opts.max_matches);
  }

  splm::json::Value root = splm::json::Value::object();
  root.set("pattern", pattern);
  root.set("total_matches", total.lines_matched);
  root.set("total_files", sorted_files.size());
  root.set("returned_matches", matches.size());
  root.set("truncated", matches.size() < total.lines_matched);
  root.set("elapsed_ms", total.elapsed_ms);

  splm::json::Value top_files = splm::json::Value::array();
  const size_t top_n = std::min<size_t>(20, sorted_files.size());
  for (size_t i = 0; i < top_n; ++i) {
    splm::json::Value fobj = splm::json::Value::object();
    fobj.set("path", sorted_files[i].first);
    fobj.set("count", sorted_files[i].second);
    top_files.push(std::move(fobj));
  }
  root.set("top_files", std::move(top_files));

  const bool include_before = opts.before_context > 0;
  const bool include_after = opts.after_context > 0;
  splm::json::Value marr = splm::json::Value::array();
  for (const auto& m : matches) {
    splm::json::Value mobj = splm::json::Value::object();
    mobj.set("path", m.path);
    mobj.set("line", m.line_no);
    mobj.set("text", m.line);
    if (include_before) {
      splm::json::Value barr = splm::json::Value::array();
      for (const auto& s : m.before) barr.push(s);
      mobj.set("before", std::move(barr));
    }
    if (include_after) {
      splm::json::Value aarr = splm::json::Value::array();
      for (const auto& s : m.after) aarr.push(s);
      mobj.set("after", std::move(aarr));
    }
    marr.push(std::move(mobj));
  }
  root.set("matches", std::move(marr));

  const std::string out = splm::json::dump(root);
  std::fwrite(out.data(), 1, out.size(), stdout);
  std::fputc('\n', stdout);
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
  if (cmd1 == "mcp") {
    return exec_sibling(argv[0], "sup-mcp", argc, argv);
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
      if (a == "--") {
        while (++i < argc) pos.emplace_back(argv[i]);
        break;
      }
      if (a == "--snapshot") opts.snapshot = true;
      else if (a == "--compress") opts.compress_snapshot = true;
      else if (a == "--line-index") opts.line_index = true;
      else if (a == "--no-ignore") { opts.skip_hidden = false; opts.no_ignore = true; }
      else if (a == "-g" || a == "--glob") opts.globs.push_back(require_arg(i, argc, argv, a.c_str()));
      else if (a.rfind("--glob=", 0) == 0) opts.globs.push_back(a.substr(7));
      else if (a.size() > 2 && a[0] == '-' && a[1] == 'g') opts.globs.push_back(a.substr(2));
      else if (a == "-j") opts.threads = parse_nonneg_int(require_arg(i, argc, argv, "-j"), "-j");
      else if (a.size() > 2 && a[0] == '-' && a[1] == 'j') opts.threads = parse_nonneg_int(a.substr(2), "-j");
      else if (a == "-h" || a == "--help") { usage(argv[0]); return 0; }
      else if (a.size() > 1 && a[0] == '-') throw std::invalid_argument("Unknown option for index: " + a);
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
  bool per_file = false, json_mode = false;
  bool max_matches_set = false, max_line_chars_set = false;
  std::vector<std::string> pos;

  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    if (a == "--") {
      while (++i < argc) pos.emplace_back(argv[i]);
      break;
    }
    if (a.size() >= 2 && a[0] == '-' && a[1] == '-') {
      if (a == "--session") session = true;
      else if (a == "--cache") cache = true;
      else if (a == "--batch-count") batch = true;
      else if (a == "--files") list_files = true;
      else if (a == "--per-file") per_file = true;
      else if (a == "--json") json_mode = true;
      else if (a == "--regex") opts.regex = true;
      else if (a == "--pcre2") { opts.regex = true; opts.pcre = true; }
      else if (a == "--ignore-case") opts.case_insensitive = true;
      else if (a == "--word-regexp") opts.word_regexp = true;
      else if (a == "--count") opts.count_only = true;
      else if (a == "--files-with-matches") opts.files_only = true;
      else if (a == "--line-number") { /* no-op: sup always emits line numbers */ }
      else if (a == "--no-ignore") { opts.skip_hidden = false; opts.no_ignore = true; }
      else if (a == "--stats") stats_only = true;
      else if (a == "--glob") opts.globs.push_back(require_arg(i, argc, argv, "--glob"));
      else if (a.rfind("--glob=", 0) == 0) opts.globs.push_back(a.substr(7));
      else if (a == "--context") {
        const uint32_t n = static_cast<uint32_t>(parse_nonneg_int(require_arg(i, argc, argv, "--context"), "--context"));
        opts.before_context = n;
        opts.after_context = n;
      } else if (a.rfind("--context=", 0) == 0) {
        const uint32_t n = static_cast<uint32_t>(parse_nonneg_int(a.substr(10), "--context"));
        opts.before_context = n;
        opts.after_context = n;
      } else if (a == "--after-context") {
        opts.after_context = static_cast<uint32_t>(parse_nonneg_int(require_arg(i, argc, argv, "--after-context"), "--after-context"));
      } else if (a.rfind("--after-context=", 0) == 0) {
        opts.after_context = static_cast<uint32_t>(parse_nonneg_int(a.substr(16), "--after-context"));
      } else if (a == "--before-context") {
        opts.before_context = static_cast<uint32_t>(parse_nonneg_int(require_arg(i, argc, argv, "--before-context"), "--before-context"));
      } else if (a.rfind("--before-context=", 0) == 0) {
        opts.before_context = static_cast<uint32_t>(parse_nonneg_int(a.substr(17), "--before-context"));
      } else if (a == "--max-count") {
        opts.max_count = parse_nonneg_size(require_arg(i, argc, argv, "--max-count"), "--max-count");
      } else if (a.rfind("--max-count=", 0) == 0) {
        opts.max_count = parse_nonneg_size(a.substr(12), "--max-count");
      } else if (a == "--max-per-file") {
        opts.max_emitted_per_file = parse_nonneg_size(require_arg(i, argc, argv, "--max-per-file"), "--max-per-file");
      } else if (a.rfind("--max-per-file=", 0) == 0) {
        opts.max_emitted_per_file = parse_nonneg_size(a.substr(15), "--max-per-file");
      } else if (a == "--max-matches") {
        opts.max_matches = parse_nonneg_size(require_arg(i, argc, argv, "--max-matches"), "--max-matches");
        max_matches_set = true;
      } else if (a.rfind("--max-matches=", 0) == 0) {
        opts.max_matches = parse_nonneg_size(a.substr(14), "--max-matches");
        max_matches_set = true;
      } else if (a == "--max-line-chars") {
        opts.max_line_chars = parse_nonneg_size(require_arg(i, argc, argv, "--max-line-chars"), "--max-line-chars");
        max_line_chars_set = true;
      } else if (a.rfind("--max-line-chars=", 0) == 0) {
        opts.max_line_chars = parse_nonneg_size(a.substr(17), "--max-line-chars");
        max_line_chars_set = true;
      } else if (a == "--version") {
        std::printf("sup %s\n", SUP_VERSION);
        return 0;
      } else if (a == "--help") {
        usage(argv[0]);
        return 0;
      } else {
        throw std::invalid_argument("Unknown option: " + a);
      }
      continue;
    }

    if (a.size() >= 2 && a[0] == '-') {
      for (size_t k = 1; k < a.size(); ++k) {
        const char ch = a[k];
        auto rest_or_next = [&](const char* flag) -> std::string {
          if (k + 1 < a.size()) return a.substr(k + 1);
          return require_arg(i, argc, argv, flag);
        };
        switch (ch) {
          case 'E': opts.regex = true; break;
          case 'P': opts.regex = true; opts.pcre = true; break;
          case 'i': opts.case_insensitive = true; break;
          case 'w': opts.word_regexp = true; break;
          case 'c': opts.count_only = true; break;
          case 'l': opts.files_only = true; break;
          case 'n': /* no-op: sup always emits line numbers */ break;
          case 'V': std::printf("sup %s\n", SUP_VERSION); return 0;
          case 'h': usage(argv[0]); return 0;
          case 'g': opts.globs.push_back(rest_or_next("-g")); k = a.size(); break;
          case 'C': {
            const uint32_t n = static_cast<uint32_t>(parse_nonneg_int(rest_or_next("-C"), "-C"));
            opts.before_context = n;
            opts.after_context = n;
            k = a.size();
            break;
          }
          case 'A':
            opts.after_context = static_cast<uint32_t>(parse_nonneg_int(rest_or_next("-A"), "-A"));
            k = a.size();
            break;
          case 'B':
            opts.before_context = static_cast<uint32_t>(parse_nonneg_int(rest_or_next("-B"), "-B"));
            k = a.size();
            break;
          case 'm':
            opts.max_count = parse_nonneg_size(rest_or_next("-m"), "-m");
            k = a.size();
            break;
          case 'j':
            opts.threads = parse_nonneg_int(rest_or_next("-j"), "-j");
            k = a.size();
            break;
          case 'I':
            opts.index_path = rest_or_next("-I");
            k = a.size();
            break;
          default:
            throw std::invalid_argument(std::string("Unknown option: -") + ch);
        }
      }
      continue;
    }

    pos.push_back(a);
  }

  if (list_files) {
    if (session || batch || cache || opts.count_only || opts.files_only ||
        (!opts.index_path.empty() && !pos.empty())) {
      throw std::invalid_argument("Use --files [-g <glob>] [--no-ignore] [-j N] [path... | -I <index>]");
    }
    if (!opts.index_path.empty()) {
      const size_t count = stats_only
          ? list_files_indexed(opts.index_path, nullptr, opts)
          : list_files_indexed_to_fd(opts.index_path, STDOUT_FILENO, opts);
      if (stats_only) std::printf("files=%zu\n", count);
      return count > 0 ? 0 : 1;
    }
    std::vector<std::string> paths = pos.empty() ? std::vector<std::string>{"."} : pos;
    for (const auto& p : paths) {
      std::error_code ec;
      if (!std::filesystem::exists(p, ec)) {
        std::fprintf(stderr, "sup: %s: No such file or directory\n", p.c_str());
        return 2;
      }
    }
    paths = deduplicate_paths(paths);
    size_t count = 0;
    for (const auto& p : paths) {
      count += stats_only
          ? list_files_streaming(p, opts, nullptr)
          : list_files_streaming_to_fd(p, opts, STDOUT_FILENO);
    }
    if (stats_only) std::printf("files=%zu\n", count);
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
  std::vector<std::string> paths;
  if (opts.index_path.empty()) {
    if (pos.size() >= 2) {
      paths.assign(pos.begin() + 1, pos.end());
    } else {
      paths.push_back(".");
    }
    for (const auto& p : paths) {
      std::error_code ec;
      if (!std::filesystem::exists(p, ec)) {
        std::fprintf(stderr, "sup: %s: No such file or directory\n", p.c_str());
        return 2;
      }
    }
    paths = deduplicate_paths(paths);
  }

  if (json_mode) {
    if (!max_matches_set) opts.max_matches = 50;
    if (!max_line_chars_set) opts.max_line_chars = 300;
    opts.collect_file_counts = true;
    opts.count_only = false;
    opts.files_only = false;

    // Collect per-file capped matches without racing global cap, then sort deterministically
    // by (path, line) BEFORE applying max_matches truncation.
    GrepOptions scan_opts = opts;
    scan_opts.max_matches = 0;
    if (opts.max_matches > 0) {
      scan_opts.max_emitted_per_file = (opts.max_emitted_per_file > 0)
          ? std::min(opts.max_emitted_per_file, opts.max_matches)
          : opts.max_matches;
    }

    const auto t0 = Clock::now();
    GrepStats total{};
    std::vector<GrepMatch> matches;
    if (!opts.index_path.empty()) {
      total = grep_directory_indexed(opts.index_path, pattern, scan_opts, &matches);
    } else {
      for (const auto& p : paths) {
        auto st = grep_directory_streaming(p, pattern, scan_opts, &matches);
        total.files_scanned += st.files_scanned;
        total.files_matched += st.files_matched;
        total.lines_matched += st.lines_matched;
        total.bytes_scanned += st.bytes_scanned;
        total.file_counts.insert(total.file_counts.end(),
                                 std::make_move_iterator(st.file_counts.begin()),
                                 std::make_move_iterator(st.file_counts.end()));
      }
    }
    total.elapsed_ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
    auto sorted_files = merge_and_sort_file_counts(total.file_counts);
    print_json_output(pattern, total, sorted_files, matches, opts);
    return total.lines_matched > 0 ? 0 : 1;
  }

  if (per_file && opts.count_only) {
    opts.collect_file_counts = true;
  }

  const bool stream_output = (!opts.count_only && !stats_only);
  const auto t0 = Clock::now();
  GrepStats total{};

  if (!opts.index_path.empty()) {
    total = stream_output
        ? grep_directory_indexed_to_fd(opts.index_path, pattern, opts, STDOUT_FILENO)
        : grep_directory_indexed(opts.index_path, pattern, opts, nullptr);
  } else {
    size_t remaining_matches = opts.max_matches;
    for (const auto& p : paths) {
      if (stream_output && opts.max_matches > 0 && remaining_matches == 0) break;
      GrepOptions sub_opts = opts;
      if (stream_output && opts.max_matches > 0) sub_opts.max_matches = remaining_matches;
      GrepStats st = stream_output
          ? grep_directory_streaming_to_fd(p, pattern, sub_opts, STDOUT_FILENO)
          : grep_directory_streaming(p, pattern, sub_opts, nullptr);
      total.files_scanned += st.files_scanned;
      total.files_matched += st.files_matched;
      total.lines_matched += st.lines_matched;
      total.bytes_scanned += st.bytes_scanned;
      if (opts.collect_file_counts && !st.file_counts.empty()) {
        total.file_counts.insert(total.file_counts.end(),
                                 std::make_move_iterator(st.file_counts.begin()),
                                 std::make_move_iterator(st.file_counts.end()));
      }
      if (stream_output && opts.max_matches > 0) {
        remaining_matches = (st.lines_matched >= remaining_matches)
            ? 0 : (remaining_matches - st.lines_matched);
      }
    }
    total.elapsed_ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
  }

  if (stats_only) {
    std::printf("matches=%zu files_matched=%zu files_scanned=%zu bytes=%.1fMB elapsed=%.2fms\n",
                total.lines_matched, total.files_matched, total.files_scanned,
                static_cast<double>(total.bytes_scanned) / (1024.0 * 1024.0), total.elapsed_ms);
    return total.lines_matched > 0 ? 0 : 1;
  }

  if (opts.count_only) {
    if (per_file) {
      auto sorted_files = merge_and_sort_file_counts(total.file_counts);
      for (const auto& kv : sorted_files) {
        std::printf("%s:%zu\n", kv.first.c_str(), kv.second);
      }
    } else {
      std::printf("%zu\n", total.lines_matched);
    }
    return total.lines_matched > 0 ? 0 : 1;
  }

  return total.lines_matched > 0 ? 0 : 1;
}
catch (const std::exception& e) {
  std::fprintf(stderr, "sup: %s\n", e.what());
  return 2;
}
