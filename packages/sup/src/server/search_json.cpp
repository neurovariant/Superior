#include "splm/server/search_json.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <map>
#include <re2/re2.h>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace splm::server {
namespace {

inline char lower_ascii_char(char c) noexcept {
  return (c >= 'A' && c <= 'Z') ? static_cast<char>(c + 32) : c;
}

std::string to_lower_ascii(std::string_view s) {
  std::string out(s.size(), '\0');
  for (size_t i = 0; i < s.size(); ++i) {
    out[i] = lower_ascii_char(s[i]);
  }
  return out;
}

bool eq_ci_ascii(std::string_view a, std::string_view b) noexcept {
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); ++i) {
    if (lower_ascii_char(a[i]) != lower_ascii_char(b[i])) return false;
  }
  return true;
}

bool starts_with_ci_ascii(std::string_view s, std::string_view prefix) noexcept {
  if (s.size() < prefix.size()) return false;
  return eq_ci_ascii(s.substr(0, prefix.size()), prefix);
}

// Evaluates only repo:/branch: predicates on a QueryNode for `/api/list`
// filtering. Non-repo/branch leaves evaluate to `true` (optimistic) so queries
// like `repo:redis dictCreate` still match repo `redis`.
enum class TriBool : uint8_t { False = 0, True = 1, Unknown = 2 };

TriBool eval_list_node(const QueryNode& node,
                       std::string_view repo,
                       std::string_view label) {
  switch (node.kind) {
    case QueryNodeKind::Const:
      return node.const_value ? TriBool::True : TriBool::False;
    case QueryNodeKind::Repo: {
      re2::RE2::Options ro;
      ro.set_log_errors(false);
      re2::RE2 re(re2::StringPiece(node.pattern.data(), node.pattern.size()), ro);
      if (!re.ok()) return TriBool::False;
      return re2::RE2::PartialMatch(re2::StringPiece(repo.data(), repo.size()), re)
                 ? TriBool::True
                 : TriBool::False;
    }
    case QueryNodeKind::Branch: {
      if (node.branch_is_regex) {
        re2::RE2::Options ro;
        ro.set_log_errors(false);
        re2::RE2 re(re2::StringPiece(node.pattern.data(), node.pattern.size()), ro);
        if (!re.ok()) return TriBool::False;
        return re2::RE2::PartialMatch(
                   re2::StringPiece(label.data(), label.size()), re)
                   ? TriBool::True
                   : TriBool::False;
      }
      return (label.find(node.pattern) != std::string_view::npos)
                 ? TriBool::True
                 : TriBool::False;
    }
    case QueryNodeKind::Not: {
      if (node.children.empty()) return TriBool::Unknown;
      const TriBool inner = eval_list_node(node.children[0], repo, label);
      if (inner == TriBool::True) return TriBool::False;
      if (inner == TriBool::False) return TriBool::True;
      return TriBool::Unknown;
    }
    case QueryNodeKind::And: {
      bool any_unknown = false;
      for (const auto& ch : node.children) {
        const TriBool v = eval_list_node(ch, repo, label);
        if (v == TriBool::False) return TriBool::False;
        if (v == TriBool::Unknown) any_unknown = true;
      }
      return any_unknown ? TriBool::Unknown : TriBool::True;
    }
    case QueryNodeKind::Or: {
      bool any_unknown = false;
      for (const auto& ch : node.children) {
        const TriBool v = eval_list_node(ch, repo, label);
        if (v == TriBool::True) return TriBool::True;
        if (v == TriBool::Unknown) any_unknown = true;
      }
      return any_unknown ? TriBool::Unknown : TriBool::False;
    }
    case QueryNodeKind::Bare:
    case QueryNodeKind::Regex:
    case QueryNodeKind::Content:
    case QueryNodeKind::File:
    case QueryNodeKind::Sym:
    case QueryNodeKind::Lang:
      return TriBool::Unknown;
  }
  return TriBool::Unknown;
}

}  // namespace

