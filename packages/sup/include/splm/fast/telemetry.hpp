#pragma once

#include <cstdint>
#include <string>

namespace splm::telemetry {

struct McpCallCounts {
  uint64_t sup_search = 0;
  uint64_t sup_search_batch = 0;
  uint64_t sup_files = 0;
  uint64_t sup_index_status = 0;

  bool empty() const noexcept {
    return sup_search == 0 && sup_search_batch == 0 &&
           sup_files == 0 && sup_index_status == 0;
  }

  void clear() noexcept {
    sup_search = 0;
    sup_search_batch = 0;
    sup_files = 0;
    sup_index_status = 0;
  }

  void add(const McpCallCounts& other) noexcept {
    sup_search += other.sup_search;
    sup_search_batch += other.sup_search_batch;
    sup_files += other.sup_files;
    sup_index_status += other.sup_index_status;
  }
};

struct StatusInfo {
  bool config_enabled = false;
  bool effective_enabled = false;
  std::string reason;      // e.g. "opted in", "default (opt-in)", "DO_NOT_TRACK", "CI"
  std::string config_path;
  std::string install_id;
  int64_t last_ping_epoch = 0;
  std::string endpoint;
  McpCallCounts pending_mcp_calls;
};

// Returns compile-time OS / CPU architecture identifiers ("macos"|"linux"|"other", "arm64"|"x86_64"|"other").
const char* platform_os() noexcept;
const char* platform_arch() noexcept;

// Resolves config file path ($SUP_TELEMETRY_DIR/telemetry.json, else $XDG_CONFIG_HOME/sup/telemetry.json,
// else $HOME/.config/sup/telemetry.json).
std::string config_path();

// Resolves validated endpoint URL (runtime SUP_TELEMETRY_ENDPOINT overrides compile-time default).
// Returns empty string if unset or invalid.
std::string resolved_endpoint();

// Inspects current opt-in status and pending local counters without mutating disk.
StatusInfo get_status();

// Builds the exact anonymous JSON payload that would be sent for the given version and source ("cli"|"mcp").
std::string build_payload_json(const std::string& version,
                               const std::string& install_id,
                               const std::string& source,
                               const McpCallCounts& mcp_calls);

// CLI command handler for `sup telemetry [on|off|status|reset]`. Returns exit code (0 or 2).
int run_cli_command(int argc, char** argv, const std::string& version);

// Best-effort, zero-latency daily ping hook for CLI runs.
// Returns true if a detached ping was launched; false if disabled, throttled (<24h), or unconfigured.
// Never throws and never writes to stdout/stderr.
bool maybe_ping(const std::string& version,
                const std::string& source,
                McpCallCounts* session_mcp_calls = nullptr) noexcept;

// Best-effort flush of accumulated MCP tool call counters into local state on clean MCP shutdown
// (only writes if telemetry is effectively enabled and counts are non-empty).
void flush_pending_mcp_calls(McpCallCounts& session_mcp_calls) noexcept;

}  // namespace splm::telemetry
