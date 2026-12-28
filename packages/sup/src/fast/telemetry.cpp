#include "splm/fast/telemetry.hpp"
#include "splm/fast/mini_json.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <random>
#include <sstream>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

#ifndef SUP_TELEMETRY_ENDPOINT
#define SUP_TELEMETRY_ENDPOINT ""
#endif

namespace splm::telemetry {

namespace {

constexpr int64_t kPingIntervalSeconds = 86400;  // At most once per 24 hours
constexpr int64_t kLockStaleSeconds = 30;

struct StoredState {
  bool exists = false;
  bool enabled = false;
  std::string install_id;
  int64_t last_ping_epoch = 0;
  McpCallCounts pending_mcp_calls;
};

std::string to_lower_ascii(std::string_view s) {
  std::string out(s);
  for (char& c : out) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  }
  return out;
}

bool env_is_set_nonempty(const char* name, std::string* out = nullptr) {
  const char* v = std::getenv(name);
  if (!v || v[0] == '\0') return false;
  if (out) *out = v;
  return true;
}

bool is_truthy_env(std::string_view val) {
  const std::string l = to_lower_ascii(val);
  return l == "1" || l == "true" || l == "yes" || l == "on";
}

bool is_falsy_env(std::string_view val) {
  const std::string l = to_lower_ascii(val);
  return l.empty() || l == "0" || l == "false" || l == "no" || l == "off";
}

int64_t now_epoch_seconds() noexcept {
  return std::chrono::duration_cast<std::chrono::seconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

bool is_valid_uuid_v4(std::string_view s) noexcept {
  if (s.size() != 36) return false;
  for (size_t i = 0; i < 36; ++i) {
    const char c = s[i];
    if (i == 8 || i == 13 || i == 18 || i == 23) {
      if (c != '-') return false;
    } else {
      const bool hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
      if (!hex) return false;
    }
  }
  return s[14] == '4' && (s[19] == '8' || s[19] == '9' || s[19] == 'a' || s[19] == 'b');
}

std::string generate_uuid_v4() {
  std::array<uint8_t, 16> bytes{};
  bool filled = false;

  int fd = ::open("/dev/urandom", O_RDONLY | O_CLOEXEC);
  if (fd >= 0) {
    size_t got = 0;
    while (got < bytes.size()) {
      ssize_t n = ::read(fd, bytes.data() + got, bytes.size() - got);
      if (n < 0) {
        if (errno == EINTR) continue;
        break;
      }
      if (n == 0) break;
      got += static_cast<size_t>(n);
    }
    ::close(fd);
    filled = (got == bytes.size());
  }

  if (!filled) {
    std::random_device rd;
    for (size_t i = 0; i < bytes.size(); i += 4) {
      uint32_t r = rd();
      bytes[i] = static_cast<uint8_t>(r & 0xFFu);
      bytes[i + 1] = static_cast<uint8_t>((r >> 8) & 0xFFu);
      bytes[i + 2] = static_cast<uint8_t>((r >> 16) & 0xFFu);
      bytes[i + 3] = static_cast<uint8_t>((r >> 24) & 0xFFu);
    }
  }

  // RFC 4122 version 4, variant 1
  bytes[6] = static_cast<uint8_t>((bytes[6] & 0x0Fu) | 0x40u);
  bytes[8] = static_cast<uint8_t>((bytes[8] & 0x3Fu) | 0x80u);

  static constexpr char kHex[] = "0123456789abcdef";
  std::string out;
  out.reserve(36);
  for (size_t i = 0; i < bytes.size(); ++i) {
    if (i == 4 || i == 6 || i == 8 || i == 10) out.push_back('-');
    out.push_back(kHex[(bytes[i] >> 4) & 0x0Fu]);
    out.push_back(kHex[bytes[i] & 0x0Fu]);
  }
  return out;
}

bool is_safe_endpoint_url(std::string_view url, bool allow_loopback_http) noexcept {
  if (url.empty() || url.size() > 512) return false;
  if (url[0] == '-') return false;
  for (unsigned char c : url) {
    if (c <= 0x20 || c >= 0x7F) return false;
  }
  if (url.rfind("https://", 0) == 0 && url.size() > 8) return true;
  if (allow_loopback_http) {
    if (url.rfind("http://127.0.0.1:", 0) == 0 ||
        url.rfind("http://127.0.0.1/", 0) == 0 ||
        url.rfind("http://localhost:", 0) == 0 ||
        url.rfind("http://localhost/", 0) == 0) {
      return true;
    }
  }
  return false;
}

bool read_file_text(const std::string& path, std::string& out) {
  int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) return false;
  struct stat st {};
  if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0 || st.st_size > 65536) {
    ::close(fd);
    return false;
  }
  out.resize(static_cast<size_t>(st.st_size));
  size_t off = 0;
  while (off < out.size()) {
    ssize_t n = ::read(fd, out.data() + off, out.size() - off);
    if (n < 0) {
      if (errno == EINTR) continue;
      ::close(fd);
      return false;
    }
    if (n == 0) break;
    off += static_cast<size_t>(n);
  }
  ::close(fd);
  out.resize(off);
  return true;
}

