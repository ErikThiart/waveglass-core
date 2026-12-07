#!/bin/sh
# Turn a folder of .deb packages into a signed apt repository:
#
#   APT_SIGNING_KEY="$(cat private-key.asc)" packaging/apt/build-repo.sh site/apt
#
# The packages go in <folder>/pool/main first. It writes dists/stable (the package lists,
# signed with APT_SIGNING_KEY) and waveglass.gpg (the public key apt checks them with), and
# refuses to sign with a key other than packaging/apt/waveglass.asc.
set -e
KEY=$(cd "$(dirname "$0")" && pwd)/waveglass.asc
cd "${1:?usage: $0 folder}"
[ -n "$APT_SIGNING_KEY" ] || { echo "APT_SIGNING_KEY is empty."; exit 1; }
ls pool/main/*.deb >/dev/null

D=dists/stable
rm -rf "$D"
for arch in amd64 arm64; do
    mkdir -p "$D/main/binary-$arch"
    apt-ftparchive --arch "$arch" packages pool > "$D/main/binary-$arch/Packages"
    gzip -9kf "$D/main/binary-$arch/Packages"
done
apt-ftparchive \
    -o APT::FTPArchive::Release::Origin=Waveglass \
    -o APT::FTPArchive::Release::Label=Waveglass \
    -o APT::FTPArchive::Release::Suite=stable \
    -o APT::FTPArchive::Release::Codename=stable \
    -o "APT::FTPArchive::Release::Architectures=amd64 arm64" \
    -o APT::FTPArchive::Release::Components=main \
    -o "APT::FTPArchive::Release::Description=Waveglass Core: the MSi2500 driver and its SoapySDR module" \
    release "$D" > Release.new
mv Release.new "$D/Release"

GNUPGHOME=$(mktemp -d); export GNUPGHOME
trap 'rm -rf "$GNUPGHOME"' EXIT
printf '%s\n' "$APT_SIGNING_KEY" | gpg --batch --quiet --import
gpg --batch --yes --armor --detach-sign -o "$D/Release.gpg" "$D/Release"
gpg --batch --yes --clearsign -o "$D/InRelease" "$D/Release"
gpg --dearmor < "$KEY" > waveglass.gpg
cp "$KEY" waveglass.asc
gpgv --quiet --keyring "$PWD/waveglass.gpg" "$D/InRelease" ||
    { echo "APT_SIGNING_KEY isn't the key in packaging/apt/waveglass.asc."; exit 1; }
echo "apt repository in $PWD: $(ls pool/main | wc -l) packages."
