#!/usr/bin/env bash
# Runs once as root on a clean Ubuntu 24.04: installs the Zane compiler, whose
# release holds everything it needs, Clang and a linker included.
set -euo pipefail
VERSION=v0.81
SHA=64ab90d0886f79808ffa55925a58240719a016490ee2cde326c75f727d7b7d8a
NAME=zane-compiler-$VERSION-linux-x86_64
apt-get update
apt-get install -y ca-certificates curl unzip
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
curl -fsSL --retry 3 -o "$TMP/zane.tar.gz" "https://github.com/zane-lang/compiler/releases/download/$VERSION/$NAME.tar.gz"
echo "$SHA  $TMP/zane.tar.gz" | sha256sum -c -
rm -rf /opt/zane-$VERSION
mkdir -p /opt/zane-$VERSION
tar -xzf "$TMP/zane.tar.gz" -C /opt/zane-$VERSION --strip-components=1