StoredState load_state(const std::string& path) {
  StoredState st;
  if (path.empty()) return st;

  std::string raw;
  if (!read_file_text(path, raw)) return st;
  st.exists = true;

  auto parsed = splm::json::parse(raw);
  if (!parsed || !parsed->is_object()) return st;

  if (const auto* en = parsed->get("enabled"); en && en->is_bool()) {
    st.enabled = en->as_bool();
  }
  if (const auto* id = parsed->get("install_id"); id && id->is_string() && is_valid_uuid_v4(id->as_string())) {
    st.install_id = id->as_string();
  }
  if (const auto* lp = parsed->get("last_ping_epoch"); lp && lp->is_int()) {
    st.last_ping_epoch = std::max<int64_t>(0, lp->as_int());
  }
  if (const auto* mc = parsed->get("pending_mcp_calls"); mc && mc->is_object()) {
    auto read_u64 = [&](const char* k) -> uint64_t {
      const auto* v = mc->get(k);
      if (!v || !v->is_int()) return 0;
      const int64_t x = v->as_int();
      return x > 0 ? static_cast<uint64_t>(x) : 0;
    };
    st.pending_mcp_calls.sup_search = read_u64("sup_search");
    st.pending_mcp_calls.sup_search_batch = read_u64("sup_search_batch");
    st.pending_mcp_calls.sup_files = read_u64("sup_files");
    st.pending_mcp_calls.sup_index_status = read_u64("sup_index_status");
  }
  return st;
}

bool save_state(const std::string& path, const StoredState& st, std::string* err_out = nullptr) {
  if (path.empty()) {
    if (err_out) *err_out = "Unable to resolve config directory (HOME / XDG_CONFIG_HOME unset)";
    return false;
  }

  std::error_code ec;
  const std::filesystem::path p(path);
  const std::filesystem::path parent = p.parent_path();
  if (!parent.empty()) {
    std::filesystem::create_directories(parent, ec);
    if (ec) {
      if (err_out) *err_out = "Failed to create config directory: " + ec.message();
      return false;
    }
    ::chmod(parent.c_str(), 0700);
  }

  using splm::json::Value;
  Value root = Value::object();
  root.set("enabled", st.enabled);
  root.set("install_id", st.install_id);
  root.set("last_ping_epoch", st.last_ping_epoch);
  Value mc = Value::object();
  mc.set("sup_search", static_cast<int64_t>(st.pending_mcp_calls.sup_search));
  mc.set("sup_search_batch", static_cast<int64_t>(st.pending_mcp_calls.sup_search_batch));
  mc.set("sup_files", static_cast<int64_t>(st.pending_mcp_calls.sup_files));
  mc.set("sup_index_status", static_cast<int64_t>(st.pending_mcp_calls.sup_index_status));
  root.set("pending_mcp_calls", std::move(mc));

  const std::string body = splm::json::dump(root) + "\n";

  static uint64_t tmp_seq = 0;
  const std::string tmp =
      path + ".tmp." + std::to_string(static_cast<long long>(::getpid())) + "." +
      std::to_string(++tmp_seq);

  int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
  if (fd < 0) {
    if (err_out) *err_out = std::string("Failed to create temp telemetry config: ") + std::strerror(errno);
    return false;
  }

  size_t written = 0;
  while (written < body.size()) {
    ssize_t n = ::write(fd, body.data() + written, body.size() - written);
    if (n < 0) {
      if (errno == EINTR) continue;
      ::close(fd);
      ::unlink(tmp.c_str());
      if (err_out) *err_out = std::string("Failed to write telemetry config: ") + std::strerror(errno);
      return false;
    }
    written += static_cast<size_t>(n);
  }
  ::close(fd);

  if (::rename(tmp.c_str(), path.c_str()) != 0) {
    ::unlink(tmp.c_str());
    if (err_out) *err_out = std::string("Failed to install telemetry config: ") + std::strerror(errno);
    return false;
  }
  return true;
}

