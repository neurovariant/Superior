#include "splm/server/http_server.hpp"

#ifndef CPPHTTPLIB_LISTEN_BACKLOG
#define CPPHTTPLIB_LISTEN_BACKLOG 512
#endif
#include <httplib.h>
#include <nlohmann/json.hpp>
#include <type_traits>

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <fstream>
#include <future>
#include <iomanip>
#include <iostream>
#include <memory>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/resource.h>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#if defined(__APPLE__)
#include <mach/mach.h>
#elif defined(__linux__)
#include <unistd.h>
#endif

namespace splm::server {

uint64_t current_rss_bytes() noexcept {
#if defined(__APPLE__)
  mach_task_basic_info_data_t info{};
  mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
  if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO,
                reinterpret_cast<task_info_t>(&info),
                &count) == KERN_SUCCESS) {
    return static_cast<uint64_t>(info.resident_size);
  }
  struct rusage ru {};
  if (getrusage(RUSAGE_SELF, &ru) == 0 && ru.ru_maxrss > 0) {
    return static_cast<uint64_t>(ru.ru_maxrss);
  }
  return 0u;
#elif defined(__linux__)
  {
    std::ifstream in("/proc/self/statm");
    uint64_t total_pages = 0;
    uint64_t resident_pages = 0;
    if (in >> total_pages >> resident_pages) {
      const long page_size = ::sysconf(_SC_PAGESIZE);
      if (page_size > 0) {
        return resident_pages * static_cast<uint64_t>(page_size);
      }
    }
  }
  struct rusage ru {};
  if (getrusage(RUSAGE_SELF, &ru) == 0 && ru.ru_maxrss > 0) {
    return static_cast<uint64_t>(ru.ru_maxrss) * 1024ULL;
  }
  return 0u;
#else
  struct rusage ru {};
  if (getrusage(RUSAGE_SELF, &ru) == 0 && ru.ru_maxrss > 0) {
    return static_cast<uint64_t>(ru.ru_maxrss) * 1024ULL;
  }
  return 0u;
#endif
}

void parse_listen_address(std::string_view spec,
                          std::string& host_out,
                          int& port_out) {
  if (spec.empty()) {
    throw std::invalid_argument("listen address must not be empty");
  }

  std::string_view host_part;
  std::string_view port_part;

  if (spec.front() == '[') {
    const size_t rb = spec.find(']');
    if (rb == std::string_view::npos || rb + 2u > spec.size() ||
        spec[rb + 1u] != ':') {
      throw std::invalid_argument("invalid bracketed listen address: '" +
                                  std::string(spec) + "'");
    }
    host_part = spec.substr(1u, rb - 1u);
    port_part = spec.substr(rb + 2u);
  } else {
    const size_t colon = spec.rfind(':');
    if (colon == std::string_view::npos) {
      throw std::invalid_argument(
          "listen address must be <host:port> or <:port>: '" +
          std::string(spec) + "'");
    }
    host_part = spec.substr(0u, colon);
    port_part = spec.substr(colon + 1u);
  }

  if (port_part.empty()) {
    throw std::invalid_argument("missing port in listen address: '" +
                                std::string(spec) + "'");
  }

  int port = -1;
  const auto [ptr, ec] =
      std::from_chars(port_part.data(), port_part.data() + port_part.size(),
                      port);
  if (ec != std::errc{} || ptr != port_part.data() + port_part.size() ||
      port < 0 || port > 65535) {
    throw std::invalid_argument("invalid port in listen address: '" +
                                std::string(spec) + "'");
  }

  host_out = host_part.empty() ? "0.0.0.0" : std::string(host_part);
  port_out = port;
}

namespace {

enum class QueryKind : size_t {
  Literal = 0,
  Regex = 1,
  Symbol = 2,
  Whole = 3,
  Other = 4,
  Count = 5,
};

constexpr std::array<const char*, static_cast<size_t>(QueryKind::Count)>
    kQueryKindNames = {"literal", "regex", "symbol", "whole", "other"};

enum class ErrorKind : size_t {
  Http400 = 0,
  Http401 = 1,
  Http409 = 2,
  Http503 = 3,
  Http504 = 4,
  Http507 = 5,
  Http500 = 6,
  Count = 7,
};

constexpr std::array<const char*, static_cast<size_t>(ErrorKind::Count)>
    kErrorKindNames = {"400", "401", "409", "503", "504", "507", "500"};

constexpr std::array<double, 11> kHistogramBoundsSec = {
    0.001, 0.005, 0.01, 0.025, 0.05, 0.1, 0.25, 0.5, 1.0, 5.0, 10.0};

constexpr std::array<const char*, 11> kHistogramBoundLabels = {
    "0.001", "0.005", "0.01", "0.025", "0.05", "0.1",
    "0.25",  "0.5",   "1.0",  "5.0",   "10.0"};

struct QueryHistogram {
  // buckets[0..10] correspond to <= kHistogramBoundsSec[i]; buckets[11] is overflow (> 10.0s).
  std::array<std::atomic<uint64_t>, 12> buckets{};
  std::atomic<uint64_t> sum_ns{0};

  void observe_ns(uint64_t ns) noexcept {
    const double sec = static_cast<double>(ns) * 1e-9;
    size_t idx = kHistogramBoundsSec.size();
    for (size_t i = 0; i < kHistogramBoundsSec.size(); ++i) {
      if (sec <= kHistogramBoundsSec[i]) {
        idx = i;
        break;
      }
    }
    buckets[idx].fetch_add(1u, std::memory_order_relaxed);
    sum_ns.fetch_add(ns, std::memory_order_relaxed);
  }
};

struct ServerMetrics {
  std::array<QueryHistogram, static_cast<size_t>(QueryKind::Count)>
      query_duration{};
  std::atomic<int64_t> queries_in_flight{0};
  std::array<std::atomic<uint64_t>, static_cast<size_t>(ErrorKind::Count)>
      errors_total{};

  void record_error(ErrorKind kind) noexcept {
    errors_total[static_cast<size_t>(kind)].fetch_add(1u,
                                                      std::memory_order_relaxed);
  }

