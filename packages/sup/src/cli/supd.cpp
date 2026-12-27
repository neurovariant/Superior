#include "splm/server/http_server.hpp"

#include <charconv>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <iostream>
#include <string>
#include <string_view>
#include <thread>

#ifndef SUP_VERSION
#define SUP_VERSION "dev"
#endif

namespace {

volatile std::sig_atomic_t g_shutdown_signal = 0;

void handle_shutdown_signal(int sig) { g_shutdown_signal = sig; }

void print_usage(std::ostream& out, const char* prog) {
  out << "Usage: " << prog << " [options]\n\n"
      << "Multi-version layered code search HTTP daemon.\n\n"
      << "Options:\n"
      << "  Use --auth-token-file on non-loopback interfaces to protect /api/*.\n"
      << "  --listen <host:port>          Listen address (default: 0.0.0.0:6070; ':6070' -> 0.0.0.0:6070)\n"
      << "  --data-dir <path>             Blob store and layers directory (default: ./splm-data)\n"
      << "  --max-concurrent-queries <N>  Max concurrent in-flight queries (default: 2 * hw_concurrency)\n"
      << "  --query-timeout-ms <ms>       Per-query timeout in milliseconds (default: 10000)\n"
      << "  --max-rss-mb <MiB>            RSS memory budget in MiB for layer loads (default: 0 = unlimited)\n"
      << "  --auth-token-file <path>      Optional bearer token file for /api/* auth\n"
      << "  --threads <N>                 Worker thread cap (respects 1-CPU pods; default: hw_concurrency)\n"
      << "  -V, --version                 Show version information\n"
      << "  -h, --help                    Show this help message\n";
}

template <typename T>
bool parse_uint(std::string_view sv, T& out) {
  if (sv.empty()) return false;
  uint64_t val = 0;
  const auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), val);
  if (ec != std::errc{} || ptr != sv.data() + sv.size()) return false;
  out = static_cast<T>(val);
  return true;
}

}  // namespace

int main(int argc, char** argv) {
  splm::server::ServerConfig cfg;
  cfg.listen_host = "0.0.0.0";
  cfg.listen_port = 6070;
  cfg.data_dir = "./splm-data";

  auto next_val = [&](int& idx, std::string_view flag,
                      std::string_view inline_val,
                      bool has_inline) -> std::string_view {
    if (has_inline) return inline_val;
    if (idx + 1 >= argc) {
      std::cerr << "Error: missing value for " << flag << "\n";
      std::exit(2);
    }
    return argv[++idx];
  };

  for (int i = 1; i < argc; ++i) {
    std::string_view arg(argv[i]);
    if (arg == "-h" || arg == "--help") {
      print_usage(std::cout, argv[0]);
      return 0;
    }
    if (arg == "-V" || arg == "--version") {
      std::cout << "supd " << SUP_VERSION << "\n";
      return 0;
    }

    std::string_view flag = arg;
    std::string_view inline_val;
    bool has_inline = false;
    const size_t eq = arg.find('=');
    if (eq != std::string_view::npos) {
      flag = arg.substr(0, eq);
      inline_val = arg.substr(eq + 1);
      has_inline = true;
    }

    if (flag == "--listen") {
      const std::string_view val = next_val(i, flag, inline_val, has_inline);
      try {
        splm::server::parse_listen_address(val, cfg.listen_host,
                                           cfg.listen_port);
      } catch (const std::exception& e) {
        std::cerr << "Error: " << e.what() << "\n";
        return 2;
      }
    } else if (flag == "--data-dir") {
      cfg.data_dir = std::string(next_val(i, flag, inline_val, has_inline));
    } else if (flag == "--max-concurrent-queries") {
      const std::string_view val = next_val(i, flag, inline_val, has_inline);
      if (!parse_uint(val, cfg.max_concurrent_queries) ||
          cfg.max_concurrent_queries == 0u) {
        std::cerr << "Error: --max-concurrent-queries must be a positive integer\n";
        return 2;
      }
    } else if (flag == "--query-timeout-ms") {
      const std::string_view val = next_val(i, flag, inline_val, has_inline);
      if (!parse_uint(val, cfg.query_timeout_ms)) {
        std::cerr << "Error: --query-timeout-ms must be a non-negative integer\n";
        return 2;
      }
    } else if (flag == "--max-rss-mb") {
      const std::string_view val = next_val(i, flag, inline_val, has_inline);
      if (!parse_uint(val, cfg.max_rss_mb)) {
        std::cerr << "Error: --max-rss-mb must be a non-negative integer\n";
        return 2;
      }
    } else if (flag == "--auth-token-file") {
      cfg.auth_token_file =
          std::string(next_val(i, flag, inline_val, has_inline));
    } else if (flag == "--threads") {
      const std::string_view val = next_val(i, flag, inline_val, has_inline);
      if (!parse_uint(val, cfg.threads) || cfg.threads == 0u) {
        std::cerr << "Error: --threads must be a positive integer\n";
        return 2;
      }
    } else {
      std::cerr << "Error: unknown argument '" << arg << "'\n";
      print_usage(std::cerr, argv[0]);
      return 2;
    }
  }

  std::signal(SIGPIPE, SIG_IGN);
  struct sigaction sa {};
  sa.sa_handler = handle_shutdown_signal;
  sigemptyset(&sa.sa_mask);
  sa.sa_flags = 0;
  sigaction(SIGINT, &sa, nullptr);
  sigaction(SIGTERM, &sa, nullptr);

  try {
    splm::server::HttpServer server(cfg);
    server.start();

    std::cerr << "[supd] listening on " << server.listen_host() << ":"
              << server.bound_port() << " (data_dir=" << cfg.data_dir.string()
              << ", timeout_ms=" << cfg.query_timeout_ms
              << ", max_rss_mb=" << cfg.max_rss_mb
              << ", auth=" << (cfg.auth_token_file.empty() ? "off" : "bearer")
              << ")\n";

    bool reported_ready = false;
    while (g_shutdown_signal == 0 && server.is_running()) {
      if (!reported_ready && server.is_ready()) {
        reported_ready = true;
        const size_t n_layers =
            server.catalog() ? server.catalog()->layer_count() : 0u;
        std::cerr << "[supd] ready (" << n_layers
                  << " layer(s) loaded)\n";
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }

    if (g_shutdown_signal != 0) {
      std::cerr << "[supd] received signal " << g_shutdown_signal
                << ", shutting down gracefully...\n";
    }
    server.stop();
    std::cerr << "[supd] shutdown complete.\n";
    return 0;
  } catch (const std::exception& e) {
    std::cerr << "[supd] fatal: " << e.what() << "\n";
    return 1;
  }
}
