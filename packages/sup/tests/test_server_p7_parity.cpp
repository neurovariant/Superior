#include "splm/server/blob_store.hpp"
#include "splm/server/http_server.hpp"
#include "splm/server/layer_store.hpp"
#include "splm/server/query_engine.hpp"
#include "splm/server/search_json.hpp"

#include <doctest/doctest.h>
#include <git2.h>
#include <httplib.h>
#include <nlohmann/json.hpp>
#include <re2/re2.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <map>
#include <random>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <sys/wait.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace {

using namespace splm::server;

struct TempDir {
  std::filesystem::path path;
  explicit TempDir(const std::string& prefix) {
    auto pattern =
        (std::filesystem::temp_directory_path() / (prefix + "_XXXXXX")).string();
    REQUIRE(::mkdtemp(pattern.data()) != nullptr);
    path = pattern;
  }
  ~TempDir() {
    std::error_code ec;
    std::filesystem::remove_all(path, ec);
  }
};

struct TreeNode {
  std::map<std::string, TreeNode> dirs;
  struct Leaf {
    git_oid oid{};
    git_filemode_t mode = GIT_FILEMODE_BLOB;
  };
  std::map<std::string, Leaf> files;
};

git_oid write_tree(git_repository* repo, const TreeNode& node) {
  git_treebuilder* tb = nullptr;
  REQUIRE(git_treebuilder_new(&tb, repo, nullptr) == 0);
  for (const auto& [name, leaf] : node.files) {
    REQUIRE(git_treebuilder_insert(nullptr, tb, name.c_str(), &leaf.oid,
                                   leaf.mode) == 0);
  }
  for (const auto& [name, child] : node.dirs) {
    const git_oid child_oid = write_tree(repo, child);
    REQUIRE(git_treebuilder_insert(nullptr, tb, name.c_str(), &child_oid,
                                   GIT_FILEMODE_TREE) == 0);
  }
  git_oid tree_oid{};
  REQUIRE(git_treebuilder_write(&tree_oid, tb) == 0);
  git_treebuilder_free(tb);
  return tree_oid;
}

git_oid commit_tree_files(git_repository* repo,
                          const std::string& ref_name,
                          const std::map<std::string, std::string>& files,
                          const git_oid* parent_oid = nullptr) {
  TreeNode root;
  for (const auto& [path, content] : files) {
    git_oid blob_oid{};
    REQUIRE(git_blob_create_from_buffer(&blob_oid, repo, content.data(),
                                        content.size()) == 0);
    TreeNode* cur = &root;
    size_t start = 0;
    while (true) {
      const size_t slash = path.find('/', start);
      if (slash == std::string::npos) {
        cur->files[path.substr(start)] =
            TreeNode::Leaf{blob_oid, GIT_FILEMODE_BLOB};
        break;
      }
      cur = &cur->dirs[path.substr(start, slash - start)];
      start = slash + 1u;
    }
  }

  const git_oid tree_oid = write_tree(repo, root);
  git_tree* tree = nullptr;
  REQUIRE(git_tree_lookup(&tree, repo, &tree_oid) == 0);

  git_signature* sig = nullptr;
  REQUIRE(git_signature_new(&sig, "SPLM Parity", "parity@splm.local",
                            1700007000, 0) == 0);

  git_commit* parent_commit = nullptr;
  const git_commit* parents[1] = {nullptr};
  size_t parent_count = 0;
  if (parent_oid != nullptr) {
    REQUIRE(git_commit_lookup(&parent_commit, repo, parent_oid) == 0);
    parents[0] = parent_commit;
    parent_count = 1;
  }

  git_oid commit_oid{};
  REQUIRE(git_commit_create(&commit_oid, repo, ref_name.c_str(), sig, sig,
                            nullptr, ("commit " + ref_name).c_str(), tree,
                            parent_count, parents) == 0);

  if (parent_commit != nullptr) git_commit_free(parent_commit);
  git_signature_free(sig);
  git_tree_free(tree);
  return commit_oid;
}

using HitSet = std::set<std::pair<std::string, uint32_t>>;