  void record_query(QueryKind kind, uint64_t duration_ns) noexcept {
    query_duration[static_cast<size_t>(kind)].observe_ns(duration_ns);
  }
};

void classify_node(const QueryNode& node,
                   bool& has_symbol,
                   bool& has_regex,
                   bool& has_literal) {
  switch (node.kind) {
    case QueryNodeKind::Sym:
      has_symbol = true;
      break;
    case QueryNodeKind::Regex:
      has_regex = true;
      break;
    case QueryNodeKind::Bare:
    case QueryNodeKind::Content: {
      const RegexAnalysis ra = analyze_regex_for_prefilter(node.pattern);
      if (ra.exact_literal.has_value()) {
        has_literal = true;
      } else {
        has_regex = true;
      }
      break;
    }
    case QueryNodeKind::And:
    case QueryNodeKind::Or:
    case QueryNodeKind::Not:
      for (const auto& ch : node.children) {
        classify_node(ch, has_symbol, has_regex, has_literal);
      }
      break;
    case QueryNodeKind::File:
    case QueryNodeKind::Repo:
    case QueryNodeKind::Branch:
    case QueryNodeKind::Lang:
    case QueryNodeKind::Const:
      break;
  }
}

QueryKind classify_query_kind(const ParsedQuery& parsed,
                              const SearchOptions& opts) {
  if (opts.whole) return QueryKind::Whole;
  bool has_symbol = false;
  bool has_regex = false;
  bool has_literal = false;
  classify_node(parsed.root, has_symbol, has_regex, has_literal);
  if (has_symbol) return QueryKind::Symbol;
  if (has_regex) return QueryKind::Regex;
  if (has_literal) return QueryKind::Literal;
  return QueryKind::Other;
}

bool constant_time_equals(std::string_view a, std::string_view b) noexcept {
  if (a.size() != b.size()) return false;
  unsigned char diff = 0;
  for (size_t i = 0; i < a.size(); ++i) {
    diff |= static_cast<unsigned char>(a[i] ^ b[i]);
  }
  return diff == 0;
}

std::string load_token_from_file(const std::filesystem::path& p) {
  std::ifstream in(p, std::ios::in | std::ios::binary);
  if (!in.is_open()) {
    throw std::runtime_error("failed to open auth token file: " + p.string());
  }
  std::ostringstream ss;
  ss << in.rdbuf();
  std::string tok = ss.str();
  while (!tok.empty() &&
         (tok.back() == '\n' || tok.back() == '\r' || tok.back() == ' ' ||
          tok.back() == '\t')) {
    tok.pop_back();
  }
  size_t start = 0;
  while (start < tok.size() && (tok[start] == ' ' || tok[start] == '\t')) {
    ++start;
  }
  tok.erase(0, start);
  if (tok.empty()) {
    throw std::runtime_error("auth token file is empty: " + p.string());
  }
  return tok;
}

class ConcurrencyLimiter {
 public:
  ConcurrencyLimiter(uint32_t max_in_flight,
                     uint32_t max_queued,
                     std::chrono::milliseconds max_wait,
                     std::atomic<int64_t>& in_flight_gauge)
      : max_in_flight_(std::max<uint32_t>(1u, max_in_flight)),
        max_queued_(max_queued),
        max_wait_(max_wait),
        in_flight_gauge_(in_flight_gauge) {}

  bool try_acquire(uint32_t& active_after_acquire) {
    std::unique_lock<std::mutex> lk(mu_);
    if (closed_) return false;
    if (in_flight_ < max_in_flight_) {
      ++in_flight_;
      active_after_acquire = in_flight_;
      in_flight_gauge_.fetch_add(1, std::memory_order_relaxed);
      return true;
    }
    if (max_queued_ == 0u || queued_ >= max_queued_) {
      return false;
    }
    ++queued_;
    const bool acquired = cv_.wait_for(
        lk, max_wait_, [&] { return closed_ || in_flight_ < max_in_flight_; });
    --queued_;
    if (!acquired || closed_) return false;
    ++in_flight_;
    active_after_acquire = in_flight_;
    in_flight_gauge_.fetch_add(1, std::memory_order_relaxed);
    return true;
  }

  void release() noexcept {
    {
      std::lock_guard<std::mutex> lk(mu_);
      if (in_flight_ > 0u) --in_flight_;
    }
    in_flight_gauge_.fetch_sub(1, std::memory_order_relaxed);
    cv_.notify_one();
  }

  void close() noexcept {
    {
      std::lock_guard<std::mutex> lk(mu_);
      closed_ = true;
    }
    cv_.notify_all();
  }

 private:
  uint32_t max_in_flight_;
  uint32_t max_queued_;
  std::chrono::milliseconds max_wait_;
  std::atomic<int64_t>& in_flight_gauge_;

  std::mutex mu_;
  std::condition_variable cv_;
  uint32_t in_flight_ = 0;
  uint32_t queued_ = 0;
  bool closed_ = false;
};

struct ConcurrencySlotGuard {
  ConcurrencyLimiter* limiter = nullptr;
  ~ConcurrencySlotGuard() { release(); }
  void release() noexcept {
    if (limiter != nullptr) {
      limiter->release();
      limiter = nullptr;
    }
  }
};

struct AsyncBuildJob {
  std::string job_id;
  std::string layer_id;
  std::string status;  // "pending" | "running" | "completed" | "failed"
  int http_status = 202;
  nlohmann::json result_json;
};

void send_json(httplib::Response& res, int status, const nlohmann::json& body) {
  res.status = status;
  res.set_content(body.dump(), "application/json");
}

}  // namespace

struct HttpServer::Impl {
  explicit Impl(ServerConfig cfg) : config(std::move(cfg)) {}

  ~Impl() { stop(); }

  void resolve_runtime_settings() {
    const unsigned hw = std::max<unsigned>(1u, std::thread::hardware_concurrency());
    query_threads = (config.threads > 0u) ? config.threads : static_cast<uint32_t>(hw);
    max_concurrent = (config.max_concurrent_queries > 0u)
                         ? config.max_concurrent_queries
                         : std::max<uint32_t>(2u, 2u * query_threads);
    max_queued = (config.max_queued_queries >= 0)
                     ? static_cast<uint32_t>(config.max_queued_queries)
                     : std::max<uint32_t>(64u, max_concurrent * 4u);
    layer_build_threads = std::max<uint32_t>(1u, query_threads / 2u);
    if (config.threads == 1u) {
      layer_build_threads = 1u;
    }

    if (config.http_threads > 0u) {
      base_http_threads = config.http_threads;
      max_http_threads = std::max<uint32_t>(base_http_threads * 4u, 256u);
    } else {
      base_http_threads = std::max<uint32_t>(64u, max_concurrent * 2u);
      max_http_threads = std::max<uint32_t>(256u, base_http_threads * 4u);
    }

    if (!config.auth_token.empty()) {
      expected_token = config.auth_token;
    } else if (!config.auth_token_file.empty()) {
      expected_token = load_token_from_file(config.auth_token_file);
    } else {
      expected_token.clear();
    }
  }