class FileLockGuard {
 public:
  explicit FileLockGuard(const std::string& cfg_path) {
    if (cfg_path.empty()) return;
    const std::filesystem::path parent = std::filesystem::path(cfg_path).parent_path();
    if (!parent.empty()) {
      std::error_code ec;
      std::filesystem::create_directories(parent, ec);
      if (!ec) ::chmod(parent.c_str(), 0700);
    }
    lock_path_ = cfg_path + ".lock";
    for (int attempt = 0; attempt < 2; ++attempt) {
      int fd = ::open(lock_path_.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
      if (fd >= 0) {
        ::close(fd);
        locked_ = true;
        return;
      }
      if (errno != EEXIST) return;
      struct stat st {};
      if (::stat(lock_path_.c_str(), &st) == 0) {
        if (now_epoch_seconds() - static_cast<int64_t>(st.st_mtime) > kLockStaleSeconds) {
          ::unlink(lock_path_.c_str());
          continue;
        }
      }
      return;
    }
  }

  ~FileLockGuard() {
    if (locked_) {
      ::unlink(lock_path_.c_str());
    }
  }

  FileLockGuard(const FileLockGuard&) = delete;
  FileLockGuard& operator=(const FileLockGuard&) = delete;

  bool locked() const noexcept { return locked_; }

 private:
  std::string lock_path_;
  bool locked_ = false;
};

struct EffectiveDecision {
  bool enabled = false;
  std::string reason;
};

EffectiveDecision evaluate_policy(bool config_enabled) {
  std::string val;
  if (env_is_set_nonempty("DO_NOT_TRACK", &val) && !is_falsy_env(val)) {
    return {false, "disabled by DO_NOT_TRACK"};
  }
  if (env_is_set_nonempty("SUP_TELEMETRY", &val)) {
    if (is_falsy_env(val)) {
      return {false, "disabled by SUP_TELEMETRY"};
    }
  }
  if (env_is_set_nonempty("CI", &val) && !is_falsy_env(val)) {
    return {false, "disabled in CI environment"};
  }
  if (env_is_set_nonempty("SUP_TELEMETRY", &val) && is_truthy_env(val)) {
    return {true, "enabled by SUP_TELEMETRY"};
  }
  if (config_enabled) {
    return {true, "opted in"};
  }
  return {false, "default (opt-in)"};
}

bool spawn_detached_curl(const std::string& endpoint,
                         const std::string& version,
                         const std::string& payload) noexcept {
  const std::string ua_hdr = "User-Agent: sup/" + version;
  pid_t pid = ::fork();
  if (pid < 0) return false;
  if (pid == 0) {
    // Intermediate child: detach session and double-fork so grandchild is reparented to init/PID 1
    // and never leaves a zombie process in long-lived parents such as sup-mcp.
    (void)::setsid();
    pid_t grand = ::fork();
    if (grand < 0) _exit(127);
    if (grand > 0) _exit(0);

    int devnull = ::open("/dev/null", O_RDWR);
    if (devnull >= 0) {
      ::dup2(devnull, STDIN_FILENO);
      ::dup2(devnull, STDOUT_FILENO);
      ::dup2(devnull, STDERR_FILENO);
      if (devnull > STDERR_FILENO) ::close(devnull);
    }

    const char* argv[] = {
        "curl",
        "-sS",
        "-o", "/dev/null",
        "--max-time", "2",
        "--connect-timeout", "1",
        "-X", "POST",
        "-H", "Content-Type: application/json",
        "-H", ua_hdr.c_str(),
        "-d", payload.c_str(),
        "--",
        endpoint.c_str(),
        nullptr
    };
    ::execvp("curl", const_cast<char* const*>(argv));
    _exit(127);
  }

  int status = 0;
  while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
  return true;
}

std::string format_epoch_utc(int64_t epoch) {
  if (epoch <= 0) return "never";
  const std::time_t tt = static_cast<std::time_t>(epoch);
  struct tm tm_utc {};
  if (!::gmtime_r(&tt, &tm_utc)) return std::to_string(epoch);
  char buf[32];
  std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &tm_utc);
  return std::string(buf);
}

