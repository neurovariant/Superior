// sup-aot (Superior): Zero-MLX AOT-Compiled Neural Code Search (SPLM V2).
//   - Embedded 28->48->48->64 residual SiLU neural schedule policy in pure C++23 NEON/AVX2 (~0.4 us)
//   - Zero third-party runtime dependencies, zero heap allocs on planner hot path
//   - Full parity with sup CLI + O(1) lazy SPLMIDX2 open + parallel pread() low-RSS sharding

#include "splm/grep_v2.hpp"
#include "splm/fast/mini_json.hpp"
#include "splm/fast/path_filter.hpp"

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstdlib>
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

#ifndef SUP_VERSION
#define SUP_VERSION "dev"
#endif

using namespace splm::grep_v2;

namespace {

using Clock = std::chrono::steady_clock;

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
                       const GrepV2Stats& total,
                       const std::vector<std::pair<std::string, size_t>>& sorted_files,
                       std::vector<GrepMatch>& matches,
                       const GrepV2Options& opts) {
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

void usage(const char* argv0) {
  std::fprintf(
      stderr,
      "sup-aot (Superior) - Zero-MLX AOT Neural-Planned Adaptive Code Search\n"
      "Usage:\n"
      "  %s [flags] [-I <idx>] [--policy-weights <p>] [--stats] [--explain] <pattern> [path...]\n"
      "  %s --files [-g <glob>] [--no-ignore] [-j N] [--stats] [path... | -I <index>]\n"
      "  %s index [--snapshot] [--compress] [--line-index] [-g <glob>] [--no-ignore] [-j N] <dir> <output.idx>\n"
      "  %s --session [--cache] [--session-stats] [-c|-l] [-E|--regex|-P|--pcre2] [-i] [-j N] [--policy-weights <p>] -I <snapshot>\n"
      "  %s --micro-bench [--check-all-algos] [--iters N] [-c|-l] [-E|-P] [-i] [--policy-weights <p>] -I <snapshot> <pattern>...\n"
      "  %s --batch-count [-E|--regex|-P|--pcre2] [-i] [-j N] [--policy-weights <p>] (<path> | -I <index>) <pattern>...\n"
      "  %s -V, --version\n"
      "  %s -h, --help\n"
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
      "  -I <index>                Search an SPLMIDX2 index/snapshot\n"
      "  --policy-weights <path>   Override embedded AOT neural policy weights (.splmpol)\n"
      "  --stats                   Print summary statistics only\n"
      "  --explain                 Print chosen AOT neural schedule to stderr\n",
      argv0, argv0, argv0, argv0, argv0, argv0, argv0, argv0);
}

int run_micro_bench(const GrepV2Options& base_opts,
                    const std::vector<std::string>& patterns,
                    int iters,
                    bool check_all_algos) {
  GrepV2Session session(base_opts.index_path, base_opts);
  std::vector<std::string> chunks;

  // Warmup hybrid-spin pool & page cache once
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
    GrepV2Stats last{};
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
      const int max_ix = (telem.mode == SearchMode::IdxSnapshotLine && telem.line_accel_avail) ? 4 : 3;
      const int sweep_iters = std::clamp(n_iters / 4, 5, 30);
      oracle_us = std::numeric_limits<double>::infinity();
      for (int s = 0; s < 3; ++s) {
        for (int ix = 0; ix < max_ix; ++ix) {
          for (int t = 0; t < 4; ++t) {
            GrepV2Options fopts = base_opts;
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
        scan_schedule_name(last.plan.scan),
        index_schedule_name(last.plan.index),
        thread_schedule_name(last.plan.threads));
    if (check_all_algos) {
      std::printf(
          ",\"oracle_us\":%.2f,\"oracle_algo\":\"%s/%s/%s\",\"pct_of_oracle\":%.1f,\"all_algos_exact\":%s",
          oracle_us,
          scan_schedule_name(static_cast<ScanSchedule>(best_s)),
          index_schedule_name(static_cast<IndexSchedule>(best_i)),
          thread_schedule_name(static_cast<ThreadSchedule>(best_t)),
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

int run_session(const GrepV2Options& opts, bool result_cache, bool session_stats) {
  GrepV2Session session(opts.index_path, opts);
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

  if (std::string(argv[1]) == "index") {
    GrepV2Options opts;
    opts.use_aot_policy = true;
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
    auto st = build_trigram_index_v2(pos[0], pos[1], opts);
    std::printf("Indexed %zu files (%.1f MB) -> %s (%.1f MB, %zu unique trigrams, %zu postings) in %.1f ms\n",
                st.files_indexed, static_cast<double>(st.bytes_indexed) / (1024.0 * 1024.0),
                pos[1].c_str(), static_cast<double>(st.index_bytes) / (1024.0 * 1024.0),
                st.unique_trigrams, st.total_postings, st.elapsed_ms);
    return 0;
  }

  GrepV2Options opts;
  opts.use_aot_policy = true;
  opts.model_kind = "aot";
  bool stats_only = false;
  bool explain = false;
  bool session = false;
  bool session_stats = false;
  bool result_cache = false;
  bool batch = false;
  bool list_files = false;
  bool micro_bench = false;
  bool check_all_algos = false;
  bool per_file = false;
  bool json_mode = false;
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
      if (a == "--session") session = true;
      else if (a == "--cache") result_cache = true;
      else if (a == "--session-stats") session_stats = true;
      else if (a == "--batch-count") batch = true;
      else if (a == "--files") list_files = true;
      else if (a == "--micro-bench") micro_bench = true;
      else if (a == "--check-all-algos") check_all_algos = true;
      else if (a == "--iters") micro_iters = parse_nonneg_int(require_arg(i, argc, argv, "--iters"), "--iters");
      else if (a == "--stats") stats_only = true;
      else if (a == "--explain") explain = true;
      else if (a == "--per-file") per_file = true;
      else if (a == "--json") json_mode = true;
      else if (a == "--regex") opts.regex = true;
      else if (a == "--pcre2") { opts.regex = true; opts.pcre = true; }
      else if (a == "--ignore-case") opts.case_insensitive = true;
      else if (a == "--word-regexp") opts.word_regexp = true;
      else if (a == "--count") opts.count_only = true;
      else if (a == "--files-with-matches") opts.files_only = true;
      else if (a == "--line-number") { /* no-op: sup-aot always emits line numbers */ }
      else if (a == "--no-ignore") { opts.skip_hidden = false; opts.no_ignore = true; }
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
      } else if (a == "--policy-weights") {
        opts.policy_weights_path = require_arg(i, argc, argv, "--policy-weights");
      } else if (a == "--force-scan") {
        opts.forced_scan = parse_nonneg_int(require_arg(i, argc, argv, "--force-scan"), "--force-scan");
      } else if (a == "--force-index") {
        opts.forced_index = parse_nonneg_int(require_arg(i, argc, argv, "--force-index"), "--force-index");
      } else if (a == "--force-threads") {
        opts.forced_threads = parse_nonneg_int(require_arg(i, argc, argv, "--force-threads"), "--force-threads");
      } else if (a == "--version") {
        std::printf("sup-aot %s\n", SUP_VERSION);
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
          case 'n': /* no-op: sup-aot always emits line numbers */ break;
          case 'V': std::printf("sup-aot %s\n", SUP_VERSION); return 0;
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
    if (session || batch || result_cache || opts.count_only || opts.files_only ||
        (!opts.index_path.empty() && !pos.empty())) {
      throw std::invalid_argument("Use --files [-g <glob>] [--no-ignore] [-j N] [path... | -I <index>]");
    }
    if (!opts.index_path.empty()) {
      const size_t count = stats_only
          ? list_files_v2_indexed(opts.index_path, -1, opts)
          : list_files_v2_indexed(opts.index_path, STDOUT_FILENO, opts);
      if (stats_only) std::printf("files=%zu\n", count);
      return count > 0 ? 0 : 1;
    }
    std::vector<std::string> paths = pos.empty() ? std::vector<std::string>{"."} : pos;
    for (const auto& p : paths) {
      std::error_code ec;
      if (!std::filesystem::exists(p, ec)) {
        std::fprintf(stderr, "sup-aot: %s: No such file or directory\n", p.c_str());
        return 2;
      }
    }
    paths = splm::fast::deduplicate_paths(paths);
    size_t count = 0;
    for (const auto& p : paths) {
      count += stats_only
          ? list_files_v2_streaming(p, opts, -1)
          : list_files_v2_streaming(p, opts, STDOUT_FILENO);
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
          "Use --session [--cache] [--session-stats] [-c|-l] [-E|-P] [-i] [-j N] -I <snapshot>");
    }
    return run_session(opts, result_cache, session_stats);
  }
  if (result_cache) throw std::invalid_argument("--cache requires --session");

  if (pos.empty()) {
    usage(argv[0]);
    return 1;
  }

  if (batch) {
    if ((opts.index_path.empty() && pos.size() < 2) || opts.files_only || stats_only) {
      throw std::invalid_argument("--batch-count requires a path or index and one or more patterns");
    }
    const bool is_idx = !opts.index_path.empty();
    if (!is_idx) {
      std::error_code ec;
      if (!std::filesystem::exists(pos.front(), ec)) {
        std::fprintf(stderr, "sup-aot: %s: No such file or directory\n", pos.front().c_str());
        return 2;
      }
    }
    const std::string target = is_idx ? opts.index_path : pos.front();
    std::vector<std::string> pats = is_idx ? pos : std::vector<std::string>(pos.begin() + 1, pos.end());
    auto counts = grep_v2_batch_counts(target, pats, opts, is_idx);
    bool any = false;
    for (size_t count : counts) {
      std::printf("%zu\n", count);
      any |= (count != 0);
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
        std::fprintf(stderr, "sup-aot: %s: No such file or directory\n", p.c_str());
        return 2;
      }
    }
    paths = splm::fast::deduplicate_paths(paths);
  }

  if (json_mode) {
    if (!max_matches_set) opts.max_matches = 50;
    if (!max_line_chars_set) opts.max_line_chars = 300;
    opts.collect_file_counts = true;
    opts.count_only = false;
    opts.files_only = false;

    // Collect per-file capped matches without racing global cap, then sort deterministically
    // by (path, line) BEFORE applying max_matches truncation.
    GrepV2Options scan_opts = opts;
    scan_opts.max_matches = 0;
    if (opts.max_matches > 0) {
      scan_opts.max_emitted_per_file = (opts.max_emitted_per_file > 0)
          ? std::min(opts.max_emitted_per_file, opts.max_matches)
          : opts.max_matches;
    }

    const auto t0 = Clock::now();
    GrepV2Stats total{};
    std::vector<GrepMatch> matches;
    if (!opts.index_path.empty()) {
      total = grep_v2_indexed(opts.index_path, pattern, scan_opts, nullptr, &matches);
    } else {
      for (const auto& p : paths) {
        auto st = grep_v2_streaming(p, pattern, scan_opts, nullptr, &matches);
        total.files_scanned += st.files_scanned;
        total.files_matched += st.files_matched;
        total.lines_matched += st.lines_matched;
        total.bytes_scanned += st.bytes_scanned;
        total.plan = st.plan;
        total.plan_ms += st.plan_ms;
        total.search_ms += st.search_ms;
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
  GrepV2Stats st{};

  if (!opts.index_path.empty()) {
    st = stream_output
        ? grep_v2_indexed_to_fd(opts.index_path, pattern, opts, STDOUT_FILENO)
        : grep_v2_indexed(opts.index_path, pattern, opts);
  } else {
    size_t remaining_matches = opts.max_matches;
    for (const auto& p : paths) {
      if (stream_output && opts.max_matches > 0 && remaining_matches == 0) break;
      GrepV2Options sub_opts = opts;
      if (stream_output && opts.max_matches > 0) sub_opts.max_matches = remaining_matches;
      GrepV2Stats cur = stream_output
          ? grep_v2_streaming_to_fd(p, pattern, sub_opts, STDOUT_FILENO)
          : grep_v2_streaming(p, pattern, sub_opts);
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
    st.elapsed_ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
  }

  if (explain) {
    std::fprintf(stderr,
                 "[sup-aot] scan=%s index=%s threads=%s plan=%.4fms index=%.3fms search=%.3fms total=%.3fms\n",
                 scan_schedule_name(st.plan.scan),
                 index_schedule_name(st.plan.index),
                 thread_schedule_name(st.plan.threads),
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
} catch (const std::exception& e) {
  std::fprintf(stderr, "sup-aot error: %s\n", e.what());
  return 2;
}
