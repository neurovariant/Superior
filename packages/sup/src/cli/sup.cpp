// sup (Superior): Unified Code Search CLI (NEON/AVX2 Streaming + AOT Neural-Planned SPLMIDX2).
// Usage:
//   sup [flags] <pattern> [path...]          : unindexed ignore-aware NEON/AVX2 search
//   sup [flags] -I <index> <pattern>         : AOT neural-planned SPLMIDX2 indexed search
//   sup index <dir> <output.idx>             : build SPLMIDX2 snapshot index (default --snapshot)
//   sup --files [flags] [path... | -I <idx>] : fast file listing
//   sup mcp [root...]                        : native zero-dep stdio MCP server (sup-mcp)
//   sup serve [args...]                      : multi-version layered Git HTTP daemon (supd)

#include "auto_index.hpp"
#include "splm/fast_grep.hpp"
#include "splm/grep_v2.hpp"
#include "splm/fast/mini_json.hpp"
#include "splm/fast/path_filter.hpp"
#include "splm/fast/telemetry.hpp"
#include "../fast/fast_regex.hpp"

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
#include <limits>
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

namespace {

using Clock = std::chrono::steady_clock;
namespace fast = splm::fast;
namespace v2 = splm::grep_v2;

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

fast::GrepOptions to_fast_options(const v2::GrepV2Options& o) {
  fast::GrepOptions f;
  f.case_insensitive = o.case_insensitive;
  f.count_only = o.count_only;
  f.files_only = o.files_only;
  f.skip_hidden = o.skip_hidden;
  f.skip_binary = o.skip_binary;
  f.no_ignore = o.no_ignore;
  f.threads = o.threads;
  f.index_path = o.index_path;
  f.snapshot = o.snapshot;
  f.compress_snapshot = o.compress_snapshot;
  f.line_index = o.line_index;
  f.regex = o.regex;
  f.pcre = o.pcre;
  f.globs = o.globs;
  f.type_globs = o.type_globs;
  f.word_regexp = o.word_regexp;
  f.before_context = o.before_context;
  f.after_context = o.after_context;
  f.max_count = o.max_count;
  f.max_emitted_per_file = o.max_emitted_per_file;
  f.max_matches = o.max_matches;
  f.max_retained_matches = o.max_retained_matches;
  f.max_line_chars = o.max_line_chars;
  f.collect_file_counts = o.collect_file_counts;
  return f;
}

std::string derive_indexed_strip_root(const std::string& index_path) {
  std::vector<std::string> idx_files;
  v2::list_files_v2_indexed(index_path, -1, {}, &idx_files);
  if (idx_files.empty()) return {};

  const std::string cwd_canon = fast::normalize_canon_dir(".");
  if (!cwd_canon.empty()) {
    bool all_under_cwd = true;
    for (const auto& p : idx_files) {
      if (cwd_canon == "/") {
        if (p.empty() || p[0] != '/') { all_under_cwd = false; break; }
      } else {
        if (!(p.size() > cwd_canon.size() &&
              p[cwd_canon.size()] == '/' &&
              p.compare(0, cwd_canon.size(), cwd_canon) == 0)) {
          all_under_cwd = false;
          break;
        }
      }
    }
    if (all_under_cwd) return cwd_canon;
  }

  // Fallback for indexes built with an absolute/prefixed directory when invoked from elsewhere:
  // compute the longest common directory prefix across all indexed files.
  std::string prefix = idx_files[0];
  size_t last_slash = prefix.rfind('/');
  if (last_slash == std::string::npos) return {};
  prefix.resize(last_slash);
  for (size_t i = 1; i < idx_files.size() && !prefix.empty(); ++i) {
    const auto& p = idx_files[i];
    size_t common = 0;
    const size_t lim = std::min(prefix.size(), p.size());
    while (common < lim && prefix[common] == p[common]) ++common;
    if (common < prefix.size() || (common < p.size() && p[common] != '/')) {
      const size_t cut = prefix.rfind('/', common > 0 ? common - 1 : 0);
      if (cut == std::string::npos || cut == 0) {
        prefix.clear();
      } else {
        prefix.resize(cut);
      }
    }
  }
  if (prefix == "/" || prefix == ".") return {};
  return prefix;
}

bool has_regex_metachar(std::string_view pat) noexcept {
  return pat.find_first_of("\\.^$*+?()[]{}|") != std::string_view::npos;
}

void usage(const char* argv0) {
  std::fprintf(
      stderr,
      "sup (Superior %s) - Fast Code Search CLI & AI Agent MCP Suite\n\n"
      "Usage:\n"
      "  %s [flags] <pattern> [path...]\n"
      "  %s [flags] -I <index> <pattern>\n"
      "  %s index <dir> <output.idx>\n"
      "  %s --files [flags] [path... | -I <index>]\n"
      "  %s mcp [root...]\n"
      "  %s serve [args...]\n"
      "  %s telemetry [on|off|status|reset]\n\n"
      "Flags:\n"
      "  --auto-index               Build or refresh a private compact index for a directory\n"
      "  --live                     Skip automatic indexing and search files directly\n"
      "  -i, --ignore-case          Case-insensitive search (with Unicode case folding)\n"
      "  -S, --smart-case           Case-insensitive unless pattern has uppercase\n"
      "  -w, --word-regexp          Whole-word boundary matching\n"
      "  -F, --fixed-strings        Treat pattern as a literal string (disable regex)\n"
      "  -E, --regex / -P, --pcre2  Regular expression (default) / PCRE2 pattern\n"
      "  -n, --line-number          Show 1-based line numbers (enabled by default)\n"
      "  -g, --glob <glob>          Include/exclude glob (repeatable, '!' excludes)\n"
      "  -t, --type <type>          Language type filter (e.g. ts, py, cpp, rust, go)\n"
      "  -C/-A/-B <N>               Show N context lines (around / after / before)\n"
      "  -c, --count [--per-file]   Print match count (or sorted path:count per file)\n"
      "  -l, --files-with-matches   Print only matching filenames\n"
      "  -m <N> / --max-matches <N> Cap matches per file / globally\n"
      "  --json                     Structured JSON output\n"
      "  -., --hidden               Include hidden dotfiles (still respects ignore files)\n"
      "  --no-ignore                Disable ignore files and search hidden files\n"
      "  -j <N>                     Number of worker threads\n"
      "  -V, --version              Print version\n"
      "  -h, --help                 Print this help message\n",
      SUP_VERSION, argv0, argv0, argv0, argv0, argv0, argv0, argv0);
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
                 "Portable CLI release archives ship 'sup' and 'sup-mcp'.\n"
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

template <typename MatchT>
void print_json_output(const std::string& pattern,
                       size_t lines_matched,
                       double elapsed_ms,
                       const std::vector<std::pair<std::string, size_t>>& sorted_files,
                       std::vector<MatchT>& matches,
                       const v2::GrepV2Options& opts) {
  std::sort(matches.begin(), matches.end(), [](const MatchT& a, const MatchT& b) {
    if (a.path != b.path) return a.path < b.path;
    return a.line_no < b.line_no;
  });
  if (opts.max_matches > 0 && matches.size() > opts.max_matches) {
    matches.resize(opts.max_matches);
  }

  splm::json::Value root = splm::json::Value::object();
  root.set("pattern", pattern);
  root.set("total_matches", lines_matched);
  root.set("total_files", sorted_files.size());
  root.set("returned_matches", matches.size());
  root.set("truncated", matches.size() < lines_matched);
  root.set("elapsed_ms", elapsed_ms);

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

int run_micro_bench(const v2::GrepV2Options& base_opts,
                    const std::vector<std::string>& patterns,
                    int iters,
                    bool check_all_algos) {
  v2::GrepV2Session session(base_opts.index_path, base_opts);
  std::vector<std::string> chunks;

  for (const auto& pat : patterns) {
    session.search_formatted(pat, base_opts, chunks);
  }

  const int n_iters = std::max(1, iters);
  double sum_aot_us = 0.0;
  double sum_oracle_us = 0.0;
  std::printf("{\"index\":\"%s\",\"model\":\"%s\",\"params\":%llu,\"planner_load_us\":%.2f,\"iters\":%d,\"patterns\":[\n",
              base_opts.index_path.c_str(),
              session.planner_model_kind().c_str(),
              static_cast<unsigned long long>(session.planner_param_count()),
              session.planner_load_ms() * 1000.0,
              n_iters);

  for (size_t pi = 0; pi < patterns.size(); ++pi) {
    const std::string& pat = patterns[pi];
    std::vector<double> samples_us;
    samples_us.reserve(static_cast<size_t>(n_iters));
    double plan_sum_us = 0.0;
    double idx_sum_us = 0.0;
    double srch_sum_us = 0.0;
    v2::GrepV2Stats last{};
    for (int it = 0; it < n_iters; ++it) {
      const auto t0 = Clock::now();
      last = session.search_formatted(pat, base_opts, chunks);
      const double us = std::chrono::duration<double, std::micro>(Clock::now() - t0).count();
      samples_us.push_back(us);
      plan_sum_us += last.plan_ms * 1000.0;
      idx_sum_us += last.index_ms * 1000.0;
      srch_sum_us += last.search_ms * 1000.0;
    }
    std::sort(samples_us.begin(), samples_us.end());
    const double p50 = samples_us[samples_us.size() / 2];
    const double p95 = samples_us[(samples_us.size() * 95) / 100];
    const double mean_plan = plan_sum_us / n_iters;
    const double mean_idx = idx_sum_us / n_iters;
    const double mean_srch = srch_sum_us / n_iters;
    sum_aot_us += p50;

    double oracle_us = p50;
    int best_s = static_cast<int>(last.plan.scan);
    int best_i = static_cast<int>(last.plan.index);
    int best_t = static_cast<int>(last.plan.threads);
    bool all_exact = true;

    if (check_all_algos) {
      const auto telem = session.probe_telemetry(pat, base_opts);
      const int max_ix = (telem.mode == v2::SearchMode::IdxSnapshotLine && telem.line_accel_avail) ? 4 : 3;
      const int sweep_iters = std::clamp(n_iters / 4, 5, 30);
      oracle_us = std::numeric_limits<double>::infinity();
      for (int s = 0; s < 3; ++s) {
        for (int ix = 0; ix < max_ix; ++ix) {
          for (int t = 0; t < 4; ++t) {
            v2::GrepV2Options fopts = base_opts;
            fopts.forced_scan = s;
            fopts.forced_index = ix;
            fopts.forced_threads = t;
            std::vector<double> ts;
            ts.reserve(static_cast<size_t>(sweep_iters));
            for (int r = 0; r < sweep_iters; ++r) {
              const auto t0 = Clock::now();
              auto st = session.search_formatted(pat, fopts, chunks);
              ts.push_back(std::chrono::duration<double, std::micro>(Clock::now() - t0).count());
              if (st.lines_matched != last.lines_matched) all_exact = false;
            }
            std::sort(ts.begin(), ts.end());
            const double med = ts[ts.size() / 2];
            if (med < oracle_us) {
              oracle_us = med;
              best_s = s;
              best_i = ix;
              best_t = t;
            }
          }
        }
      }
      sum_oracle_us += oracle_us;
    }

    std::printf(
        "  {\"pattern\":\"%s\",\"matches\":%zu,\"p50_us\":%.2f,\"p95_us\":%.2f,"
        "\"plan_us\":%.2f,\"index_us\":%.2f,\"search_us\":%.2f,"
        "\"chosen\":\"%s/%s/%s\"",
        pat.c_str(), last.lines_matched, p50, p95, mean_plan, mean_idx, mean_srch,
        v2::scan_schedule_name(last.plan.scan),
        v2::index_schedule_name(last.plan.index),
        v2::thread_schedule_name(last.plan.threads));
    if (check_all_algos) {
      std::printf(
          ",\"oracle_us\":%.2f,\"oracle_algo\":\"%s/%s/%s\",\"pct_of_oracle\":%.1f,\"all_algos_exact\":%s",
          oracle_us,
          v2::scan_schedule_name(static_cast<v2::ScanSchedule>(best_s)),
          v2::index_schedule_name(static_cast<v2::IndexSchedule>(best_i)),
          v2::thread_schedule_name(static_cast<v2::ThreadSchedule>(best_t)),
          oracle_us > 0.0 ? std::min(100.0, 100.0 * oracle_us / p50) : 100.0,
          all_exact ? "true" : "false");
    }
    std::printf("}%s\n", (pi + 1 < patterns.size()) ? "," : "");
  }

  std::printf("],\"mean_p50_us\":%.2f", patterns.empty() ? 0.0 : sum_aot_us / patterns.size());
  if (check_all_algos && sum_aot_us > 0.0) {
    std::printf(",\"mean_oracle_us\":%.2f,\"agg_pct_of_oracle\":%.2f",
                patterns.empty() ? 0.0 : sum_oracle_us / patterns.size(),
                100.0 * sum_oracle_us / sum_aot_us);
  }
  std::printf("}\n");
  return 0;
}

int run_session(const v2::GrepV2Options& opts, bool result_cache, bool session_stats) {
  v2::GrepV2Session session(opts.index_path, opts);
  std::ios::sync_with_stdio(false);
  std::cin.tie(nullptr);
  std::string pattern;
  std::vector<std::string> chunks;
  std::vector<struct iovec> iovs;
  iovs.reserve(16);

  struct Entry {
    std::string key, data;
  };
  std::deque<Entry> recent;
  size_t used = 0;
  constexpr size_t budget = 16 * 1024 * 1024;

  double total_plan_ms = 0.0;
  double total_index_ms = 0.0;
  double total_search_ms = 0.0;
  size_t total_queries = 0;
  size_t scan_hist[4] = {0, 0, 0, 0};
  size_t idx_hist[4] = {0, 0, 0, 0};
  size_t thr_hist[4] = {0, 0, 0, 0};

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
    ++total_queries;
    auto hit = std::find_if(recent.begin(), recent.end(),
                            [&](const Entry& e) { return e.key == pattern; });
    if (hit != recent.end()) {
      send_one(hit->data);
      continue;
    }
    auto st = session.search_formatted(pattern, opts, chunks);
    total_plan_ms += st.plan_ms;
    total_index_ms += st.index_ms;
    total_search_ms += st.search_ms;
    ++scan_hist[static_cast<int>(st.plan.scan)];
    ++idx_hist[static_cast<int>(st.plan.index)];
    ++thr_hist[static_cast<int>(st.plan.threads)];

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
    if (result_cache && bytes <= budget) {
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

  if (session_stats) {
    std::fprintf(
        stderr,
        "{\"model_kind\":\"%s\",\"device\":\"%s\",\"param_count\":%llu,"
        "\"planner_load_ms\":%.4f,\"queries\":%zu,\"total_plan_ms\":%.4f,"
        "\"total_index_ms\":%.4f,\"total_search_ms\":%.4f,"
        "\"scan_hist\":[%zu,%zu,%zu,%zu],\"index_hist\":[%zu,%zu,%zu,%zu],"
        "\"thread_hist\":[%zu,%zu,%zu,%zu]}\n",
        session.planner_model_kind().c_str(),
        session.planner_device().c_str(),
        static_cast<unsigned long long>(session.planner_param_count()),
        session.planner_load_ms(),
        total_queries,
        total_plan_ms,
        total_index_ms,
        total_search_ms,
        scan_hist[0], scan_hist[1], scan_hist[2], scan_hist[3],
        idx_hist[0], idx_hist[1], idx_hist[2], idx_hist[3],
        thr_hist[0], thr_hist[1], thr_hist[2], thr_hist[3]);
  }
  return std::cin.eof() ? 0 : 2;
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
  if (cmd1 == "mcp") {
    return exec_sibling(argv[0], "sup-mcp", argc, argv);
  }
  if (cmd1 == "telemetry") {
    return splm::telemetry::run_cli_command(argc, argv, SUP_VERSION);
  }

  // Trigger opt-in telemetry at most once per 24h after normal CLI execution completes
  // (never during --help, --version, telemetry, or exec_sibling subcommands).
  struct TelemetryExitGuard {
    bool active = false;
    ~TelemetryExitGuard() {
      if (active) {
        std::fflush(stdout);
        splm::telemetry::maybe_ping(SUP_VERSION, "cli");
      }
    }
  } telemetry_guard;

  if (cmd1 == "index") {
    v2::GrepV2Options opts;
    opts.use_aot_policy = true;
    opts.snapshot = true;  // SPLMIDX2 --snapshot by default
    std::vector<std::string> pos;
    for (int i = 2; i < argc; ++i) {
      std::string a = argv[i];
      if (a == "--") {
        while (++i < argc) pos.emplace_back(argv[i]);
        break;
      }
      if (a == "--snapshot") opts.snapshot = true;
      else if (a == "--no-snapshot") opts.snapshot = false;
      else if (a == "--compress") opts.compress_snapshot = true;
      else if (a == "--line-index") opts.line_index = true;
      else if (a == "--no-ignore") { opts.skip_hidden = false; opts.no_ignore = true; }
      else if (a == "-g" || a == "--glob") opts.globs.push_back(require_arg(i, argc, argv, a.c_str()));
      else if (a.rfind("--glob=", 0) == 0) opts.globs.push_back(a.substr(7));
      else if (a.size() > 2 && a[0] == '-' && a[1] == 'g') opts.globs.push_back(a.substr(2));
      else if (a == "-j") opts.threads = std::min(256, parse_nonneg_int(require_arg(i, argc, argv, "-j"), "-j"));
      else if (a.size() > 2 && a[0] == '-' && a[1] == 'j') opts.threads = std::min(256, parse_nonneg_int(a.substr(2), "-j"));
      else if (a == "-h" || a == "--help") { usage(argv[0]); return 0; }
      else if (a.size() > 1 && a[0] == '-') throw std::invalid_argument("Unknown option for index: " + a);
      else pos.push_back(a);
    }
    if (pos.size() < 2) {
      usage(argv[0]);
      return 1;
    }
    auto st = v2::build_trigram_index_v2(pos[0], pos[1], opts);
    telemetry_guard.active = true;
    std::printf("Indexed %zu files (%.1f MB) -> %s (%.1f MB, %zu unique trigrams, %zu postings) in %.1f ms\n",
                st.files_indexed, static_cast<double>(st.bytes_indexed) / (1024.0 * 1024.0),
                pos[1].c_str(), static_cast<double>(st.index_bytes) / (1024.0 * 1024.0),
                st.unique_trigrams, st.total_postings, st.elapsed_ms);
    return 0;
  }

  v2::GrepV2Options opts;
  opts.use_aot_policy = true;
  opts.model_kind = "aot";
  bool stats_only = false;
  bool explain = false;
  bool batch = false;
  bool session = false;
  bool session_stats = false;
  bool cache = false;
  enum class IndexMode { Live, Git, Auto };
  IndexMode mode = SUP_AUTO_INDEX ? IndexMode::Git : IndexMode::Live;
  bool list_files = false;
  bool micro_bench = false;
  bool check_all_algos = false;
  bool per_file = false;
  bool json_mode = false;
  bool fixed_strings = false;
  bool smart_case = false;
  bool max_matches_set = false;
  bool max_line_chars_set = false;
  int micro_iters = 200;
  std::vector<std::string> pos;

  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    if (a == "--") {
      while (++i < argc) pos.emplace_back(argv[i]);
      break;
    }
    if (a.size() >= 2 && a[0] == '-' && a[1] == '-') {
      if (a == "--auto-index") mode = IndexMode::Auto;
      else if (a == "--live") mode = IndexMode::Live;
      else if (a == "--session") session = true;
      else if (a == "--cache") cache = true;
      else if (a == "--session-stats") session_stats = true;
      else if (a == "--batch-count") batch = true;
      else if (a == "--files") list_files = true;
      else if (a == "--micro-bench") micro_bench = true;
      else if (a == "--check-all-algos") check_all_algos = true;
      else if (a == "--iters") micro_iters = parse_nonneg_int(require_arg(i, argc, argv, "--iters"), "--iters");
      else if (a == "--per-file") per_file = true;
      else if (a == "--json") json_mode = true;
      else if (a == "--fixed-strings") { fixed_strings = true; opts.regex = false; opts.pcre = false; }
      else if (a == "--regex") { fixed_strings = false; opts.regex = true; }
      else if (a == "--pcre2") { fixed_strings = false; opts.regex = true; opts.pcre = true; }
      else if (a == "--ignore-case") opts.case_insensitive = true;
      else if (a == "--smart-case") smart_case = true;
      else if (a == "--word-regexp") opts.word_regexp = true;
      else if (a == "--count") opts.count_only = true;
      else if (a == "--files-with-matches") opts.files_only = true;
      else if (a == "--line-number") { /* no-op: sup always emits line numbers */ }
      else if (a == "--hidden") { opts.skip_hidden = false; }
      else if (a == "--no-ignore") { opts.skip_hidden = false; opts.no_ignore = true; }
      else if (a == "--type") {
        const std::string tn = require_arg(i, argc, argv, "--type");
        if (!fast::expand_type_to_globs(tn, opts.type_globs))
          throw std::invalid_argument("Unknown file type: " + tn);
      } else if (a.rfind("--type=", 0) == 0) {
        const std::string tn = a.substr(7);
        if (!fast::expand_type_to_globs(tn, opts.type_globs))
          throw std::invalid_argument("Unknown file type: " + tn);
      }
      else if (a == "--stats") stats_only = true;
      else if (a == "--explain") explain = true;
      else if (a == "--policy-weights") opts.policy_weights_path = require_arg(i, argc, argv, "--policy-weights");
      else if (a == "--force-scan") opts.forced_scan = parse_nonneg_int(require_arg(i, argc, argv, "--force-scan"), "--force-scan");
      else if (a == "--force-index") opts.forced_index = parse_nonneg_int(require_arg(i, argc, argv, "--force-index"), "--force-index");
      else if (a == "--force-threads") opts.forced_threads = parse_nonneg_int(require_arg(i, argc, argv, "--force-threads"), "--force-threads");
      else if (a == "--glob") opts.globs.push_back(require_arg(i, argc, argv, "--glob"));
      else if (a.rfind("--glob=", 0) == 0) opts.globs.push_back(a.substr(7));
      else if (a == "--strip-root") opts.strip_root = require_arg(i, argc, argv, "--strip-root");
      else if (a.rfind("--strip-root=", 0) == 0) opts.strip_root = a.substr(13);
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
          case 'F': fixed_strings = true; opts.regex = false; opts.pcre = false; break;
          case 'E': fixed_strings = false; opts.regex = true; break;
          case 'P': fixed_strings = false; opts.regex = true; opts.pcre = true; break;
          case 'i': opts.case_insensitive = true; break;
          case 'S': smart_case = true; break;
          case '.': opts.skip_hidden = false; break;
          case 'w': opts.word_regexp = true; break;
          case 'c': opts.count_only = true; break;
          case 'l': opts.files_only = true; break;
          case 'n': /* no-op: sup always emits line numbers */ break;
          case 'V': std::printf("sup %s\n", SUP_VERSION); return 0;
          case 'h': usage(argv[0]); return 0;
          case 'g': opts.globs.push_back(rest_or_next("-g")); k = a.size(); break;
          case 't': {
            const std::string tn = rest_or_next("-t");
            if (!fast::expand_type_to_globs(tn, opts.type_globs))
              throw std::invalid_argument("Unknown file type: " + tn);
            k = a.size();
            break;
          }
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
            opts.threads = std::min(256, parse_nonneg_int(rest_or_next("-j"), "-j"));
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

  telemetry_guard.active = true;

  if (list_files) {
    if (session || batch || cache || micro_bench || opts.count_only || opts.files_only ||
        (!opts.index_path.empty() && !pos.empty())) {
      throw std::invalid_argument("Use --files [-g <glob>] [--no-ignore] [-j N] [path... | -I <index>]");
    }
    if (!opts.index_path.empty()) {
      if (!opts.globs.empty() && opts.strip_root.empty()) {
        opts.strip_root = derive_indexed_strip_root(opts.index_path);
      }
      const size_t count = stats_only
          ? v2::list_files_v2_indexed(opts.index_path, -1, opts)
          : v2::list_files_v2_indexed(opts.index_path, STDOUT_FILENO, opts);
      if (stats_only) std::printf("files=%zu\n", count);
      return count > 0 ? 0 : 1;
    }
    std::vector<std::string> paths = pos.empty() ? std::vector<std::string>{"."} : pos;
    for (const auto& p : paths) {
      if (p.empty()) {
        std::fprintf(stderr,
                     "sup: --files takes directory or file paths, not a search pattern (got empty path \"\").\n"
                     "Use 'sup --files [path...]' to list files, or '-g <glob>' to filter filenames.\n");
        return 2;
      }
      std::error_code ec;
      if (!std::filesystem::exists(p, ec)) {
        if (p.find_first_of("*?|[") != std::string::npos) {
          std::fprintf(stderr,
                       "sup: %s: No such file or directory (note: --files takes paths, not patterns; use -g '%s')\n",
                       p.c_str(), p.c_str());
        } else {
          std::fprintf(stderr, "sup: %s: No such file or directory\n", p.c_str());
        }
        return 2;
      }
    }
    paths = fast::deduplicate_paths(paths);
    const fast::GrepOptions fopts = to_fast_options(opts);
    size_t count = 0;
    for (const auto& p : paths) {
      count += stats_only
          ? fast::list_files_streaming(p, fopts, nullptr)
          : fast::list_files_streaming_to_fd(p, fopts, STDOUT_FILENO);
    }
    if (stats_only) std::printf("files=%zu\n", count);
    return count > 0 ? 0 : 1;
  }

  if (micro_bench) {
    if (opts.index_path.empty() || pos.empty()) {
      throw std::invalid_argument("Use --micro-bench [--check-all-algos] [--iters N] -I <snapshot> <pattern>...");
    }
    return run_micro_bench(opts, pos, micro_iters, check_all_algos);
  }

  if (session) {
    if (opts.index_path.empty() || !pos.empty() || batch || stats_only ||
        (opts.files_only && opts.count_only) || !opts.skip_hidden) {
      throw std::invalid_argument(
          "Use --session [--cache] [--session-stats] [-c|-l] [-E|--regex|-P|--pcre2] [-i] [-j N] -I <snapshot>");
    }
    return run_session(opts, cache, session_stats);
  }
  if (cache) throw std::invalid_argument("--cache requires --session");
  if (pos.empty()) {
    usage(argv[0]);
    return 1;
  }

  const bool use_v2_streaming = explain || !opts.policy_weights_path.empty() ||
                                opts.forced_scan >= 0 || opts.forced_index >= 0 || opts.forced_threads >= 0;

  const auto search_start = Clock::now();
  splm::cli::AutoIndex managed;
  auto select_index = [&](const std::string& root) {
    if (mode == IndexMode::Live || opts.no_ignore || !opts.index_path.empty()) return;
    opts.index_path = managed.acquire(root, !opts.skip_hidden, opts.threads,
                                      mode == IndexMode::Git, explain);
    if (!opts.index_path.empty() && opts.strip_root.empty()) opts.strip_root = root;
    if (opts.index_path.empty() && explain) std::fprintf(stderr, "[sup] auto-index=live\n");
  };

  if (batch) {
    if ((opts.index_path.empty() && pos.size() < 2) || opts.files_only || stats_only) {
      throw std::invalid_argument("--batch-count requires a path or index and one or more patterns");
    }
    if (opts.index_path.empty()) {
      select_index(pos.front());
      if (!opts.index_path.empty()) pos.erase(pos.begin());
    }
    const bool is_idx = !opts.index_path.empty();
    const size_t pat_start = is_idx ? 0u : 1u;
    if (!fixed_strings && !opts.pcre) {
      for (size_t pi = pat_start; pi < pos.size(); ++pi) {
        if (has_regex_metachar(pos[pi])) {
          opts.regex = true;
          break;
        }
      }
    }
    if (!is_idx) {
      std::error_code ec;
      if (!std::filesystem::exists(pos.front(), ec)) {
        std::fprintf(stderr, "sup: %s: No such file or directory\n", pos.front().c_str());
        return 2;
      }
    }
    std::vector<size_t> counts;
    if (is_idx) {
      if (!opts.globs.empty() && opts.strip_root.empty()) {
        opts.strip_root = derive_indexed_strip_root(opts.index_path);
      }
      counts = v2::grep_v2_batch_counts(opts.index_path, pos, opts, true);
    } else if (use_v2_streaming) {
      counts = v2::grep_v2_batch_counts(pos.front(), {pos.begin() + 1, pos.end()}, opts, false);
    } else {
      counts = fast::grep_counts_streaming(pos.front(), {pos.begin() + 1, pos.end()}, to_fast_options(opts));
    }
    bool any = false;
    for (size_t count : counts) {
      std::printf("%zu\n", count);
      any |= (count != 0);
    }
    return any ? 0 : 1;
  }

  if (!opts.index_path.empty() && pos.size() > 1) {
    throw std::invalid_argument(
        "Extra path arguments are not supported with -I <index>; use -g/--glob to filter indexed paths");
  }
  if (!opts.index_path.empty() && !opts.globs.empty() && opts.strip_root.empty()) {
    opts.strip_root = derive_indexed_strip_root(opts.index_path);
  }

  const std::string pattern = pos[0];
  if (smart_case && !opts.case_insensitive) {
    if (!fast::detail::pattern_has_uppercase(pattern, fixed_strings)) {
      opts.case_insensitive = true;
    }
  }
  if (pattern.empty()) {
    std::fprintf(stderr,
                 "sup: empty search pattern (use -E '.*' to match all lines, or 'sup --files' to list files)\n");
    return 2;
  }
  // Ergonomics: regex-by-default like ripgrep, while keeping pure-literal patterns
  // on the zero-overhead NEON/AVX2 SIMD literal path unless -E/-P is explicitly forced.
  bool auto_regex = false;
  if (!fixed_strings && !opts.pcre) {
    if (pattern.find('\n') != std::string::npos) {
      // Keep regex enabled so single-line validation reports exit 2 consistently with sup-mcp.
      opts.regex = true;
    } else if (has_regex_metachar(pattern)) {
      if (!opts.regex) auto_regex = true;
      opts.regex = true;
    } else if (opts.regex) {
      // Pattern has no regex metacharacters; literal SIMD produces identical results faster.
      opts.regex = false;
    }
  }
  if (auto_regex) {
    // Validate regex upfront so malformed literal-intended patterns (like "foo(") give a clear -F hint.
    try {
      splm::fast::detail::Regex rx_check(pattern, opts.case_insensitive, false);
      (void)rx_check;
    } catch (const std::exception& e) {
      std::fprintf(stderr, "sup: %s (tip: pass -F / --fixed-strings for literal search)\n", e.what());
      return 2;
    }
  }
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
    paths = fast::deduplicate_paths(paths);
    if (paths.size() == 1) select_index(paths.front());
  }

  if (json_mode) {
    if (!max_matches_set) opts.max_matches = 50;
    if (!max_line_chars_set) opts.max_line_chars = 300;
    opts.collect_file_counts = true;
    opts.count_only = false;
    opts.files_only = false;

    v2::GrepV2Options scan_opts = opts;
    scan_opts.max_matches = 0;
    if (opts.max_matches > 0) {
      scan_opts.max_retained_matches = opts.max_matches;
      scan_opts.max_emitted_per_file = (opts.max_emitted_per_file > 0)
          ? std::min(opts.max_emitted_per_file, opts.max_matches)
          : opts.max_matches;
    }

    const auto t0 = search_start;
    if (!opts.index_path.empty() || use_v2_streaming) {
      v2::GrepV2Stats total{};
      std::vector<v2::GrepMatch> matches;
      if (!opts.index_path.empty()) {
        total = v2::grep_v2_indexed(opts.index_path, pattern, scan_opts, nullptr, &matches);
      } else {
        for (const auto& p : paths) {
          auto st = v2::grep_v2_streaming(p, pattern, scan_opts, nullptr, &matches);
          total.files_scanned += st.files_scanned;
          total.files_matched += st.files_matched;
          total.lines_matched += st.lines_matched;
          total.bytes_scanned += st.bytes_scanned;
          total.plan = st.plan;
          total.plan_ms += st.plan_ms;
          total.index_ms += st.index_ms;
          total.search_ms += st.search_ms;
          total.file_counts.insert(total.file_counts.end(),
                                   std::make_move_iterator(st.file_counts.begin()),
                                   std::make_move_iterator(st.file_counts.end()));
        }
      }
      total.elapsed_ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
      if (explain) {
        std::fprintf(stderr,
                     "[sup] scan=%s index=%s threads=%s plan=%.4fms index=%.3fms search=%.3fms total=%.3fms\n",
                     v2::scan_schedule_name(total.plan.scan),
                     v2::index_schedule_name(total.plan.index),
                     v2::thread_schedule_name(total.plan.threads),
                     total.plan_ms, total.index_ms, total.search_ms, total.elapsed_ms);
      }
      auto sorted_files = merge_and_sort_file_counts(total.file_counts);
      print_json_output(pattern, total.lines_matched, total.elapsed_ms, sorted_files, matches, opts);
      return total.lines_matched > 0 ? 0 : 1;
    } else {
      const fast::GrepOptions fscan_opts = to_fast_options(scan_opts);
      fast::GrepStats total{};
      std::vector<fast::GrepMatch> matches;
      for (const auto& p : paths) {
        auto st = fast::grep_directory_streaming(p, pattern, fscan_opts, &matches);
        total.files_scanned += st.files_scanned;
        total.files_matched += st.files_matched;
        total.lines_matched += st.lines_matched;
        total.bytes_scanned += st.bytes_scanned;
        total.file_counts.insert(total.file_counts.end(),
                                 std::make_move_iterator(st.file_counts.begin()),
                                 std::make_move_iterator(st.file_counts.end()));
      }
      total.elapsed_ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
      auto sorted_files = merge_and_sort_file_counts(total.file_counts);
      print_json_output(pattern, total.lines_matched, total.elapsed_ms, sorted_files, matches, opts);
      return total.lines_matched > 0 ? 0 : 1;
    }
  }

  if (per_file && opts.count_only) {
    opts.collect_file_counts = true;
  }

  const bool stream_output = (!opts.count_only && !stats_only);
  const auto t0 = search_start;

  if (!opts.index_path.empty() || use_v2_streaming) {
    v2::GrepV2Stats st{};
    if (!opts.index_path.empty()) {
      st = stream_output
          ? v2::grep_v2_indexed_to_fd(opts.index_path, pattern, opts, STDOUT_FILENO)
          : v2::grep_v2_indexed(opts.index_path, pattern, opts);
    } else {
      size_t remaining_matches = opts.max_matches;
      for (const auto& p : paths) {
        if (stream_output && opts.max_matches > 0 && remaining_matches == 0) break;
        v2::GrepV2Options sub_opts = opts;
        if (stream_output && opts.max_matches > 0) sub_opts.max_matches = remaining_matches;
        v2::GrepV2Stats cur = stream_output
            ? v2::grep_v2_streaming_to_fd(p, pattern, sub_opts, STDOUT_FILENO)
            : v2::grep_v2_streaming(p, pattern, sub_opts);
        st.files_scanned += cur.files_scanned;
        st.files_matched += cur.files_matched;
        st.lines_matched += cur.lines_matched;
        st.bytes_scanned += cur.bytes_scanned;
        st.plan = cur.plan;
        st.plan_ms += cur.plan_ms;
        st.index_ms += cur.index_ms;
        st.search_ms += cur.search_ms;
        if (opts.collect_file_counts && !cur.file_counts.empty()) {
          st.file_counts.insert(st.file_counts.end(),
                                std::make_move_iterator(cur.file_counts.begin()),
                                std::make_move_iterator(cur.file_counts.end()));
        }
        if (stream_output && opts.max_matches > 0) {
          remaining_matches = (cur.lines_matched >= remaining_matches)
              ? 0 : (remaining_matches - cur.lines_matched);
        }
      }
    }

    st.elapsed_ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
    if (explain) {
      std::fprintf(stderr,
                   "[sup] scan=%s index=%s threads=%s plan=%.4fms index=%.3fms search=%.3fms total=%.3fms\n",
                   v2::scan_schedule_name(st.plan.scan),
                   v2::index_schedule_name(st.plan.index),
                   v2::thread_schedule_name(st.plan.threads),
                   st.plan_ms, st.index_ms, st.search_ms, st.elapsed_ms);
    }

    if (stats_only) {
      std::printf("matches=%zu files_matched=%zu files_scanned=%zu bytes=%.1fMB plan=%.4fms idx=%.3fms search=%.3fms elapsed=%.3fms\n",
                  st.lines_matched, st.files_matched, st.files_scanned,
                  static_cast<double>(st.bytes_scanned) / (1024.0 * 1024.0),
                  st.plan_ms, st.index_ms, st.search_ms, st.elapsed_ms);
    } else if (opts.count_only) {
      if (per_file) {
        auto sorted_files = merge_and_sort_file_counts(st.file_counts);
        for (const auto& kv : sorted_files) {
          std::printf("%s:%zu\n", kv.first.c_str(), kv.second);
        }
      } else {
        std::printf("%zu\n", st.lines_matched);
      }
    }
    return st.lines_matched > 0 ? 0 : 1;
  }

  // Unindexed streaming search via fast_grep NEON/AVX2 engine
  const fast::GrepOptions fopts = to_fast_options(opts);
  fast::GrepStats total{};
  size_t remaining_matches = fopts.max_matches;
  for (const auto& p : paths) {
    if (stream_output && fopts.max_matches > 0 && remaining_matches == 0) break;
    fast::GrepOptions sub_opts = fopts;
    if (stream_output && fopts.max_matches > 0) sub_opts.max_matches = remaining_matches;
    fast::GrepStats st = stream_output
        ? fast::grep_directory_streaming_to_fd(p, pattern, sub_opts, STDOUT_FILENO)
        : fast::grep_directory_streaming(p, pattern, sub_opts, nullptr);
    total.files_scanned += st.files_scanned;
    total.files_matched += st.files_matched;
    total.lines_matched += st.lines_matched;
    total.bytes_scanned += st.bytes_scanned;
    if (fopts.collect_file_counts && !st.file_counts.empty()) {
      total.file_counts.insert(total.file_counts.end(),
                               std::make_move_iterator(st.file_counts.begin()),
                               std::make_move_iterator(st.file_counts.end()));
    }
    if (stream_output && fopts.max_matches > 0) {
      remaining_matches = (st.lines_matched >= remaining_matches)
          ? 0 : (remaining_matches - st.lines_matched);
    }
  }
  total.elapsed_ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();

  if (stats_only) {
    std::printf("matches=%zu files_matched=%zu files_scanned=%zu bytes=%.1fMB elapsed=%.2fms\n",
                total.lines_matched, total.files_matched, total.files_scanned,
                static_cast<double>(total.bytes_scanned) / (1024.0 * 1024.0), total.elapsed_ms);
    return total.lines_matched > 0 ? 0 : 1;
  }

  if (fopts.count_only) {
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