  bool check_auth(const httplib::Request& req, httplib::Response& res) {
    if (expected_token.empty()) return true;
    const std::string hdr = req.get_header_value("Authorization");
    constexpr std::string_view kPrefix = "Bearer ";
    if (hdr.size() <= kPrefix.size() ||
        std::string_view(hdr).substr(0, kPrefix.size()) != kPrefix) {
      metrics.record_error(ErrorKind::Http401);
      res.set_header("WWW-Authenticate", "Bearer");
      send_json(res, 401, {{"error", "unauthorized"}});
      return false;
    }
    const std::string_view presented(hdr.data() + kPrefix.size(),
                                     hdr.size() - kPrefix.size());
    if (!constant_time_equals(presented, expected_token)) {
      metrics.record_error(ErrorKind::Http401);
      res.set_header("WWW-Authenticate", "Bearer");
      send_json(res, 401, {{"error", "unauthorized"}});
      return false;
    }
    return true;
  }

  bool check_ready_for_api(httplib::Response& res) {
    if (ready.load(std::memory_order_acquire)) return true;
    metrics.record_error(ErrorKind::Http503);
    res.set_header("Retry-After", "1");
    send_json(res, 503, {{"error", "server_starting"}});
    return false;
  }

  bool check_rss_budget(int& out_status, nlohmann::json& out_body) {
    if (config.max_rss_mb == 0u) return true;
    const uint64_t rss_bytes = current_rss_bytes();
    const uint64_t limit_bytes = config.max_rss_mb * 1024ULL * 1024ULL;
    if (rss_bytes >= limit_bytes) {
      metrics.record_error(ErrorKind::Http507);
      const double rss_mb =
          static_cast<double>(rss_bytes) / (1024.0 * 1024.0);
      out_status = 507;
      out_body = {
          {"error", "memory_budget_exceeded"},
          {"rss_mb", std::round(rss_mb * 100.0) / 100.0},
          {"limit_mb", config.max_rss_mb},
      };
      return false;
    }
    return true;
  }

  bool enqueue_layer_task(std::function<void()> task) {
    {
      std::lock_guard<std::mutex> lk(worker_mu);
      if (worker_stop) return false;
      worker_queue.push_back(std::move(task));
    }
    worker_cv.notify_one();
    return true;
  }

  void layer_worker_loop() {
    while (true) {
      std::function<void()> task;
      {
        std::unique_lock<std::mutex> lk(worker_mu);
        worker_cv.wait(lk, [&] { return worker_stop || !worker_queue.empty(); });
        if (worker_stop && worker_queue.empty()) break;
        task = std::move(worker_queue.front());
        worker_queue.pop_front();
      }
      if (task) {
        try {
          task();
        } catch (...) {
          // Exceptions are captured by task promises or startup_error.
        }
      }
    }
  }

  void run_initial_load() {
    try {
      if (config.before_initial_load_hook) {
        config.before_initial_load_hook();
      }
      if (stopping.load(std::memory_order_acquire)) {
        std::lock_guard<std::mutex> lk(ready_mu);
        init_done = true;
        ready_cv.notify_all();
        return;
      }

      if (config.data_dir.empty()) {
        throw std::invalid_argument("ServerConfig::data_dir must not be empty");
      }

      BlobStoreOptions bopts;
      bopts.num_threads = layer_build_threads;
      auto bs = BlobStore::open(config.data_dir, bopts);
      auto cat = LayerCatalog::open(*bs, config.data_dir);

      {
        std::lock_guard<std::mutex> lk(ready_mu);
        blob_store = std::move(bs);
        catalog = std::move(cat);
        init_done = true;
        ready.store(true, std::memory_order_release);
      }
      ready_cv.notify_all();
    } catch (const std::exception& e) {
      std::lock_guard<std::mutex> lk(ready_mu);
      startup_error_msg = e.what();
      init_done = true;
      ready.store(false, std::memory_order_release);
      ready_cv.notify_all();
    }
  }

  void handle_healthz(const httplib::Request&, httplib::Response& res) {
    if (!ready.load(std::memory_order_acquire)) {
      nlohmann::json body = {{"status", "starting"}};
      {
        std::lock_guard<std::mutex> lk(ready_mu);
        if (!startup_error_msg.empty()) {
          body["error"] = startup_error_msg;
        }
      }
      send_json(res, 503, body);
      return;
    }
    const size_t n_layers = catalog ? catalog->layer_count() : 0u;
    send_json(res, 200, {{"status", "ready"}, {"layers", n_layers}});
  }

  void handle_metrics(const httplib::Request&, httplib::Response& res) {
    res.status = 200;
    res.set_content(render_metrics(), "text/plain; version=0.0.4; charset=utf-8");
  }