// Runs `git -C <repo_dir> grep -n -I ...` directly via fork/execvp (no shell).
HitSet run_git_grep_oracle(const std::filesystem::path& repo_dir,
                           const std::vector<std::string>& grep_args,
                           const std::string& ref_name,
                           const std::string& path_suffix_filter = "") {
  int pipefd[2];
  REQUIRE(::pipe(pipefd) == 0);

  std::vector<std::string> argv_str;
  argv_str.push_back("git");
  argv_str.push_back("-C");
  argv_str.push_back(repo_dir.string());
  argv_str.push_back("grep");
  argv_str.push_back("-n");
  argv_str.push_back("-I");
  for (const auto& a : grep_args) argv_str.push_back(a);
  argv_str.push_back(ref_name);

  std::vector<char*> argv_c;
  argv_c.reserve(argv_str.size() + 1u);
  for (auto& s : argv_str) argv_c.push_back(s.data());
  argv_c.push_back(nullptr);

  const pid_t pid = ::fork();
  REQUIRE(pid >= 0);
  if (pid == 0) {
    ::close(pipefd[0]);
    ::dup2(pipefd[1], STDOUT_FILENO);
    ::close(pipefd[1]);
    ::execvp("git", argv_c.data());
    ::_exit(127);
  }

  ::close(pipefd[1]);
  std::string out;
  char buf[4096];
  while (true) {
    const ssize_t n = ::read(pipefd[0], buf, sizeof(buf));
    if (n <= 0) break;
    out.append(buf, static_cast<size_t>(n));
  }
  ::close(pipefd[0]);

  int status = 0;
  REQUIRE(::waitpid(pid, &status, 0) == pid);
  REQUIRE(WIFEXITED(status));
  const int code = WEXITSTATUS(status);
  // git grep returns 0 on match, 1 on no match.
  REQUIRE((code == 0 || code == 1));

  HitSet hits;
  const std::string prefix = ref_name + ":";
  size_t pos = 0;
  while (pos < out.size()) {
    size_t nl = out.find('\n', pos);
    if (nl == std::string::npos) nl = out.size();
    const std::string_view line(out.data() + pos, nl - pos);
    pos = nl + 1u;
    if (line.size() <= prefix.size() || line.substr(0, prefix.size()) != prefix) {
      continue;
    }
    const std::string_view rest = line.substr(prefix.size());
    const size_t c1 = rest.find(':');
    if (c1 == std::string_view::npos) continue;
    const std::string_view path = rest.substr(0, c1);
    const size_t c2 = rest.find(':', c1 + 1u);
    if (c2 == std::string_view::npos) continue;
    const std::string_view ln_str = rest.substr(c1 + 1u, c2 - c1 - 1u);
    uint32_t ln = 0;
    for (char ch : ln_str) {
      if (ch < '0' || ch > '9') {
        ln = 0;
        break;
      }
      ln = ln * 10u + static_cast<uint32_t>(ch - '0');
    }
    if (ln == 0u) continue;
    if (!path_suffix_filter.empty() &&
        (path.size() < path_suffix_filter.size() ||
         path.substr(path.size() - path_suffix_filter.size()) !=
             path_suffix_filter)) {
      continue;
    }
    hits.emplace(std::string(path), ln);
  }
  return hits;
}

HitSet collect_splm_hits(const SearchResult& res) {
  HitSet hits;
  for (const auto& fm : res.files) {
    for (const auto& lm : fm.line_matches) {
      hits.emplace(fm.file_name, lm.line_number);
    }
  }
  return hits;
}

std::string generate_random_file(std::mt19937_64& rng,
                                 const std::string& ext,
                                 int file_idx) {
  static constexpr std::array<const char*, 12> kTokens = {
      "alpha_one",    "alpha_two",    "alpha_three",  "BetaMixed",
      "delta_marker", "omega_guard",  "cache_probe",  "shard_router",
      "trigram_scan", "sym_42_fn(",   "sym_99_fn(",   "ret_status_ok",
  };
  std::uniform_int_distribution<int> line_dist(6, 28);
  std::uniform_int_distribution<size_t> tok_dist(0, kTokens.size() - 1u);
  std::uniform_int_distribution<int> coin(0, 99);

  const int nlines = line_dist(rng);
  std::ostringstream os;
  if (ext == ".c" || ext == ".h") {
    os << "/* generated file " << file_idx << " */\n";
    os << "int sym_" << (file_idx % 97) << "_fn(int x) {\n";
  } else if (ext == ".py") {
    os << "# generated python module " << file_idx << "\n";
    os << "def py_worker_" << file_idx << "(x):\n";
  } else {
    os << "# Generated Doc " << file_idx << "\n";
  }

  for (int i = 0; i < nlines; ++i) {
    os << "  line_" << i << " ";
    const int k = 1 + (coin(rng) % 3);
    for (int j = 0; j < k; ++j) {
      if (j > 0) os << ' ';
      os << kTokens[tok_dist(rng)];
    }
    if (coin(rng) < 15) {
      os << " CASE_EXACT_TOKEN";
    }
    if (coin(rng) < 12) {
      os << " case_exact_token";
    }
    os << "\n";
  }
  if (ext == ".c" || ext == ".h") {
    os << "  return x;\n}\n";
  }
  return os.str();
}

