# Homebrew tap formula template for neurovariant/homebrew-sup.
# Once the v0.1.1 GitHub Release is published, replace the placeholder sha256
# below with the SHA-256 of the v0.1.1 source tarball:
#   curl -fsSL https://github.com/neurovariant/Superior/archive/refs/tags/v0.1.1.tar.gz | shasum -a 256
class Sup < Formula
  desc "NEON/AVX2, AOT trigram, Metal GPU & layered Git code search suite"
  homepage "https://github.com/neurovariant/Superior"
  url "https://github.com/neurovariant/Superior/archive/refs/tags/v0.1.1.tar.gz"
  sha256 "REPLACE_WITH_V0_1_1_SOURCE_TARBALL_SHA256"
  license "MIT"
  head "https://github.com/neurovariant/Superior.git", branch: "main"

  depends_on "cmake" => :build
  depends_on "cpp-httplib" => :build
  depends_on "doctest" => :build
  depends_on "nlohmann-json" => :build
  depends_on "pkg-config" => :build

  depends_on "libgit2"
  depends_on "re2"
  depends_on "zstd"

  def install
    system "cmake", "-S", ".", "-B", "build", *std_cmake_args, "-DCMAKE_BUILD_TYPE=Release"
    targets = %w[sup sup-aot supd]
    targets << "sup-metal" if OS.mac?
    system "cmake", "--build", "build", "--target", *targets
    # Installs sibling binaries (sup, sup-aot, supd, and sup-metal on macOS) into bin/
    # and LICENSE into share/licenses/sup/.
    system "cmake", "--install", "build"
  end

  test do
    assert_match "sup #{version}", shell_output("#{bin}/sup --version")
    assert_match "sup-aot #{version}", shell_output("#{bin}/sup aot --version")
    assert_match "supd #{version}", shell_output("#{bin}/sup serve --version")
    if OS.mac? && Hardware::CPU.arm?
      assert_match "sup-metal #{version}", shell_output("#{bin}/sup gpu --version")
    end
  end
end
