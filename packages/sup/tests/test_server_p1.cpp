#include "splm/server/blob_store.hpp"
#include "splm/server/git_indexer.hpp"

#include <doctest/doctest.h>
#include <cstdlib>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <git2.h>
#include <iostream>
#include <map>
#include <random>
#include <sstream>
#include <string>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {

using namespace splm::server;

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

uint64_t dir_total_bytes(const std::filesystem::path& root) {
  uint64_t total = 0;
  std::error_code ec;
  for (const auto& entry :
       std::filesystem::recursive_directory_iterator(root, ec)) {
    if (entry.is_regular_file(ec)) {
      total += entry.file_size(ec);
    }
  }
  return total;
}

void corrupt_flip_byte(const std::filesystem::path& path, size_t offset) {
  std::fstream f(path, std::ios::in | std::ios::out | std::ios::binary);
  REQUIRE(f.good());
  f.seekg(static_cast<std::streamoff>(offset));
  char c = 0;
  f.read(&c, 1);
  REQUIRE(f.good());
  c = static_cast<char>(static_cast<unsigned char>(c) ^ 0x5Au);
  f.seekp(static_cast<std::streamoff>(offset));
  f.write(&c, 1);
  f.flush();
  REQUIRE(f.good());
}

void truncate_file_to(const std::filesystem::path& path, uintmax_t new_size) {
  std::filesystem::resize_file(path, new_size);
}

// Helper to build a synthetic bare git repository directly with libgit2.
struct SyntheticFileSpec {
  std::string path;  // May contain nested '/' components
  std::string content;
  git_filemode_t mode = GIT_FILEMODE_BLOB;
  bool is_submodule = false;
};

struct TreeNode {
  std::map<std::string, TreeNode> dirs;
  struct Leaf {
    git_oid oid{};
    git_filemode_t mode = GIT_FILEMODE_BLOB;
  };
  std::map<std::string, Leaf> files;
};

git_oid write_tree_recursive(git_repository* repo, const TreeNode& node) {
  git_treebuilder* tb = nullptr;
  REQUIRE(git_treebuilder_new(&tb, repo, nullptr) == 0);

  for (const auto& [name, leaf] : node.files) {
    REQUIRE(git_treebuilder_insert(nullptr, tb, name.c_str(), &leaf.oid,
                                   leaf.mode) == 0);
  }
  for (const auto& [name, child] : node.dirs) {
    git_oid child_oid = write_tree_recursive(repo, child);
    REQUIRE(git_treebuilder_insert(nullptr, tb, name.c_str(), &child_oid,
                                   GIT_FILEMODE_TREE) == 0);
  }

  git_oid tree_oid{};
  REQUIRE(git_treebuilder_write(&tree_oid, tb) == 0);
  git_treebuilder_free(tb);
  return tree_oid;
}

void create_synthetic_bare_repo(const std::filesystem::path& repo_path,
                                const std::string& tag_name,
                                const std::vector<SyntheticFileSpec>& files) {
  REQUIRE(git_libgit2_init() >= 0);

  git_repository* repo = nullptr;
  REQUIRE(git_repository_init(&repo, repo_path.c_str(), /*is_bare=*/1) == 0);

  TreeNode root;
  git_oid dummy_submod_oid{};
  REQUIRE(git_oid_fromstr(&dummy_submod_oid,
                          "1111111111111111111111111111111111111111") == 0);

  for (const auto& spec : files) {
    git_oid oid{};
    git_filemode_t mode = spec.mode;
    if (spec.is_submodule) {
      oid = dummy_submod_oid;
      mode = GIT_FILEMODE_COMMIT;
    } else {
      REQUIRE(git_blob_create_from_buffer(&oid, repo, spec.content.data(),
                                          spec.content.size()) == 0);
    }

    TreeNode* cur = &root;
    size_t start = 0;
    while (true) {
      const size_t slash = spec.path.find('/', start);
      if (slash == std::string::npos) {
        const std::string fname = spec.path.substr(start);
        cur->files[fname] = TreeNode::Leaf{oid, mode};
        break;
      }
      const std::string dname = spec.path.substr(start, slash - start);
      cur = &cur->dirs[dname];
      start = slash + 1u;
    }
  }

  const git_oid tree_oid = write_tree_recursive(repo, root);
  git_tree* tree = nullptr;
  REQUIRE(git_tree_lookup(&tree, repo, &tree_oid) == 0);

  git_signature* sig = nullptr;
  REQUIRE(git_signature_new(&sig, "SPLM Test", "test@splm.local", 1700000000,
                            0) == 0);

  git_oid commit_oid{};
  REQUIRE(git_commit_create(&commit_oid, repo, "HEAD", sig, sig, "UTF-8",
                            "synthetic test commit", tree, 0, nullptr) == 0);

  git_object* commit_obj = nullptr;
  REQUIRE(git_object_lookup(&commit_obj, repo, &commit_oid,
                            GIT_OBJECT_COMMIT) == 0);

  git_oid tag_oid{};
  REQUIRE(git_tag_create(&tag_oid, repo, tag_name.c_str(), commit_obj, sig,
                         "annotated tag", /*force=*/1) == 0);

  git_object_free(commit_obj);
  git_signature_free(sig);
  git_tree_free(tree);
  git_repository_free(repo);
  git_libgit2_shutdown();
}