bool contains_ci_ascii(std::string_view hay, std::string_view needle) {
  if (needle.empty()) return true;
  if (hay.size() < needle.size()) return false;
  auto lo = [](unsigned char c) -> unsigned char {
    return (c >= 'A' && c <= 'Z') ? static_cast<unsigned char>(c + 32u) : c;
  };
  for (size_t i = 0; i + needle.size() <= hay.size(); ++i) {
    bool ok = true;
    for (size_t j = 0; j < needle.size(); ++j) {
      if (lo(static_cast<unsigned char>(hay[i + j])) !=
          lo(static_cast<unsigned char>(needle[j]))) {
        ok = false;
        break;
      }
    }
    if (ok) return true;
  }
  return false;
}

std::vector<std::string_view> split_lines_sv(std::string_view content) {
  std::vector<std::string_view> lines;
  size_t pos = 0;
  while (pos < content.size()) {
    size_t nl = content.find('\n', pos);
    if (nl == std::string_view::npos) {
      lines.push_back(content.substr(pos));
      break;
    }
    lines.push_back(content.substr(pos, nl - pos));
    pos = nl + 1u;
  }
  return lines;
}

bool is_binary_content(std::string_view content) {
  return content.find('\0') != std::string_view::npos;
}

struct BranchSpec {
  std::string label;
  std::string parent_label;  // empty for base
  std::vector<std::string> stack_ids;
  git_oid commit_oid{};
  std::map<std::string, std::string> tree_files;
};

}  // namespace

