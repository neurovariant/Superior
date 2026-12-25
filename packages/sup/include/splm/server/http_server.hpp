#pragma once

#include "splm/server/blob_store.hpp"
#include "splm/server/layer_store.hpp"
#include "splm/server/query_engine.hpp"
#include "splm/server/search_json.hpp"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <string_view>

namespace splm::server {

// Returns the current process resident set size (RSS) in bytes using
// `mach_task_basic_info` on macOS, `/proc/self/statm` on Linux, and `getrusage`
// as a fallback.
uint64_t current_rss_bytes() noexcept;

// Parses a listen address string (`host:port`, `:port` -> `0.0.0.0:port`,
// `[::1]:port`). Throws std::invalid_argument on malformed input.
void parse_listen_address(std::string_view spec,
                          std::string& host_out,
                          int& port_out);

struct ServerConfig {
  std::string listen_host = "0.0.0.0";
  int listen_port = 6070;  // 0 = bind an ephemeral localhost/host port
  std::filesystem::path data_dir;

  // Query execution limits.
  uint32_t max_concurrent_queries = 0;  // 0 = 2 * hardware_concurrency()
  int32_t max_queued_queries = -1;      // < 0 = max_concurrent_queries * 4; 0 = reject immediately
  uint32_t queue_wait_ms = 250;         // max wait in queue before 503
  uint32_t query_timeout_ms = 10000;    // 10s default (0 = no timeout)

  // RSS memory budget in MiB for dynamic layer loading/building (0 = unlimited).
  uint64_t max_rss_mb = 0;

  // Optional bearer authentication on all `/api/*` endpoints (`/healthz` and
  // `/metrics` stay open). If `auth_token` is empty and `auth_token_file` is
  // non-empty, the token is read from `auth_token_file` at start().
  std::filesystem::path auth_token_file;
  std::string auth_token;

  // Per-query & layer-build thread cap (0 = hardware_concurrency; 1 = single-threaded).
  uint32_t threads = 0;

  // HTTP connection worker thread pool floor (0 = auto >= 64, scales dynamically).
  uint32_t http_threads = 0;

  // Socket timeouts.
  int read_timeout_sec = 30;
  int write_timeout_sec = 30;
  int keep_alive_timeout_sec = 10;

  // Optional deterministic test hooks.
  // Invoked on the dedicated layer worker thread BEFORE initial scan finishes.
  std::function<void()> before_initial_load_hook;
  // Invoked inside `/api/search` after acquiring the concurrency slot and
  // before `execute_query()` (for deterministic concurrency/timeout tests).
  std::function<void()> before_query_exec_hook;
};

// Multi-threaded HTTP/1.1 multi-version layered code search server.
//
// Threading model:
// - HTTP connection workers handle network I/O and execute `/api/search` and
//   `/api/list` against an immutable atomic LayerCatalog snapshot (zero lock
//   held across query execution or response socket writes).
// - A single dedicated background layer-worker thread handles initial startup
//   loading and all `/api/layers/{load,unload,build}` operations so layer
//   builds and disk I/O never block search workers.
class HttpServer {
 public:
  explicit HttpServer(ServerConfig config);
  ~HttpServer();

  HttpServer(const HttpServer&) = delete;
  HttpServer& operator=(const HttpServer&) = delete;
  HttpServer(HttpServer&&) = delete;
  HttpServer& operator=(HttpServer&&) = delete;

  // Binds the listening socket, starts the dedicated layer-worker thread
  // (which opens BlobStore/LayerCatalog and scans initial layers), and starts
  // the HTTP accept loop. Returns once the socket is listening (even while
  // initial layers are still loading so `/healthz` can serve 503 -> 200).
  void start();

  // Gracefully stops accepting new connections, drains active HTTP handlers,
  // shuts down the dedicated layer-worker thread, and releases storage.
  void stop();

  // Blocks until initial layer loading completes (or `timeout` expires).
  // Returns true iff the server reached the Ready state.
  bool wait_until_ready(
      std::chrono::milliseconds timeout = std::chrono::seconds(30)) const;

  bool is_running() const noexcept;
  bool is_ready() const noexcept;
  int bound_port() const noexcept;
  const std::string& listen_host() const noexcept;
  const std::string& startup_error() const;

  // Accessors (non-null once `is_ready() == true`).
  LayerCatalog* catalog() noexcept;
  const LayerCatalog* catalog() const noexcept;
  BlobStore* blob_store() noexcept;
  const BlobStore* blob_store() const noexcept;

  // Renders the Prometheus text exposition payload served by `GET /metrics`.
  std::string render_metrics() const;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace splm::server
