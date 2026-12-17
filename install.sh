#!/bin/sh
# Builds lanaudio from source and installs it as a Debian package.
# Usage: ./install.sh   (from inside the cloned repository)
set -eu
cd "$(dirname "$0")"
SUDO=""
[ "$(id -u)" -eq 0 ] || SUDO="sudo"

echo ">> Installing build dependencies"
$SUDO apt-get update
$SUDO apt-get install -y build-essential dpkg-dev portaudio19-dev

echo ">> Building package"
./packaging/build-deb.sh

echo ">> Installing package"
$SUDO apt-get install -y "$PWD"/build/lanaudio_*.deb

echo
echo "Done. Try:  lanaudio list"