std::string_view detect_language(std::string_view path) noexcept {
  if (path.empty()) return "";

  const size_t slash = path.rfind('/');
  const std::string_view base =
      (slash == std::string_view::npos) ? path : path.substr(slash + 1u);
  if (base.empty()) return "";

  // Special exact / prefix basenames.
  if (eq_ci_ascii(base, "makefile") || eq_ci_ascii(base, "gnumakefile") ||
      eq_ci_ascii(base, "bsdmakefile")) {
    return "Makefile";
  }
  if (eq_ci_ascii(base, "cmakelists.txt")) {
    return "CMake";
  }
  if (eq_ci_ascii(base, "dockerfile") ||
      starts_with_ci_ascii(base, "dockerfile.")) {
    return "Dockerfile";
  }
  if (eq_ci_ascii(base, "rakefile") || eq_ci_ascii(base, "gemfile")) {
    return "Ruby";
  }

  const size_t dot = base.rfind('.');
  if (dot == std::string_view::npos || dot + 1u >= base.size()) {
    return "";
  }
  const std::string_view ext = base.substr(dot + 1u);

  // Extension dispatch (ASCII case-insensitive).
  if (eq_ci_ascii(ext, "c") || eq_ci_ascii(ext, "h")) return "C";
  if (eq_ci_ascii(ext, "cc") || eq_ci_ascii(ext, "cpp") ||
      eq_ci_ascii(ext, "cxx") || eq_ci_ascii(ext, "c++") ||
      eq_ci_ascii(ext, "hpp") || eq_ci_ascii(ext, "hh") ||
      eq_ci_ascii(ext, "hxx") || eq_ci_ascii(ext, "h++") ||
      eq_ci_ascii(ext, "ipp") || eq_ci_ascii(ext, "tpp") ||
      eq_ci_ascii(ext, "inl")) {
    return "C++";
  }
  if (eq_ci_ascii(ext, "py") || eq_ci_ascii(ext, "pyi") ||
      eq_ci_ascii(ext, "pyw")) {
    return "Python";
  }
  if (eq_ci_ascii(ext, "go")) return "Go";
  if (eq_ci_ascii(ext, "rs")) return "Rust";
  if (eq_ci_ascii(ext, "js") || eq_ci_ascii(ext, "mjs") ||
      eq_ci_ascii(ext, "cjs") || eq_ci_ascii(ext, "jsx")) {
    return "JavaScript";
  }
  if (eq_ci_ascii(ext, "ts") || eq_ci_ascii(ext, "mts") ||
      eq_ci_ascii(ext, "cts") || eq_ci_ascii(ext, "tsx")) {
    return "TypeScript";
  }
  if (eq_ci_ascii(ext, "java")) return "Java";
  if (eq_ci_ascii(ext, "sh") || eq_ci_ascii(ext, "bash") ||
      eq_ci_ascii(ext, "zsh") || eq_ci_ascii(ext, "ksh") ||
      eq_ci_ascii(ext, "fish")) {
    return "Shell";
  }
  if (eq_ci_ascii(ext, "mk") || eq_ci_ascii(ext, "mak")) return "Makefile";
  if (eq_ci_ascii(ext, "cmake")) return "CMake";
  if (eq_ci_ascii(ext, "md") || eq_ci_ascii(ext, "markdown") ||
      eq_ci_ascii(ext, "mdown")) {
    return "Markdown";
  }
  if (eq_ci_ascii(ext, "json") || eq_ci_ascii(ext, "jsonl")) return "JSON";
  if (eq_ci_ascii(ext, "yml") || eq_ci_ascii(ext, "yaml")) return "YAML";
  if (eq_ci_ascii(ext, "html") || eq_ci_ascii(ext, "htm") ||
      eq_ci_ascii(ext, "xhtml")) {
    return "HTML";
  }
  if (eq_ci_ascii(ext, "css") || eq_ci_ascii(ext, "scss") ||
      eq_ci_ascii(ext, "sass") || eq_ci_ascii(ext, "less")) {
    return "CSS";
  }
  if (eq_ci_ascii(ext, "rb") || eq_ci_ascii(ext, "rake") ||
      eq_ci_ascii(ext, "gemspec")) {
    return "Ruby";
  }
  if (eq_ci_ascii(ext, "php")) return "PHP";
  if (eq_ci_ascii(ext, "pl") || eq_ci_ascii(ext, "pm")) return "Perl";
  if (eq_ci_ascii(ext, "lua")) return "Lua";
  if (eq_ci_ascii(ext, "tcl")) return "Tcl";
  if (eq_ci_ascii(ext, "sql")) return "SQL";
  if (eq_ci_ascii(ext, "xml") || eq_ci_ascii(ext, "xsd") ||
      eq_ci_ascii(ext, "xsl") || eq_ci_ascii(ext, "svg") ||
      eq_ci_ascii(ext, "plist")) {
    return "XML";
  }
  if (eq_ci_ascii(ext, "toml")) return "TOML";
  if (eq_ci_ascii(ext, "proto")) return "Protocol Buffer";
  if (eq_ci_ascii(ext, "swift")) return "Swift";
  if (eq_ci_ascii(ext, "kt") || eq_ci_ascii(ext, "kts")) return "Kotlin";
  if (eq_ci_ascii(ext, "cs")) return "C#";
  if (eq_ci_ascii(ext, "dockerfile")) return "Dockerfile";
  if (eq_ci_ascii(ext, "m")) return "Objective-C";
  if (eq_ci_ascii(ext, "mm")) return "Objective-C++";
  if (eq_ci_ascii(ext, "s") || eq_ci_ascii(ext, "asm")) return "Assembly";
  if (eq_ci_ascii(ext, "txt") || eq_ci_ascii(ext, "rst")) return "Text";

  return "";
}

