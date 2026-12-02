#!/bin/sh
# Install Wavedesk Station for this user: build it, start it now and at every boot,
# and add "Wavedesk Station" to the applications menu. No root needed.
#
#   station/install.sh            install or update
#   station/install.sh --remove   stop it and remove it (the history is kept)
set -e
cd "$(dirname "$0")/.."

BIN="$HOME/.local/bin/wavedesk-station"
UNIT_DIR="$HOME/.config/systemd/user"
UNIT="$UNIT_DIR/wavedesk-station.service"
APP="$HOME/.local/share/applications/wavedesk-station.desktop"
ICON="$HOME/.local/share/icons/hicolor/scalable/apps/wavedesk-station.svg"
PORT=8457

if [ "$1" = "--remove" ]; then
    systemctl --user disable --now wavedesk-station 2>/dev/null || true
    rm -f "$BIN" "$UNIT" "$APP" "$ICON"
    systemctl --user daemon-reload
    echo "Removed. The history is still in ~/.local/share/wavedesk-station."
    exit 0
fi

echo "Building..."
make -s all station >/dev/null

mkdir -p "$HOME/.local/bin" "$UNIT_DIR" "$(dirname "$APP")" "$(dirname "$ICON")"
systemctl --user stop wavedesk-station 2>/dev/null || true
install -m 755 build/wavedesk-station "$BIN"
install -m 644 station/web/icon.svg "$ICON"

cat > "$UNIT" <<UNIT
[Unit]
Description=Wavedesk Station radio logger
After=network-online.target

[Service]
ExecStart=$BIN -p $PORT
Restart=always
RestartSec=5
Nice=5

[Install]
WantedBy=default.target
UNIT

cat > "$APP" <<DESKTOP
[Desktop Entry]
Type=Application
Name=Wavedesk Station
Comment=See what your radio has been hearing
Exec=xdg-open http://localhost:$PORT/
Icon=wavedesk-station
Categories=AudioVideo;HamRadio;Network;
Terminal=false
DESKTOP

systemctl --user daemon-reload
systemctl --user enable --now wavedesk-station >/dev/null 2>&1
sleep 2
if ! systemctl --user is-active --quiet wavedesk-station; then
    echo "It didn't start. See: journalctl --user -u wavedesk-station"
    exit 1
fi

echo
echo "Wavedesk Station is running."
echo "  On this computer:  http://localhost:$PORT/  (or Wavedesk Station in the applications menu)"
for ip in $(hostname -I 2>/dev/null); do
    case "$ip" in *:*) ;; *) echo "  On your phone:     http://$ip:$PORT/  (same Wi-Fi)";; esac
done
if [ "$(loginctl show-user "$USER" -p Linger --value 2>/dev/null)" != "yes" ]; then
    echo
    echo "It runs while you are logged in. To keep it running after a restart before anyone logs in, run once:"
    echo "  sudo loginctl enable-linger $USER"
fi