  void handle_search(const httplib::Request& req, httplib::Response& res) {
    if (!check_auth(req, res)) return;
    if (!check_ready_for_api(res)) return;

    const auto t_start = std::chrono::steady_clock::now();

    nlohmann::json req_json;
    try {
      req_json = nlohmann::json::parse(req.body);
    } catch (const std::exception& e) {
      metrics.record_error(ErrorKind::Http400);
      send_json(res, 400,
                {{"error", "invalid_query"},
                 {"message", std::string("invalid JSON: ") + e.what()}});
      return;
    }

    SearchRequest search_req;
    try {
      search_req = parse_search_request(req_json);
    } catch (const std::exception& e) {
      metrics.record_error(ErrorKind::Http400);
      send_json(res, 400,
                {{"error", "invalid_query"}, {"message", e.what()}});
      return;
    }

    if (req.has_param("explain")) {
      const std::string ep = req.get_param_value("explain");
      if (ep == "1" || ep == "true" || ep == "yes") {
        search_req.options.explain = true;
      } else if (ep == "0" || ep == "false" || ep == "no") {
        search_req.options.explain = false;
      } else {
        metrics.record_error(ErrorKind::Http400);
        send_json(res, 400,
                  {{"error", "invalid_query"},
                   {"message", "'explain' query param must be 1/0 or true/false"}});
        return;
      }
    }

    ParsedQuery parsed;
    try {
      parsed = parse_search_query(search_req.query);
    } catch (const QueryParseError& e) {
      metrics.record_error(ErrorKind::Http400);
      send_json(res, 400,
                {{"error", "invalid_query"}, {"message", e.what()}});
      return;
    }

    const QueryKind qkind = classify_query_kind(parsed, search_req.options);

    uint32_t active_in_flight = 1u;
    if (!limiter->try_acquire(active_in_flight)) {
      metrics.record_error(ErrorKind::Http503);
      res.set_header("Retry-After", "1");
      send_json(res, 503, {{"error", "server_busy"}});
      return;
    }
    ConcurrencySlotGuard slot_guard{limiter.get()};

    // Dynamically cap per-query threads when multiple queries run concurrently
    // so 50 concurrent clients never oversubscribe CPU cores.
    search_req.options.num_threads =
        std::max<uint32_t>(1u, query_threads / std::max<uint32_t>(1u, active_in_flight));

    if (config.query_timeout_ms > 0u) {
      search_req.options.deadline =
          std::chrono::steady_clock::now() +
          std::chrono::milliseconds(config.query_timeout_ms);
    }

    if (config.before_query_exec_hook) {
      config.before_query_exec_hook();
    }

    SearchResult result;
    try {
      result = execute_query(*catalog, parsed, search_req.options,
                             search_req.scope);
    } catch (const LayerNotReadyError& e) {
      slot_guard.release();
      metrics.record_error(ErrorKind::Http409);
      send_json(res, 409,
                {{"error", "layer_not_ready"}, {"layer", e.layer_id()}});
      return;
    } catch (const QueryParseError& e) {
      slot_guard.release();
      metrics.record_error(ErrorKind::Http400);
      send_json(res, 400,
                {{"error", "invalid_query"}, {"message", e.what()}});
      return;
    } catch (const std::invalid_argument& e) {
      slot_guard.release();
      metrics.record_error(ErrorKind::Http400);
      send_json(res, 400,
                {{"error", "invalid_query"}, {"message", e.what()}});
      return;
    } catch (const std::exception& e) {
      slot_guard.release();
      metrics.record_error(ErrorKind::Http500);
      send_json(res, 500,
                {{"error", "internal_error"}, {"message", e.what()}});
      return;
    }

    nlohmann::json resp_json =
        format_search_response_json(result, search_req.options);
    int status_code = 200;
    if (result.timed_out) {
      resp_json["Result"]["TimedOut"] = true;
      resp_json["Result"]["Partial"] = true;
      status_code = 504;
      metrics.record_error(ErrorKind::Http504);
    }

    std::string payload = resp_json.dump();

    const auto t_end = std::chrono::steady_clock::now();
    const auto dur_ns = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(t_end - t_start)
            .count());
    metrics.record_query(qkind, dur_ns);

    // Release concurrency slot BEFORE httplib writes the response over the socket
    // so a slow-reading TCP client NEVER holds a query slot or lock!
    slot_guard.release();