std::optional<std::string_view> canonicalize_language(
    std::string_view lang_query) noexcept {
  if (lang_query.empty()) return std::nullopt;
  const std::string q = to_lower_ascii(lang_query);

  if (q == "c") return "C";
  if (q == "c++" || q == "cpp" || q == "cxx" || q == "cc") return "C++";
  if (q == "python" || q == "py") return "Python";
  if (q == "go" || q == "golang") return "Go";
  if (q == "rust" || q == "rs") return "Rust";
  if (q == "javascript" || q == "js") return "JavaScript";
  if (q == "typescript" || q == "ts") return "TypeScript";
  if (q == "java") return "Java";
  if (q == "shell" || q == "sh" || q == "bash" || q == "zsh") return "Shell";
  if (q == "makefile" || q == "make") return "Makefile";
  if (q == "cmake") return "CMake";
  if (q == "markdown" || q == "md") return "Markdown";
  if (q == "json") return "JSON";
  if (q == "yaml" || q == "yml") return "YAML";
  if (q == "html" || q == "htm") return "HTML";
  if (q == "css" || q == "scss") return "CSS";
  if (q == "ruby" || q == "rb") return "Ruby";
  if (q == "php") return "PHP";
  if (q == "perl" || q == "pl") return "Perl";
  if (q == "lua") return "Lua";
  if (q == "tcl") return "Tcl";
  if (q == "sql") return "SQL";
  if (q == "xml") return "XML";
  if (q == "toml") return "TOML";
  if (q == "proto" || q == "protobuf" || q == "protocol buffer") {
    return "Protocol Buffer";
  }
  if (q == "swift") return "Swift";
  if (q == "kotlin" || q == "kt") return "Kotlin";
  if (q == "c#" || q == "csharp" || q == "cs") return "C#";
  if (q == "dockerfile" || q == "docker") return "Dockerfile";
  if (q == "objective-c" || q == "objc") return "Objective-C";
  if (q == "objective-c++" || q == "objcpp") return "Objective-C++";
  if (q == "assembly" || q == "asm") return "Assembly";
  if (q == "text" || q == "txt") return "Text";
  return std::nullopt;
}

std::string base64_encode(std::string_view raw) {
  static constexpr char kAlphabet[] =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  const size_t n = raw.size();
  if (n == 0u) return {};

  std::string out;
  out.resize(((n + 2u) / 3u) * 4u);
  size_t i = 0;
  size_t o = 0;
  while (i + 3u <= n) {
    const uint32_t v =
        (static_cast<uint32_t>(static_cast<uint8_t>(raw[i])) << 16u) |
        (static_cast<uint32_t>(static_cast<uint8_t>(raw[i + 1u])) << 8u) |
        static_cast<uint32_t>(static_cast<uint8_t>(raw[i + 2u]));
    out[o++] = kAlphabet[(v >> 18u) & 0x3Fu];
    out[o++] = kAlphabet[(v >> 12u) & 0x3Fu];
    out[o++] = kAlphabet[(v >> 6u) & 0x3Fu];
    out[o++] = kAlphabet[v & 0x3Fu];
    i += 3u;
  }
  const size_t rem = n - i;
  if (rem == 1u) {
    const uint32_t v =
        static_cast<uint32_t>(static_cast<uint8_t>(raw[i])) << 16u;
    out[o++] = kAlphabet[(v >> 18u) & 0x3Fu];
    out[o++] = kAlphabet[(v >> 12u) & 0x3Fu];
    out[o++] = '=';
    out[o++] = '=';
  } else if (rem == 2u) {
    const uint32_t v =
        (static_cast<uint32_t>(static_cast<uint8_t>(raw[i])) << 16u) |
        (static_cast<uint32_t>(static_cast<uint8_t>(raw[i + 1u])) << 8u);
    out[o++] = kAlphabet[(v >> 18u) & 0x3Fu];
    out[o++] = kAlphabet[(v >> 12u) & 0x3Fu];
    out[o++] = kAlphabet[(v >> 6u) & 0x3Fu];
    out[o++] = '=';
  }
  return out;
}