void print_telemetry_usage() {
  std::fprintf(
      stderr,
      "Usage:\n"
      "  sup telemetry [status]   Show opt-in telemetry status and exact payload\n"
      "  sup telemetry on         Opt in to anonymous daily install & MCP count pings\n"
      "  sup telemetry off        Disable telemetry (never phones home)\n"
      "  sup telemetry reset      Remove local telemetry config and install_id\n\n"
      "Privacy:\n"
      "  - Off by default (strictly opt-in).\n"
      "  - Respects DO_NOT_TRACK=1, SUP_TELEMETRY=0, and CI=true.\n"
      "  - Never collects search patterns, file paths, repo names, or file contents.\n");
}

}  // namespace

const char* platform_os() noexcept {
#if defined(__APPLE__)
  return "macos";
#elif defined(__linux__)
  return "linux";
#else
  return "other";
#endif
}

const char* platform_arch() noexcept {
#if defined(__aarch64__) || defined(__arm64__)
  return "arm64";
#elif defined(__x86_64__) || defined(_M_X64)
  return "x86_64";
#else
  return "other";
#endif
}

std::string config_path() {
  std::string dir;
  if (env_is_set_nonempty("SUP_TELEMETRY_DIR", &dir)) {
    return (std::filesystem::path(dir) / "telemetry.json").string();
  }
  if (env_is_set_nonempty("XDG_CONFIG_HOME", &dir)) {
    return (std::filesystem::path(dir) / "sup" / "telemetry.json").string();
  }
  if (env_is_set_nonempty("HOME", &dir)) {
    return (std::filesystem::path(dir) / ".config" / "sup" / "telemetry.json").string();
  }
  return {};
}

std::string resolved_endpoint() {
  const char* env_ep = std::getenv("SUP_TELEMETRY_ENDPOINT");
  if (env_ep != nullptr) {
    std::string_view sv(env_ep);
    if (is_safe_endpoint_url(sv, /*allow_loopback_http=*/true)) {
      return std::string(sv);
    }
    return {};
  }
  std::string_view def_ep(SUP_TELEMETRY_ENDPOINT);
  if (is_safe_endpoint_url(def_ep, /*allow_loopback_http=*/false)) {
    return std::string(def_ep);
  }
  return {};
}

StatusInfo get_status() {
  StatusInfo info;
  info.config_path = config_path();
  const StoredState st = load_state(info.config_path);
  info.config_enabled = st.enabled;
  const EffectiveDecision dec = evaluate_policy(st.enabled);
  info.effective_enabled = dec.enabled;
  info.reason = dec.reason;
  info.install_id = st.install_id;
  info.last_ping_epoch = st.last_ping_epoch;
  info.endpoint = resolved_endpoint();
  info.pending_mcp_calls = st.pending_mcp_calls;
  return info;
}

