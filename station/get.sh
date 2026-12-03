#!/bin/sh
# Waveglass Station, the one-line install for Linux and Raspberry Pi OS (64-bit):
#
#   curl -fsSL https://erikthiart.com/waveglass/station/get.sh | sh
#   curl -fsSL https://erikthiart.com/waveglass/station/get.sh | sh -s -- --with-transcripts
#
# It installs the build tools and USB library (asks for your password once), lets your
# user reach MSi2500 and RTL-SDR receivers, downloads the source to ~/waveglass-core,
# builds it, and starts the station. Run it again any time to update.
set -e

REPO=${WAVEGLASS_REPO:-https://github.com/ErikThiart/waveglass-core.git}
SRC=${WAVEGLASS_SRC:-$HOME/waveglass-core}

say() { printf '\n\033[1m%s\033[0m\n' "$*"; }

if [ "$(uname -s)" != Linux ]; then
    echo "This installer is for Linux and Raspberry Pi. On a Mac, use the Waveglass app."
    exit 1
fi
if [ "$(id -u)" = 0 ]; then
    echo "Run this as your normal user, not root. It asks for your password when it needs it."
    exit 1
fi

SUDO=sudo
command -v sudo >/dev/null || SUDO=""

say "1/4  Installing what it needs to build"
if command -v apt-get >/dev/null; then
    $SUDO apt-get update -qq
    # the RTL-SDR library is librtlsdr2 on newer Ubuntu/Debian, librtlsdr0 on Raspberry Pi OS and older ones
    RTL=librtlsdr2
    LC_ALL=C apt-cache policy librtlsdr2 2>/dev/null | grep -q "Candidate: [0-9]" || RTL=librtlsdr0
    $SUDO apt-get install -y -qq build-essential git curl pkg-config libusb-1.0-0-dev "$RTL" cmake >/dev/null
elif command -v dnf >/dev/null; then
    $SUDO dnf install -y -q gcc make git curl pkgconf-pkg-config libusb1-devel rtl-sdr cmake
elif command -v pacman >/dev/null; then
    $SUDO pacman -S --needed --noconfirm base-devel git curl pkgconf libusb rtl-sdr cmake
else
    echo "Install a C compiler, make, git, curl, pkg-config and the libusb-1.0 development files, then run this again."
    exit 1
fi

say "2/4  Letting your user reach the receiver"
RULES=/etc/udev/rules.d/66-waveglass.rules
$SUDO tee "$RULES" >/dev/null <<'RULES'
# Waveglass: let logged-in users and the plugdev group use the receivers
# MSi2500 (SDRplay RSP1, MSI.SDR and clones)
SUBSYSTEM=="usb", ATTR{idVendor}=="1df7", ATTR{idProduct}=="2500", MODE="0660", GROUP="plugdev", TAG+="uaccess"
# RTL2832U dongles (RTL-SDR Blog and others)
SUBSYSTEM=="usb", ATTR{idVendor}=="0bda", ATTR{idProduct}=="2832", MODE="0660", GROUP="plugdev", TAG+="uaccess"
SUBSYSTEM=="usb", ATTR{idVendor}=="0bda", ATTR{idProduct}=="2838", MODE="0660", GROUP="plugdev", TAG+="uaccess"
RULES
# the TV drivers would otherwise claim the receivers
$SUDO tee /etc/modprobe.d/waveglass-blacklist.conf >/dev/null <<'BL'
blacklist msi2500
blacklist msi001
blacklist dvb_usb_rtl28xxu
blacklist rtl2832
blacklist rtl2832_sdr
BL
for m in msi2500 msi001 dvb_usb_rtl28xxu rtl2832_sdr rtl2832; do $SUDO modprobe -r "$m" 2>/dev/null || true; done
getent group plugdev >/dev/null && $SUDO usermod -aG plugdev "$USER" 2>/dev/null || true
$SUDO udevadm control --reload-rules 2>/dev/null || true
$SUDO udevadm trigger 2>/dev/null || true
# keep the station running after a restart, before anyone logs in
$SUDO loginctl enable-linger "$USER" 2>/dev/null || true

say "3/4  Downloading Waveglass"
if [ -d "$SRC/.git" ]; then git -C "$SRC" pull -q --ff-only
else git clone -q --depth 1 "$REPO" "$SRC"; fi

say "4/4  Building and starting the station"
sh "$SRC/station/install.sh" "$@"

echo
echo "If the receiver was already plugged in, unplug it and plug it back in once."