std::optional<std::string> base64_decode(std::string_view b64) {
  if (b64.empty()) return std::string{};
  if ((b64.size() & 3u) != 0u) return std::nullopt;

  auto decode_char = [](unsigned char c) noexcept -> int {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return 26 + (c - 'a');
    if (c >= '0' && c <= '9') return 52 + (c - '0');
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
  };

  size_t out_len = (b64.size() / 4u) * 3u;
  if (b64.back() == '=') --out_len;
  if (b64.size() >= 2u && b64[b64.size() - 2u] == '=') --out_len;

  std::string out;
  out.reserve(out_len);

  for (size_t i = 0; i < b64.size(); i += 4u) {
    const unsigned char c0 = static_cast<unsigned char>(b64[i]);
    const unsigned char c1 = static_cast<unsigned char>(b64[i + 1u]);
    const unsigned char c2 = static_cast<unsigned char>(b64[i + 2u]);
    const unsigned char c3 = static_cast<unsigned char>(b64[i + 3u]);

    const int v0 = decode_char(c0);
    const int v1 = decode_char(c1);
    if (v0 < 0 || v1 < 0) return std::nullopt;

    const bool pad2 = (c2 == '=');
    const bool pad3 = (c3 == '=');
    if ((pad2 || pad3) && (i + 4u != b64.size())) return std::nullopt;
    if (pad2 && !pad3) return std::nullopt;

    const int v2 = pad2 ? 0 : decode_char(c2);
    const int v3 = pad3 ? 0 : decode_char(c3);
    if (v2 < 0 || v3 < 0) return std::nullopt;

    const uint32_t triple = (static_cast<uint32_t>(v0) << 18u) |
                            (static_cast<uint32_t>(v1) << 12u) |
                            (static_cast<uint32_t>(v2) << 6u) |
                            static_cast<uint32_t>(v3);

    out.push_back(static_cast<char>((triple >> 16u) & 0xFFu));
    if (!pad2) {
      out.push_back(static_cast<char>((triple >> 8u) & 0xFFu));
    }
    if (!pad3) {
      out.push_back(static_cast<char>(triple & 0xFFu));
    }
  }
  return out;
}

