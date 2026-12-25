#include "splm/server/blob_store.hpp"
#include "splm/server/http_server.hpp"
#include "splm/server/layer_store.hpp"
#include "splm/server/query_engine.hpp"
#include "splm/server/search_json.hpp"

#include <doctest/doctest.h>
#include <cstdlib>
#include <git2.h>
#include <httplib.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <iomanip>
#include <iostream>
#include <map>
#include <netinet/in.h>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

std::filesystem::path redis_test_repo();

namespace {

using namespace splm::server;

#if defined(__SANITIZE_ADDRESS__)
constexpr bool kUnderSanitizer = true;
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
constexpr bool kUnderSanitizer = true;
#else
constexpr bool kUnderSanitizer = false;
#endif
#else
constexpr bool kUnderSanitizer = false;
#endif

struct TempDir {
  std::filesystem::path path;
  explicit TempDir(const std::string& prefix) {
    auto pattern = (std::filesystem::temp_directory_path() /
                    (prefix + "_XXXXXX")).string();
    REQUIRE(::mkdtemp(pattern.data()) != nullptr);
    path = pattern;
  }
  ~TempDir() {
    std::error_code ec;
    std::filesystem::remove_all(path, ec);
  }
};

struct SimpleTreeNode {
  std::map<std::string, SimpleTreeNode> dirs;
  struct Leaf {
    git_oid oid{};
    git_filemode_t mode = GIT_FILEMODE_BLOB;
  };
  std::map<std::string, Leaf> files;
};

git_oid write_simple_tree(git_repository* repo, const SimpleTreeNode& node) {
  git_treebuilder* tb = nullptr;
  REQUIRE(git_treebuilder_new(&tb, repo, nullptr) == 0);
  for (const auto& [name, leaf] : node.files) {
    REQUIRE(git_treebuilder_insert(nullptr, tb, name.c_str(), &leaf.oid,
                                   leaf.mode) == 0);
  }
  for (const auto& [name, child] : node.dirs) {
    const git_oid child_oid = write_simple_tree(repo, child);
    REQUIRE(git_treebuilder_insert(nullptr, tb, name.c_str(), &child_oid,
                                   GIT_FILEMODE_TREE) == 0);
  }
  git_oid tree_oid{};
  REQUIRE(git_treebuilder_write(&tree_oid, tb) == 0);
  git_treebuilder_free(tb);
  return tree_oid;
}

git_oid commit_file_map(git_repository* repo,
                        const std::string& ref_name,
                        const std::map<std::string, std::string>& files,
                        const git_oid* parent_commit_oid = nullptr) {
  SimpleTreeNode root;
  for (const auto& [path, content] : files) {
    git_oid blob_oid{};
    REQUIRE(git_blob_create_from_buffer(&blob_oid, repo, content.data(),
                                        content.size()) == 0);
    SimpleTreeNode* cur = &root;
    size_t start = 0;
    while (true) {
      const size_t slash = path.find('/', start);
      if (slash == std::string::npos) {
        cur->files[path.substr(start)] =
            SimpleTreeNode::Leaf{blob_oid, GIT_FILEMODE_BLOB};
        break;
      }
      cur = &cur->dirs[path.substr(start, slash - start)];
      start = slash + 1u;
    }
  }

  const git_oid tree_oid = write_simple_tree(repo, root);
  git_tree* tree = nullptr;
  REQUIRE(git_tree_lookup(&tree, repo, &tree_oid) == 0);

  git_signature* sig = nullptr;
  REQUIRE(git_signature_new(&sig, "SPLM P5", "p5@splm.local", 1700005000, 0) ==
          0);

  git_commit* parent_commit = nullptr;
  const git_commit* parents[1] = {nullptr};
  size_t parent_count = 0;
  if (parent_commit_oid != nullptr) {
    REQUIRE(git_commit_lookup(&parent_commit, repo, parent_commit_oid) == 0);
    parents[0] = parent_commit;
    parent_count = 1;
  }

  git_oid commit_oid{};
  REQUIRE(git_commit_create(&commit_oid, repo, nullptr, sig, sig, "UTF-8",
                            ref_name.c_str(), tree, parent_count,
                            parent_count ? parents : nullptr) == 0);

  git_reference* ref = nullptr;
  REQUIRE(git_reference_create(&ref, repo, ref_name.c_str(), &commit_oid, 1,
                               "create ref") == 0);

  git_reference_free(ref);
  if (parent_commit != nullptr) git_commit_free(parent_commit);
  git_signature_free(sig);
  git_tree_free(tree);
  return commit_oid;
}

std::unique_ptr<httplib::Client> make_client(int port) {
  auto cli = std::make_unique<httplib::Client>("127.0.0.1", port);
  cli->set_tcp_nodelay(true);
  cli->set_connection_timeout(5, 0);
  cli->set_read_timeout(10, 0);
  cli->set_write_timeout(10, 0);
  return cli;
}

double percentile(std::vector<double> values, double pct) {
  if (values.empty()) return 0.0;
  std::sort(values.begin(), values.end());
  const double idx = (pct / 100.0) * static_cast<double>(values.size() - 1u);
  const size_t lo = static_cast<size_t>(idx);
  const size_t hi = std::min(values.size() - 1u, lo + 1u);
  const double frac = idx - static_cast<double>(lo);
  return values[lo] * (1.0 - frac) + values[hi] * frac;
}

}  // namespace