    res.status = status_code;
    res.set_content(std::move(payload), "application/json");
  }

  void handle_list(const httplib::Request& req, httplib::Response& res) {
    if (!check_auth(req, res)) return;
    if (!check_ready_for_api(res)) return;

    std::string query;
    if (!req.body.empty()) {
      try {
        const auto j = nlohmann::json::parse(req.body);
        if (!j.is_object()) {
          metrics.record_error(ErrorKind::Http400);
          send_json(res, 400,
                    {{"error", "invalid_query"},
                     {"message", "list request body must be a JSON object"}});
          return;
        }
        if (j.contains("Q") && !j["Q"].is_null()) {
          if (!j["Q"].is_string()) {
            metrics.record_error(ErrorKind::Http400);
            send_json(res, 400,
                      {{"error", "invalid_query"},
                       {"message", "'Q' must be a string"}});
            return;
          }
          query = j["Q"].get<std::string>();
        } else if (j.contains("q") && !j["q"].is_null()) {
          if (!j["q"].is_string()) {
            metrics.record_error(ErrorKind::Http400);
            send_json(res, 400,
                      {{"error", "invalid_query"},
                       {"message", "'q' must be a string"}});
            return;
          }
          query = j["q"].get<std::string>();
        }
      } catch (const std::exception& e) {
        metrics.record_error(ErrorKind::Http400);
        send_json(res, 400,
                  {{"error", "invalid_query"},
                   {"message", std::string("invalid JSON: ") + e.what()}});
        return;
      }
    }

    try {
      std::string payload = format_list_response(*catalog, query);
      res.status = 200;
      res.set_content(std::move(payload), "application/json");
    } catch (const QueryParseError& e) {
      metrics.record_error(ErrorKind::Http400);
      send_json(res, 400,
                {{"error", "invalid_query"}, {"message", e.what()}});
    } catch (const std::exception& e) {
      metrics.record_error(ErrorKind::Http500);
      send_json(res, 500,
                {{"error", "internal_error"}, {"message", e.what()}});
    }
  }

  void handle_layer_load(const httplib::Request& req, httplib::Response& res) {
    if (!check_auth(req, res)) return;
    if (!check_ready_for_api(res)) return;

    nlohmann::json j;
    try {
      j = nlohmann::json::parse(req.body);
      if (!j.is_object()) {
        throw std::invalid_argument("request body must be a JSON object");
      }
    } catch (const std::exception& e) {
      metrics.record_error(ErrorKind::Http400);
      send_json(res, 400,
                {{"error", "invalid_request"}, {"message", e.what()}});
      return;
    }

    std::string layer_id;
    std::string custom_path;
    if (j.contains("layer_id") && !j["layer_id"].is_null()) {
      if (!j["layer_id"].is_string()) {
        metrics.record_error(ErrorKind::Http400);
        send_json(res, 400,
                  {{"error", "invalid_request"},
                   {"message", "'layer_id' must be a string"}});
        return;
      }
      layer_id = j["layer_id"].get<std::string>();
    }
    if (j.contains("path") && !j["path"].is_null()) {
      if (!j["path"].is_string()) {
        metrics.record_error(ErrorKind::Http400);
        send_json(res, 400,
                  {{"error", "invalid_request"},
                   {"message", "'path' must be a string"}});
        return;
      }
      custom_path = j["path"].get<std::string>();
    }
    if (layer_id.empty() && custom_path.empty()) {
      metrics.record_error(ErrorKind::Http400);
      send_json(res, 400,
                {{"error", "invalid_request"},
                 {"message", "requires 'layer_id' or 'path'"}});
      return;
    }

    struct Outcome {
      int status = 200;
      nlohmann::json body;
    };
    auto prom = std::make_shared<std::promise<Outcome>>();
    std::future<Outcome> fut = prom->get_future();

    const bool ok = enqueue_layer_task(
        [this, layer_id = std::move(layer_id),
         custom_path = std::move(custom_path), prom]() {
          Outcome out;
          if (!check_rss_budget(out.status, out.body)) {
            prom->set_value(std::move(out));
            return;
          }
          try {
            const auto loaded = catalog->load_layer(
                layer_id, custom_path.empty()
                              ? std::filesystem::path{}
                              : std::filesystem::path(custom_path));
            out.status = 200;
            out.body = {
                {"status", "loaded"},
                {"layer_id", loaded->layer_id()},
                {"parent_layer_id", loaded->parent_layer_id()},
                {"repo", loaded->repo()},
                {"label", loaded->label()},
                {"commit", loaded->commit_sha()},
                {"changed_files", loaded->num_changed()},
                {"tombstones", loaded->num_tombstones()},
                {"file_bytes", loaded->file_bytes()},
            };
          } catch (const LayerNotReadyError& e) {
            metrics.record_error(ErrorKind::Http409);
            out.status = 409;
            out.body = {{"error", "layer_not_ready"}, {"layer", e.layer_id()}};
          } catch (const std::invalid_argument& e) {
            metrics.record_error(ErrorKind::Http400);
            out.status = 400;
            out.body = {{"error", "invalid_request"}, {"message", e.what()}};
          } catch (const std::exception& e) {
            metrics.record_error(ErrorKind::Http500);
            out.status = 500;
            out.body = {{"error", "internal_error"}, {"message", e.what()}};
          }
          prom->set_value(std::move(out));
        });

    if (!ok) {
      metrics.record_error(ErrorKind::Http503);
      res.set_header("Retry-After", "1");
      send_json(res, 503, {{"error", "server_stopping"}});
      return;
    }

    const Outcome out = fut.get();
    send_json(res, out.status, out.body);
  }

  void handle_layer_unload(const httplib::Request& req,
                           httplib::Response& res) {
    if (!check_auth(req, res)) return;
    if (!check_ready_for_api(res)) return;

    nlohmann::json j;
    try {
      j = nlohmann::json::parse(req.body);
      if (!j.is_object()) {
        throw std::invalid_argument("request body must be a JSON object");
      }
    } catch (const std::exception& e) {
      metrics.record_error(ErrorKind::Http400);
      send_json(res, 400,
                {{"error", "invalid_request"}, {"message", e.what()}});
      return;
    }

    if (!j.contains("layer_id") || !j["layer_id"].is_string() ||
        j["layer_id"].get<std::string>().empty()) {
      metrics.record_error(ErrorKind::Http400);
      send_json(res, 400,
                {{"error", "invalid_request"},
                 {"message", "missing required string 'layer_id'"}});
      return;
    }
    const std::string layer_id = j["layer_id"].get<std::string>();

    bool cascade = false;
    if (j.contains("cascade") && !j["cascade"].is_null()) {
      if (!j["cascade"].is_boolean()) {
        metrics.record_error(ErrorKind::Http400);
        send_json(res, 400,
                  {{"error", "invalid_request"},
                   {"message", "'cascade' must be a boolean"}});
        return;
      }
      cascade = j["cascade"].get<bool>();
    }

    bool delete_files = false;
    if (j.contains("delete_files") && !j["delete_files"].is_null()) {
      if (!j["delete_files"].is_boolean()) {
        metrics.record_error(ErrorKind::Http400);
        send_json(res, 400,
                  {{"error", "invalid_request"},
                   {"message", "'delete_files' must be a boolean"}});
        return;
      }
      delete_files = j["delete_files"].get<bool>();
    }

    struct Outcome {
      int status = 200;
      nlohmann::json body;
    };
    auto prom = std::make_shared<std::promise<Outcome>>();
    std::future<Outcome> fut = prom->get_future();

    const bool ok = enqueue_layer_task(
        [this, layer_id, cascade, delete_files, prom]() {
          Outcome out;
          try {
            const auto removed =
                catalog->unload_layer(layer_id, cascade, delete_files);
            out.status = 200;
            out.body = {
                {"status", "unloaded"},
                {"removed", removed},
            };
          } catch (const LayerDependencyError& e) {
            metrics.record_error(ErrorKind::Http409);
            out.status = 409;
            out.body = {
                {"error", "layer_has_dependents"},
                {"layer", e.layer_id()},
                {"dependents", e.dependents()},
            };
          } catch (const LayerNotReadyError& e) {
            metrics.record_error(ErrorKind::Http409);
            out.status = 409;
            out.body = {{"error", "layer_not_ready"}, {"layer", e.layer_id()}};
          } catch (const std::exception& e) {
            metrics.record_error(ErrorKind::Http500);
            out.status = 500;
            out.body = {{"error", "internal_error"}, {"message", e.what()}};
          }
          prom->set_value(std::move(out));
        });

    if (!ok) {
      metrics.record_error(ErrorKind::Http503);
      res.set_header("Retry-After", "1");
      send_json(res, 503, {{"error", "server_stopping"}});
      return;
    }

    const Outcome out = fut.get();
    send_json(res, out.status, out.body);
  }

  void handle_layer_build(const httplib::Request& req, httplib::Response& res) {
    if (!check_auth(req, res)) return;
    if (!check_ready_for_api(res)) return;

    nlohmann::json j;
    try {
      j = nlohmann::json::parse(req.body);
      if (!j.is_object()) {
        throw std::invalid_argument("request body must be a JSON object");
      }
    } catch (const std::exception& e) {
      metrics.record_error(ErrorKind::Http400);
      send_json(res, 400,
                {{"error", "invalid_request"}, {"message", e.what()}});
      return;
    }

    auto read_str_opt = [&](const char* key, std::string& out) -> bool {
      if (!j.contains(key) || j[key].is_null()) return true;
      if (!j[key].is_string()) return false;
      out = j[key].get<std::string>();
      return true;
    };

    std::string build_type;
    std::string git_dir;
    std::string repo;
    std::string label;
    std::string commit;
    std::string layer_id;
    std::string parent_layer_id;

    if (!read_str_opt("type", build_type) ||
        !read_str_opt("git_dir", git_dir) || !read_str_opt("repo", repo) ||
        !read_str_opt("label", label) || !read_str_opt("commit", commit) ||
        !read_str_opt("layer_id", layer_id) ||
        !read_str_opt("parent_layer_id", parent_layer_id)) {
      metrics.record_error(ErrorKind::Http400);
      send_json(res, 400,
                {{"error", "invalid_request"},
                 {"message", "build string fields must be strings"}});
      return;
    }
    if (commit.empty() && j.contains("commit_ref") && j["commit_ref"].is_string()) {
      commit = j["commit_ref"].get<std::string>();
    }
    if (build_type.empty()) {
      build_type = parent_layer_id.empty() ? "base" : "delta";
    }
    if (build_type != "base" && build_type != "delta") {
      metrics.record_error(ErrorKind::Http400);
      send_json(res, 400,
                {{"error", "invalid_request"},
                 {"message", "'type' must be 'base' or 'delta'"}});
      return;
    }
    if (git_dir.empty() || label.empty() || commit.empty() || layer_id.empty()) {
      metrics.record_error(ErrorKind::Http400);
      send_json(
          res, 400,
          {{"error", "invalid_request"},
           {"message",
            "requires non-empty 'git_dir', 'label', 'commit', 'layer_id'"}});
      return;
    }
    if (build_type == "base" && repo.empty()) {
      metrics.record_error(ErrorKind::Http400);
      send_json(res, 400,
                {{"error", "invalid_request"},
                 {"message", "base layer build requires 'repo'"}});
      return;
    }
    if (build_type == "delta" && parent_layer_id.empty()) {
      metrics.record_error(ErrorKind::Http400);
      send_json(res, 400,
                {{"error", "invalid_request"},
                 {"message", "delta layer build requires 'parent_layer_id'"}});
      return;
    }

    bool is_async = false;
    if (j.contains("async") && !j["async"].is_null()) {
      if (!j["async"].is_boolean()) {
        metrics.record_error(ErrorKind::Http400);
        send_json(res, 400,
                  {{"error", "invalid_request"},
                   {"message", "'async' must be a boolean"}});
        return;
      }
      is_async = j["async"].get<bool>();
    }

    struct Outcome {
      int status = 200;
      nlohmann::json body;
    };

    auto execute_build = [this, build_type, git_dir, repo, label, commit,
                          layer_id, parent_layer_id]() -> Outcome {
      Outcome out;
      if (!check_rss_budget(out.status, out.body)) {
        return out;
      }
      try {
        LayerBuildOptions bopts;
        bopts.num_threads = layer_build_threads;
        LayerBuildStats stats;
        if (build_type == "base") {
          stats = catalog->build_base_layer(git_dir, repo, label, commit,
                                            layer_id, bopts);
        } else {
          stats = catalog->build_delta_layer(git_dir, parent_layer_id, label,
                                             commit, layer_id, bopts);
        }
        out.status = 200;
        out.body = {
            {"status", "built"},
            {"layer_id", layer_id},
            {"type", build_type},
            {"changed_files", stats.changed_files},
            {"tombstones", stats.tombstones},
            {"renamed_files", stats.renamed_files},
            {"blobs_ingested", stats.blobs_ingested},
            {"blobs_reused", stats.blobs_reused},
            {"skipped_too_large", stats.skipped_too_large},
            {"skipped_binary", stats.skipped_binary},
            {"layer_file_bytes", stats.layer_file_bytes},
            {"build_ms", stats.build_ms},
        };
      } catch (const LayerNotReadyError& e) {
        metrics.record_error(ErrorKind::Http409);
        out.status = 409;
        out.body = {{"error", "layer_not_ready"}, {"layer", e.layer_id()}};
      } catch (const std::invalid_argument& e) {
        metrics.record_error(ErrorKind::Http400);
        out.status = 400;
        out.body = {{"error", "invalid_request"}, {"message", e.what()}};
      } catch (const std::exception& e) {
        const std::string msg = e.what();
        if (msg.find("layer already exists") != std::string::npos) {
          metrics.record_error(ErrorKind::Http409);
          out.status = 409;
          out.body = {{"error", "layer_already_exists"},
                      {"layer", layer_id},
                      {"message", msg}};
        } else {
          metrics.record_error(ErrorKind::Http500);
          out.status = 500;
          out.body = {{"error", "build_failed"}, {"message", msg}};
        }
      }
      return out;
    };

    if (is_async) {
      const uint64_t seq = next_job_seq.fetch_add(1u, std::memory_order_relaxed);
      const std::string job_id = "job-" + std::to_string(seq);
      {
        std::lock_guard<std::mutex> lk(jobs_mu);
        if (jobs.size() > 1024u) {
          jobs.clear();
        }
        jobs[job_id] = AsyncBuildJob{job_id, layer_id, "pending", 202,
                                     nlohmann::json::object()};
      }
      const bool ok = enqueue_layer_task(
          [this, job_id, execute_build = std::move(execute_build)]() {
            {
              std::lock_guard<std::mutex> lk(jobs_mu);
              if (auto it = jobs.find(job_id); it != jobs.end()) {
                it->second.status = "running";
              }
            }
            Outcome out = execute_build();
            {
              std::lock_guard<std::mutex> lk(jobs_mu);
              if (auto it = jobs.find(job_id); it != jobs.end()) {
                it->second.http_status = out.status;
                it->second.status = (out.status == 200) ? "completed" : "failed";
                it->second.result_json = std::move(out.body);
              }
            }
          });
      if (!ok) {
        metrics.record_error(ErrorKind::Http503);
        res.set_header("Retry-After", "1");
        send_json(res, 503, {{"error", "server_stopping"}});
        return;
      }
      send_json(res, 202,
                {{"status", "accepted"},
                 {"job_id", job_id},
                 {"layer_id", layer_id}});
      return;
    }

    auto prom = std::make_shared<std::promise<Outcome>>();
    std::future<Outcome> fut = prom->get_future();
    const bool ok = enqueue_layer_task(
        [prom, execute_build = std::move(execute_build)]() {
          prom->set_value(execute_build());
        });
    if (!ok) {
      metrics.record_error(ErrorKind::Http503);
      res.set_header("Retry-After", "1");
      send_json(res, 503, {{"error", "server_stopping"}});
      return;
    }
    const Outcome out = fut.get();
    send_json(res, out.status, out.body);
  }

  void handle_layer_job_status(const httplib::Request& req,
                               httplib::Response& res) {
    if (!check_auth(req, res)) return;
    if (!check_ready_for_api(res)) return;
    const std::string job_id = req.matches[1];
    std::lock_guard<std::mutex> lk(jobs_mu);
    auto it = jobs.find(job_id);
    if (it == jobs.end()) {
      send_json(res, 404, {{"error", "job_not_found"}, {"job_id", job_id}});
      return;
    }
    const AsyncBuildJob& job = it->second;
    nlohmann::json body = {
        {"job_id", job.job_id},
        {"layer_id", job.layer_id},
        {"status", job.status},
        {"http_status", job.http_status},
    };
    if (!job.result_json.empty()) {
      body["result"] = job.result_json;
    }
    send_json(res, 200, body);
  }

  std::string render_metrics() const {
    std::ostringstream out;
    out.setf(std::ios::fixed);

    out << "# HELP splm_grep_query_duration_seconds Search query duration in seconds.\n";
    out << "# TYPE splm_grep_query_duration_seconds histogram\n";
    for (size_t k = 0; k < static_cast<size_t>(QueryKind::Count); ++k) {
      const char* kind_name = kQueryKindNames[k];
      const QueryHistogram& h = metrics.query_duration[k];
      uint64_t cumulative = 0;
      for (size_t b = 0; b < kHistogramBoundsSec.size(); ++b) {
        cumulative += h.buckets[b].load(std::memory_order_relaxed);
        out << "splm_grep_query_duration_seconds_bucket{kind=\"" << kind_name
            << "\",le=\"" << kHistogramBoundLabels[b] << "\"} " << cumulative
            << "\n";
      }
      cumulative += h.buckets[kHistogramBoundsSec.size()].load(
          std::memory_order_relaxed);
      out << "splm_grep_query_duration_seconds_bucket{kind=\"" << kind_name
          << "\",le=\"+Inf\"} " << cumulative << "\n";
      const double sum_sec =
          static_cast<double>(h.sum_ns.load(std::memory_order_relaxed)) * 1e-9;
      out << std::setprecision(9)
          << "splm_grep_query_duration_seconds_sum{kind=\"" << kind_name
          << "\"} " << sum_sec << "\n";
      out << "splm_grep_query_duration_seconds_count{kind=\"" << kind_name
          << "\"} " << cumulative << "\n";
    }

    const int64_t in_flight =
        metrics.queries_in_flight.load(std::memory_order_relaxed);
    const size_t layers_loaded =
        (ready.load(std::memory_order_acquire) && catalog)
            ? catalog->layer_count()
            : 0u;
    const uint64_t bytes_mapped =
        (ready.load(std::memory_order_acquire) && catalog)
            ? catalog->total_mapped_bytes()
            : 0u;
    const uint64_t rss_bytes = current_rss_bytes();

    out << "# HELP splm_grep_queries_in_flight Currently executing search queries.\n";
    out << "# TYPE splm_grep_queries_in_flight gauge\n";
    out << "splm_grep_queries_in_flight " << in_flight << "\n";

    out << "# HELP splm_grep_layers_loaded Number of loaded immutable layers.\n";
    out << "# TYPE splm_grep_layers_loaded gauge\n";
    out << "splm_grep_layers_loaded " << layers_loaded << "\n";

    out << "# HELP splm_grep_bytes_mapped Total bytes mapped across blobs and layers.\n";
    out << "# TYPE splm_grep_bytes_mapped gauge\n";
    out << "splm_grep_bytes_mapped " << bytes_mapped << "\n";

    out << "# HELP splm_grep_rss_bytes Current process resident set size in bytes.\n";
    out << "# TYPE splm_grep_rss_bytes gauge\n";
    out << "splm_grep_rss_bytes " << rss_bytes << "\n";

    out << "# HELP splm_grep_errors_total Total HTTP error responses by status class.\n";
    out << "# TYPE splm_grep_errors_total counter\n";
    for (size_t e = 0; e < static_cast<size_t>(ErrorKind::Count); ++e) {
      const uint64_t v =
          metrics.errors_total[e].load(std::memory_order_relaxed);
      out << "splm_grep_errors_total{kind=\"" << kErrorKindNames[e] << "\"} "
          << v << "\n";
    }

    return out.str();
  }

  void start() {
    if (started.exchange(true)) {
      throw std::runtime_error("HttpServer::start() called twice");
    }

    try {
      resolve_runtime_settings();
      stopping.store(false, std::memory_order_release);
      ready.store(false, std::memory_order_release);
      {
        std::lock_guard<std::mutex> lk(ready_mu);
        init_done = false;
        startup_error_msg.clear();
      }

      limiter = std::make_unique<ConcurrencyLimiter>(
          max_concurrent, max_queued,
          std::chrono::milliseconds(config.queue_wait_ms),
          metrics.queries_in_flight);

      svr = std::make_unique<httplib::Server>();
      svr->set_tcp_nodelay(true);
      svr->set_read_timeout(config.read_timeout_sec, 0);
      svr->set_write_timeout(config.write_timeout_sec, 0);
      svr->set_keep_alive_timeout(config.keep_alive_timeout_sec);
      svr->set_keep_alive_max_count(1000u);
      svr->set_payload_max_length(64u * 1024u * 1024u);

      const size_t base_tp = base_http_threads;
      const size_t max_tp = max_http_threads;
      svr->new_task_queue = [base_tp, max_tp]() -> httplib::TaskQueue* {
        auto make_pool = []<typename Pool>(size_t b, size_t m) -> httplib::TaskQueue* {
          if constexpr (std::is_constructible_v<Pool, size_t, size_t>) {
            return new Pool(b, m);
          } else {
            (void)b;
            return new Pool(m);
          }
        };
        return make_pool.template operator()<httplib::ThreadPool>(base_tp, max_tp);
      };

      svr->Get("/healthz",
               [this](const httplib::Request& req, httplib::Response& res) {
                 handle_healthz(req, res);
               });
      svr->Get("/metrics",
               [this](const httplib::Request& req, httplib::Response& res) {
                 handle_metrics(req, res);
               });
      svr->Post("/api/search",
                [this](const httplib::Request& req, httplib::Response& res) {
                  handle_search(req, res);
                });
      svr->Post("/api/list",
                [this](const httplib::Request& req, httplib::Response& res) {
                  handle_list(req, res);
                });
      svr->Post("/api/layers/load",
                [this](const httplib::Request& req, httplib::Response& res) {
                  handle_layer_load(req, res);
                });
      svr->Post("/api/layers/unload",
                [this](const httplib::Request& req, httplib::Response& res) {
                  handle_layer_unload(req, res);
                });
      svr->Post("/api/layers/build",
                [this](const httplib::Request& req, httplib::Response& res) {
                  handle_layer_build(req, res);
                });
      svr->Get(R"(/api/layers/jobs/([^/]+))",
               [this](const httplib::Request& req, httplib::Response& res) {
                 handle_layer_job_status(req, res);
               });

      if (config.listen_port == 0) {
        const int port = svr->bind_to_any_port(config.listen_host);
        if (port <= 0) {
          throw std::runtime_error("failed to bind ephemeral port on " +
                                   config.listen_host);
        }
        bound_port = port;
      } else {
        if (!svr->bind_to_port(config.listen_host, config.listen_port)) {
          throw std::runtime_error("failed to bind " + config.listen_host + ":" +
                                   std::to_string(config.listen_port));
        }
        bound_port = config.listen_port;
      }

      if (expected_token.empty() && config.listen_host != "127.0.0.1" &&
          config.listen_host != "localhost" && config.listen_host != "::1") {
        std::cerr << "[splm_grepd] WARNING: unauthenticated API on "
                  << config.listen_host << ":" << bound_port
                  << " allows remote search and layer changes. "
                     "Use --auth-token-file or bind to loopback.\n";
      }

      // Start the dedicated background layer-worker thread and enqueue initial load.
      {
        std::lock_guard<std::mutex> lk(worker_mu);
        worker_stop = false;
        worker_queue.clear();
      }
      layer_worker_thread = std::thread([this]() { layer_worker_loop(); });
      enqueue_layer_task([this]() { run_initial_load(); });

      // Start HTTP accept loop and wait until listening.
      accept_thread = std::thread([this]() { svr->listen_after_bind(); });
      svr->wait_until_ready();
    } catch (...) {
      stop();
      throw;
    }
  }

  void stop() noexcept {
    if (!started.exchange(false)) return;
    stopping.store(true, std::memory_order_release);
    ready.store(false, std::memory_order_release);

    if (limiter) {
      limiter->close();
    }

    // Stop HTTP server first and join accept thread while layer worker is still
    // alive so any in-flight layer HTTP request completes cleanly.
    if (svr) {
      svr->stop();
    }
    if (accept_thread.joinable()) {
      accept_thread.join();
    }

    // Now stop and join the dedicated layer-worker thread.
    {
      std::lock_guard<std::mutex> lk(worker_mu);
      worker_stop = true;
    }
    worker_cv.notify_all();
    if (layer_worker_thread.joinable()) {
      layer_worker_thread.join();
    }

    svr.reset();
    limiter.reset();
    {
      std::lock_guard<std::mutex> lk(ready_mu);
      catalog.reset();
      blob_store.reset();
      init_done = true;
    }
    ready_cv.notify_all();
  }

  ServerConfig config;

  uint32_t query_threads = 1u;
  uint32_t max_concurrent = 2u;
  uint32_t max_queued = 8u;
  uint32_t layer_build_threads = 1u;
  uint32_t base_http_threads = 64u;
  uint32_t max_http_threads = 256u;
  std::string expected_token;

  std::atomic<bool> started{false};
  std::atomic<bool> stopping{false};
  std::atomic<bool> ready{false};
  int bound_port = 0;

  mutable std::mutex ready_mu;
  mutable std::condition_variable ready_cv;
  bool init_done = false;
  std::string startup_error_msg;

  std::unique_ptr<BlobStore> blob_store;
  std::unique_ptr<LayerCatalog> catalog;

  ServerMetrics metrics;
  std::unique_ptr<ConcurrencyLimiter> limiter;
  std::unique_ptr<httplib::Server> svr;
  std::thread accept_thread;

  std::mutex worker_mu;
  std::condition_variable worker_cv;
  std::deque<std::function<void()>> worker_queue;
  bool worker_stop = false;
  std::thread layer_worker_thread;

  std::atomic<uint64_t> next_job_seq{1};
  std::mutex jobs_mu;
  std::unordered_map<std::string, AsyncBuildJob> jobs;
};

