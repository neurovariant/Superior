#include "splm/server/blob_store.hpp"
#include "splm/server/git_indexer.hpp"
#include "splm/server/layer_store.hpp"

#include <doctest/doctest.h>
#include <cstdlib>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <git2.h>
#include <iomanip>
#include <iostream>
#include <map>
#include <re2/re2.h>
#include <string>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>
#include <unordered_map>
#include <vector>

#if defined(__APPLE__)
#include <mach/mach.h>
#endif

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

double current_rss_mib() {
#if defined(__APPLE__)
  mach_task_basic_info_data_t info{};
  mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
  if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO,
                reinterpret_cast<task_info_t>(&info), &count) == KERN_SUCCESS) {
    return static_cast<double>(info.resident_size) / (1024.0 * 1024.0);
  }
#endif
  struct rusage ru {};
  if (::getrusage(RUSAGE_SELF, &ru) == 0) {
#if defined(__APPLE__)
    return static_cast<double>(ru.ru_maxrss) / (1024.0 * 1024.0);
#else
    return static_cast<double>(ru.ru_maxrss) / 1024.0;
#endif
  }
  return 0.0;
}

// Run a child command with execvp and capture stdout.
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
                                    const std::string& query,
                                    bool is_regex,
                                    bool case_sensitive,
                                    const std::string& file_regex = "",
                                    const std::string& neg_file_regex = "") {
  std::vector<std::string> args = {"git", "-C", bare_repo.string(), "grep",
                                   "-I", "-n"};
  args.push_back(is_regex ? "-E" : "-F");
  if (!case_sensitive) args.push_back("-i");
  args.push_back("--");
  args.push_back(query);
  args.push_back(rev);

  std::string out;
  const int rc = run_exec_capture(args, out);
  REQUIRE((rc == 0 || rc == 1));

  std::unique_ptr<re2::RE2> pos_re;
  std::unique_ptr<re2::RE2> neg_re;
  if (!file_regex.empty()) {
    pos_re = std::make_unique<re2::RE2>(file_regex);
    REQUIRE(pos_re->ok());
  }
  if (!neg_file_regex.empty()) {
    neg_re = std::make_unique<re2::RE2>(neg_file_regex);
    REQUIRE(neg_re->ok());
  }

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

    std::string p(rest.substr(0, c1));
    if (pos_re && !re2::RE2::PartialMatch(p, *pos_re)) continue;
    if (neg_re && re2::RE2::PartialMatch(p, *neg_re)) continue;

    SearchHit h;
    h.path = std::move(p);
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

// Helper for building small-to-medium commits directly into a bare libgit2 repo.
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
  REQUIRE(git_signature_new(&sig, "SPLM P2", "p2@splm.local", 1700000100, 0) ==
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
  REQUIRE(git_reference_create(&ref, repo, ref_name.c_str(), &commit_oid,
                               /*force=*/1, "create ref") == 0);

  git_reference_free(ref);
  if (parent_commit != nullptr) git_commit_free(parent_commit);
  git_signature_free(sig);
  git_tree_free(tree);
  return commit_oid;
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

// Generates a realistic C source file (~1.8–2.2 KB) for scale benchmarks.
std::string make_synthetic_c_file(int pkg, int sub, int file_idx, int rev_id) {
  std::string out;
  out.reserve(2100);
  const std::string tag = "p" + std::to_string(pkg) + "_s" +
                          std::to_string(sub) + "_f" + std::to_string(file_idx);
  out += "#include <stdint.h>\n";
  out += "#include <stddef.h>\n";
  out += "#include \"pkg_" + std::to_string(pkg) + "/common.h\"\n\n";
  out += "#define MOD_VERSION_" + tag + " " + std::to_string(rev_id) + "\n\n";
  out += "struct State_" + tag + " {\n";
  out += "  uint64_t counter;\n";
  out += "  uint32_t flags;\n";
  out += "  int32_t status_code;\n";
  out += "  const char* label;\n";
  out += "};\n\n";
  out += "/* Module " + tag + " rev=" + std::to_string(rev_id) + " */\n";
  out += "static uint64_t helper_" + tag +
         "(const struct State_" + tag + "* st, uint64_t seed) {\n";
  out += "  uint64_t acc = st->counter ^ seed;\n";
  out += "  for (uint32_t i = 0; i < 16u; ++i) {\n";
  out += "    acc = (acc * 1315423911ULL) ^ (uint64_t)(st->flags + i);\n";
  out += "  }\n";
  out += "  return acc;\n";
  out += "}\n\n";
  out += "int process_" + tag + "(struct State_" + tag + "* st, int mode) {\n";
  out += "  if (!st) return -1;\n";
  out += "  uint64_t h = helper_" + tag + "(st, " +
         std::to_string(pkg * 1000 + sub * 100 + file_idx + rev_id * 7) +
         "ULL);\n";
  if (pkg % 20 == 0 && file_idx % 5 == 0) {
    out += "  /* BENCH_SHARED_NEEDLE_ALPHA hotpath dispatch */\n";
  }
  if (sub == 3 && file_idx == 7) {
    out += "  /* BENCH_MEDIUM_NEEDLE_BETA packet scheduler */\n";
  }
  if (rev_id > 0) {
    out += "  /* DELTA_REV_TOKEN_" + std::to_string(rev_id) + " updated_" +
           tag + " */\n";
  } else {
    out += "  /* BASE_ONLY_SENTINEL_" + tag + " original */\n";
  }
  out += "  st->counter = h + (uint64_t)mode;\n";
  out += "  st->status_code = (int32_t)(h & 0xFFu);\n";
  out += "  if (st->status_code == 0) {\n";
  out += "    st->flags |= 0x01u;\n";
  out += "  } else if (st->status_code == 1) {\n";
  out += "    st->flags |= 0x02u;\n";
  out += "  } else {\n";
  out += "    st->flags ^= 0x04u;\n";
  out += "  }\n";
  for (int k = 0; k < 10; ++k) {
    out += "  st->counter += (uint64_t)(" + std::to_string(k * 17 + pkg) +
           "u ^ (st->flags >> " + std::to_string(k % 4) + "u));\n";
  }
  out += "  return (int)(st->counter & 0x7FFFFFFFu);\n";
  out += "}\n";
  return out;
}

}  // namespace

TEST_CASE("P2: Golden corpus parity, unlimited labels, fail-closed, safe removal") {
  REQUIRE(git_libgit2_init() >= 0);

  TempDir work("splm_p2_golden");
  const auto bare_repo = work.path / "bare.git";
  const auto data_dir = work.path / "data";

  git_repository* repo = nullptr;
  REQUIRE(git_repository_init(&repo, bare_repo.c_str(), /*is_bare=*/1) == 0);

  // base: a.c, c.c, d.c, other.h
  const std::map<std::string, std::string> base_files = {
      {"a.c",
       "/* SHARED_ALL_FILES line */\n"
       "int alpha_func(void) {\n"
       "  return BASE_A_ONLY_VALUE + 10;\n"
       "}\n"
       "const char* mixed_case = \"HelloWorldToken\";\n"},
      {"c.c",
       "/* SHARED_ALL_FILES line */\n"
       "int charlie_func(void) {\n"
       "  return OLD_CHARLIE_TOKEN_42;\n"
       "}\n"},
      {"d.c",
       "/* SHARED_ALL_FILES line */\n"
       "int delta_renamed_func(int x) {\n"
       "  return RENAMED_PAYLOAD_MARKER_777 + x;\n"
       "}\n"},
      {"other.h",
       "#pragma once\n"
       "/* SHARED_ALL_FILES line */\n"
       "#define OTHER_HEADER_CONST 9001\n"},
  };
  const git_oid base_oid = commit_file_map(repo, "refs/heads/base", base_files);

  // d1 on base: modify a.c, add b.c, delete c.c, rename d.c -> e.c
  std::map<std::string, std::string> d1_files = base_files;
  d1_files["a.c"] =
      "/* SHARED_ALL_FILES line */\n"
      "int alpha_func(void) {\n"
      "  return D1_MODIFIED_A_VALUE + 20;\n"
      "}\n"
      "const char* mixed_case = \"helloworldtoken\";\n";
  d1_files["b.c"] =
      "/* SHARED_ALL_FILES line */\n"
      "#include <stdint.h>\n"
      "struct BravoContext {\n"
      "  int factor;\n"
      "  int offset;\n"
      "};\n"
      "int bravo_func(int y) {\n"
      "  struct BravoContext ctx = {3, 7};\n"
      "  return D1_BRAVO_VALUE_100 + y * ctx.factor + ctx.offset;\n"
      "}\n";
  d1_files.erase("c.c");
  d1_files["e.c"] = d1_files["d.c"];
  d1_files.erase("d.c");
  const git_oid d1_oid =
      commit_file_map(repo, "refs/heads/d1", d1_files, &base_oid);

  // d2 on d1: modify b.c, re-add c.c (with new content)
  std::map<std::string, std::string> d2_files = d1_files;
  d2_files["b.c"] =
      "/* SHARED_ALL_FILES line */\n"
      "int bravo_func(int y) {\n"
      "  return D2_BRAVO_UPDATED_200 + y;\n"
      "}\n";
  d2_files["c.c"] =
      "/* SHARED_ALL_FILES line */\n"
      "int charlie_reborn(void) {\n"
      "  return NEW_CHARLIE_REBORN_99;\n"
      "}\n";
  (void)commit_file_map(repo, "refs/heads/d2", d2_files, &d1_oid);

  // Also create 75 hotfix branches on `base` to prove unlimited labels (> 70, no 64 cap!).
  for (int i = 0; i < 75; ++i) {
    std::map<std::string, std::string> hf_files = base_files;
    hf_files["hf_" + std::to_string(i) + ".c"] =
        "int hotfix_" + std::to_string(i) + "(void) { return " +
        std::to_string(i) + "; }\n";
    if (i < 3) {
      // 3 hotfixes modify other.h
      hf_files["other.h"] = "#pragma once\n#define OTHER_HEADER_CONST " +
                            std::to_string(8000 + i) + "\n";
    } else if (i < 5) {
      // 2 hotfixes delete other.h
      hf_files.erase("other.h");
    }
    // Remaining 70 hotfixes keep base's exact `other.h`!
    const std::string ref = "refs/heads/hotfix/" + std::to_string(i);
    (void)commit_file_map(repo, ref, hf_files, &base_oid);
  }

  git_repository_free(repo);

  auto store = BlobStore::open(data_dir);
  auto catalog = LayerCatalog::open(*store, data_dir);

  const auto base_stats = catalog->build_base_layer(
      bare_repo, "golden", "release/base", "refs/heads/base", "base");
  CHECK(base_stats.changed_files == 4u);
  CHECK(base_stats.tombstones == 0u);

  const auto d1_stats = catalog->build_delta_layer(
      bare_repo, "base", "release/d1", "refs/heads/d1", "d1");
  CHECK(d1_stats.renamed_files == 1u);
  CHECK(d1_stats.changed_files == 3u);  // a.c, b.c, e.c
  CHECK(d1_stats.tombstones == 3u);     // a.c (mod), c.c (del), d.c (renamed)

  const auto d1_layer = catalog->require_layer("d1");
  CHECK(d1_layer->has_tombstone("a.c"));
  CHECK(d1_layer->has_tombstone("c.c"));
  CHECK(d1_layer->has_tombstone("d.c"));
  CHECK(d1_layer->find_changed_path("a.c").has_value());
  CHECK(d1_layer->find_changed_path("b.c").has_value());
  CHECK(d1_layer->find_changed_path("e.c").has_value());

  const auto d2_stats = catalog->build_delta_layer(
      bare_repo, "d1", "release/d2", "refs/heads/d2", "d2");
  CHECK(d2_stats.changed_files == 2u);  // b.c, c.c
  CHECK(d2_stats.tombstones == 1u);     // b.c

  // Verify exact parity with `git grep -n` across EVERY stack:
  // [base], [base, d1], [base, d1, d2]
  struct StackCase {
    std::vector<std::string> ids;
    std::string git_rev;
    size_t expected_visible_files;
  };
  const std::vector<StackCase> stacks = {
      {{"base"}, "refs/heads/base", 4u},
      {{"base", "d1"}, "refs/heads/d1", 4u},
      {{"base", "d1", "d2"}, "refs/heads/d2", 5u},
  };

  struct QueryCase {
    std::string pattern;
    bool is_regex;
    bool case_sensitive;
    std::string file_regex;
    std::string neg_file_regex;
  };
  const std::vector<QueryCase> queries = {
      // Literal case-sensitive
      {"SHARED_ALL_FILES", false, true, "", ""},
      {"BASE_A_ONLY_VALUE", false, true, "", ""},
      {"D1_MODIFIED_A_VALUE", false, true, "", ""},
      {"OLD_CHARLIE_TOKEN_42", false, true, "", ""},
      {"NEW_CHARLIE_REBORN_99", false, true, "", ""},
      {"RENAMED_PAYLOAD_MARKER_777", false, true, "", ""},
      {"D1_BRAVO_VALUE_100", false, true, "", ""},
      {"D2_BRAVO_UPDATED_200", false, true, "", ""},
      {"OTHER_HEADER_CONST", false, true, "", ""},
      {"HelloWorldToken", false, true, "", ""},
      {"()", false, true, "", ""},  // < 3 bytes (no trigrams)
      {"NO_SUCH_TOKEN_ZZZZ", false, true, "", ""},
      // Literal case-insensitive
      {"helloworldtoken", false, false, "", ""},
      {"shared_all_files", false, false, "", ""},
      {"charlie", false, false, "", ""},
      // Regex (RE2)
      {"(OLD|NEW)_CHARLIE_[A-Z]+_[0-9]+", true, true, "", ""},
      {"int [a-z_]+_func\\(", true, true, "", ""},
      {"^#define OTHER_HEADER_CONST [0-9]+$", true, true, "", ""},
      {"D[12]_BRAVO_[A-Z]+_[0-9]+", true, true, "", ""},
      {"helloworldtoken", true, false, "", ""},
      // file: and -file: filters
      {"SHARED_ALL_FILES", false, true, "\\.c$", ""},
      {"SHARED_ALL_FILES", false, true, "\\.h$", ""},
      {"SHARED_ALL_FILES", false, true, "", "\\.h$"},
      {"SHARED_ALL_FILES", false, true, "^[ae]\\.c$", ""},
      {"return [A-Z0-9_]+", true, true, "\\.c$", "b\\.c$"},
      {"func", false, false, "\\.c$", "^(a|c)\\.c$"},
  };

  for (const auto& sc : stacks) {
    const ResolvedStack stack = catalog->resolve_stack("golden", sc.ids);
    CHECK(stack.visible_file_count() == sc.expected_visible_files);

    // Also verify resolve_stack_for_layer produces identical stack.
    const ResolvedStack by_chain =
        catalog->resolve_stack_for_layer(sc.ids.back());
    CHECK(by_chain.layers.size() == stack.layers.size());
    CHECK(by_chain.visible_file_count() == stack.visible_file_count());

    for (const auto& qc : queries) {
      const auto got =
          qc.is_regex
              ? search_stack_regex(*store, stack, qc.pattern, qc.file_regex,
                                   qc.neg_file_regex, qc.case_sensitive)
              : search_stack_literal(*store, stack, qc.pattern,
                                     qc.case_sensitive, qc.file_regex,
                                     qc.neg_file_regex);
      const auto expected =
          run_git_grep(bare_repo, sc.git_rev, qc.pattern, qc.is_regex,
                       qc.case_sensitive, qc.file_regex, qc.neg_file_regex);
      INFO("Stack=" << sc.git_rev << " pattern='" << qc.pattern
                    << "' regex=" << qc.is_regex
                    << " cs=" << qc.case_sensitive
                    << " file='" << qc.file_regex
                    << "' -file='" << qc.neg_file_regex << "'");
      REQUIRE(got == expected);
    }
  }

  // Unlimited labels (> 70 labels sharing one base, zero 64-branch cap!).
  for (int i = 0; i < 75; ++i) {
    const std::string lid = "hf_" + std::to_string(i);
    const std::string lbl = "tag/hotfix-" + std::to_string(i);
    const std::string ref = "refs/heads/hotfix/" + std::to_string(i);
    (void)catalog->build_delta_layer(bare_repo, "base", lbl, ref, lid);
  }
  const auto base_layer = catalog->require_layer("base");
  const auto other_doc = base_layer->find_changed_path("other.h");
  REQUIRE(other_doc.has_value());
  const BlobSha base_other_sha = base_layer->changed_blob_sha(*other_doc);

  const auto labels =
      catalog->labels_for_path_blob("golden", "other.h", base_other_sha);
  // base + d1 + d2 + 70 hotfixes (hf_5..hf_74) = 73 labels (> 70, > 64!).
  CHECK(labels.size() == 73u);
  CHECK(std::find(labels.begin(), labels.end(), "release/base") != labels.end());
  CHECK(std::find(labels.begin(), labels.end(), "release/d1") != labels.end());
  CHECK(std::find(labels.begin(), labels.end(), "release/d2") != labels.end());
  CHECK(std::find(labels.begin(), labels.end(), "tag/hotfix-74") != labels.end());
  // Modified (0..2) and deleted (3..4) hotfixes MUST NOT appear!
  for (int i = 0; i < 5; ++i) {
    CHECK(std::find(labels.begin(), labels.end(),
                    "tag/hotfix-" + std::to_string(i)) == labels.end());
  }

  // Verify modified hotfix label attribution.
  const auto hf0 = catalog->require_layer("hf_0");
  const auto hf0_other = hf0->find_changed_path("other.h");
  REQUIRE(hf0_other.has_value());
  const auto hf0_labels = catalog->labels_for_path_blob(
      "golden", "other.h", hf0->changed_blob_sha(*hf0_other));
  REQUIRE(hf0_labels.size() == 1u);
  CHECK(hf0_labels[0] == "tag/hotfix-0");

  // Fail-closed LayerNotReadyError tests.
  {
    const std::vector<std::string> bad_missing = {"base", "does_not_exist"};
    bool caught = false;
    try {
      (void)catalog->resolve_stack("golden", bad_missing);
    } catch (const LayerNotReadyError& e) {
      caught = true;
      CHECK(e.error_code() == "layer_not_ready");
      CHECK(e.layer_id() == "does_not_exist");
    }
    CHECK(caught);

    // Missing parent during build_delta_layer fails closed too.
    CHECK_THROWS_AS(catalog->build_delta_layer(bare_repo, "ghost_parent", "lbl",
                                               "refs/heads/d1", "ghost_child"),
                    LayerNotReadyError);

    // Simulated `.writing` file on disk is NEVER loaded and fails closed.
    const auto writing_file = catalog->layers_dir() / "in_progress.writing";
    {
      std::ofstream ofs(writing_file, std::ios::binary);
      ofs << "SPLMLYR1partial_uncommitted_data";
    }
    catalog->scan_layers();
    CHECK_FALSE(catalog->has_layer("in_progress"));
    const std::vector<std::string> bad_writing = {"base", "in_progress"};
    caught = false;
    try {
      (void)catalog->resolve_stack("golden", bad_writing);
    } catch (const LayerNotReadyError& e) {
      caught = true;
      CHECK(e.error_code() == "layer_not_ready");
      CHECK(e.layer_id() == "in_progress");
    }
    CHECK(caught);
    std::filesystem::remove(writing_file);

    // Corrupted & truncated `.layer` files are NEVER loaded and fail closed.
    const auto corrupt_file = catalog->layers_dir() / "corrupt_l.layer";
    std::filesystem::copy_file(catalog->layers_dir() / "d1.layer", corrupt_file);
    corrupt_flip_byte(corrupt_file, 20);
    const auto trunc_file = catalog->layers_dir() / "trunc_l.layer";
    std::filesystem::copy_file(catalog->layers_dir() / "d1.layer", trunc_file);
    std::filesystem::resize_file(trunc_file, 40);

    catalog->scan_layers();
    CHECK_FALSE(catalog->has_layer("corrupt_l"));
    CHECK_FALSE(catalog->has_layer("trunc_l"));
    CHECK_THROWS_AS(catalog->require_layer("corrupt_l"), LayerNotReadyError);
    CHECK_THROWS_AS(catalog->require_layer("trunc_l"), LayerNotReadyError);
    std::filesystem::remove(corrupt_file);
    std::filesystem::remove(trunc_file);
  }

  // Safe layer removal (`cascade=false` refused on parents, `cascade=true` removes tree).
  CHECK_THROWS_AS(catalog->remove_layer("base", /*cascade=*/false),
                  std::runtime_error);
  CHECK_THROWS_AS(catalog->remove_layer("d1", /*cascade=*/false),
                  std::runtime_error);
  CHECK(catalog->has_layer("base"));
  CHECK(catalog->has_layer("d1"));

  // Leaf layer removal succeeds with cascade=false.
  const auto removed_leaf = catalog->remove_layer("d2", /*cascade=*/false);
  REQUIRE(removed_leaf.size() == 1u);
  CHECK(removed_leaf[0] == "d2");
  CHECK_FALSE(catalog->has_layer("d2"));

  // Cascade removal of base removes base + d1 + all 75 hotfixes = 77 layers.
  const auto removed_all = catalog->remove_layer("base", /*cascade=*/true);
  CHECK(removed_all.size() == 77u);
  CHECK(catalog->list_layers("golden").empty());

  // Cold reload confirms removed layers are gone on disk too.
  catalog.reset();
  store.reset();
  auto reloaded_store = BlobStore::open(data_dir);
  auto reloaded_cat = LayerCatalog::open(*reloaded_store, data_dir);
  CHECK(reloaded_cat->list_layers().empty());

  git_libgit2_shutdown();
}

TEST_CASE("P2: Crash / SIGKILL atomicity") {
  REQUIRE(git_libgit2_init() >= 0);

  TempDir work("splm_p2_crash");
  const auto bare_repo = work.path / "bare.git";

  // Create a bare repo with 500 C files so base layer build takes ~30-80 ms,
  // allowing staggered SIGKILL signals to span git walk, blob ingest, `.writing`
  // write+fsync, and post-rename completion.
  {
    git_repository* repo = nullptr;
    REQUIRE(git_repository_init(&repo, bare_repo.c_str(), /*is_bare=*/1) == 0);
    std::map<std::string, std::string> files;
    for (int p = 0; p < 10; ++p) {
      for (int f = 0; f < 50; ++f) {
        std::string path = "mod_" + std::to_string(p) + "/src_" +
                           std::to_string(f) + ".c";
        files.emplace(std::move(path), make_synthetic_c_file(p, 0, f, 0));
      }
    }
    (void)commit_file_map(repo, "refs/heads/main", files);
    git_repository_free(repo);
  }

  // First measure baseline build time in a throwaway dir to calibrate delays
  // right around the `.writing` -> `fsync` -> `rename` transition window.
  double baseline_ms = 50.0;
  {
    const auto cal_data = work.path / "cal_data";
    BlobStoreOptions bopts;
    bopts.num_threads = 2;
    auto s = BlobStore::open(cal_data, bopts);
    auto c = LayerCatalog::open(*s, cal_data);
    LayerBuildOptions lopts;
    lopts.num_threads = 2;
    const auto st = c->build_base_layer(bare_repo, "crashrepo", "main",
                                        "refs/heads/main", "cal_base", lopts);
    baseline_ms = std::max(10.0, st.build_ms);
  }

  // Staggered microsecond/millisecond delays spanning 2%..140% of baseline_ms.
  const std::vector<useconds_t> delays_us = {
      100,
      500,
      static_cast<useconds_t>(baseline_ms * 150.0),
      static_cast<useconds_t>(baseline_ms * 350.0),
      static_cast<useconds_t>(baseline_ms * 550.0),
      static_cast<useconds_t>(baseline_ms * 700.0),
      static_cast<useconds_t>(baseline_ms * 800.0),
      static_cast<useconds_t>(baseline_ms * 880.0),
      static_cast<useconds_t>(baseline_ms * 940.0),
      static_cast<useconds_t>(baseline_ms * 1000.0),
      static_cast<useconds_t>(baseline_ms * 1150.0),
      static_cast<useconds_t>(baseline_ms * 1400.0),
  };

  int killed_incomplete = 0;
  int completed_intact = 0;
  int writing_artifacts_seen = 0;

  for (size_t i = 0; i < delays_us.size(); ++i) {
    const auto iter_data = work.path / ("data_" + std::to_string(i));
    const std::string lid = "crash_layer_" + std::to_string(i);

    // Pre-initialize empty store before fork so child only runs build_base_layer.
    {
      auto s = BlobStore::open(iter_data);
      auto c = LayerCatalog::open(*s, iter_data);
    }

    const pid_t pid = ::fork();
    REQUIRE(pid >= 0);
    if (pid == 0) {
      try {
        BlobStoreOptions bopts;
        bopts.num_threads = 2;
        auto child_store = BlobStore::open(iter_data, bopts);
        auto child_cat = LayerCatalog::open(*child_store, iter_data);
        LayerBuildOptions lopts;
        lopts.num_threads = 2;
        (void)child_cat->build_base_layer(bare_repo, "crashrepo", "main",
                                          "refs/heads/main", lid, lopts);
      } catch (...) {
        ::_exit(2);
      }
      ::_exit(0);
    }

    ::usleep(delays_us[i]);
    ::kill(pid, SIGKILL);
    int status = 0;
    REQUIRE(::waitpid(pid, &status, 0) == pid);

    const bool has_writing =
        std::filesystem::exists(iter_data / "layers" / (lid + ".writing"));
    if (has_writing) ++writing_artifacts_seen;

    // Parent opens BlobStore and LayerCatalog cleanly — NEVER corrupt!
    auto store = BlobStore::open(iter_data);
    auto catalog = LayerCatalog::open(*store, iter_data);

    if (catalog->has_layer(lid)) {
      // Child finished atomic rename before SIGKILL: must be 100% intact!
      ++completed_intact;
      const auto stack = catalog->resolve_stack("crashrepo", {lid});
      CHECK(stack.visible_file_count() == 500u);
      const auto hits =
          search_stack_literal(*store, stack, "BASE_ONLY_SENTINEL_p7_s0_f25");
      REQUIRE(hits.size() == 1u);
      CHECK(hits[0].path == "mod_7/src_25.c");
    } else {
      // Child was killed before rename: MUST fail closed with LayerNotReadyError!
      ++killed_incomplete;
      bool caught = false;
      try {
        (void)catalog->resolve_stack("crashrepo", {lid});
      } catch (const LayerNotReadyError& e) {
        caught = true;
        CHECK(e.error_code() == "layer_not_ready");
        CHECK(e.layer_id() == lid);
      }
      CHECK(caught);
    }
  }

  std::cout << "[P2 Crash / SIGKILL Report]\n"
            << "  Total staggered SIGKILL trials: " << delays_us.size() << "\n"
            << "  Killed before atomic commit (fail-closed LayerNotReadyError): "
            << killed_incomplete << "\n"
            << "  Completed atomically intact before SIGKILL: "
            << completed_intact << "\n"
            << "  Observed .writing artifacts safely rejected: "
            << writing_artifacts_seen << "\n";

  CHECK(killed_incomplete >= 1);

  git_libgit2_shutdown();
}

TEST_CASE("P2: Multi-stack incremental segments & reload stress (sanitizer-safe)") {
  REQUIRE(git_libgit2_init() >= 0);

  TempDir work("splm_p2_stress");
  const auto bare_repo = work.path / "bare.git";
  const auto data_dir = work.path / "data";

  git_repository* repo = nullptr;
  REQUIRE(git_repository_init(&repo, bare_repo.c_str(), /*is_bare=*/1) == 0);

  std::map<std::string, std::string> base_files;
  for (int p = 0; p < 10; ++p) {
    for (int f = 0; f < 50; ++f) {
      base_files["pkg_" + std::to_string(p) + "/f_" + std::to_string(f) + ".c"] =
          make_synthetic_c_file(p, 0, f, 0);
    }
  }
  const git_oid base_oid =
      commit_file_map(repo, "refs/heads/base", base_files);

  for (int d = 1; d <= 15; ++d) {
    auto df = base_files;
    for (int k = 0; k < 25; ++k) {
      const int p = (d + k) % 10;
      const int f = (d * 3 + k) % 50;
      df["pkg_" + std::to_string(p) + "/f_" + std::to_string(f) + ".c"] =
          make_synthetic_c_file(p, 0, f, d);
    }
    df.erase("pkg_" + std::to_string(d % 10) + "/f_49.c");
    df["pkg_" + std::to_string(d % 10) + "/added_" + std::to_string(d) + ".c"] =
        "int added_delta_" + std::to_string(d) + "(void) { return " +
        std::to_string(d) + "; }\n";
    (void)commit_file_map(repo, "refs/heads/d_" + std::to_string(d), df,
                          &base_oid);
  }
  git_repository_free(repo);

  {
    auto store = BlobStore::open(data_dir);
    auto catalog = LayerCatalog::open(*store, data_dir);
    (void)catalog->build_base_layer(bare_repo, "stress", "base",
                                    "refs/heads/base", "base");
    for (int d = 1; d <= 15; ++d) {
      (void)catalog->build_delta_layer(bare_repo, "base",
                                       "delta/" + std::to_string(d),
                                       "refs/heads/d_" + std::to_string(d),
                                       "d_" + std::to_string(d));
    }
  }

  // Cold reload all 16 layers + 15 incremental BlobStore segments from disk.
  auto store = BlobStore::open(data_dir);
  auto catalog = LayerCatalog::open(*store, data_dir);
  CHECK(catalog->list_layers("stress").size() == 16u);

  const auto stack7 = catalog->resolve_stack("stress", {"base", "d_7"});
  CHECK(stack7.visible_file_count() == 500u);  // 500 - 1 deleted + 1 added
  const auto hits7 = search_stack_literal(*store, stack7, "DELTA_REV_TOKEN_7");
  CHECK(hits7.size() == 25u);
  const auto added7 = search_stack_literal(*store, stack7, "added_delta_7");
  REQUIRE(added7.size() == 1u);
  CHECK(added7[0].path == "pkg_7/added_7.c");

  git_libgit2_shutdown();
}

TEST_CASE("P2: Scale 50k base + 200 deltas (100-500 changed files each)") {
  REQUIRE(git_libgit2_init() >= 0);

  TempDir work("splm_p2_scale50k");
  const auto bare_repo = work.path / "bare50k.git";
  const auto data_dir = work.path / "data";

  constexpr int kNumPkgs = 100;
  constexpr int kSubsPerPkg = 10;
  constexpr int kFilesPerSub = 50;
  constexpr int kTotalBaseFiles = kNumPkgs * kSubsPerPkg * kFilesPerSub;  // 50,000
  constexpr int kNumDeltas = 200;

  // 1. Fast libgit2 ODB tree construction: 1 base of 50,000 files + 200 deltas.
  const auto t_git_start = std::chrono::steady_clock::now();
  git_repository* repo = nullptr;
  REQUIRE(git_repository_init(&repo, bare_repo.c_str(), /*is_bare=*/1) == 0);

  git_signature* sig = nullptr;
  REQUIRE(git_signature_new(&sig, "SPLM Scale", "scale@splm.local", 1700001000,
                            0) == 0);

  // Store leaf OIDs + cached subtree OIDs for O(changed) delta commits!
  std::vector<std::array<std::array<git_oid, kFilesPerSub>, kSubsPerPkg>>
      base_file_oids(kNumPkgs);
  std::vector<std::array<git_oid, kSubsPerPkg>> base_sub_oids(kNumPkgs);
  std::vector<git_oid> base_pkg_oids(kNumPkgs);

  std::array<std::string, kFilesPerSub> file_names;
  for (int f = 0; f < kFilesPerSub; ++f) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "file_%02d.c", f);
    file_names[f] = buf;
  }
  std::array<std::string, kSubsPerPkg> sub_names;
  for (int s = 0; s < kSubsPerPkg; ++s) {
    sub_names[s] = "sub_" + std::to_string(s);
  }
  std::vector<std::string> pkg_names(kNumPkgs);
  for (int p = 0; p < kNumPkgs; ++p) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "pkg_%02d", p);
    pkg_names[p] = buf;
  }

  git_treebuilder* root_tb = nullptr;
  REQUIRE(git_treebuilder_new(&root_tb, repo, nullptr) == 0);

  for (int p = 0; p < kNumPkgs; ++p) {
    git_treebuilder* pkg_tb = nullptr;
    REQUIRE(git_treebuilder_new(&pkg_tb, repo, nullptr) == 0);
    for (int s = 0; s < kSubsPerPkg; ++s) {
      git_treebuilder* sub_tb = nullptr;
      REQUIRE(git_treebuilder_new(&sub_tb, repo, nullptr) == 0);
      for (int f = 0; f < kFilesPerSub; ++f) {
        const std::string content = make_synthetic_c_file(p, s, f, 0);
        git_oid boid{};
        REQUIRE(git_blob_create_from_buffer(&boid, repo, content.data(),
                                            content.size()) == 0);
        base_file_oids[p][s][f] = boid;
        REQUIRE(git_treebuilder_insert(nullptr, sub_tb, file_names[f].c_str(),
                                       &boid, GIT_FILEMODE_BLOB) == 0);
      }
      git_oid sub_oid{};
      REQUIRE(git_treebuilder_write(&sub_oid, sub_tb) == 0);
      git_treebuilder_free(sub_tb);
      base_sub_oids[p][s] = sub_oid;
      REQUIRE(git_treebuilder_insert(nullptr, pkg_tb, sub_names[s].c_str(),
                                     &sub_oid, GIT_FILEMODE_TREE) == 0);
    }
    git_oid pkg_oid{};
    REQUIRE(git_treebuilder_write(&pkg_oid, pkg_tb) == 0);
    git_treebuilder_free(pkg_tb);
    base_pkg_oids[p] = pkg_oid;
    REQUIRE(git_treebuilder_insert(nullptr, root_tb, pkg_names[p].c_str(),
                                   &pkg_oid, GIT_FILEMODE_TREE) == 0);
  }

  git_oid base_tree_oid{};
  REQUIRE(git_treebuilder_write(&base_tree_oid, root_tb) == 0);
  git_treebuilder_free(root_tb);

  git_tree* base_tree = nullptr;
  REQUIRE(git_tree_lookup(&base_tree, repo, &base_tree_oid) == 0);
  git_oid base_commit_oid{};
  REQUIRE(git_commit_create(&base_commit_oid, repo, nullptr, sig, sig, "UTF-8",
                            "base 50k", base_tree, 0, nullptr) == 0);
  git_reference* base_ref = nullptr;
  REQUIRE(git_reference_create(&base_ref, repo, "refs/heads/base",
                               &base_commit_oid, 1, "base") == 0);
  git_reference_free(base_ref);
  git_tree_free(base_tree);

  git_commit* base_commit = nullptr;
  REQUIRE(git_commit_lookup(&base_commit, repo, &base_commit_oid) == 0);

  // Create 200 delta commits, each changing 100..500 files (modify + add + delete + rename).
  struct DeltaTruth {
    int num_changed = 0;
    std::string modified_path;
    std::string deleted_path;
    std::string renamed_old_path;
    std::string renamed_new_path;
    std::string added_path;
  };
  std::vector<DeltaTruth> truths(kNumDeltas);

  for (int d = 0; d < kNumDeltas; ++d) {
    const int rev_id = d + 1;
    // Deterministic size in [100, 500], average ~300 files.
    const int target_changes = 100 + ((d * 37) % 401);
    truths[d].num_changed = target_changes;

    // Pick a contiguous block of subdirs (2..10 subdirs = 100..500 files) so
    // subtree diffs are realistic and git commit generation is instant.
    const int start_sub_global = (d * 13) % (kNumPkgs * kSubsPerPkg);
    // Group modifications by (pkg, sub).
    std::map<int, std::map<int, std::vector<int>>> touched;
    for (int k = 0; k < target_changes; ++k) {
      const int idx = (start_sub_global * kFilesPerSub + k) % kTotalBaseFiles;
      const int p = idx / (kSubsPerPkg * kFilesPerSub);
      const int rem = idx % (kSubsPerPkg * kFilesPerSub);
      const int s = rem / kFilesPerSub;
      const int f = rem % kFilesPerSub;
      touched[p][s].push_back(f);
    }

    // Clone root treebuilder from base_pkg_oids and update only touched pkgs!
    git_treebuilder* d_root_tb = nullptr;
    REQUIRE(git_treebuilder_new(&d_root_tb, repo, nullptr) == 0);
    for (int p = 0; p < kNumPkgs; ++p) {
      auto pit = touched.find(p);
      if (pit == touched.end()) {
        REQUIRE(git_treebuilder_insert(nullptr, d_root_tb, pkg_names[p].c_str(),
                                       &base_pkg_oids[p],
                                       GIT_FILEMODE_TREE) == 0);
        continue;
      }

      git_treebuilder* d_pkg_tb = nullptr;
      REQUIRE(git_treebuilder_new(&d_pkg_tb, repo, nullptr) == 0);
      for (int s = 0; s < kSubsPerPkg; ++s) {
        auto sit = pit->second.find(s);
        if (sit == pit->second.end()) {
          REQUIRE(git_treebuilder_insert(nullptr, d_pkg_tb, sub_names[s].c_str(),
                                         &base_sub_oids[p][s],
                                         GIT_FILEMODE_TREE) == 0);
          continue;
        }

        git_treebuilder* d_sub_tb = nullptr;
        REQUIRE(git_treebuilder_new(&d_sub_tb, repo, nullptr) == 0);
        // Start with base files in this subdir.
        for (int f = 0; f < kFilesPerSub; ++f) {
          REQUIRE(git_treebuilder_insert(
                      nullptr, d_sub_tb, file_names[f].c_str(),
                      &base_file_oids[p][s][f], GIT_FILEMODE_BLOB) == 0);
        }

        // Apply edits for files in sit->second.
        for (size_t idx_i = 0; idx_i < sit->second.size(); ++idx_i) {
          const int f = sit->second[idx_i];
          const std::string full_path =
              pkg_names[p] + "/" + sub_names[s] + "/" + file_names[f];

          if (truths[d].deleted_path.empty() && idx_i == 0) {
            // Delete 1 file per delta.
            REQUIRE(git_treebuilder_remove(d_sub_tb, file_names[f].c_str()) == 0);
            truths[d].deleted_path = full_path;
          } else if (truths[d].renamed_old_path.empty() && idx_i == 1) {
            // Rename 1 file per delta (exact OID reuse!).
            const std::string new_name =
                "renamed_" + std::to_string(rev_id) + "_" + file_names[f];
            REQUIRE(git_treebuilder_remove(d_sub_tb, file_names[f].c_str()) == 0);
            REQUIRE(git_treebuilder_insert(
                        nullptr, d_sub_tb, new_name.c_str(),
                        &base_file_oids[p][s][f], GIT_FILEMODE_BLOB) == 0);
            truths[d].renamed_old_path = full_path;
            truths[d].renamed_new_path =
                pkg_names[p] + "/" + sub_names[s] + "/" + new_name;
          } else if (truths[d].added_path.empty() && idx_i == 2) {
            // Add a brand-new file (and also modify f).
            const std::string added_name =
                "added_" + std::to_string(rev_id) + ".c";
            const std::string added_body =
                make_synthetic_c_file(p, s, f, rev_id + 10000);
            git_oid aoid{};
            REQUIRE(git_blob_create_from_buffer(&aoid, repo, added_body.data(),
                                                added_body.size()) == 0);
            REQUIRE(git_treebuilder_insert(nullptr, d_sub_tb,
                                           added_name.c_str(), &aoid,
                                           GIT_FILEMODE_BLOB) == 0);
            truths[d].added_path =
                pkg_names[p] + "/" + sub_names[s] + "/" + added_name;

            const std::string mod_body = make_synthetic_c_file(p, s, f, rev_id);
            git_oid moid{};
            REQUIRE(git_blob_create_from_buffer(&moid, repo, mod_body.data(),
                                                mod_body.size()) == 0);
            REQUIRE(git_treebuilder_insert(nullptr, d_sub_tb,
                                           file_names[f].c_str(), &moid,
                                           GIT_FILEMODE_BLOB) == 0);
            if (truths[d].modified_path.empty()) {
              truths[d].modified_path = full_path;
            }
          } else {
            const std::string mod_body = make_synthetic_c_file(p, s, f, rev_id);
            git_oid moid{};
            REQUIRE(git_blob_create_from_buffer(&moid, repo, mod_body.data(),
                                                mod_body.size()) == 0);
            REQUIRE(git_treebuilder_insert(nullptr, d_sub_tb,
                                           file_names[f].c_str(), &moid,
                                           GIT_FILEMODE_BLOB) == 0);
            if (truths[d].modified_path.empty()) {
              truths[d].modified_path = full_path;
            }
          }
        }

        git_oid d_sub_oid{};
        REQUIRE(git_treebuilder_write(&d_sub_oid, d_sub_tb) == 0);
        git_treebuilder_free(d_sub_tb);
        REQUIRE(git_treebuilder_insert(nullptr, d_pkg_tb, sub_names[s].c_str(),
                                       &d_sub_oid, GIT_FILEMODE_TREE) == 0);
      }

      git_oid d_pkg_oid{};
      REQUIRE(git_treebuilder_write(&d_pkg_oid, d_pkg_tb) == 0);
      git_treebuilder_free(d_pkg_tb);
      REQUIRE(git_treebuilder_insert(nullptr, d_root_tb, pkg_names[p].c_str(),
                                     &d_pkg_oid, GIT_FILEMODE_TREE) == 0);
    }

    git_oid d_tree_oid{};
    REQUIRE(git_treebuilder_write(&d_tree_oid, d_root_tb) == 0);
    git_treebuilder_free(d_root_tb);

    git_tree* d_tree = nullptr;
    REQUIRE(git_tree_lookup(&d_tree, repo, &d_tree_oid) == 0);
    const git_commit* parents[1] = {base_commit};
    git_oid d_commit_oid{};
    REQUIRE(git_commit_create(&d_commit_oid, repo, nullptr, sig, sig, "UTF-8",
                              ("delta_" + std::to_string(d)).c_str(), d_tree, 1,
                              parents) == 0);
    git_reference* d_ref = nullptr;
    const std::string ref_name = "refs/heads/delta_" + std::to_string(d);
    REQUIRE(git_reference_create(&d_ref, repo, ref_name.c_str(), &d_commit_oid,
                                 1, "delta") == 0);
    git_reference_free(d_ref);
    git_tree_free(d_tree);
  }

  git_commit_free(base_commit);
  git_signature_free(sig);
  git_repository_free(repo);

  const double git_setup_ms =
      std::chrono::duration<double, std::milli>(
          std::chrono::steady_clock::now() - t_git_start)
          .count();

  // 2. Build Base Layer (50,000 files).
  auto store = BlobStore::open(data_dir);
  auto catalog = LayerCatalog::open(*store, data_dir);

  const LayerBuildStats base_stats = catalog->build_base_layer(
      bare_repo, "monorepo", "release/base", "refs/heads/base", "base_50k");
  REQUIRE(base_stats.changed_files == static_cast<uint32_t>(kTotalBaseFiles));

  const uint64_t disk_after_base = dir_total_bytes(data_dir);

  // 3. Build 200 Deltas (100-500 changed files each).
  std::vector<double> delta_build_ms;
  delta_build_ms.reserve(kNumDeltas);
  uint64_t total_raw_changed_bytes = 0;
  uint64_t total_changed_files = 0;

  for (int d = 0; d < kNumDeltas; ++d) {
    const std::string lid = "delta_" + std::to_string(d);
    const std::string lbl = "hotfix/" + std::to_string(d);
    const std::string ref = "refs/heads/delta_" + std::to_string(d);
    const LayerBuildStats ds =
        catalog->build_delta_layer(bare_repo, "base_50k", lbl, ref, lid);
    delta_build_ms.push_back(ds.build_ms);
    total_raw_changed_bytes += ds.raw_changed_bytes;
    total_changed_files += ds.changed_files;
    CHECK(ds.renamed_files >= 1u);
  }

  const uint64_t disk_after_deltas = dir_total_bytes(data_dir);
  const uint64_t disk_growth_bytes = disk_after_deltas - disk_after_base;
  const double disk_growth_ratio =
      static_cast<double>(disk_growth_bytes) /
      static_cast<double>(total_raw_changed_bytes);

  std::vector<double> sorted_delta_ms = delta_build_ms;
  std::sort(sorted_delta_ms.begin(), sorted_delta_ms.end());
  const double delta_p50_ms = sorted_delta_ms[sorted_delta_ms.size() / 2u];
  const double delta_p95_ms =
      sorted_delta_ms[(sorted_delta_ms.size() * 95u) / 100u];
  const double delta_max_ms = sorted_delta_ms.back();

  // 4. Correctness spot-checks across deltas (modify, delete, rename, add).
  for (int d : {0, 42, 199}) {
    const auto stack =
        catalog->resolve_stack("monorepo", {"base_50k", "delta_" + std::to_string(d)});
    CHECK(stack.visible_file_count() == static_cast<size_t>(kTotalBaseFiles));
    CHECK(stack.resolve_path(truths[d].deleted_path) == std::nullopt);
    CHECK(stack.resolve_path(truths[d].renamed_old_path) == std::nullopt);
    CHECK(stack.resolve_path(truths[d].renamed_new_path).has_value());
    CHECK(stack.resolve_path(truths[d].added_path).has_value());

    const auto mod_hits = search_stack_literal(
        *store, stack, "DELTA_REV_TOKEN_" + std::to_string(d + 1));
    CHECK(mod_hits.size() >= 90u);
  }

  // 5. Query latency benchmark: [base_50k] vs [base_50k, delta_i].
  const ResolvedStack base_stack =
      catalog->resolve_stack("monorepo", {"base_50k"});
  std::vector<ResolvedStack> delta_stacks;
  for (int d : {0, 25, 50, 100, 150, 199}) {
    delta_stacks.push_back(catalog->resolve_stack(
        "monorepo", {"base_50k", "delta_" + std::to_string(d)}));
  }

  const std::vector<std::string> bench_queries = {
      "BENCH_SHARED_NEEDLE_ALPHA",
      "BENCH_MEDIUM_NEEDLE_BETA",
      "BENCH_SHARED_NEEDLE_ALPHA hotpath",
      "BENCH_MEDIUM_NEEDLE_BETA packet",
  };

  // Warmup page cache and ZSTD contexts.
  for (const auto& q : bench_queries) {
    auto h0 = search_stack_literal(*store, base_stack, q);
    REQUIRE(!h0.empty());
    auto h1 = search_stack_literal(*store, delta_stacks[0], q);
    REQUIRE(!h1.empty());
  }

  constexpr int kRounds = 15;
  std::vector<double> base_round_ms;
  std::vector<double> stack_round_ms;
  base_round_ms.reserve(kRounds);
  stack_round_ms.reserve(kRounds);

  for (int r = 0; r < kRounds; ++r) {
    const auto t0 = std::chrono::steady_clock::now();
    size_t base_hits_cnt = 0;
    for (const auto& q : bench_queries) {
      base_hits_cnt += search_stack_literal(*store, base_stack, q).size();
    }
    const auto t1 = std::chrono::steady_clock::now();
    base_round_ms.push_back(
        std::chrono::duration<double, std::milli>(t1 - t0).count() /
        static_cast<double>(bench_queries.size()));

    const auto& ds = delta_stacks[static_cast<size_t>(r) % delta_stacks.size()];
    const auto t2 = std::chrono::steady_clock::now();
    size_t stack_hits_cnt = 0;
    for (const auto& q : bench_queries) {
      stack_hits_cnt += search_stack_literal(*store, ds, q).size();
    }
    const auto t3 = std::chrono::steady_clock::now();
    stack_round_ms.push_back(
        std::chrono::duration<double, std::milli>(t3 - t2).count() /
        static_cast<double>(bench_queries.size()));

    CHECK(base_hits_cnt > 0u);
    CHECK(stack_hits_cnt > 0u);
  }

  std::sort(base_round_ms.begin(), base_round_ms.end());
  std::sort(stack_round_ms.begin(), stack_round_ms.end());
  const double base_query_p50_ms = base_round_ms[kRounds / 2];
  const double stack_query_p50_ms = stack_round_ms[kRounds / 2];
  const double query_ratio = stack_query_p50_ms / base_query_p50_ms;
  const double rss_mib = current_rss_mib();

  std::cout << std::fixed << std::setprecision(3)
            << "\n[P2 Scale Benchmark Report: 50,000-File Base + 200 Deltas]\n"
            << "  Synthetic git repo setup:  " << git_setup_ms << " ms\n"
            << "  Base build (50,000 files): " << base_stats.build_ms << " ms"
            << " (raw=" << (base_stats.raw_changed_bytes / (1024.0 * 1024.0))
            << " MiB, disk_after_base="
            << (disk_after_base / (1024.0 * 1024.0)) << " MiB)\n"
            << "  200 Deltas (" << total_changed_files
            << " total changed files, avg "
            << (static_cast<double>(total_changed_files) / kNumDeltas)
            << "/delta):\n"
            << "    Delta build latency: p50=" << delta_p50_ms
            << " ms, p95=" << delta_p95_ms
            << " ms, max=" << delta_max_ms << " ms (gate: <= 1000.0 ms)\n"
            << "    Raw changed content: " << total_raw_changed_bytes
            << " bytes (" << (total_raw_changed_bytes / (1024.0 * 1024.0))
            << " MiB)\n"
            << "    Disk growth:         " << disk_growth_bytes << " bytes ("
            << (disk_growth_bytes / (1024.0 * 1024.0)) << " MiB)\n"
            << "    Disk growth ratio:   " << disk_growth_ratio
            << "x (gate: <= 1.20x)\n"
            << "  Query latency (per query, p50 over " << kRounds << " rounds):\n"
            << "    Base [base_50k]:            " << base_query_p50_ms << " ms\n"
            << "    Stack [base_50k, delta_i]:  " << stack_query_p50_ms << " ms\n"
            << "    Stack / Base query ratio:   " << query_ratio
            << "x (gate: <= 2.00x)\n"
            << "  Resident memory (RSS):        " << rss_mib << " MiB\n";

  // Assert ALL 4 Spec P2 Scale Gates!
  CHECK(delta_max_ms <= 1000.0);
  CHECK(query_ratio <= 2.0);
  CHECK(disk_growth_ratio <= 1.20);
  CHECK(rss_mib < 1024.0);

  // Verify cold reload of all 201 layers from disk.
  catalog.reset();
  store.reset();
  const auto t_reload0 = std::chrono::steady_clock::now();
  auto reloaded_store = BlobStore::open(data_dir);
  auto reloaded_cat = LayerCatalog::open(*reloaded_store, data_dir);
  const double reload_ms =
      std::chrono::duration<double, std::milli>(
          std::chrono::steady_clock::now() - t_reload0)
          .count();
  CHECK(reloaded_cat->list_layers("monorepo").size() ==
        static_cast<size_t>(kNumDeltas + 1));
  std::cout << "  Cold reload (201 layers + 110k blobs): " << reload_ms
            << " ms, RSS=" << current_rss_mib() << " MiB\n";

  git_libgit2_shutdown();
}
