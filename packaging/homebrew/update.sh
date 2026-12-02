#!/bin/sh
# Point the formula at a release tag: packaging/homebrew/update.sh v1.0.0
# Needs the tag pushed and the repository public (Homebrew cannot fetch private archives).
set -e
TAG=${1:?usage: $0 vX.Y.Z}
F=$(dirname "$0")/msi2500-sdr.rb
URL="https://github.com/ErikThiart/waveglass-core/archive/refs/tags/$TAG.tar.gz"
SHA=$(curl -fsSL "$URL" | shasum -a 256 | cut -d' ' -f1)
sed -i '' -e "s|^  url \".*\"|  url \"$URL\"|" -e "s|^  sha256 \".*\"|  sha256 \"$SHA\"|" "$F" 2>/dev/null ||
sed -i -e "s|^  url \".*\"|  url \"$URL\"|" -e "s|^  sha256 \".*\"|  sha256 \"$SHA\"|" "$F"
echo "$F -> $TAG ($SHA)"