TEST_CASE("P5: parse_listen_address covers host:port, :port, IPv6, errors") {
  std::string host;
  int port = -1;

  parse_listen_address("0.0.0.0:6070", host, port);
  CHECK(host == "0.0.0.0");
  CHECK(port == 6070);

  parse_listen_address(":6070", host, port);
  CHECK(host == "0.0.0.0");
  CHECK(port == 6070);

  parse_listen_address("127.0.0.1:0", host, port);
  CHECK(host == "127.0.0.1");
  CHECK(port == 0);

  parse_listen_address("[::1]:8080", host, port);
  CHECK(host == "::1");
  CHECK(port == 8080);

  CHECK_THROWS_AS(parse_listen_address("", host, port), std::invalid_argument);
  CHECK_THROWS_AS(parse_listen_address("localhost", host, port),
                  std::invalid_argument);
  CHECK_THROWS_AS(parse_listen_address(":99999", host, port),
                  std::invalid_argument);
  CHECK_THROWS_AS(parse_listen_address(":abc", host, port),
                  std::invalid_argument);
}

TEST_CASE("P5: HTTP server /healthz 503->200, /api/search, /api/list, /api/layers/*, /metrics") {
  git_libgit2_init();
  TempDir tmp("splm_p5_core");
  const auto bare_repo = tmp.path / "demo.git";
  const auto data_dir = tmp.path / "data";

  // Build synthetic git repo with v1 (base), v2 (delta), and v3 (built dynamically via HTTP).
  {
    git_repository* repo = nullptr;
    REQUIRE(git_repository_init(&repo, bare_repo.c_str(), /*is_bare=*/1) == 0);

    std::map<std::string, std::string> v1_files = {
        {"src/engine.c",
         "// header\n"
         "int searchEngineInit(int cap) {\n"
         "  return cap * 2;\n"
         "}\n"
         "int runLookup(void) {\n"
         "  return searchEngineInit(16);\n"
         "}\n"},
        {"src/util.py",
         "def helper():\n"
         "    return 'searchEngineInit'\n"},
        {"src/legacy.c",
         "// removed in v2\n"
         "int legacy_only_token(void) { return 42; }\n"},
    };
    for (int i = 0; i < 40; ++i) {
      v1_files["pkg/mod_" + std::to_string(i) + ".c"] =
          "int mod_fn_" + std::to_string(i) + "(void) { return " +
          std::to_string(i) + "; }\n";
    }
    const git_oid c1 = commit_file_map(repo, "refs/heads/v1", v1_files);

    auto v2_files = v1_files;
    v2_files.erase("src/legacy.c");
    v2_files["src/hotfix.c"] =
        "int hotfixPatchToken(void) {\n"
        "  return searchEngineInit(99);\n"
        "}\n";
    const git_oid c2 = commit_file_map(repo, "refs/heads/v2", v2_files, &c1);

    auto v3_files = v2_files;
    v3_files["src/dynamic_v3.c"] =
        "int dynamicLayerBuiltLive(void) {\n"
        "  return 1337;\n"
        "}\n";
    (void)commit_file_map(repo, "refs/heads/v3", v3_files, &c2);
    git_repository_free(repo);
  }

  // Pre-build base layer v1 and delta layer v2 on disk before starting HttpServer.
  {
    auto store = BlobStore::open(data_dir);
    auto cat = LayerCatalog::open(*store, data_dir);
    (void)cat->build_base_layer(bare_repo, "demo", "v1.0", "refs/heads/v1",
                                "demo_v1");
    (void)cat->build_delta_layer(bare_repo, "demo_v1", "v2.0", "refs/heads/v2",
                                 "demo_v2");
  }

  // Create a `.writing` sentinel file to test fail-closed 409 on incomplete layer.
  {
    std::ofstream out(data_dir / "layers" / "demo_incomplete.writing",
                      std::ios::binary);
    out << "PARTIAL";
  }

  // Use a promise/future gate in `before_initial_load_hook` to deterministically
  // observe `/healthz` returning 503 while starting and 200 once ready!
  std::promise<void> release_load;
  auto release_fut = release_load.get_future().share();
  std::promise<void> hook_entered;
  auto hook_entered_fut = hook_entered.get_future();
  bool released = false;
  auto release_once = [&]() {
    if (!released) {
      released = true;
      release_load.set_value();
    }
  };

  ServerConfig cfg;
  cfg.listen_host = "127.0.0.1";
  cfg.listen_port = 0;
  cfg.data_dir = data_dir;
  cfg.before_initial_load_hook = [&]() {
    hook_entered.set_value();
    release_fut.wait();
  };

  HttpServer server(cfg);
  server.start();
  const int port = server.bound_port();
  REQUIRE(port > 0);
  REQUIRE(hook_entered_fut.wait_for(std::chrono::seconds(5)) ==
          std::future_status::ready);

  auto cli = make_client(port);

  // 1. GET /healthz returns 503 while starting!
  {
    auto res = cli->Get("/healthz");
    REQUIRE(res);
    CHECK(res->status == 503);
    const auto j = nlohmann::json::parse(res->body);
    CHECK(j["status"] == "starting");

    // `/api/search` also fails closed with 503 while starting!
    auto sres = cli->Post("/api/search", R"({"Q":"searchEngineInit"})",
                          "application/json");
    REQUIRE(sres);
    CHECK(sres->status == 503);
    CHECK(sres->get_header_value("Retry-After") == "1");
  }

  // Release initial load -> wait for Ready -> GET /healthz returns 200!
  release_once();
  REQUIRE(server.wait_until_ready(std::chrono::seconds(10)));
  {
    auto res = cli->Get("/healthz");
    REQUIRE(res);
    CHECK(res->status == 200);
    const auto j = nlohmann::json::parse(res->body);
    CHECK(j["status"] == "ready");
    CHECK(j["layers"] == 2u);
  }

  // 2. POST /api/list matches exact Section 2.2 schema.
  {
    auto res = cli->Post("/api/list", "{}", "application/json");
    REQUIRE(res);
    CHECK(res->status == 200);
    const auto j = nlohmann::json::parse(res->body);
    REQUIRE(j.contains("List"));
    REQUIRE(j["List"]["Repos"].size() == 1u);
    const auto& r0 = j["List"]["Repos"][0];
    CHECK(r0["Repository"]["Name"] == "demo");
    REQUIRE(r0["Repository"]["Branches"].size() == 2u);
    CHECK(r0["Repository"]["Branches"][0]["Name"] == "v1.0");
    CHECK(r0["Repository"]["Branches"][0]["Version"].get<std::string>().size() ==
          40u);
    CHECK(r0["Repository"]["Branches"][1]["Name"] == "v2.0");
    CHECK(r0["Stats"]["Documents"].get<uint64_t>() == 43u);
  }

  // 3. POST /api/search: Scoped query, Native Scope, Whole=true (hit & 0-hit),
  //    ChunkMatches=true, 409 layer_not_ready, 400 invalid_query.
  {
    // Scoped query across loaded repo/branch
    auto r1 = cli->Post(
        "/api/search",
        R"({"Q":"repo:^demo$ branch:^v2\\.0$ hotfixPatchToken"})",
        "application/json");
    REQUIRE(r1);
    CHECK(r1->status == 200);
    const auto j1 = nlohmann::json::parse(r1->body);
    REQUIRE(j1["Result"]["Files"].size() == 1u);
    CHECK(j1["Result"]["Files"][0]["FileName"] == "src/hotfix.c");
    CHECK(j1["Result"]["Files"][0]["Branches"] == nlohmann::json({"v2.0"}));

    // Native Scope mode [demo_v1, demo_v2]
    auto r2 = cli->Post(
        "/api/search",
        R"({"Q":"searchEngineInit","Scope":{"repo":"demo","layers":["demo_v1","demo_v2"]}})",
        "application/json");
    REQUIRE(r2);
    CHECK(r2->status == 200);
    const auto j2 = nlohmann::json::parse(r2->body);
    CHECK(j2["Result"]["FileCount"].get<uint64_t>() == 3u);

    // Whole=true HIT -> base64 Content matches exact file bytes
    auto r3 = cli->Post(
        "/api/search",
        R"({"Q":"lang:python searchEngineInit","Opts":{"Whole":true},"Scope":{"repo":"demo","layers":["demo_v1"]}})",
        "application/json");
    REQUIRE(r3);
    CHECK(r3->status == 200);
    const auto j3 = nlohmann::json::parse(r3->body);
    REQUIRE(j3["Result"]["Files"].size() == 1u);
    const auto decoded =
        base64_decode(j3["Result"]["Files"][0]["Content"].get<std::string>());
    REQUIRE(decoded.has_value());
    CHECK(*decoded == "def helper():\n    return 'searchEngineInit'\n");

    // Whole=true 0-HIT -> non-empty exact JSON!
    auto r4 = cli->Post(
        "/api/search",
        R"({"Q":"ZERO_HIT_TOKEN_XYZ_999","Opts":{"Whole":true},"Scope":{"repo":"demo","layers":["demo_v1"]}})",
        "application/json");
    REQUIRE(r4);
    CHECK(r4->status == 200);
    CHECK(!r4->body.empty());
    CHECK(nlohmann::json::parse(r4->body) ==
          nlohmann::json::parse(
              R"({"Result":{"Files":[],"MatchCount":0,"FileCount":0}})"));

    // ChunkMatches=true with NumContextLines=1
    auto r5 = cli->Post(
        "/api/search",
        R"({"Q":"file:^src/engine\\.c$ searchEngineInit","Opts":{"ChunkMatches":true,"NumContextLines":1},"Scope":{"repo":"demo","layers":["demo_v1"]}})",
        "application/json");
    REQUIRE(r5);
    CHECK(r5->status == 200);
    const auto j5 = nlohmann::json::parse(r5->body);
    REQUIRE(j5["Result"]["Files"].size() == 1u);
    CHECK(j5["Result"]["Files"][0].contains("ChunkMatches"));
    CHECK(!j5["Result"]["Files"][0].contains("LineMatches"));
    REQUIRE(!j5["Result"]["Files"][0]["ChunkMatches"].empty());

    // 409 layer_not_ready on missing layer
    auto r6 = cli->Post(
        "/api/search",
        R"({"Q":"searchEngineInit","Scope":{"repo":"demo","layers":["demo_v1","no_such_layer"]}})",
        "application/json");
    REQUIRE(r6);
    CHECK(r6->status == 409);
    CHECK(nlohmann::json::parse(r6->body) ==
          nlohmann::json({{"error", "layer_not_ready"},
                          {"layer", "no_such_layer"}}));

    // 409 layer_not_ready on `.writing` layer
    auto r7 = cli->Post(
        "/api/search",
        R"({"Q":"searchEngineInit","Scope":{"repo":"demo","layers":["demo_incomplete"]}})",
        "application/json");
    REQUIRE(r7);
    CHECK(r7->status == 409);
    CHECK(nlohmann::json::parse(r7->body) ==
          nlohmann::json({{"error", "layer_not_ready"},
                          {"layer", "demo_incomplete"}}));

    // 400 invalid_query on bad regex & malformed JSON
    auto r8 = cli->Post("/api/search", R"({"Q":"(unclosed"})",
                        "application/json");
    REQUIRE(r8);
    CHECK(r8->status == 400);
    CHECK(nlohmann::json::parse(r8->body)["error"] == "invalid_query");

    auto r9 = cli->Post("/api/search", "{not json", "application/json");
    REQUIRE(r9);
    CHECK(r9->status == 400);
    CHECK(nlohmann::json::parse(r9->body)["error"] == "invalid_query");
  }

  // 4. Dynamic layer management: /api/layers/build while search queries run
  //    concurrently (zero query blocking!), /api/layers/unload (refuse parent
  //    without cascade -> 409; succeed with cascade:true), /api/layers/load!
  {
    std::atomic<bool> build_done{false};
    std::atomic<int> search_errors{0};
    std::atomic<int> search_ok{0};
    std::vector<double> concurrent_search_ms;
    std::mutex lat_mu;

    std::thread search_driver([&]() {
      auto scli = make_client(port);
      while (!build_done.load(std::memory_order_acquire) ||
             search_ok.load(std::memory_order_relaxed) < 10) {
        const auto t0 = std::chrono::steady_clock::now();
        auto r = scli->Post(
            "/api/search",
            R"({"Q":"searchEngineInit","Scope":{"repo":"demo","layers":["demo_v1","demo_v2"]}})",
            "application/json");
        const auto t1 = std::chrono::steady_clock::now();
        if (!r || r->status != 200) {
          search_errors.fetch_add(1, std::memory_order_relaxed);
        } else {
          search_ok.fetch_add(1, std::memory_order_relaxed);
          const double ms =
              std::chrono::duration<double, std::milli>(t1 - t0).count();
          std::lock_guard<std::mutex> lk(lat_mu);
          concurrent_search_ms.push_back(ms);
        }
      }
    });

    const nlohmann::json build_req = {
        {"type", "delta"},
        {"git_dir", bare_repo.string()},
        {"label", "v3.0"},
        {"commit", "refs/heads/v3"},
        {"layer_id", "demo_v3"},
        {"parent_layer_id", "demo_v2"},
    };
    auto bres = cli->Post("/api/layers/build", build_req.dump(),
                          "application/json");
    build_done.store(true, std::memory_order_release);
    search_driver.join();

    REQUIRE(bres);
    CHECK(bres->status == 200);
    const auto bj = nlohmann::json::parse(bres->body);
    CHECK(bj["status"] == "built");
    CHECK(bj["layer_id"] == "demo_v3");
    CHECK(bj["changed_files"] == 1u);
    CHECK(search_errors.load() == 0);
    CHECK(search_ok.load() >= 10);

    // Verify the dynamically built layer is immediately searchable!
    auto qv3 = cli->Post(
        "/api/search",
        R"({"Q":"dynamicLayerBuiltLive","Scope":{"repo":"demo","layers":["demo_v1","demo_v2","demo_v3"]}})",
        "application/json");
    REQUIRE(qv3);
    CHECK(qv3->status == 200);
    CHECK(nlohmann::json::parse(qv3->body)["Result"]["FileCount"] == 1u);

    // Unload parent `demo_v1` WITHOUT cascade -> refused with HTTP 409!
    auto u_refuse = cli->Post(
        "/api/layers/unload",
        R"({"layer_id":"demo_v1","cascade":false})", "application/json");
    REQUIRE(u_refuse);
    CHECK(u_refuse->status == 409);
    CHECK(nlohmann::json::parse(u_refuse->body)["error"] ==
          "layer_has_dependents");

    // Unload `demo_v2` WITH cascade:true -> removes demo_v2 and demo_v3 cleanly!
    auto u_casc = cli->Post(
        "/api/layers/unload",
        R"({"layer_id":"demo_v2","cascade":true})", "application/json");
    REQUIRE(u_casc);
    CHECK(u_casc->status == 200);
    const auto uj = nlohmann::json::parse(u_casc->body);
    CHECK(uj["removed"] == nlohmann::json({"demo_v2", "demo_v3"}));

    // Querying unloaded layer fails closed with 409!
    auto q_gone = cli->Post(
        "/api/search",
        R"({"Q":"dynamicLayerBuiltLive","Scope":{"repo":"demo","layers":["demo_v1","demo_v2","demo_v3"]}})",
        "application/json");
    REQUIRE(q_gone);
    CHECK(q_gone->status == 409);

    // Reload `demo_v2` and `demo_v3` via `/api/layers/load` without restart!
    auto l2 = cli->Post("/api/layers/load", R"({"layer_id":"demo_v2"})",
                        "application/json");
    REQUIRE(l2);
    CHECK(l2->status == 200);
    auto l3 = cli->Post("/api/layers/load", R"({"layer_id":"demo_v3"})",
                        "application/json");
    REQUIRE(l3);
    CHECK(l3->status == 200);

    // Query works again!
    auto q_back = cli->Post(
        "/api/search",
        R"({"Q":"dynamicLayerBuiltLive","Scope":{"repo":"demo","layers":["demo_v1","demo_v2","demo_v3"]}})",
        "application/json");
    REQUIRE(q_back);
    CHECK(q_back->status == 200);
    CHECK(nlohmann::json::parse(q_back->body)["Result"]["FileCount"] == 1u);

    // Async build test: unload+delete demo_v3, then rebuild with `"async": true`
    auto u3 = cli->Post(
        "/api/layers/unload",
        R"({"layer_id":"demo_v3","cascade":false,"delete_files":true})",
        "application/json");
    REQUIRE(u3);
    CHECK(u3->status == 200);

    nlohmann::json async_req = build_req;
    async_req["async"] = true;
    auto ares = cli->Post("/api/layers/build", async_req.dump(),
                          "application/json");
    REQUIRE(ares);
    CHECK(ares->status == 202);
    const auto aj = nlohmann::json::parse(ares->body);
    const std::string job_id = aj["job_id"].get<std::string>();
    REQUIRE(!job_id.empty());

    bool completed = false;
    for (int attempt = 0; attempt < 200; ++attempt) {
      auto jres = cli->Get("/api/layers/jobs/" + job_id);
      REQUIRE(jres);
      CHECK(jres->status == 200);
      const auto jj = nlohmann::json::parse(jres->body);
      if (jj["status"] == "completed") {
        completed = true;
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    CHECK(completed);
  }

  // 5. GET /metrics validates Prometheus text exposition format & values!
  {
    auto mres = cli->Get("/metrics");
    REQUIRE(mres);
    CHECK(mres->status == 200);
    CHECK(mres->get_header_value("Content-Type")
              .find("text/plain; version=0.0.4") == 0u);
    const std::string& body = mres->body;
    CHECK(body.find("splm_grep_query_duration_seconds_bucket{kind=\"literal\",le=\"0.001\"}") !=
          std::string::npos);
    CHECK(body.find("splm_grep_query_duration_seconds_bucket{kind=\"literal\",le=\"+Inf\"}") !=
          std::string::npos);
    CHECK(body.find("splm_grep_query_duration_seconds_bucket{kind=\"whole\",le=\"+Inf\"}") !=
          std::string::npos);
    CHECK(body.find("splm_grep_queries_in_flight 0\n") != std::string::npos);
    CHECK(body.find("splm_grep_layers_loaded 3\n") != std::string::npos);
    CHECK(body.find("splm_grep_bytes_mapped ") != std::string::npos);
    CHECK(body.find("splm_grep_rss_bytes ") != std::string::npos);
    CHECK(body.find("splm_grep_errors_total{kind=\"400\"} ") !=
          std::string::npos);
    CHECK(body.find("splm_grep_errors_total{kind=\"409\"} ") !=
          std::string::npos);
    CHECK(body.find("splm_grep_errors_total{kind=\"503\"} ") !=
          std::string::npos);
  }

  server.stop();
  git_libgit2_shutdown();
}

TEST_CASE("P5: Bearer token auth, concurrency 503, timeout 504, and RSS budget 507") {
  git_libgit2_init();
  TempDir tmp("splm_p5_limits");
  const auto bare_repo = tmp.path / "demo.git";
  const auto data_dir = tmp.path / "data";
  const auto token_file = tmp.path / "auth.token";

  {
    std::ofstream out(token_file);
    out << "super-secret-splm-token-42\n";
  }

  {
    git_repository* repo = nullptr;
    REQUIRE(git_repository_init(&repo, bare_repo.c_str(), 1) == 0);
    std::map<std::string, std::string> files;
    for (int i = 0; i < 64; ++i) {
      files["src/file_" + std::to_string(i) + ".c"] =
          "int shared_token_" + std::to_string(i) + "(void) { return " +
          std::to_string(i) + "; }\n";
    }
    const git_oid c1 = commit_file_map(repo, "refs/heads/v1", files);
    files["src/extra.c"] = "int extra_layer_token(void) { return 7; }\n";
    (void)commit_file_map(repo, "refs/heads/v2", files, &c1);
    git_repository_free(repo);
  }

  {
    auto store = BlobStore::open(data_dir);
    auto cat = LayerCatalog::open(*store, data_dir);
    (void)cat->build_base_layer(bare_repo, "demo", "v1", "refs/heads/v1",
                                "lim_v1");
    (void)cat->build_delta_layer(bare_repo, "lim_v1", "v2", "refs/heads/v2",
                                 "lim_v2");
  }

  // Subtest A: Bearer token auth via --auth-token-file
  SUBCASE("Bearer token authentication guards /api/* while /healthz stays open") {
    ServerConfig cfg;
    cfg.listen_host = "127.0.0.1";
    cfg.listen_port = 0;
    cfg.data_dir = data_dir;
    cfg.auth_token_file = token_file;

    HttpServer server(cfg);
    server.start();
    REQUIRE(server.wait_until_ready());
    auto cli = make_client(server.bound_port());

    // /healthz stays open without auth
    auto hz = cli->Get("/healthz");
    REQUIRE(hz);
    CHECK(hz->status == 200);

    // Missing token -> 401
    auto no_auth =
        cli->Post("/api/search", R"({"Q":"shared_token_0"})", "application/json");
    REQUIRE(no_auth);
    CHECK(no_auth->status == 401);

    // Wrong token -> 401
    httplib::Headers bad_hdr = {{"Authorization", "Bearer wrong-token"}};
    auto bad_auth = cli->Post("/api/search", bad_hdr,
                              R"({"Q":"shared_token_0"})", "application/json");
    REQUIRE(bad_auth);
    CHECK(bad_auth->status == 401);

    // Wrong scheme -> 401
    httplib::Headers basic_hdr = {{"Authorization", "Basic dXNlcjpwYXNz"}};
    auto basic_auth = cli->Post("/api/list", basic_hdr, "{}", "application/json");
    REQUIRE(basic_auth);
    CHECK(basic_auth->status == 401);

    // Valid Bearer token -> 200 on /api/search & /api/list
    httplib::Headers ok_hdr = {
        {"Authorization", "Bearer super-secret-splm-token-42"}};
    auto ok_search = cli->Post("/api/search", ok_hdr,
                               R"({"Q":"shared_token_0"})", "application/json");
    REQUIRE(ok_search);
    CHECK(ok_search->status == 200);
    CHECK(nlohmann::json::parse(ok_search->body)["Result"]["FileCount"] == 1u);

    auto ok_list = cli->Post("/api/list", ok_hdr, "{}", "application/json");
    REQUIRE(ok_list);
    CHECK(ok_list->status == 200);

    // Metrics recorded 401 errors
    auto mres = cli->Get("/metrics");
    REQUIRE(mres);
    CHECK(mres->body.find("splm_grep_errors_total{kind=\"401\"} 3\n") !=
          std::string::npos);

    server.stop();
  }

  // Subtest B: Concurrency limit (max_concurrent_queries=1, max_queued_queries=0) -> 503 + Retry-After
  SUBCASE("Concurrency saturation returns 503 with Retry-After header") {
    std::promise<void> in_query;
    auto in_query_fut = in_query.get_future();
    std::promise<void> release_query;
    auto release_query_fut = release_query.get_future().share();
    std::atomic<bool> hooked_once{false};

    ServerConfig cfg;
    cfg.listen_host = "127.0.0.1";
    cfg.listen_port = 0;
    cfg.data_dir = data_dir;
    cfg.max_concurrent_queries = 1;
    cfg.max_queued_queries = 0;
    cfg.before_query_exec_hook = [&]() {
      if (!hooked_once.exchange(true)) {
        in_query.set_value();
        release_query_fut.wait();
      }
    };

    HttpServer server(cfg);
    server.start();
    REQUIRE(server.wait_until_ready());
    const int port = server.bound_port();

    std::future<int> req1_status = std::async(std::launch::async, [port]() {
      auto c1 = make_client(port);
      auto r = c1->Post("/api/search", R"({"Q":"shared_token_0"})",
                        "application/json");
      return r ? r->status : -1;
    });

    REQUIRE(in_query_fut.wait_for(std::chrono::seconds(5)) ==
            std::future_status::ready);

    // Second concurrent query must be rejected immediately with 503 + Retry-After!
    auto c2 = make_client(port);
    auto r2 = c2->Post("/api/search", R"({"Q":"shared_token_1"})",
                       "application/json");
    release_query.set_value();

    REQUIRE(r2);
    CHECK(r2->status == 503);
    CHECK(r2->get_header_value("Retry-After") == "1");
    CHECK(nlohmann::json::parse(r2->body)["error"] == "server_busy");
    CHECK(req1_status.get() == 200);

    server.stop();
  }

  // Subtest C: Per-request timeout returns 504 with TimedOut:true & Partial:true
  SUBCASE("Query timeout returns 504 with TimedOut and Partial flags") {
    ServerConfig cfg;
    cfg.listen_host = "127.0.0.1";
    cfg.listen_port = 0;
    cfg.data_dir = data_dir;
    cfg.query_timeout_ms = 5;
    cfg.before_query_exec_hook = []() {
      std::this_thread::sleep_for(std::chrono::milliseconds(15));
    };

    HttpServer server(cfg);
    server.start();
    REQUIRE(server.wait_until_ready());
    auto cli = make_client(server.bound_port());

    auto res =
        cli->Post("/api/search", R"({"Q":"shared_token_0"})", "application/json");
    REQUIRE(res);
    CHECK(res->status == 504);
    const auto j = nlohmann::json::parse(res->body);
    REQUIRE(j.contains("Result"));
    CHECK(j["Result"]["TimedOut"] == true);
    CHECK(j["Result"]["Partial"] == true);

    auto mres = cli->Get("/metrics");
    REQUIRE(mres);
    CHECK(mres->body.find("splm_grep_errors_total{kind=\"504\"} 1\n") !=
          std::string::npos);

    server.stop();
  }

  // Subtest D: RSS budget enforcement (max_rss_mb=1) refuses /api/layers/load with 507
  SUBCASE("RSS budget refuses /api/layers/load with 507 memory_budget_exceeded") {
    ServerConfig cfg;
    cfg.listen_host = "127.0.0.1";
    cfg.listen_port = 0;
    cfg.data_dir = data_dir;
    cfg.max_rss_mb = 1;  // 1 MiB — always below running process RSS!

    HttpServer server(cfg);
    server.start();
    REQUIRE(server.wait_until_ready());
    auto cli = make_client(server.bound_port());

    // Unload lim_v2 so we can attempt to reload it under max_rss_mb=1.
    auto ures = cli->Post("/api/layers/unload", R"({"layer_id":"lim_v2"})",
                          "application/json");
    REQUIRE(ures);
    CHECK(ures->status == 200);

    auto lres = cli->Post("/api/layers/load", R"({"layer_id":"lim_v2"})",
                          "application/json");
    REQUIRE(lres);
    CHECK(lres->status == 507);
    const auto lj = nlohmann::json::parse(lres->body);
    CHECK(lj["error"] == "memory_budget_exceeded");
    CHECK(lj["limit_mb"] == 1u);
    CHECK(lj["rss_mb"].get<double>() >= 1.0);

    auto mres = cli->Get("/metrics");
    REQUIRE(mres);
    CHECK(mres->body.find("splm_grep_errors_total{kind=\"507\"} 1\n") !=
          std::string::npos);

    server.stop();
  }

  git_libgit2_shutdown();
}

TEST_CASE("P5: 50-concurrent-client stress test + slow-reading TCP client on redis/redis") {
  const auto redis_bare = redis_test_repo();

  git_libgit2_init();
  TempDir tmp("splm_p5_redis50");
  const auto data_dir = tmp.path / "data";

  // Build redis 7.2.5 base + 7.2.6 delta.
  {
    auto store = BlobStore::open(data_dir);
    auto cat = LayerCatalog::open(*store, data_dir);
    (void)cat->build_base_layer(redis_bare, "redis", "7.2.5", "refs/tags/7.2.5",
                                "redis_7_2_5");
    (void)cat->build_delta_layer(redis_bare, "redis_7_2_5", "7.2.6",
                                 "refs/tags/7.2.6", "redis_7_2_6");
  }

  ServerConfig cfg;
  cfg.listen_host = "127.0.0.1";
  cfg.listen_port = 0;
  cfg.data_dir = data_dir;
  cfg.query_timeout_ms = 10000;
  if constexpr (kUnderSanitizer) {
    cfg.queue_wait_ms = 2000;
  }

  HttpServer server(cfg);
  server.start();
  REQUIRE(server.wait_until_ready(std::chrono::seconds(30)));
  const int port = server.bound_port();

  // Warmup 1 request to ensure OS page cache & thread pool are initialized.
  {
    auto wcli = make_client(port);
    auto wres = wcli->Post(
        "/api/search",
        R"({"Q":"dictCreate","Scope":{"repo":"redis","layers":["redis_7_2_5","redis_7_2_6"]}})",
        "application/json");
    REQUIRE(wres);
    REQUIRE(wres->status == 200);
  }

  // Launch a simulated slow-reading TCP socket client that sends a large
  // Whole=true search request and intentionally delays reading bytes from the
  // socket while all 50 concurrent fast clients hammer the server!
  std::atomic<bool> slow_connected{false};
  std::atomic<bool> stress_done{false};
  std::atomic<bool> slow_received_ok{false};

  std::thread slow_client([&]() {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return;
    struct sockaddr_in addr {};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<uint16_t>(port));
    ::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    if (::connect(fd, reinterpret_cast<struct sockaddr*>(&addr),
                  sizeof(addr)) != 0) {
      ::close(fd);
      return;
    }

    // Shrink socket receive buffer so the server's write blocks/stalls if
    // the response is large, simulating a truly slow-reading TCP peer.
    int rcvbuf = 4096;
    ::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));

    const std::string body =
        R"({"Q":"dictCreate","Opts":{"Whole":true,"MaxDocDisplayCount":50},"Scope":{"repo":"redis","layers":["redis_7_2_5","redis_7_2_6"]}})";
    const std::string raw_req =
        "POST /api/search HTTP/1.1\r\n"
        "Host: 127.0.0.1\r\n"
        "Content-Type: application/json\r\n"
        "Connection: close\r\n"
        "Content-Length: " +
        std::to_string(body.size()) + "\r\n\r\n" + body;

    // Send first half, signal connected, wait briefly, then send second half
    // and intentionally stall reading while the 50-client stress runs!
    const size_t half = raw_req.size() / 2u;
    (void)::send(fd, raw_req.data(), half, 0);
    slow_connected.store(true, std::memory_order_release);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    (void)::send(fd, raw_req.data() + half, raw_req.size() - half, 0);

    // Wait until the 50-client burst completes before draining the socket!
    while (!stress_done.load(std::memory_order_acquire)) {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    // Drain response slowly and verify HTTP 200 header received cleanly.
    std::string resp_head;
    char buf[4096];
    while (true) {
      const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
      if (n <= 0) break;
      if (resp_head.size() < 256u) {
        resp_head.append(buf, static_cast<size_t>(n));
      }
    }
    ::close(fd);
    if (resp_head.find("HTTP/1.1 200") != std::string::npos) {
      slow_received_ok.store(true, std::memory_order_release);
    }
  });

  while (!slow_connected.load(std::memory_order_acquire)) {
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }

  // Section-0 literal queries against redis 7.2.5 + 7.2.6 delta.
  const std::vector<std::string> bodies = {
      R"({"Q":"dictCreate","Scope":{"repo":"redis","layers":["redis_7_2_5","redis_7_2_6"]}})",
      R"({"Q":"aeCreateEventLoop","Scope":{"repo":"redis","layers":["redis_7_2_5","redis_7_2_6"]}})",
      R"({"Q":"dictFind file:\\.c$","Scope":{"repo":"redis","layers":["redis_7_2_5","redis_7_2_6"]}})",
      R"({"Q":"RARE_SENTINEL_99999","Scope":{"repo":"redis","layers":["redis_7_2_5","redis_7_2_6"]}})",
      R"({"Q":"PoolCache","Scope":{"repo":"redis","layers":["redis_7_2_5","redis_7_2_6"]}})",
  };

  constexpr int kNumClients = 50;
  constexpr int kReqsPerClient = kUnderSanitizer ? 6 : 12;

  std::vector<std::vector<double>> per_client_ms(kNumClients);
  std::atomic<int> error_count{0};
  std::atomic<int> ready_clients{0};
  std::atomic<bool> go{false};

  std::vector<std::thread> clients;
  clients.reserve(kNumClients);
  for (int c = 0; c < kNumClients; ++c) {
    clients.emplace_back([&, c]() {
      auto cli = make_client(port);
      cli->set_keep_alive(true);
      // Pre-establish the keep-alive TCP connection (matching wrk/hey -c 50).
      auto pre = cli->Get("/healthz");
      if (!pre || pre->status != 200) {
        error_count.fetch_add(1, std::memory_order_relaxed);
      }
      per_client_ms[c].reserve(kReqsPerClient);
      ready_clients.fetch_add(1, std::memory_order_release);
      while (!go.load(std::memory_order_acquire)) {
        std::this_thread::yield();
      }
      for (int r = 0; r < kReqsPerClient; ++r) {
        const std::string& body =
            bodies[static_cast<size_t>((c + r) % static_cast<int>(bodies.size()))];
        const auto t0 = std::chrono::steady_clock::now();
        auto res = cli->Post("/api/search", body, "application/json");
        const auto t1 = std::chrono::steady_clock::now();
        if (!res || res->status != 200) {
          error_count.fetch_add(1, std::memory_order_relaxed);
        } else {
          const double ms =
              std::chrono::duration<double, std::milli>(t1 - t0).count();
          per_client_ms[c].push_back(ms);
        }
      }
    });
  }

  while (ready_clients.load(std::memory_order_acquire) < kNumClients) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }

  const auto wall_start = std::chrono::steady_clock::now();
  go.store(true, std::memory_order_release);
  for (auto& th : clients) th.join();
  const auto wall_end = std::chrono::steady_clock::now();

  stress_done.store(true, std::memory_order_release);
  slow_client.join();

  std::vector<double> all_ms;
  all_ms.reserve(kNumClients * kReqsPerClient);
  for (const auto& v : per_client_ms) {
    all_ms.insert(all_ms.end(), v.begin(), v.end());
  }

  const double wall_sec =
      std::chrono::duration<double>(wall_end - wall_start).count();
  const double qps =
      wall_sec > 0.0 ? static_cast<double>(all_ms.size()) / wall_sec : 0.0;
  const double p50 = percentile(all_ms, 50.0);
  const double p95 = percentile(all_ms, 95.0);
  const double p99 = percentile(all_ms, 99.0);
  const double rss_mb =
      static_cast<double>(current_rss_bytes()) / (1024.0 * 1024.0);

  std::cout << std::fixed << std::setprecision(2)
            << "[P5 50-Client Stress] total_reqs=" << all_ms.size()
            << " errors=" << error_count.load()
            << " p50=" << p50 << "ms p95=" << p95 << "ms p99=" << p99 << "ms"
            << " qps=" << qps << " rss=" << rss_mb << " MiB"
            << " slow_client_ok=" << (slow_received_ok.load() ? "true" : "false")
            << "\n";

  CHECK(error_count.load() == 0);
  CHECK(all_ms.size() == static_cast<size_t>(kNumClients * kReqsPerClient));
  CHECK(slow_received_ok.load() == true);
  if (!kUnderSanitizer) {
    const double p99_limit_ms =
        (std::getenv("CI") != nullptr) ? 150.0 : 30.0;
    CHECK(p99 <= p99_limit_ms);
    CHECK(rss_mb < 1024.0);
  }

  server.stop();
  git_libgit2_shutdown();
}
