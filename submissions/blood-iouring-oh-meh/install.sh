#!/usr/bin/env bash
# Runs once as root on a clean Ubuntu 24.04: the C toolchain for the shim and Clang, which
# Blood uses to turn its output into machine code, from apt; and the official Blood release,
# pinned by version and SHA-256, in /opt/blood.
set -euo pipefail
export DEBIAN_FRONTEND=noninteractive
apt-get update -qq
apt-get install -y -qq build-essential clang lld curl unzip ca-certificates >/dev/null

BLOOD_VER=0.0.19
BLOOD_TGZ="blood-$BLOOD_VER-linux-x86_64.tar.gz"
BLOOD_URL="https://github.com/anomalyco/blood/releases/download/v$BLOOD_VER/$BLOOD_TGZ"
BLOOD_SHA=1ed9c1a22f26a5de04901a0cd2ac4e5dc86fc74dc1151231d30cc01f88a1b9c8

grep -q -w avx2 /proc/cpuinfo || { echo "Blood's x86-64 builds need AVX2, which this processor lacks"; exit 1; }
# Beside the destination, so that the checked toolchain goes in place with a rename.
tmp=$(mktemp -d /opt/.blood.XXXXXX)
trap 'rm -rf "$tmp"' EXIT
curl -fsSL -o "$tmp/$BLOOD_TGZ" "$BLOOD_URL"
echo "$BLOOD_SHA  $tmp/$BLOOD_TGZ" | sha256sum -c -
mkdir "$tmp/blood"
tar -xzf "$tmp/$BLOOD_TGZ" -C "$tmp/blood" --no-same-owner
test -x "$tmp/blood/blood"
chmod 755 "$tmp/blood"
rm -rf /opt/blood
mv "$tmp/blood" /opt/blood
/opt/blood/blood --version