SearchRequest parse_search_request(const nlohmann::json& req_json) {
  if (!req_json.is_object()) {
    throw std::invalid_argument("search request must be a JSON object");
  }

  SearchRequest req;
  if (req_json.contains("Q")) {
    if (!req_json["Q"].is_string()) {
      throw std::invalid_argument("'Q' must be a string");
    }
    req.query = req_json["Q"].get<std::string>();
  } else if (req_json.contains("q")) {
    if (!req_json["q"].is_string()) {
      throw std::invalid_argument("'q' must be a string");
    }
    req.query = req_json["q"].get<std::string>();
  } else {
    throw std::invalid_argument("missing required field 'Q'");
  }

  const nlohmann::json* opts_j = nullptr;
  if (req_json.contains("Opts") && !req_json["Opts"].is_null()) {
    opts_j = &req_json["Opts"];
  } else if (req_json.contains("opts") && !req_json["opts"].is_null()) {
    opts_j = &req_json["opts"];
  }
  if (opts_j != nullptr) {
    if (!opts_j->is_object()) {
      throw std::invalid_argument("'Opts' must be a JSON object");
    }
    if (opts_j->contains("NumContextLines")) {
      const auto& v = (*opts_j)["NumContextLines"];
      if (!v.is_number_integer() || v.get<int64_t>() < 0) {
        throw std::invalid_argument("'NumContextLines' must be a non-negative integer");
      }
      req.options.num_context_lines = static_cast<uint32_t>(v.get<int64_t>());
    }
    if (opts_j->contains("MaxDocDisplayCount")) {
      const auto& v = (*opts_j)["MaxDocDisplayCount"];
      if (!v.is_number_integer() || v.get<int64_t>() < 0) {
        throw std::invalid_argument(
            "'MaxDocDisplayCount' must be a non-negative integer");
      }
      req.options.max_doc_display_count = static_cast<uint32_t>(v.get<int64_t>());
    }
    if (opts_j->contains("Whole")) {
      if (!(*opts_j)["Whole"].is_boolean()) {
        throw std::invalid_argument("'Whole' must be a boolean");
      }
      req.options.whole = (*opts_j)["Whole"].get<bool>();
    }
    if (opts_j->contains("ChunkMatches")) {
      if (!(*opts_j)["ChunkMatches"].is_boolean()) {
        throw std::invalid_argument("'ChunkMatches' must be a boolean");
      }
      req.options.chunk_matches = (*opts_j)["ChunkMatches"].get<bool>();
    }
    if (opts_j->contains("Explain")) {
      if (!(*opts_j)["Explain"].is_boolean()) {
        throw std::invalid_argument("'Explain' must be a boolean");
      }
      req.options.explain = (*opts_j)["Explain"].get<bool>();
    } else if (opts_j->contains("explain")) {
      if (!(*opts_j)["explain"].is_boolean()) {
        throw std::invalid_argument("'explain' must be a boolean");
      }
      req.options.explain = (*opts_j)["explain"].get<bool>();
    }
  }

  if (req_json.contains("Explain") && !req_json["Explain"].is_null()) {
    if (!req_json["Explain"].is_boolean()) {
      throw std::invalid_argument("'Explain' must be a boolean");
    }
    req.options.explain = req_json["Explain"].get<bool>();
  } else if (req_json.contains("explain") && !req_json["explain"].is_null()) {
    if (!req_json["explain"].is_boolean()) {
      throw std::invalid_argument("'explain' must be a boolean");
    }
    req.options.explain = req_json["explain"].get<bool>();
  }

  const nlohmann::json* scope_j = nullptr;
  if (req_json.contains("Scope") && !req_json["Scope"].is_null()) {
    scope_j = &req_json["Scope"];
  } else if (req_json.contains("scope") && !req_json["scope"].is_null()) {
    scope_j = &req_json["scope"];
  }
  if (scope_j != nullptr) {
    if (!scope_j->is_object()) {
      throw std::invalid_argument("'Scope' must be a JSON object");
    }
    NativeScope scope;
    if (scope_j->contains("Repo") && (*scope_j)["Repo"].is_string()) {
      scope.repo = (*scope_j)["Repo"].get<std::string>();
    } else if (scope_j->contains("repo") && (*scope_j)["repo"].is_string()) {
      scope.repo = (*scope_j)["repo"].get<std::string>();
    }
    const nlohmann::json* layers_j = nullptr;
    if (scope_j->contains("Layers")) {
      layers_j = &(*scope_j)["Layers"];
    } else if (scope_j->contains("layers")) {
      layers_j = &(*scope_j)["layers"];
    }
    if (layers_j == nullptr || !layers_j->is_array() || layers_j->empty()) {
      throw std::invalid_argument("'Scope.Layers' must be a non-empty string array");
    }
    for (const auto& item : *layers_j) {
      if (!item.is_string()) {
        throw std::invalid_argument("'Scope.Layers' elements must be strings");
      }
      scope.layers.push_back(item.get<std::string>());
    }
    req.scope = std::move(scope);
  }

  return req;
}

