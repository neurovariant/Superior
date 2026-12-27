// splm_grep_v2_aot: Zero-MLX AOT-Compiled Neural Code Search (SPLM V2).
// Synthesized by SPLM (scripts/splm_compile_policy.py + scripts/splm_synth.py):
//   - Embedded 28->48->48->64 residual SiLU neural schedule policy in pure C++23 NEON/AVX2 (~0.4 us)
//   - Zero libmlx.dylib runtime linkage, zero heap allocs on planner hot path, < 300 KB stripped
//   - Full parity with splm_grep Gold + O(1) lazy SPLMIDX2 open + parallel pread() low-RSS sharding

#include "splm/grep_v2.hpp"

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>
#include <sys/uio.h>
#include <unistd.h>
#include <vector>

#ifndef SUP_VERSION
#define SUP_VERSION "dev"
#endif

using namespace splm::grep_v2;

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

void usage(const char* argv0) {
  std::fprintf(
      stderr,
      "sup-aot (Superior) - Zero-MLX AOT Neural-Planned Adaptive Code Search\n"
      "Usage:\n"
      "  %s [-E|--regex|-P|--pcre2] [-i] [-c] [-l] [--no-ignore] [-j N] [-I <idx>] [--policy-weights <p>] [--stats] [--explain] <pattern> [path]\n"
      "  %s --files [--no-ignore] [-j N] [--stats] [path | -I <index>]\n"
      "  %s index [--snapshot] [--compress] [--line-index] [--no-ignore] [-j N] <dir> <output.idx>\n"
      "  %s --session [--cache] [--session-stats] [-c|-l] [-E|--regex|-P|--pcre2] [-i] [-j N] [--policy-weights <p>] -I <snapshot>\n"
      "  %s --micro-bench [--check-all-algos] [--iters N] [-c|-l] [-E|-P] [-i] [--policy-weights <p>] -I <snapshot> <pattern>...\n"
      "  %s --batch-count [-E|--regex|-P|--pcre2] [-i] [-j N] [--policy-weights <p>] (<path> | -I <index>) <pattern>...\n"
      "  %s -V, --version\n"
      "  %s -h, --help\n",
      argv0, argv0, argv0, argv0, argv0, argv0, argv0, argv0);
}

int run_micro_bench(const GrepV2Options& base_opts,
                    const std::vector<std::string>& patterns,
                    int iters,
                    bool check_all_algos) {
  using Clock = std::chrono::steady_clock;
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
  int micro_iters = 200;
  std::vector<std::string> pos;

  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    if (a == "--") {
      while (++i < argc) pos.emplace_back(argv[i]);
      break;
    }
    else if (a == "--session") session = true;
    else if (a == "--cache") result_cache = true;
    else if (a == "--session-stats") session_stats = true;
    else if (a == "--batch-count") batch = true;
    else if (a == "--files") list_files = true;
    else if (a == "--micro-bench") micro_bench = true;
    else if (a == "--check-all-algos") check_all_algos = true;
    else if (a == "--iters" && i + 1 < argc) micro_iters = std::stoi(argv[++i]);
    else if (a == "--stats") stats_only = true;
    else if (a == "--explain") explain = true;
    else if (a == "-E" || a == "--regex") opts.regex = true;
    else if (a == "-P" || a == "--pcre2") { opts.regex = true; opts.pcre = true; }
    else if (a == "-i") opts.case_insensitive = true;
    else if (a == "-c") opts.count_only = true;
    else if (a == "-l") opts.files_only = true;
    else if (a == "--no-ignore") { opts.skip_hidden = false; opts.no_ignore = true; }
    else if (a == "-j" && i + 1 < argc) opts.threads = std::stoi(argv[++i]);
    else if (a == "-I" && i + 1 < argc) opts.index_path = argv[++i];
    else if (a == "--policy-weights" && i + 1 < argc) opts.policy_weights_path = argv[++i];
    else if (a == "--force-scan" && i + 1 < argc) opts.forced_scan = std::stoi(argv[++i]);
    else if (a == "--force-index" && i + 1 < argc) opts.forced_index = std::stoi(argv[++i]);
    else if (a == "--force-threads" && i + 1 < argc) opts.forced_threads = std::stoi(argv[++i]);
    else if (a == "-V" || a == "--version") { std::printf("sup-aot %s\n", SUP_VERSION); return 0; }
    else if (a == "-h" || a == "--help") { usage(argv[0]); return 0; }
    else pos.push_back(a);
  }

  if (list_files) {
    if (session || batch || result_cache || opts.count_only || opts.files_only ||
        (!opts.index_path.empty() && !pos.empty()) || pos.size() > 1) {
      throw std::invalid_argument("Use --files [--no-ignore] [-j N] [path | -I <index>]");
    }
    const std::string path = pos.empty() ? "." : pos[0];
    size_t count = 0;
    if (stats_only) {
      count = opts.index_path.empty()
          ? list_files_v2_streaming(path, opts, -1)
          : list_files_v2_indexed(opts.index_path, -1);
      std::printf("files=%zu\n", count);
    } else {
      count = opts.index_path.empty()
          ? list_files_v2_streaming(path, opts, STDOUT_FILENO)
          : list_files_v2_indexed(opts.index_path, STDOUT_FILENO);
    }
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
  const std::string path = (pos.size() >= 2) ? pos[1] : ".";
  const bool stream_output = (!opts.count_only && !stats_only);

  GrepV2Stats st{};
  if (stream_output) {
    st = opts.index_path.empty()
        ? grep_v2_streaming_to_fd(path, pattern, opts, STDOUT_FILENO)
        : grep_v2_indexed_to_fd(opts.index_path, pattern, opts, STDOUT_FILENO);
  } else {
    st = opts.index_path.empty()
        ? grep_v2_streaming(path, pattern, opts)
        : grep_v2_indexed(opts.index_path, pattern, opts);
  }

  if (explain) {
    std::fprintf(stderr,
                 "[splm-grep-v2-aot] scan=%s index=%s threads=%s plan=%.4fms index=%.3fms search=%.3fms total=%.3fms\n",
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
    std::printf("%zu\n", st.lines_matched);
  }
  return st.lines_matched > 0 ? 0 : 1;
} catch (const std::exception& e) {
  std::fprintf(stderr, "sup-aot error: %s\n", e.what());
  return 2;
}