TEST_CASE("P7 Parity Oracle: randomized multi-branch DAG matches git grep") {
  git_libgit2_init();

  const std::array<uint64_t, 3> seeds = {
      0x53504C4D0001ULL,
      0x53504C4D0002ULL,
      0x53504C4D0003ULL,
  };

  for (const uint64_t seed : seeds) {
    CAPTURE(seed);
    std::mt19937_64 rng(seed);
    TempDir tmp("splm_p7_parity");
    const auto bare_dir = tmp.path / "repo.git";
    const auto data_dir = tmp.path / "data";

    git_repository* repo = nullptr;
    REQUIRE(git_repository_init(&repo, bare_dir.c_str(), /*is_bare=*/1) == 0);

    static constexpr std::array<const char*, 4> kExts = {".c", ".h", ".py", ".md"};
    static constexpr std::array<const char*, 4> kDirs = {
        "src", "include", "scripts", "docs"};

    std::map<std::string, std::string> base_files;
    for (int i = 0; i < 44; ++i) {
      const std::string ext = kExts[static_cast<size_t>(i % 4)];
      const std::string dir = kDirs[static_cast<size_t>((i / 4) % 4)];
      const std::string path = dir + "/mod_" + std::to_string(i) + ext;
      base_files[path] = generate_random_file(rng, ext, i);
    }
    // Include an empty file and two binary files (NUL bytes) to verify both
    // splm_grepd and git grep skip binary content identically.
    base_files["docs/empty.md"] = "";
    base_files["assets/blob_a.bin"] =
        std::string("alpha_one\0beta_binary\nCASE_EXACT_TOKEN\n", 39);
    base_files["assets/blob_b.bin"] =
        std::string("delta_marker\0omega_guard\n", 25);
    // Dedicated file that will be deleted in rel-1 and re-added in fix-1a.
    base_files["src/resurrected.c"] =
        "/* resurrected file */\nint tomb_probe(void) { return 1; }\n"
        "/* RESURRECT_BASE_ONLY alpha_one */\n";

    std::vector<BranchSpec> branches;
    auto add_branch = [&](const std::string& label,
                          const std::string& parent_label,
                          std::map<std::string, std::string> files) {
      BranchSpec bs;
      bs.label = label;
      bs.parent_label = parent_label;
      bs.tree_files = std::move(files);
      const git_oid* parent_oid = nullptr;
      if (parent_label.empty()) {
        bs.stack_ids = {label};
      } else {
        for (const auto& prev : branches) {
          if (prev.label == parent_label) {
            parent_oid = &prev.commit_oid;
            bs.stack_ids = prev.stack_ids;
            bs.stack_ids.push_back(label);
            break;
          }
        }
        REQUIRE(parent_oid != nullptr);
      }
      bs.commit_oid = commit_tree_files(repo, "refs/heads/" + label,
                                        bs.tree_files, parent_oid);
      branches.push_back(std::move(bs));
    };

    auto mutate_tree = [&](std::map<std::string, std::string> files,
                           const std::string& tag,
                           int branch_id) {
      std::vector<std::string> text_paths;
      for (const auto& [p, c] : files) {
        if (!is_binary_content(c) && p != "src/resurrected.c") {
          text_paths.push_back(p);
        }
      }
      std::shuffle(text_paths.begin(), text_paths.end(), rng);

      // Modify 6 files.
      for (size_t i = 0; i < std::min<size_t>(6u, text_paths.size()); ++i) {
        const std::string& p = text_paths[i];
        files[p] += "\n/* mutated_" + tag + " alpha_two BetaMixed */\n";
        if (i == 0u) {
          files[p] += "/* BRANCH_UNIQUE_" + tag + " */\n";
        }
      }
      // Delete 3 files (exercises delta tombstones).
      for (size_t i = 6u; i < std::min<size_t>(9u, text_paths.size()); ++i) {
        files.erase(text_paths[i]);
      }
      // Rename 2 files (delete old + add new with same or modified content).
      for (size_t i = 9u; i < std::min<size_t>(11u, text_paths.size()); ++i) {
        const std::string old_p = text_paths[i];
        const std::string new_p =
            "src/renamed_" + tag + "_" + std::to_string(i) + ".c";
        files[new_p] = files[old_p] + "\n/* renamed_marker " + tag + " */\n";
        files.erase(old_p);
      }
      // Add 3 brand-new files, including 1 duplicate blob from an existing file.
      files["src/added_" + tag + "_a.c"] =
          generate_random_file(rng, ".c", 200 + branch_id * 10);
      files["scripts/added_" + tag + "_b.py"] =
          generate_random_file(rng, ".py", 201 + branch_id * 10);
      if (!text_paths.empty() && files.contains(text_paths[0])) {
        files["src/dup_blob_" + tag + ".c"] = files[text_paths[0]];
      }
      return files;
    };

    add_branch("base", "", base_files);

    auto rel1_files = mutate_tree(branches[0].tree_files, "rel1", 1);
    // Explicitly delete resurrected.c in rel-1.
    rel1_files.erase("src/resurrected.c");
    add_branch("rel-1", "base", rel1_files);

    auto fix1a_files = mutate_tree(branches[1].tree_files, "fix1a", 2);
    // Re-add resurrected.c with new content in child delta (tombstone override!).
    fix1a_files["src/resurrected.c"] =
        "/* resurrected in fix-1a */\nint tomb_probe(void) { return 2; }\n"
        "/* RESURRECT_FIX1A_ONLY alpha_three */\n";
    add_branch("fix-1a", "rel-1", fix1a_files);

    auto fix1b_files = mutate_tree(branches[1].tree_files, "fix1b", 3);
    add_branch("fix-1b", "rel-1", fix1b_files);

    auto rel2_files = mutate_tree(branches[0].tree_files, "rel2", 4);
    add_branch("rel-2", "base", rel2_files);

    auto fix2a_files = mutate_tree(branches[4].tree_files, "fix2a", 5);
    add_branch("fix-2a", "rel-2", fix2a_files);

    git_repository_free(repo);

    // Index all 6 layers into BlobStore + LayerCatalog.
    {
      auto store = BlobStore::open(data_dir);
      auto catalog = LayerCatalog::open(*store, data_dir);
      LayerBuildOptions bopts;
      bopts.num_threads = 2;
      for (const auto& bs : branches) {
        if (bs.parent_label.empty()) {
          catalog->build_base_layer(bare_dir, "synth", bs.label,
                                    "refs/heads/" + bs.label, bs.label, bopts);
        } else {
          catalog->build_delta_layer(bare_dir, bs.parent_label, bs.label,
                                     "refs/heads/" + bs.label, bs.label, bopts);
        }
      }
    }

    // Reopen from disk to prove persisted layers match git grep identically.
    auto store = BlobStore::open(data_dir);
    auto catalog = LayerCatalog::open(*store, data_dir);
    REQUIRE(catalog->layer_count() == branches.size());

    struct GitGrepCase {
      std::string splm_query;
      std::vector<std::string> git_args;
      std::string path_suffix;
    };
    const std::vector<GitGrepCase> git_cases = {
        {"case:yes content:CASE_EXACT_TOKEN", {"-F", "CASE_EXACT_TOKEN"}, ""},
        {"case:no content:case_exact_token", {"-i", "-F", "case_exact_token"}, ""},
        {"content:alpha_one", {"-i", "-F", "alpha_one"}, ""},
        {"content:BetaMixed", {"-F", "BetaMixed"}, ""},
        {"content:RESURRECT_BASE_ONLY", {"-F", "RESURRECT_BASE_ONLY"}, ""},
        {"content:RESURRECT_FIX1A_ONLY", {"-F", "RESURRECT_FIX1A_ONLY"}, ""},
        {"content:BRANCH_UNIQUE_fix1a", {"-F", "BRANCH_UNIQUE_fix1a"}, ""},
        {R"(file:\.c$ content:delta_marker)", {"-i", "-F", "delta_marker"}, ".c"},
        {R"(regex:alpha_(one|two|three))", {"-i", "-E", "alpha_(one|two|three)"}, ""},
        {R"(regex:sym_[0-9]+_fn\()", {"-i", "-E", R"(sym_[0-9]+_fn\()"}, ""},
        {"content:ZERO_HIT_SENTINEL_XYZ", {"-F", "ZERO_HIT_SENTINEL_XYZ"}, ""},
    };

    SearchOptions sopts;
    sopts.max_doc_display_count = 0;  // Return all matching files for full parity.
    sopts.num_threads = 2;

    for (const auto& bs : branches) {
      CAPTURE(bs.label);
      const NativeScope scope{"synth", bs.stack_ids};

      // 1. Direct oracle comparison against real `git grep` on the bare repo.
      for (const auto& gc : git_cases) {
        CAPTURE(gc.splm_query);
        const HitSet expected = run_git_grep_oracle(
            bare_dir, gc.git_args, "refs/heads/" + bs.label, gc.path_suffix);

        const SearchResult native_res =
            execute_query(*catalog, gc.splm_query, sopts, scope);
        const HitSet native_hits = collect_splm_hits(native_res);
        CHECK(native_hits == expected);

        const std::string scoped_q =
            "branch:^" + bs.label + "$ (" + gc.splm_query + ")";
        const SearchResult scoped_res =
            execute_query(*catalog, scoped_q, sopts, std::nullopt);
        const HitSet scoped_hits = collect_splm_hits(scoped_res);
        CHECK(scoped_hits == expected);
      }

      // 2. Boolean AND / OR / NOT oracle against the exact branch tree map.
      //    Query: `content:alpha_one content:omega_guard -content:cache_probe`
      HitSet expected_bool;
      for (const auto& [path, content] : bs.tree_files) {
        if (is_binary_content(content)) continue;
        if (!contains_ci_ascii(content, "alpha_one")) continue;
        if (!contains_ci_ascii(content, "omega_guard")) continue;
        if (contains_ci_ascii(content, "cache_probe")) continue;
        const auto lines = split_lines_sv(content);
        for (size_t i = 0; i < lines.size(); ++i) {
          if (contains_ci_ascii(lines[i], "alpha_one") ||
              contains_ci_ascii(lines[i], "omega_guard")) {
            expected_bool.emplace(path, static_cast<uint32_t>(i + 1u));
          }
        }
      }
      const SearchResult bool_res = execute_query(
          *catalog, "content:alpha_one content:omega_guard -content:cache_probe",
          sopts, scope);
      CHECK(collect_splm_hits(bool_res) == expected_bool);

      //    Query: `(content:RESURRECT_BASE_ONLY or content:RESURRECT_FIX1A_ONLY) -file:\.md$`
      HitSet expected_or;
      for (const auto& [path, content] : bs.tree_files) {
        if (is_binary_content(content)) continue;
        if (path.size() >= 3u && path.substr(path.size() - 3u) == ".md") {
          continue;
        }
        const auto lines = split_lines_sv(content);
        for (size_t i = 0; i < lines.size(); ++i) {
          if (lines[i].find("RESURRECT_BASE_ONLY") != std::string_view::npos ||
              lines[i].find("RESURRECT_FIX1A_ONLY") != std::string_view::npos) {
            expected_or.emplace(path, static_cast<uint32_t>(i + 1u));
          }
        }
      }
      const SearchResult or_res = execute_query(
          *catalog,
          R"((content:RESURRECT_BASE_ONLY or content:RESURRECT_FIX1A_ONLY) -file:\.md$)",
          sopts, scope);
      CHECK(collect_splm_hits(or_res) == expected_or);
    }
  }
}