// Run a child command with execvp (no shell escaping issues) and capture stdout.
int run_exec_capture(const std::vector<std::string>& args,
                     std::string& stdout_out) {
  int pipefd[2];
  if (::pipe(pipefd) != 0) return -1;

  const pid_t pid = ::fork();
  if (pid < 0) {
    ::close(pipefd[0]);
    ::close(pipefd[1]);
    return -1;
  }
  if (pid == 0) {
    ::close(pipefd[0]);
    ::dup2(pipefd[1], STDOUT_FILENO);
    ::close(pipefd[1]);
    std::vector<char*> argv;
    argv.reserve(args.size() + 1u);
    for (const auto& a : args) {
      argv.push_back(const_cast<char*>(a.c_str()));
    }
    argv.push_back(nullptr);
    ::execvp(argv[0], argv.data());
    ::_exit(127);
  }

  ::close(pipefd[1]);
  stdout_out.clear();
  std::array<char, 8192> buf{};
  while (true) {
    const ssize_t n = ::read(pipefd[0], buf.data(), buf.size());
    if (n < 0) {
      if (errno == EINTR) continue;
      break;
    }
    if (n == 0) break;
    stdout_out.append(buf.data(), static_cast<size_t>(n));
  }
  ::close(pipefd[0]);

  int status = 0;
  ::waitpid(pid, &status, 0);
  return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

std::vector<SearchHit> run_git_grep(const std::filesystem::path& bare_repo,
                                    const std::string& rev,
                                    const std::string& query) {
  std::string out;
  const int rc = run_exec_capture(
      {"git", "-C", bare_repo.string(), "grep", "-I", "-n", "-F", "--", query,
       rev},
      out);
  // git grep returns 0 on match, 1 on no match.
  REQUIRE((rc == 0 || rc == 1));

  std::vector<SearchHit> hits;
  const std::string prefix = rev + ":";
  size_t pos = 0;
  while (pos < out.size()) {
    const size_t nl = out.find('\n', pos);
    const size_t end = (nl == std::string::npos) ? out.size() : nl;
    const std::string_view line(out.data() + pos, end - pos);
    pos = (nl == std::string::npos) ? out.size() : (nl + 1u);

    if (line.size() <= prefix.size() ||
        line.substr(0, prefix.size()) != prefix) {
      continue;
    }
    const std::string_view rest = line.substr(prefix.size());
    const size_t c1 = rest.find(':');
    REQUIRE(c1 != std::string_view::npos);
    const size_t c2 = rest.find(':', c1 + 1u);
    REQUIRE(c2 != std::string_view::npos);

    SearchHit h;
    h.path = std::string(rest.substr(0, c1));
    h.line_number = static_cast<uint32_t>(
        std::stoul(std::string(rest.substr(c1 + 1u, c2 - c1 - 1u))));
    h.line_text = std::string(rest.substr(c2 + 1u));
    hits.push_back(std::move(h));
  }

  std::sort(hits.begin(), hits.end(),
            [](const SearchHit& a, const SearchHit& b) {
              if (a.path != b.path) return a.path < b.path;
              return a.line_number < b.line_number;
            });
  return hits;
}

}  // namespace

