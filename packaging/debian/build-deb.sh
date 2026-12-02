#!/bin/sh
# Build Debian/Ubuntu packages from this checkout, with no root needed:
#   packaging/debian/build-deb.sh
# Needs: build-essential pkg-config libusb-1.0-0-dev dpkg-dev
# Optional, for the SoapySDR module package: cmake libsoapysdr-dev
#
# Produces in dist/:
#   msi2500-sdr_<version>_<arch>.deb               library, headers, tools, udev rule, kernel-driver blacklist
#   soapysdr-module-msi2500_<version>_<arch>.deb   SoapySDR module (if libsoapysdr-dev is installed)
# Install with: sudo apt install ./dist/msi2500-sdr_*.deb
set -e
cd "$(dirname "$0")/../.."
ROOT=$PWD
VERSION=$(sed -n 's/^#define MSI2500_VERSION *"\(.*\)"/\1/p' include/msi2500.h)
ARCH=$(dpkg --print-architecture)
MAINT="Erik Thiart <waveglass@erikthiart.com>"
HOME_URL="https://github.com/ErikThiart/waveglass-core"
OUT=$ROOT/dist
mkdir -p "$OUT"

# --- msi2500-sdr ---------------------------------------------------------
P=msi2500-sdr
STAGE=$(mktemp -d)
STAGE2=$(mktemp -d)
trap 'rm -rf "$STAGE" "$STAGE2"' EXIT
rm -rf build-deb
make -s BUILD=build-deb PREFIX=/usr
make -s BUILD=build-deb install DESTDIR="$STAGE" PREFIX=/usr
rm -rf build-deb
install -D -m 0644 linux/60-msi2500.rules "$STAGE/usr/lib/udev/rules.d/60-msi2500.rules"
install -D -m 0644 linux/msi2500-blacklist.conf "$STAGE/usr/lib/modprobe.d/msi2500-blacklist.conf"
install -D -m 0644 LICENSE "$STAGE/usr/share/doc/$P/copyright"
for f in README.md CHANGELOG.md docs/API.md docs/DSP.md; do
    install -D -m 0644 "$f" "$STAGE/usr/share/doc/$P/$(basename "$f")"
done
SIZE=$(du -sk "$STAGE/usr" | cut -f1)
mkdir -p "$STAGE/DEBIAN"
cat > "$STAGE/DEBIAN/control" <<CTL
Package: $P
Version: $VERSION
Architecture: $ARCH
Maintainer: $MAINT
Installed-Size: $SIZE
Depends: libusb-1.0-0 (>= 2:1.0.21)
Section: hamradio
Priority: optional
Homepage: $HOME_URL
Description: Waveglass Core, driver for Mirics MSi2500/MSi001 USB SDR receivers
 Waveglass Core (libmsi2500) is a userspace driver for software-defined radio receivers built on
 the Mirics MSi2500 bridge and MSi001 tuner (USB 1df7:2500): the SDRplay RSP1
 and "MSI.SDR" clones. Includes the signal-processing library, the command
 line tools, a udev rule for access without root, and a blacklist that keeps
 the kernel's own msi2500/msi001 drivers off the receiver.
CTL
cat > "$STAGE/DEBIAN/postinst" <<'SH'
#!/bin/sh
set -e
if [ "$1" = configure ]; then
    for m in msi2500 msi001; do
        if lsmod 2>/dev/null | grep -q "^$m "; then modprobe -r "$m" 2>/dev/null || true; fi
    done
    if command -v udevadm >/dev/null; then
        udevadm control --reload-rules || true
        udevadm trigger --subsystem-match=usb --attr-match=idVendor=1df7 || true
    fi
    ldconfig
fi
SH
cat > "$STAGE/DEBIAN/postrm" <<'SH'
#!/bin/sh
set -e
if [ "$1" = remove ] || [ "$1" = purge ]; then
    command -v udevadm >/dev/null && udevadm control --reload-rules || true
    ldconfig
fi
SH
chmod 0755 "$STAGE/DEBIAN/postinst" "$STAGE/DEBIAN/postrm"
dpkg-deb --root-owner-group --build "$STAGE" "$OUT/${P}_${VERSION}_${ARCH}.deb"

# --- soapysdr-module-msi2500 ---------------------------------------------
if pkg-config --exists SoapySDR 2>/dev/null && command -v cmake >/dev/null; then
    rm -rf build-deb-soapy
    cmake -S soapy -B build-deb-soapy -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=/usr >/dev/null
    cmake --build build-deb-soapy -j >/dev/null
    DESTDIR="$STAGE2" cmake --install build-deb-soapy >/dev/null
    rm -rf build-deb-soapy
    SOAPY_ABI=$(pkg-config --modversion SoapySDR | cut -d. -f1,2)
    SOAPY_PKG=$(dpkg -S "$(find /usr/lib -name 'libSoapySDR.so.*' | head -1)" 2>/dev/null | cut -d: -f1)
    install -D -m 0644 LICENSE "$STAGE2/usr/share/doc/soapysdr-module-msi2500/copyright"
    mkdir -p "$STAGE2/DEBIAN"
    cat > "$STAGE2/DEBIAN/control" <<CTL
Package: soapysdr-module-msi2500
Version: $VERSION
Architecture: $ARCH
Maintainer: $MAINT
Installed-Size: $(du -sk "$STAGE2/usr" | cut -f1)
Depends: libusb-1.0-0 (>= 2:1.0.21), ${SOAPY_PKG:-libsoapysdr$SOAPY_ABI}
Recommends: $P (= $VERSION)
Section: hamradio
Priority: optional
Homepage: $HOME_URL
Description: SoapySDR module for Mirics MSi2500/MSi001 receivers
 Part of Waveglass Core. Lets SoapySDR applications (GQRX, SDR++, CubicSDR, GNU Radio) use MSi2500
 receivers through libmsi2500. The driver is compiled into the module. Install
 msi2500-sdr as well for the udev rule and kernel-driver blacklist.
CTL
    dpkg-deb --root-owner-group --build "$STAGE2" "$OUT/soapysdr-module-msi2500_${VERSION}_${ARCH}.deb"
else
    echo "SoapySDR development files or cmake not found: skipping the SoapySDR module package"
fi
ls -l "$OUT"/*.deb
