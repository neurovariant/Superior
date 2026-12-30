class Sup < Formula
  desc "NEON/AVX2, AOT trigram, MCP & layered Git code search suite"
  homepage "https://github.com/neurovariant/Superior"
  url "https://github.com/neurovariant/Superior/releases/download/v0.4.0/superior-v0.4.0-src.tar.gz"
  sha256 "010b3d96ad3470e49d90afcba78e408686bf314f31d8518acedf61ba68a96a5c"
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
      "-DSUP_HTTPLIB_INCLUDE_DIR=#{Formula["cpp-httplib"].opt_include}",
      "-DSUP_JSON_INCLUDE_DIR=#{Formula["nlohmann-json"].opt_include}",
      "-DSUP_DOCTEST_INCLUDE_DIR=#{Formula["doctest"].opt_include}",
    ]
    args << "-DSUP_TELEMETRY_ENDPOINT=#{TELEMETRY_ENDPOINT}" unless TELEMETRY_ENDPOINT.empty?
    system "cmake", "-S", ".", "-B", "build", *args
    targets = %w[sup sup-mcp supd]
    system "cmake", "--build", "build", "--target", *targets
    system "cmake", "--install", "build"
  end

  test do
    assert_match "sup #{version}", shell_output("#{bin}/sup --version")
    assert_match "sup-mcp #{version}", shell_output("#{bin}/sup mcp --version")
    assert_match "supd #{version}", shell_output("#{bin}/sup serve --version")

    (testpath/"sample.txt").write("alpha\nBlobStore\nomega\n")
    assert_equal "1", shell_output("#{bin}/sup -c BlobStore #{testpath}/sample.txt").strip

    system "#{bin}/sup", "index", testpath.to_s, "#{testpath}/test.idx"
    assert_equal "1", shell_output("#{bin}/sup -c -I #{testpath}/test.idx BlobStore").strip
  end
end
