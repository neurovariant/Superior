class Sup < Formula
  desc "NEON/AVX2, AOT trigram, Metal GPU & layered Git code search suite"
  homepage "https://github.com/neurovariant/Superior"
  url "https://github.com/neurovariant/Superior/archive/refs/tags/v0.2.0.tar.gz"
  sha256 "f9d952aadc5d2260c535a5d7923dd8d1d1823668b98318ce6ea4e473d97adee3"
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

  def install
    args = std_cmake_args + [
      "-DCMAKE_BUILD_TYPE=Release",
      "-DSUP_HTTPLIB_INCLUDE_DIR=#{Formula["cpp-httplib"].opt_include}",
      "-DSUP_JSON_INCLUDE_DIR=#{Formula["nlohmann-json"].opt_include}",
      "-DSUP_DOCTEST_INCLUDE_DIR=#{Formula["doctest"].opt_include}",
    ]
    system "cmake", "-S", ".", "-B", "build", *args
    targets = %w[sup sup-aot sup-mcp supd]
    targets << "sup-metal" if OS.mac?
    system "cmake", "--build", "build", "--target", *targets
    system "cmake", "--install", "build"
  end

  test do
    assert_match "sup #{version}", shell_output("#{bin}/sup --version")
    assert_match "sup-aot #{version}", shell_output("#{bin}/sup aot --version")
    assert_match "sup-mcp #{version}", shell_output("#{bin}/sup mcp --version")
    assert_match "supd #{version}", shell_output("#{bin}/sup serve --version")
    if OS.mac? && Hardware::CPU.arm?
      assert_match "sup-metal #{version}", shell_output("#{bin}/sup gpu --version")
    end

    (testpath/"sample.txt").write("alpha\nBlobStore\nomega\n")
    assert_equal "1", shell_output("#{bin}/sup -c BlobStore #{testpath}/sample.txt").strip
  end
end