HttpServer::HttpServer(ServerConfig config)
    : impl_(std::make_unique<Impl>(std::move(config))) {}

HttpServer::~HttpServer() = default;

void HttpServer::start() { impl_->start(); }

void HttpServer::stop() { impl_->stop(); }

bool HttpServer::wait_until_ready(std::chrono::milliseconds timeout) const {
  std::unique_lock<std::mutex> lk(impl_->ready_mu);
  if (!impl_->ready_cv.wait_for(lk, timeout,
                                [&] { return impl_->init_done; })) {
    return false;
  }
  return impl_->ready.load(std::memory_order_acquire);
}

bool HttpServer::is_running() const noexcept {
  return impl_->started.load(std::memory_order_acquire) && impl_->svr &&
         impl_->svr->is_running();
}

bool HttpServer::is_ready() const noexcept {
  return impl_->ready.load(std::memory_order_acquire);
}

int HttpServer::bound_port() const noexcept { return impl_->bound_port; }

const std::string& HttpServer::listen_host() const noexcept {
  return impl_->config.listen_host;
}

const std::string& HttpServer::startup_error() const {
  std::lock_guard<std::mutex> lk(impl_->ready_mu);
  return impl_->startup_error_msg;
}

LayerCatalog* HttpServer::catalog() noexcept {
  if (!impl_->ready.load(std::memory_order_acquire)) return nullptr;
  return impl_->catalog.get();
}

const LayerCatalog* HttpServer::catalog() const noexcept {
  if (!impl_->ready.load(std::memory_order_acquire)) return nullptr;
  return impl_->catalog.get();
}

BlobStore* HttpServer::blob_store() noexcept {
  if (!impl_->ready.load(std::memory_order_acquire)) return nullptr;
  return impl_->blob_store.get();
}

const BlobStore* HttpServer::blob_store() const noexcept {
  if (!impl_->ready.load(std::memory_order_acquire)) return nullptr;
  return impl_->blob_store.get();
}

std::string HttpServer::render_metrics() const {
  return impl_->render_metrics();
}

}  // namespace splm::server