nlohmann::json format_search_response_json(const SearchResult& result,
                                           const SearchOptions& opts) {
  nlohmann::json files_arr = nlohmann::json::array();

  for (const FileMatchResult& fm : result.files) {
    nlohmann::json fj = nlohmann::json::object();
    fj["FileName"] = fm.file_name;
    fj["Repository"] = fm.repository;
    fj["Branches"] = fm.branches;
    fj["Language"] = fm.language;
    fj["Score"] = fm.score;
    fj["Checksum"] = sha_to_hex(fm.blob_sha);

    if (opts.chunk_matches) {
      nlohmann::json chunks = nlohmann::json::array();
      for (const ChunkMatchResult& cm : fm.chunk_matches) {
        nlohmann::json cj = nlohmann::json::object();
        cj["Content"] = base64_encode(cm.content);
        cj["BestLineMatch"] = cm.best_line_match;
        cj["ContentStart"] = nlohmann::json{{"LineNumber", cm.content_start_line}};
        cj["Score"] = cm.score;
        chunks.push_back(std::move(cj));
      }
      fj["ChunkMatches"] = std::move(chunks);
    } else {
      nlohmann::json lines = nlohmann::json::array();
      for (const LineMatchResult& lm : fm.line_matches) {
        nlohmann::json lj = nlohmann::json::object();
        lj["Line"] = base64_encode(lm.line);
        lj["LineNumber"] = lm.line_number;
        lj["Score"] = lm.score;
        if (opts.num_context_lines > 0u) {
          lj["Before"] = base64_encode(lm.before);
          lj["After"] = base64_encode(lm.after);
        }
        lines.push_back(std::move(lj));
      }
      fj["LineMatches"] = std::move(lines);
    }

    if (opts.whole) {
      fj["Content"] = base64_encode(fm.whole_content);
    }

    files_arr.push_back(std::move(fj));
  }

  nlohmann::json res_obj = nlohmann::json::object();
  res_obj["Files"] = std::move(files_arr);
  res_obj["MatchCount"] = result.match_count;
  res_obj["FileCount"] = result.file_count;
  if (result.truncated) {
    res_obj["Truncated"] = true;
  }
  if (result.timed_out) {
    res_obj["TimedOut"] = true;
    res_obj["Partial"] = true;
  }
  if (result.explain.has_value()) {
    const QueryExplain& ex = *result.explain;
    res_obj["Explain"] = nlohmann::json{
        {"DurationUs", ex.duration_us},
        {"LayersConsulted", ex.layers_consulted},
        {"TotalVisibleDocs", ex.total_visible_docs},
        {"CandidateDocs", ex.candidate_docs},
        {"PruningRatio", ex.pruning_ratio},
        {"BlobsScanned", ex.blobs_scanned},
        {"BytesScanned", ex.bytes_scanned},
        {"CacheHits", ex.cache_hits},
        {"CacheMisses", ex.cache_misses},
        {"ThreadsUsed", ex.threads_used},
    };
  }

  return nlohmann::json{{"Result", std::move(res_obj)}};
}

std::string format_search_response(const SearchResult& result,
                                   const SearchOptions& opts) {
  return format_search_response_json(result, opts).dump();
}

nlohmann::json format_list_response_json(const LayerCatalog& catalog,
                                         std::string_view query) {
  std::optional<ParsedQuery> filter;
  if (!query.empty()) {
    // Trim whitespace; empty/whitespace query lists all repos.
    size_t s = 0;
    while (s < query.size() &&
           (query[s] == ' ' || query[s] == '\t' || query[s] == '\r' ||
            query[s] == '\n')) {
      ++s;
    }
    if (s < query.size()) {
      filter = parse_search_query(query);
    }
  }

  const auto layers = catalog.list_layers();

  struct RepoAgg {
    // Map branch label -> commit_sha (sorted lexicographically by branch name).
    std::map<std::string, std::string> branches;
    uint64_t max_documents = 0;
  };
  std::map<std::string, RepoAgg> by_repo;

  for (const auto& layer : layers) {
    if (filter.has_value()) {
      const TriBool v =
          eval_list_node(filter->root, layer->repo(), layer->label());
      if (v == TriBool::False) continue;
    }
    auto& agg = by_repo[layer->repo()];
    agg.branches[layer->label()] = layer->commit_sha();

    try {
      const ResolvedStack stack = catalog.resolve_stack_for_layer(layer->layer_id());
      const uint64_t vis = static_cast<uint64_t>(stack.visible_file_count());
      if (vis > agg.max_documents) agg.max_documents = vis;
    } catch (const LayerNotReadyError&) {
      // Incomplete parent chain: fall back to layer's own changed count.
      if (layer->num_changed() > agg.max_documents) {
        agg.max_documents = layer->num_changed();
      }
    }
  }

  nlohmann::json repos_arr = nlohmann::json::array();
  for (const auto& [repo_name, agg] : by_repo) {
    nlohmann::json branches_arr = nlohmann::json::array();
    for (const auto& [bname, ver] : agg.branches) {
      branches_arr.push_back(nlohmann::json{
          {"Name", bname},
          {"Version", ver},
      });
    }

    nlohmann::json entry = nlohmann::json{
        {"Repository",
         {
             {"Name", repo_name},
             {"Branches", std::move(branches_arr)},
         }},
        {"Stats",
         {
             {"Documents", agg.max_documents},
         }},
    };
    repos_arr.push_back(std::move(entry));
  }

  return nlohmann::json{{"List", {{"Repos", std::move(repos_arr)}}}};
}

std::string format_list_response(const LayerCatalog& catalog,
                                 std::string_view query) {
  return format_list_response_json(catalog, query).dump();
}

}  // namespace splm::server
