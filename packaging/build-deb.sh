#!/bin/sh
# Builds build/lanaudio_<version>_<arch>.deb
# Needs: build-essential portaudio19-dev dpkg-dev
set -eu
cd "$(dirname "$0")/.."

VERSION=$(sed -n 's/^VERSION *?= *//p' Makefile)
ARCH=$(dpkg --print-architecture)
PKG="build/lanaudio_${VERSION}_${ARCH}"

make clean
make VERSION="$VERSION" CFLAGS="-O2 -g0"
rm -rf "$PKG"
make install DESTDIR="$PWD/$PKG" PREFIX=/usr SYSCONFDIR=/etc
strip "$PKG/usr/bin/lanaudio"

# compute library dependencies (libportaudio2, libc6) automatically
TMP=$(mktemp -d)
mkdir -p "$TMP/debian"
printf 'Source: lanaudio\n\nPackage: lanaudio\nArchitecture: any\n' > "$TMP/debian/control"
DEPS=$(cd "$TMP" && dpkg-shlibdeps -O "$OLDPWD/$PKG/usr/bin/lanaudio" 2>/dev/null \
       | sed -n 's/^shlibs:Depends=//p')
rm -rf "$TMP"
[ -n "$DEPS" ] || DEPS="libc6, libportaudio2"

mkdir -p "$PKG/DEBIAN"
SIZE=$(du -sk "$PKG" | cut -f1)
cat > "$PKG/DEBIAN/control" <<CTRL
Package: lanaudio
Version: $VERSION
Architecture: $ARCH
Maintainer: lanaudio developers <lanaudio@users.noreply.github.com>
Installed-Size: $SIZE
Depends: $DEPS
Section: sound
Priority: optional
Description: ultra low latency audio streaming over LAN
 Sends audio captured from any sound card to another computer in the local
 network as uncompressed PCM over UDP and plays it on any sound card there.
 Small packets, an adaptive jitter buffer and continuous clock drift
 compensation give an end-to-end latency of a few milliseconds.
 .
 Can run as a systemd service (system-wide with direct ALSA access, or as a
 user service with PipeWire/PulseAudio).
CTRL

printf '/etc/lanaudio/recv.conf\n/etc/lanaudio/send.conf\n' > "$PKG/DEBIAN/conffiles"
for s in postinst prerm postrm; do
    install -m 0755 "packaging/debian/$s" "$PKG/DEBIAN/$s"
done

dpkg-deb --root-owner-group --build "$PKG" >/dev/null
echo "Built $PKG.deb"
