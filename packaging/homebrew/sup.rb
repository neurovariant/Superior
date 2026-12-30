class Sup < Formula
  desc "NEON/AVX2, AOT trigram, MCP & layered Git code search suite"
  homepage "https://github.com/neurovariant/Superior"
  url "https://github.com/neurovariant/Superior/archive/refs/tags/v0.4.1.tar.gz"
  sha256 "8a741a1a6300a318f93d61f4110135085bbc21db88fbe41547eabaa6f2e2dbac"
  license "MIT"
  head "https://github.com/neurovariant/Superior.git", branch: "main"

  depends_on "cmake" => :build
  depends_on "cpp-httplib" => :build
  depends_on "doctest" => :build
  depends_on "nlohmann-json" => :build
  depends_on "pkg-config" => :build

  depends_on "abseil"
  depends_on "libgit2"
  depends_on "re2"
  depends_on "zstd"

  # Optional HTTPS collector URL for opt-in telemetry (leave blank to inherit CMakeLists.txt default).
  TELEMETRY_ENDPOINT = "".freeze

  def install
    args = std_cmake_args + [
      "-DCMAKE_BUILD_TYPE=Release",
      "-DSUP_AUTO_INDEX=ON",
      "-DSUP_HTTPLIB_INCLUDE_DIR=#{Formula["cpp-httplib"].opt_include}",
      "-DSUP_JSON_INCLUDE_DIR=#{Formula["nlohmann-json"].opt_include}",
      "-DSUP_DOCTEST_INCLUDE_DIR=#{Formula["doctest"].opt_include}",
    ]
    args << "-DSUP_TELEMETRY_ENDPOINT=#{TELEMETRY_ENDPOINT}" unless TELEMETRY_ENDPOINT.empty?
    system "cmake", "-S", ".", "-B", "build", *args
    targets = %w[sup sup-mcp supd]
    system "cmake", "--build", "build", "--target", *targets
    system "cmake", "--install", "build"
    (libexec/"sup-shims").install "packaging/homebrew/rg"
    bin.install "packaging/homebrew/sup-setup"
  end

  def caveats
    <<~EOS
      sup automatically indexes single-directory Git searches. Use --live to skip it.
      Run sup-setup --zsh once to route common rg searches through sup in new terminals.
      For one agent session only, run sup-setup -- codex or sup-setup -- claude.
      Keep ripgrep installed for unsupported flags and piped input.
    EOS
  end

  test do
    assert_match "sup #{version}", shell_output("#{bin}/sup --version")
    assert_match "sup-mcp #{version}", shell_output("#{bin}/sup mcp --version")
    assert_match "supd #{version}", shell_output("#{bin}/sup serve --version")

    (testpath/"sample.txt").write("alpha\nBlobStore\nomega\n")
    assert_equal "1", shell_output("#{bin}/sup -c BlobStore #{testpath}/sample.txt").strip

    system "#{bin}/sup", "index", testpath.to_s, "#{testpath}/test.idx"
    assert_equal "1", shell_output("#{bin}/sup -c -I #{testpath}/test.idx BlobStore").strip

    assert_predicate bin/"sup-setup", :executable?
    ENV["XDG_CACHE_HOME"] = (testpath/"cache").to_s
    (testpath/"repo/.git").mkpath
    (testpath/"repo/test.txt").write("BlobStore\n")
    assert_match "auto-index=built", shell_output("#{bin}/sup --explain BlobStore repo 2>&1")
    assert_match "auto-index=hit", shell_output("#{bin}/sup --explain BlobStore repo 2>&1")
    assert_match "BlobStore", shell_output("#{libexec}/sup-shims/rg -n BlobStore repo")
  end
end