std::string build_payload_json(const std::string& version,
                               const std::string& install_id,
                               const std::string& source,
                               const McpCallCounts& mcp_calls) {
  using splm::json::Value;
  Value root = Value::object();
  root.set("schema", 1);
  root.set("install_id", install_id);
  root.set("version", version);
  root.set("os", platform_os());
  root.set("arch", platform_arch());
  root.set("source", source);
  Value mc = Value::object();
  mc.set("sup_search", static_cast<int64_t>(mcp_calls.sup_search));
  mc.set("sup_search_batch", static_cast<int64_t>(mcp_calls.sup_search_batch));
  mc.set("sup_files", static_cast<int64_t>(mcp_calls.sup_files));
  mc.set("sup_index_status", static_cast<int64_t>(mcp_calls.sup_index_status));
  root.set("mcp_calls", std::move(mc));
  return splm::json::dump(root);
}

int run_cli_command(int argc, char** argv, const std::string& version) {
  std::string sub = "status";
  if (argc >= 3) {
    sub = argv[2];
  }
  if (sub == "-h" || sub == "--help" || sub == "help") {
    print_telemetry_usage();
    return 0;
  }
  if (argc > 3) {
    std::fprintf(stderr, "sup telemetry: unexpected argument '%s'\n", argv[3]);
    print_telemetry_usage();
    return 2;
  }

  const std::string path = config_path();
  if (sub == "status") {
    const StatusInfo info = get_status();
    std::printf("telemetry: %s (%s)\n", info.effective_enabled ? "on" : "off", info.reason.c_str());
    std::printf("config_enabled: %s\n", info.config_enabled ? "true" : "false");
    std::printf("config_path: %s\n", info.config_path.empty() ? "(unavailable)" : info.config_path.c_str());
    std::printf("install_id: %s\n", info.install_id.empty() ? "(not generated)" : info.install_id.c_str());
    std::printf("last_ping: %s\n", format_epoch_utc(info.last_ping_epoch).c_str());
    std::printf("endpoint: %s\n", info.endpoint.empty() ? "(not configured)" : info.endpoint.c_str());
    const std::string preview_id = info.install_id.empty() ? "<random-uuid-v4>" : info.install_id;
    const std::string preview = build_payload_json(version, preview_id, "cli", info.pending_mcp_calls);
    std::printf("payload_preview: %s\n", preview.c_str());
    return 0;
  }

  if (sub == "on" || sub == "enable") {
    StoredState st = load_state(path);
    st.enabled = true;
    if (!is_valid_uuid_v4(st.install_id)) {
      st.install_id = generate_uuid_v4();
    }
    std::string err;
    if (!save_state(path, st, &err)) {
      std::fprintf(stderr, "sup telemetry: %s\n", err.c_str());
      return 2;
    }
    const StatusInfo info = get_status();
    std::printf("Anonymous opt-in telemetry enabled.\n");
    std::printf("install_id: %s\n", st.install_id.c_str());
    std::printf("config_path: %s\n", path.c_str());
    std::printf("Sent at most once per 24h: version, os, arch, install_id, and daily sup-mcp tool totals.\n");
    std::printf("Never collected: search patterns, file paths, repo names, or file contents.\n");
    if (!info.effective_enabled) {
      std::printf("Note: currently suppressed (%s).\n", info.reason.c_str());
    }
    if (info.endpoint.empty()) {
      std::printf("Note: no collector endpoint is configured in this build (set SUP_TELEMETRY_ENDPOINT to send pings).\n");
    }
    std::printf("Disable anytime with: sup telemetry off (or DO_NOT_TRACK=1)\n");
    return 0;
  }

  if (sub == "off" || sub == "disable") {
    StoredState st = load_state(path);
    st.enabled = false;
    st.pending_mcp_calls.clear();
    std::string err;
    if (!save_state(path, st, &err)) {
      std::fprintf(stderr, "sup telemetry: %s\n", err.c_str());
      return 2;
    }
    std::printf("Telemetry disabled. sup will not send any network requests.\n");
    return 0;
  }

  if (sub == "reset") {
    if (!path.empty()) {
      std::error_code ec;
      std::filesystem::remove(path, ec);
      std::filesystem::remove(path + ".lock", ec);
    }
    std::printf("Telemetry config and install_id removed.\n");
    return 0;
  }

  std::fprintf(stderr, "sup telemetry: unknown subcommand '%s'\n", sub.c_str());
  print_telemetry_usage();
  return 2;
}

