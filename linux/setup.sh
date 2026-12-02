#!/bin/sh
# One-time Linux setup for MSi2500 receivers: udev rule for non-root access,
# and a blacklist for the in-kernel msi2500/msi001 modules.
#   sudo linux/setup.sh            install
#   sudo linux/setup.sh --remove   undo
set -e
if [ "$(id -u)" -ne 0 ]; then
    echo "run with sudo: sudo $0 $*" >&2
    exit 1
fi
HERE=$(cd "$(dirname "$0")" && pwd)
RULES=/etc/udev/rules.d/60-msi2500.rules
BLACKLIST=/etc/modprobe.d/msi2500-blacklist.conf

if [ "$1" = "--remove" ]; then
    rm -f "$RULES" "$BLACKLIST"
    udevadm control --reload-rules
    echo "removed $RULES and $BLACKLIST"
    exit 0
fi

install -m 0644 "$HERE/60-msi2500.rules" "$RULES"
install -m 0644 "$HERE/msi2500-blacklist.conf" "$BLACKLIST"
for m in msi2500 msi001; do
    if lsmod | grep -q "^$m "; then
        modprobe -r "$m" && echo "unloaded kernel module $m"
    fi
done
udevadm control --reload-rules
udevadm trigger --subsystem-match=usb --attr-match=idVendor=1df7
echo "installed $RULES and $BLACKLIST"
echo "unplug and replug the receiver if it was already attached"