TEST_CASE("P7 Explain Telemetry: exact pruning, scan, and cache metrics") {
  git_libgit2_init();
  TempDir tmp("splm_p7_explain");
  const auto bare_dir = tmp.path / "repo.git";
  const auto data_dir = tmp.path / "data";

  git_repository* repo = nullptr;
  REQUIRE(git_repository_init(&repo, bare_dir.c_str(), /*is_bare=*/1) == 0);

  std::map<std::string, std::string> base_files;
  for (int i = 0; i < 40; ++i) {
    std::string content = "/* regular file " + std::to_string(i) + " */\n";
    content += "int common_helper_" + std::to_string(i) + "(void) { return " +
               std::to_string(i) + "; }\n";
    if (i == 7 || i == 23) {
      content += "/* NEEDLE_EXPLAIN_HIT unique_signal */\n";
    }
    base_files["src/file_" + std::to_string(i) + ".c"] = std::move(content);
  }
  const git_oid base_oid =
      commit_tree_files(repo, "refs/heads/base", base_files, nullptr);

  auto delta_files = base_files;
  delta_files["src/file_23.c"] += "/* DELTA_ADDED_LINE */\n";
  delta_files.erase("src/file_0.c");  // 1 tombstone -> 39 visible docs total.
  commit_tree_files(repo, "refs/heads/delta", delta_files, &base_oid);
  git_repository_free(repo);

  auto store = BlobStore::open(data_dir);
  auto catalog = LayerCatalog::open(*store, data_dir);
  catalog->build_base_layer(bare_dir, "demo", "base", "refs/heads/base", "base");
  catalog->build_delta_layer(bare_dir, "base", "delta", "refs/heads/delta",
                             "delta");

  const NativeScope scope{"demo", {"base", "delta"}};

  // 1. Default explain=false preserves the default JSON schema (no Explain field).
  {
    SearchOptions opts;
    const SearchResult r = execute_query(*catalog, "NEEDLE_EXPLAIN_HIT", opts, scope);
    CHECK(r.file_count == 2u);
    CHECK_FALSE(r.explain.has_value());
    const auto j = format_search_response_json(r, opts);
    CHECK_FALSE(j["Result"].contains("Explain"));
  }

  // 2. Zero-hit sentinel prunes 100% of visible docs without reading any blobs.
  {
    SearchOptions opts;
    opts.explain = true;
    const SearchResult r =
        execute_query(*catalog, "IMPOSSIBLE_SENTINEL_99999", opts, scope);
    CHECK(r.file_count == 0u);
    REQUIRE(r.explain.has_value());
    CHECK(r.explain->layers_consulted == 2u);
    CHECK(r.explain->total_visible_docs == 39u);
    CHECK(r.explain->candidate_docs == 0u);
    CHECK(r.explain->pruning_ratio == doctest::Approx(1.0));
    CHECK(r.explain->blobs_scanned == 0u);
    CHECK(r.explain->bytes_scanned == 0u);
  }

  // 3. Cold vs warm ReadCache accounting on a selective query (fresh BlobStore).
  {
    auto cold_store = BlobStore::open(data_dir);
    auto cold_catalog = LayerCatalog::open(*cold_store, data_dir);

    SearchOptions opts;
    opts.explain = true;
    opts.num_threads = 1;

    const SearchResult cold =
        execute_query(*cold_catalog, "NEEDLE_EXPLAIN_HIT", opts, scope);
    REQUIRE(cold.explain.has_value());
    CHECK(cold.file_count == 2u);
    CHECK(cold.explain->layers_consulted == 2u);
    CHECK(cold.explain->total_visible_docs == 39u);
    CHECK(cold.explain->candidate_docs == 2u);
    CHECK(cold.explain->pruning_ratio > 0.90);
    CHECK(cold.explain->blobs_scanned == 2u);
    CHECK(cold.explain->bytes_scanned > 0u);
    CHECK(cold.explain->cache_misses == 2u);
    CHECK(cold.explain->cache_hits == 0u);

    const SearchResult warm =
        execute_query(*cold_catalog, "NEEDLE_EXPLAIN_HIT", opts, scope);
    REQUIRE(warm.explain.has_value());
    CHECK(warm.explain->blobs_scanned == 2u);
    CHECK(warm.explain->cache_hits == 2u);
    CHECK(warm.explain->cache_misses == 0u);
  }

  // 4. HTTP `/api/search` supports Opts.Explain, top-level Explain, and ?explain=1.
  ServerConfig cfg;
  cfg.listen_host = "127.0.0.1";
  cfg.listen_port = 0;
  cfg.data_dir = data_dir;
  cfg.threads = 2;

  HttpServer server(std::move(cfg));
  server.start();
  REQUIRE(server.wait_until_ready(std::chrono::seconds(10)));

  httplib::Client cli("127.0.0.1", server.bound_port());
  cli.set_read_timeout(10);

  // Without explain -> absent.
  {
    const auto res = cli.Post(
        "/api/search",
        R"({"Q":"NEEDLE_EXPLAIN_HIT","Scope":{"Repo":"demo","Layers":["base","delta"]}})",
        "application/json");
    REQUIRE(res != nullptr);
    CHECK(res->status == 200);
    const auto j = nlohmann::json::parse(res->body);
    CHECK_FALSE(j["Result"].contains("Explain"));
  }

  // Opts.Explain = true.
  {
    const auto res = cli.Post(
        "/api/search",
        R"({"Q":"NEEDLE_EXPLAIN_HIT","Opts":{"Explain":true},"Scope":{"Repo":"demo","Layers":["base","delta"]}})",
        "application/json");
    REQUIRE(res != nullptr);
    CHECK(res->status == 200);
    const auto j = nlohmann::json::parse(res->body);
    REQUIRE(j["Result"].contains("Explain"));
    const auto& ex = j["Result"]["Explain"];
    CHECK(ex["LayersConsulted"].get<uint64_t>() == 2u);
    CHECK(ex["TotalVisibleDocs"].get<uint64_t>() == 39u);
    CHECK(ex["CandidateDocs"].get<uint64_t>() == 2u);
    CHECK(ex["PruningRatio"].get<double>() > 0.90);
    CHECK(ex["BlobsScanned"].get<uint64_t>() == 2u);
    CHECK(ex["BytesScanned"].get<uint64_t>() > 0u);
    CHECK(ex.contains("DurationUs"));
    CHECK(ex.contains("CacheHits"));
    CHECK(ex.contains("CacheMisses"));
    CHECK(ex.contains("ThreadsUsed"));
  }

  // Query param ?explain=1.
  {
    const auto res = cli.Post(
        "/api/search?explain=1",
        R"({"Q":"NEEDLE_EXPLAIN_HIT","Scope":{"Repo":"demo","Layers":["base","delta"]}})",
        "application/json");
    REQUIRE(res != nullptr);
    CHECK(res->status == 200);
    const auto j = nlohmann::json::parse(res->body);
    REQUIRE(j["Result"].contains("Explain"));
    CHECK(j["Result"]["Explain"]["CandidateDocs"].get<uint64_t>() == 2u);
  }

  // Invalid ?explain=maybe -> HTTP 400.
  {
    const auto res = cli.Post(
        "/api/search?explain=maybe",
        R"({"Q":"NEEDLE_EXPLAIN_HIT"})",
        "application/json");
    REQUIRE(res != nullptr);
    CHECK(res->status == 400);
  }

  server.stop();
}