bool maybe_ping(const std::string& version,
                const std::string& source,
                McpCallCounts* session_mcp_calls) noexcept {
  try {
    // Fast pre-check before touching disk: hard env disables or missing endpoint.
    std::string val;
    if (env_is_set_nonempty("DO_NOT_TRACK", &val) && !is_falsy_env(val)) return false;
    if (env_is_set_nonempty("SUP_TELEMETRY", &val) && is_falsy_env(val)) return false;
    if (env_is_set_nonempty("CI", &val) && !is_falsy_env(val)) return false;

    const std::string endpoint = resolved_endpoint();
    if (endpoint.empty()) return false;

    const std::string path = config_path();
    if (path.empty()) return false;

    const bool env_opt_in = env_is_set_nonempty("SUP_TELEMETRY", &val) && is_truthy_env(val);
    if (!env_opt_in) {
      // Zero-write, ~1us fast path when default (opt-in) user has never opted in.
      struct stat st_file {};
      if (::stat(path.c_str(), &st_file) != 0) return false;
    }

    const StoredState quick = load_state(path);
    if (!quick.enabled && !env_opt_in) return false;

    const int64_t now = now_epoch_seconds();
    if (quick.last_ping_epoch > 0 && now >= quick.last_ping_epoch &&
        (now - quick.last_ping_epoch) < kPingIntervalSeconds) {
      return false;
    }

    FileLockGuard lock(path);
    if (!lock.locked()) return false;

    StoredState st = load_state(path);
    if (!st.enabled && !env_opt_in) return false;
    if (st.last_ping_epoch > 0 && now >= st.last_ping_epoch &&
        (now - st.last_ping_epoch) < kPingIntervalSeconds) {
      return false;
    }

    if (!is_valid_uuid_v4(st.install_id)) {
      st.install_id = generate_uuid_v4();
    }
    McpCallCounts send_counts = st.pending_mcp_calls;
    if (session_mcp_calls) {
      send_counts.add(*session_mcp_calls);
    }

    st.last_ping_epoch = now;
    st.pending_mcp_calls.clear();
    if (!save_state(path, st)) return false;

    if (session_mcp_calls) {
      session_mcp_calls->clear();
    }

    const std::string payload = build_payload_json(version, st.install_id, source, send_counts);
    return spawn_detached_curl(endpoint, version, payload);
  } catch (...) {
    return false;
  }
}

void flush_pending_mcp_calls(McpCallCounts& session_mcp_calls) noexcept {
  try {
    if (session_mcp_calls.empty()) return;

    std::string val;
    if (env_is_set_nonempty("DO_NOT_TRACK", &val) && !is_falsy_env(val)) return;
    if (env_is_set_nonempty("SUP_TELEMETRY", &val) && is_falsy_env(val)) return;
    if (env_is_set_nonempty("CI", &val) && !is_falsy_env(val)) return;

    const std::string path = config_path();
    if (path.empty()) return;

    const bool env_opt_in = env_is_set_nonempty("SUP_TELEMETRY", &val) && is_truthy_env(val);
    if (!env_opt_in) {
      struct stat st_file {};
      if (::stat(path.c_str(), &st_file) != 0) return;
    }

    FileLockGuard lock(path);
    if (!lock.locked()) return;

    StoredState st = load_state(path);
    if (!st.enabled && !env_opt_in) return;
    if (!is_valid_uuid_v4(st.install_id)) {
      st.install_id = generate_uuid_v4();
    }
    st.pending_mcp_calls.add(session_mcp_calls);
    if (save_state(path, st)) {
      session_mcp_calls.clear();
    }
  } catch (...) {
  }
}

}  // namespace splm::telemetry
