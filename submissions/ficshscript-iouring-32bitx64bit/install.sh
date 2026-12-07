#!/usr/bin/env bash
# Runs once as root on a clean Ubuntu 24.04 x86_64 box.
# Installs build-essential, curl, unzip, and the official SHA-256-verified FicshScript 26.2.1.0 compiler.
set -euo pipefail

export DEBIAN_FRONTEND=noninteractive
apt-get update -qq
apt-get install -y -qq --no-install-recommends build-essential curl unzip ca-certificates

FICSH_VER="26.2.1.0"
FICSH_TAR="ficshscript-${FICSH_VER}-linux-x86_64.tar.gz"
FICSH_URL="https://github.com/FicshScript/FicshScript/releases/download/v${FICSH_VER}/${FICSH_TAR}"
FICSH_SHA256="6d4ef9c26c5b832b905bf53bf6a6773328aaab4b19f51d17dee3442c4aad654d"

TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT

curl -fsSL --retry 3 --connect-timeout 15 --max-time 120 -o "$TMP/$FICSH_TAR" "$FICSH_URL"
echo "$FICSH_SHA256  $TMP/$FICSH_TAR" | sha256sum -c -

rm -rf /opt/ficshscript
mkdir -p /opt/ficshscript
tar -C "$TMP" -xzf "$TMP/$FICSH_TAR"
mv "$TMP/ficshscript-${FICSH_VER}-linux-x86_64"/* /opt/ficshscript/
chmod -R a+rX /opt/ficshscript
ln -sf /opt/ficshscript/ficshc /usr/local/bin/ficshc

/opt/ficshscript/ficshc --version
