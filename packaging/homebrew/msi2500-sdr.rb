# Homebrew formula for libmsi2500.
#
# Lives in a tap (github.com/ErikThiart/homebrew-sdr, Formula/msi2500-sdr.rb):
#   brew install ErikThiart/sdr/msi2500-sdr
# packaging/homebrew/update.sh fills in url and sha256 for a release tag.
class Msi2500Sdr < Formula
  desc "Waveglass Core: driver for Mirics MSi2500/MSi001 USB SDR receivers"
  homepage "https://github.com/ErikThiart/waveglass-core"
  url "https://github.com/ErikThiart/waveglass-core/archive/refs/tags/v1.0.1.tar.gz"
  sha256 "d3eb1fc7dccd86c6a7fb7f6f81e2dcc61d7fdd046553e805d4f5e7be86c7dad4"
  license "MIT"
  head "https://github.com/ErikThiart/waveglass-core.git", branch: "main"

  bottle do
    root_url "https://github.com/ErikThiart/waveglass-core/releases/download/v1.0.1"
    rebuild 1
    sha256 cellar: :any, arm64_tahoe:   "ce51690bb49d23d5324281ee21505d75059753893591a9d7a964298b8ca0e81e"
    sha256 cellar: :any, arm64_sequoia: "9dd660e64d0845a07acee4affb15d446d658f168dd88d9f16ae26198de4fa296"
    sha256 cellar: :any, sequoia:       "bf4850d44fb31efa5434ef36f31a0b5f258518ed6221e6106cde7a52931f3d1a"
  end

  depends_on "pkg-config" => [:build, :test]
  depends_on "libusb"

  def install
    system "make", "PREFIX=#{prefix}"
    system "make", "install", "PREFIX=#{prefix}"
    doc.install "README.md", "CHANGELOG.md", "docs/API.md", "docs/DSP.md"
  end

  def caveats
    <<~EOS
      No driver install is needed on macOS. Plug the receiver in and run:
        msi_info
      For SoapySDR applications (GQRX, SDR++, CubicSDR), build the module from
      the source's soapy/ folder; see the README.
    EOS
  end

  test do
    (testpath/"t.c").write <<~C
      #include <msi2500.h>
      #include <stdio.h>
      #include <string.h>
      int main(void) {
        uint32_t bw[8];
        if (strcmp(msi_version(), MSI2500_VERSION)) return 1;
        if (msi_list_bandwidths(bw, 8) != 8) return 2;
        printf("%s %d\\n", msi_version(), msi_device_count());
        return 0;
      }
    C
    flags = shell_output("pkg-config --cflags --libs libmsi2500").chomp.split
    system ENV.cc, "t.c", "-o", "t", *flags
    assert_match version.to_s, shell_output("./t")
  end
end
