#!/bin/sh
# Install Waveglass Station for this user: build it, start it now and at every boot,
# and add "Waveglass Station" to the applications menu. No root needed.
#
#   station/install.sh                      install or update
#   station/install.sh --with-transcripts   also build whisper.cpp and fetch a speech model
#                                           (base.en, 142 MB; tiny.en, 75 MB, on a Raspberry Pi;
#                                           --with-transcripts=tiny|base|small to choose)
#   station/install.sh --remove             stop it and remove it (the history is kept)
set -e
cd "$(dirname "$0")/.."

ID=waveglass-station
NAME="Waveglass Station"
OLD=wavedesk-station                 # the station's earlier name
DATA="${XDG_DATA_HOME:-$HOME/.local/share}/$ID"
BIN="$HOME/.local/bin/$ID"
UNIT_DIR="$HOME/.config/systemd/user"
UNIT="$UNIT_DIR/$ID.service"
APP="$HOME/.local/share/applications/$ID.desktop"
ICON="$HOME/.local/share/icons/hicolor/scalable/apps/$ID.svg"
PORT=8457
TRANSCRIPTS=""

for a in "$@"; do
    case "$a" in
    --remove)
        systemctl --user disable --now "$ID" 2>/dev/null || true
        rm -f "$BIN" "$UNIT" "$APP" "$ICON"
        systemctl --user daemon-reload
        echo "Removed. The history and recordings are still in $DATA."
        exit 0 ;;
    --with-transcripts)    # tiny.en on a Raspberry Pi (a Pi 4 keeps up with it on 3 cores), base.en elsewhere
        if grep -qs "Raspberry Pi" /proc/device-tree/model; then TRANSCRIPTS=tiny.en; else TRANSCRIPTS=base.en; fi ;;
    --with-transcripts=*) TRANSCRIPTS="${a#*=}"; case "$TRANSCRIPTS" in tiny|base|small) TRANSCRIPTS="$TRANSCRIPTS.en";; esac ;;
    -h|--help) sed -n '2,9p' "$0"; exit 0 ;;
    *) echo "Unknown option: $a"; exit 2 ;;
    esac
done

echo "Building..."
make -s all station >/dev/null

# the earlier name: stop its service; the program moves its history over on first start
if [ -f "$UNIT_DIR/$OLD.service" ]; then
    echo "Replacing the earlier Wavedesk Station (the history comes along)."
    systemctl --user disable --now "$OLD" 2>/dev/null || true
    rm -f "$UNIT_DIR/$OLD.service" "$HOME/.local/bin/$OLD" "$HOME/.local/share/applications/$OLD.desktop" \
          "$HOME/.local/share/icons/hicolor/scalable/apps/$OLD.svg"
fi

mkdir -p "$HOME/.local/bin" "$UNIT_DIR" "$(dirname "$APP")" "$(dirname "$ICON")"
systemctl --user stop "$ID" 2>/dev/null || true
install -m 755 "build/$ID" "$BIN"
install -m 644 station/web/icon.svg "$ICON"

if [ -n "$TRANSCRIPTS" ]; then
    command -v cmake >/dev/null || { echo "Transcripts need cmake: sudo apt install cmake"; exit 1; }
    W="$DATA/whisper"
    SRC="$W/src"
    mkdir -p "$W"
    echo "Building whisper.cpp for transcripts (a few minutes; longer on a Raspberry Pi)..."
    if [ -d "$SRC/.git" ]; then git -C "$SRC" pull -q --ff-only || true
    else git clone -q --depth 1 https://github.com/ggml-org/whisper.cpp "$SRC"; fi
    cmake -S "$SRC" -B "$SRC/build" -DCMAKE_BUILD_TYPE=Release -DBUILD_SHARED_LIBS=OFF \
          -DWHISPER_BUILD_TESTS=OFF -DWHISPER_BUILD_SERVER=OFF >/dev/null
    cmake --build "$SRC/build" -j "$(nproc)" --target whisper-cli >/dev/null
    install -m 755 "$SRC/build/bin/whisper-cli" "$W/whisper-cli"
    if [ ! -f "$W/ggml-$TRANSCRIPTS.bin" ]; then
        echo "Downloading the $TRANSCRIPTS speech model..."
        curl -fL --progress-bar -o "$W/ggml-$TRANSCRIPTS.bin.part" \
             "https://huggingface.co/ggerganov/whisper.cpp/resolve/main/ggml-$TRANSCRIPTS.bin"
        mv "$W/ggml-$TRANSCRIPTS.bin.part" "$W/ggml-$TRANSCRIPTS.bin"
    fi
    if [ ! -f "$W/ggml-silero-v6.2.0.bin" ]; then
        echo "Downloading the voice detector (Silero VAD, 1 MB)..."
        curl -fsL -o "$W/ggml-silero-v6.2.0.bin.part" \
             "https://huggingface.co/ggml-org/whisper-vad/resolve/main/ggml-silero-v6.2.0.bin"
        mv "$W/ggml-silero-v6.2.0.bin.part" "$W/ggml-silero-v6.2.0.bin"
    fi
    echo "Transcripts are ready."
fi

cat > "$UNIT" <<UNIT
[Unit]
Description=$NAME radio logger
After=network-online.target
# keep restarting however often it stops (an unplugged receiver, a crash)
StartLimitIntervalSec=0

[Service]
ExecStart=$BIN -p $PORT
Restart=always
RestartSec=5
TimeoutStopSec=20
Nice=5
# its log goes to the journal, which rotates it (journalctl --user -u $ID)

[Install]
WantedBy=default.target
UNIT

cat > "$APP" <<DESKTOP
[Desktop Entry]
Type=Application
Name=$NAME
Comment=See what your radio has been hearing
Exec=xdg-open http://localhost:$PORT/
Icon=$ID
Categories=AudioVideo;HamRadio;Network;
Terminal=false
DESKTOP

systemctl --user daemon-reload
systemctl --user enable --now "$ID" >/dev/null 2>&1
sleep 2
if ! systemctl --user is-active --quiet "$ID"; then
    echo "It didn't start. See: journalctl --user -u $ID"
    exit 1
fi

echo
echo "$NAME is running."
echo "  On this computer:  http://localhost:$PORT/  (or $NAME in the applications menu)"
for ip in $(hostname -I 2>/dev/null); do
    case "$ip" in *:*) ;; *) echo "  On your phone:     http://$ip:$PORT/  (same Wi-Fi)";; esac
done
if [ "$(loginctl show-user "$USER" -p Linger --value 2>/dev/null)" != "yes" ]; then
    echo
    echo "It runs while you are logged in. To keep it running after a restart before anyone logs in, run once:"
    echo "  sudo loginctl enable-linger $USER"
fi