TEST_CASE("P1: File rules (size, binary, high-trigram, symlink, submodule, long path)") {
  TempDir work("splm_p1_rules");
  const auto bare_repo = work.path / "bare.git";
  const auto data_dir = work.path / "data";

  // Generate high-trigram printable ASCII file (> 60,000 distinct trigrams).
  std::string high_trigram_text;
  high_trigram_text.reserve(350000);
  {
    std::mt19937 rng(42);
    static constexpr char kAlphabet[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_+-/";
    constexpr size_t kAlphaLen = sizeof(kAlphabet) - 1u;
    for (int line = 0; line < 4000; ++line) {
      for (int c = 0; c < 80; ++c) {
        high_trigram_text.push_back(kAlphabet[rng() % kAlphaLen]);
      }
      high_trigram_text.push_back('\n');
    }
    high_trigram_text.append("HIGH_TRIGRAM_MARKER_XYZ987\n");
  }
  {
    std::vector<uint32_t> trigs;
    extract_unique_trigrams(high_trigram_text, trigs);
    CHECK(trigs.size() > 50000u);
  }

  // File strictly > 2 MiB (skipped) and file == 2 MiB (indexed).
  std::string over_2mib(kDefaultMaxBlobBytes + 1u, 'A');
  over_2mib.replace(100, 18, "OVER_2MIB_SENTINEL");

  std::string exact_2mib(kDefaultMaxBlobBytes, 'B');
  exact_2mib.replace(100, 19, "EXACT_2MIB_SENTINEL");

  // Binary files: NUL at byte 1, and NUL after byte 8000.
  std::string bin_early = std::string("a\0BINARY_EARLY_SENTINEL", 23);
  std::string bin_late(9000, 'x');
  bin_late.push_back('\0');
  bin_late.append("BINARY_LATE_SENTINEL");

  // NUL only at byte 0: NOT binary per exact rule (size > 1 && memchr(data+1, 0, size-1)).
  std::string nul_byte0;
  nul_byte0.push_back('\0');
  nul_byte0.append("NUL_AT_BYTE0_TOKEN\n");

  // Deeply nested long path (> 300 chars) to verify full path never truncated.
  std::string long_path;
  for (int i = 0; i < 20; ++i) {
    long_path += "nested_dir_segment_" + std::to_string(i) + "/";
  }
  long_path += "very_long_filename_without_truncation.txt";
  REQUIRE(long_path.size() > 300u);

  std::vector<SyntheticFileSpec> specs = {
      {"normal/hello.c", "int main(void) {\n  return 0;\n}\n",
       GIT_FILEMODE_BLOB, false},
      {"scripts/run.sh", "#!/bin/sh\necho hello_exec\n",
       GIT_FILEMODE_BLOB_EXECUTABLE, false},
      {"big/over_2mib.txt", over_2mib, GIT_FILEMODE_BLOB, false},
      {"big/exact_2mib.txt", exact_2mib, GIT_FILEMODE_BLOB, false},
      {"bin/early.dat", bin_early, GIT_FILEMODE_BLOB, false},
      {"bin/late.dat", bin_late, GIT_FILEMODE_BLOB, false},
      {"edge/nul0.txt", nul_byte0, GIT_FILEMODE_BLOB, false},
      {"text/high_trigram.txt", high_trigram_text, GIT_FILEMODE_BLOB, false},
      {"links/header_link", "../normal/symlink_target_content.h",
       GIT_FILEMODE_LINK, false},
      {"vendor/my_submodule", "", GIT_FILEMODE_COMMIT, true},
      {long_path, "LONG_PATH_SENTINEL_LINE\n", GIT_FILEMODE_BLOB, false},
  };

  create_synthetic_bare_repo(bare_repo, "v1.0", specs);

  auto store = BlobStore::open(data_dir);
  GitIndexer indexer(*store);
  IndexOptions opts;
  opts.manifest_path = data_dir / "manifests" / "v1.0.manifest";
  VersionManifest manifest = indexer.index_version(bare_repo, "v1.0", opts);

  CHECK(manifest.stats.skipped_too_large == 1u);
  CHECK(manifest.stats.skipped_binary == 2u);
  CHECK(manifest.stats.skipped_submodules == 1u);
  CHECK(manifest.stats.symlinks_indexed == 1u);
  CHECK(manifest.stats.files_indexed == 7u);

  // Verify modes and exact paths preserved.
  bool saw_symlink = false;
  bool saw_exec = false;
  bool saw_long_path = false;
  for (const auto& e : manifest.entries) {
    CHECK(e.path != "big/over_2mib.txt");
    CHECK(e.path != "bin/early.dat");
    CHECK(e.path != "bin/late.dat");
    CHECK(e.path != "vendor/my_submodule");
    if (e.path == "links/header_link") {
      saw_symlink = true;
      CHECK(e.mode == static_cast<uint32_t>(GIT_FILEMODE_LINK));
    }
    if (e.path == "scripts/run.sh") {
      saw_exec = true;
      CHECK(e.mode == static_cast<uint32_t>(GIT_FILEMODE_BLOB_EXECUTABLE));
    }
    if (e.path == long_path) {
      saw_long_path = true;
    }
  }
  CHECK(saw_symlink);
  CHECK(saw_exec);
  CHECK(saw_long_path);

  // Search checks.
  CHECK(indexer.search_literal(manifest, "OVER_2MIB_SENTINEL").empty());
  CHECK(indexer.search_literal(manifest, "BINARY_EARLY_SENTINEL").empty());
  CHECK(indexer.search_literal(manifest, "BINARY_LATE_SENTINEL").empty());

  auto h_exact = indexer.search_literal(manifest, "EXACT_2MIB_SENTINEL");
  REQUIRE(h_exact.size() == 1u);
  CHECK(h_exact[0].path == "big/exact_2mib.txt");

  auto h_high = indexer.search_literal(manifest, "HIGH_TRIGRAM_MARKER_XYZ987");
  REQUIRE(h_high.size() == 1u);
  CHECK(h_high[0].path == "text/high_trigram.txt");
  CHECK(h_high[0].line_number == 4001u);

  auto h_sym = indexer.search_literal(manifest, "symlink_target_content.h");
  REQUIRE(h_sym.size() == 1u);
  CHECK(h_sym[0].path == "links/header_link");
  CHECK(h_sym[0].line_number == 1u);
  CHECK(h_sym[0].line_text == "../normal/symlink_target_content.h");

  auto h_nul0 = indexer.search_literal(manifest, "NUL_AT_BYTE0_TOKEN");
  REQUIRE(h_nul0.size() == 1u);
  CHECK(h_nul0[0].path == "edge/nul0.txt");

  auto h_long = indexer.search_literal(manifest, "LONG_PATH_SENTINEL_LINE");
  REQUIRE(h_long.size() == 1u);
  CHECK(h_long[0].path == long_path);

  // Durable reload from disk.
  store.reset();
  auto reloaded_store = BlobStore::open(data_dir);
  VersionManifest reloaded_manifest = VersionManifest::load(opts.manifest_path);
  CHECK(reloaded_store->blob_count() == 7u);
  CHECK(reloaded_manifest.entries.size() == 7u);

  auto h_reloaded =
      search_literal(*reloaded_store, reloaded_manifest, "symlink_target_content.h");
  REQUIRE(h_reloaded.size() == 1u);
  CHECK(h_reloaded[0].path == "links/header_link");

  auto h_ci =
      search_literal(*reloaded_store, reloaded_manifest, "high_trigram_marker_xyz987",
                     /*case_sensitive=*/false);
  REQUIRE(h_ci.size() == 1u);
  CHECK(h_ci[0].path == "text/high_trigram.txt");
}

TEST_CASE("P1: Multi-language symbols, bitset + varint trigrams, concurrent reads") {
  TempDir work("splm_p1_store");
  const auto data_dir = work.path / "data";

  auto store = BlobStore::open(data_dir);

  auto make_sha = [](uint32_t seed) {
    BlobSha sha{};
    for (size_t i = 0; i < 20; ++i) {
      sha[i] = static_cast<uint8_t>((seed * 31u + i * 17u) & 0xFFu);
    }
    return sha;
  };

  std::vector<BlobIngestItem> batch;
  batch.push_back({make_sha(1),
                   "#define MAX_ITEMS 64\n"
                   "struct Widget {\n  int x;\n};\n"
                   "static int compute_widget(int a) {\n  return a + 1;\n}\n"});
  batch.push_back({make_sha(2),
                   "package main\n"
                   "type ServerConfig struct {\n  Port int\n}\n"
                   "func (s *ServerConfig) StartServer() error {\n  return nil\n}\n"});
  batch.push_back({make_sha(3),
                   "class DataPipeline:\n"
                   "    async def run_stage(self, x):\n"
                   "        return x\n"});
  batch.push_back({make_sha(4),
                   "pub struct Router {\n  routes: usize,\n}\n"
                   "pub async fn dispatch_request(r: &Router) -> usize { r.routes }\n"
                   "macro_rules! register_route { () => {}; }\n"});
  batch.push_back({make_sha(5),
                   "export interface SearchQuery {\n  term: string;\n}\n"
                   "export async function executeQuery(q: SearchQuery) {}\n"
                   "export const buildFilter = (x: number) => x + 1;\n"});

  // Add 115 more blobs to exceed bitset threshold (>= 64 blobs, density >= 1/8).
  for (uint32_t i = 6; i <= 120; ++i) {
    std::string body = "COMMON_DENSE_TOKEN shared line\n";
    if (i % 2 == 0) body += "EVEN_HALF_TOKEN\n";
    if (i % 10 == 0) body += "DECILE_SPARSE_TOKEN\n";
    body += "UNIQUE_DOC_" + std::to_string(i) + "\n";
    batch.push_back({make_sha(i), std::move(body)});
  }

  // Also include a duplicate SHA in the same batch to verify intra-batch dedup.
  batch.push_back(batch[0]);

  const IngestResult res = store->ingest_blobs(batch);
  CHECK(res.ingested_count == 120u);
  CHECK(res.reused_count == 1u);
  CHECK(res.ids.front() == res.ids.back());
  CHECK(store->blob_count() == 120u);

  // Verify extracted symbols across C, Go, Python, Rust, JS/TS.
  auto has_sym = [&](BlobId id, std::string_view name, SymbolKind kind) {
    for (const auto& s : store->blob_symbols(id)) {
      if (s.name == name && s.kind == kind) return true;
    }
    return false;
  };
  CHECK(has_sym(res.ids[0], "MAX_ITEMS", SymbolKind::Macro));
  CHECK(has_sym(res.ids[0], "Widget", SymbolKind::Type));
  CHECK(has_sym(res.ids[0], "compute_widget", SymbolKind::Function));
  CHECK(has_sym(res.ids[1], "ServerConfig", SymbolKind::Type));
  CHECK(has_sym(res.ids[1], "StartServer", SymbolKind::Function));
  CHECK(has_sym(res.ids[2], "DataPipeline", SymbolKind::Type));
  CHECK(has_sym(res.ids[2], "run_stage", SymbolKind::Function));
  CHECK(has_sym(res.ids[3], "Router", SymbolKind::Type));
  CHECK(has_sym(res.ids[3], "dispatch_request", SymbolKind::Function));
  CHECK(has_sym(res.ids[3], "register_route", SymbolKind::Macro));
  CHECK(has_sym(res.ids[4], "SearchQuery", SymbolKind::Type));
  CHECK(has_sym(res.ids[4], "executeQuery", SymbolKind::Function));
  CHECK(has_sym(res.ids[4], "buildFilter", SymbolKind::Function));

  // Verify dense bitset AND sparse delta-varint trigram queries.
  std::vector<uint32_t> t_dense;
  extract_unique_trigrams("COMMON_DENSE_TOKEN", t_dense);
  auto dense_hits = store->query_trigrams_and(t_dense);
  CHECK(dense_hits.size() == 115u);

  std::vector<uint32_t> t_both;
  extract_unique_trigrams("COMMON_DENSE_TOKEN", t_both);
  std::vector<uint32_t> t_decile;
  extract_unique_trigrams("DECILE_SPARSE_TOKEN", t_decile);
  t_both.insert(t_both.end(), t_decile.begin(), t_decile.end());
  auto inter_hits = store->query_trigrams_and(t_both);
  CHECK(inter_hits.size() == 12u);  // 10, 20, ..., 120

  std::vector<uint32_t> t_or = {
      pack_trigram('W', 'i', 'd'),
      pack_trigram('R', 'o', 'u'),
  };
  auto or_hits = store->query_trigrams_or(t_or);
  CHECK(std::find(or_hits.begin(), or_hits.end(), res.ids[0]) != or_hits.end());
  CHECK(std::find(or_hits.begin(), or_hits.end(), res.ids[3]) != or_hits.end());

  // Concurrent lock-free reads from 8 threads.
  std::atomic<bool> ok{true};
  std::vector<std::thread> readers;
  for (int t = 0; t < 8; ++t) {
    readers.emplace_back([&, t]() {
      std::string out;
      for (int iter = 0; iter < 50; ++iter) {
        const BlobId id = static_cast<BlobId>((t * 13 + iter) % 120);
        if (!store->read_blob(id, out) || out != batch[id].content) {
          ok.store(false);
        }
        auto hits = store->query_trigrams_and(t_decile);
        if (hits.size() != 12u) ok.store(false);
      }
    });
  }
  for (auto& th : readers) th.join();
  CHECK(ok.load());

  // Reopen from disk and verify symbols & trigram queries match identically.
  store.reset();
  auto reopened = BlobStore::open(data_dir);
  CHECK(reopened->blob_count() == 120u);
  CHECK(reopened->query_trigrams_and(t_both) == inter_hits);
  CHECK(reopened->blob_symbols(res.ids[3]).size() >= 3u);
}

TEST_CASE("P1: Corruption & truncation rejected cleanly on open/load") {
  TempDir work("splm_p1_corrupt");
  const auto bare_repo = work.path / "bare.git";
  const auto base_data = work.path / "base_data";

  create_synthetic_bare_repo(
      bare_repo, "v1",
      {
          {"a.c", "int alpha(void) { return 42; }\n", GIT_FILEMODE_BLOB, false},
          {"b.c", "int beta(void) { return 99; }\n", GIT_FILEMODE_BLOB, false},
      });

  {
    auto store = BlobStore::open(base_data);
    GitIndexer indexer(*store);
    IndexOptions opts;
    opts.manifest_path = base_data / "v1.manifest";
    (void)indexer.index_version(bare_repo, "v1", opts);
  }

  auto clone_dir = [&](const std::string& name) {
    const auto dst = work.path / name;
    std::filesystem::copy(base_data, dst,
                          std::filesystem::copy_options::recursive);
    return dst;
  };

  // 1. Corrupt blobs.meta checksum.
  {
    auto d = clone_dir("corrupt_meta");
    corrupt_flip_byte(d / "blobs" / "blobs.meta", 16);
    CHECK_THROWS_AS(BlobStore::open(d), std::runtime_error);
  }
  // 2. Truncate blobs.meta.
  {
    auto d = clone_dir("trunc_meta");
    truncate_file_to(d / "blobs" / "blobs.meta", 32);
    CHECK_THROWS_AS(BlobStore::open(d), std::runtime_error);
  }
  // 3. Corrupt blobs.data payload.
  {
    auto d = clone_dir("corrupt_data");
    corrupt_flip_byte(d / "blobs" / "blobs.data", 0);
    CHECK_THROWS_AS(BlobStore::open(d), std::runtime_error);
  }
  // 4. Truncate blobs.data.
  {
    auto d = clone_dir("trunc_data");
    truncate_file_to(d / "blobs" / "blobs.data", 2);
    CHECK_THROWS_AS(BlobStore::open(d), std::runtime_error);
  }
  // 5. Corrupt trigrams.idx checksum.
  {
    auto d = clone_dir("corrupt_trigrams");
    corrupt_flip_byte(d / "blobs" / "trigrams.idx", 20);
    CHECK_THROWS_AS(BlobStore::open(d), std::runtime_error);
  }
  // 6. Truncate trigrams.idx.
  {
    auto d = clone_dir("trunc_trigrams");
    truncate_file_to(d / "blobs" / "trigrams.idx", 16);
    CHECK_THROWS_AS(BlobStore::open(d), std::runtime_error);
  }
  // 7. Missing trigrams.idx.
  {
    auto d = clone_dir("missing_trigrams");
    std::filesystem::remove(d / "blobs" / "trigrams.idx");
    CHECK_THROWS_AS(BlobStore::open(d), std::runtime_error);
  }
  // 8. Corrupt VersionManifest checksum.
  {
    auto d = clone_dir("corrupt_manifest");
    corrupt_flip_byte(d / "v1.manifest", 20);
    CHECK_THROWS_AS(VersionManifest::load(d / "v1.manifest"),
                    std::runtime_error);
  }
  // 9. Truncate VersionManifest.
  {
    auto d = clone_dir("trunc_manifest");
    truncate_file_to(d / "v1.manifest", 40);
    CHECK_THROWS_AS(VersionManifest::load(d / "v1.manifest"),
                    std::runtime_error);
  }
}

// Shared by the Redis integration tests, including filtered test runs.
std::filesystem::path redis_test_repo() {
  if (const char* supplied = std::getenv("SPLM_TEST_REDIS_BARE")) {
    REQUIRE(*supplied != '\0');
    return supplied;
  }
  const std::filesystem::path cached = "/tmp/splm_p1_public_bare.git";
  std::string out;
  if (std::filesystem::exists(cached) &&
      run_exec_capture({"git", "-C", cached.string(), "rev-parse", "--verify",
                        "refs/tags/7.2.5^{commit}"}, out) == 0 &&
      run_exec_capture({"git", "-C", cached.string(), "rev-parse", "--verify",
                        "refs/tags/7.2.6^{commit}"}, out) == 0) {
    return cached;
  }
  static TempDir owned("splm_redis");
  static const auto repo = [] {
    auto dir = owned.path / "redis.git";
    std::string output;
    REQUIRE(run_exec_capture({"git", "init", "--bare", dir.string()}, output) == 0);
    REQUIRE(run_exec_capture(
                {"git", "-C", dir.string(), "fetch", "--depth", "1",
                 "https://github.com/redis/redis.git",
                 "refs/tags/7.2.5:refs/tags/7.2.5",
                 "refs/tags/7.2.6:refs/tags/7.2.6"}, output) == 0);
    return dir;
  }();
  return repo;
}

TEST_CASE("P1: Real public bare C repo (redis 7.2.5 + 7.2.6) parity & dedup") {
  const auto bare_repo = redis_test_repo();
  const std::string tag1 = "7.2.5";
  const std::string tag2 = "7.2.6";

  // Confirm zero working tree (bare repository).
  {
    std::string is_bare;
    REQUIRE(run_exec_capture({"git", "-C", bare_repo.string(), "rev-parse",
                              "--is-bare-repository"},
                             is_bare) == 0);
    CHECK(is_bare.find("true") != std::string::npos);
  }

  TempDir work("splm_p1_redis_index");
  const auto data_dir = work.path / "store";

  auto store = BlobStore::open(data_dir);
  GitIndexer indexer(*store);

  // 1. Index Tag 1 (7.2.5).
  IndexOptions opts1;
  opts1.manifest_path = data_dir / "manifests" / "7.2.5.manifest";
  VersionManifest m1 = indexer.index_version(bare_repo, tag1, opts1);
  REQUIRE(m1.entries.size() > 1000u);

  const uint64_t disk_after_tag1 = dir_total_bytes(data_dir);
  REQUIRE(disk_after_tag1 > 0u);

  // 2. Run 20 diverse literal queries and compare 100% identically to git grep.
  const std::vector<std::string> queries = {
      "dictCreate",
      "sdsnewlen",
      "aeCreateFileEvent",
      "REDIS_VERSION",
      "clusterProcessPacket",
      "typedef struct",
      "#include \"server.h\"",
      "OOM command not allowed",
      "maxmemory-policy",
      "ziplistNew",
      "raxInsert",
      "listpack",
      "BIO_CLOSE_FILE",
      "7.2.5",
      "evict.c",
      "pthread_mutex_lock",
      "/* ",
      "->",
      "SPLM_NONEXISTENT_TOKEN_ZZZ999",
      "RM_CreateCommand",
  };
  REQUIRE(queries.size() == 20u);

  size_t total_verified_hits = 0;
  for (const std::string& q : queries) {
    const auto got = indexer.search_literal(m1, q, /*case_sensitive=*/true);
    const auto expected = run_git_grep(bare_repo, tag1, q);
    INFO("Query: " << q << " (got=" << got.size()
                   << ", expected=" << expected.size() << ")");
    REQUIRE(got.size() == expected.size());
    for (size_t i = 0; i < got.size(); ++i) {
      if (got[i] != expected[i]) {
        INFO("Mismatch at hit " << i << " for query '" << q << "': got=("
                                << got[i].path << ":" << got[i].line_number
                                << ":" << got[i].line_text << ") expected=("
                                << expected[i].path << ":"
                                << expected[i].line_number << ":"
                                << expected[i].line_text << ")");
        REQUIRE(got[i] == expected[i]);
      }
    }
    total_verified_hits += got.size();
  }
  CHECK(total_verified_hits > 1000u);

  // 3. Index Tag 2 (7.2.6) into the same deduplicated BlobStore.
  IndexOptions opts2;
  opts2.manifest_path = data_dir / "manifests" / "7.2.6.manifest";
  VersionManifest m2 = indexer.index_version(bare_repo, tag2, opts2);
  REQUIRE(m2.entries.size() > 1000u);

  const uint64_t disk_after_tag2 = dir_total_bytes(data_dir);
  const double dedup_size_ratio =
      static_cast<double>(disk_after_tag2) / static_cast<double>(disk_after_tag1);
  const double shared_blob_fraction =
      static_cast<double>(m2.stats.blobs_reused) /
      static_cast<double>(m2.stats.files_indexed);

  std::cout << "[P1 Redis Bare-Repo Report]\n"
            << "  Tag 1 (" << tag1 << "): files=" << m1.stats.files_indexed
            << " blobs_ingested=" << m1.stats.blobs_ingested
            << " blobs_reused=" << m1.stats.blobs_reused
            << " skipped_binary=" << m1.stats.skipped_binary
            << " disk_bytes=" << disk_after_tag1 << "\n"
            << "  Tag 2 (" << tag2 << "): files=" << m2.stats.files_indexed
            << " blobs_ingested=" << m2.stats.blobs_ingested
            << " blobs_reused=" << m2.stats.blobs_reused
            << " shared_ratio=" << (shared_blob_fraction * 100.0) << "%"
            << " disk_bytes=" << disk_after_tag2 << "\n"
            << "  2-Tag / 1-Tag Disk Size Ratio: " << dedup_size_ratio << "x\n"
            << "  20/20 Tag 1 Literal Queries Verified (" << total_verified_hits
            << " total hits, 100% git grep parity)\n";

  CHECK(shared_blob_fraction >= 0.90);
  CHECK(dedup_size_ratio < 1.30);

  // 4. Verify Tag 2 reflects version-specific changes accurately.
  for (const char* q : {"7.2.6", "7.2.5", "dictCreate"}) {
    const auto got2 = indexer.search_literal(m2, q, /*case_sensitive=*/true);
    const auto exp2 = run_git_grep(bare_repo, tag2, q);
    REQUIRE(got2 == exp2);
  }

  // 5. Verify durable reload of store + both manifests.
  store.reset();
  auto reloaded = BlobStore::open(data_dir);
  VersionManifest m1_disk = VersionManifest::load(opts1.manifest_path);
  VersionManifest m2_disk = VersionManifest::load(opts2.manifest_path);
  CHECK(search_literal(*reloaded, m1_disk, "dictCreate") ==
        run_git_grep(bare_repo, tag1, "dictCreate"));
  CHECK(search_literal(*reloaded, m2_disk, "7.2.6") ==
        run_git_grep(bare_repo, tag2, "7.2.6"));
}
