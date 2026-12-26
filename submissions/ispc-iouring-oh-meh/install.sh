#!/usr/bin/env bash
# Runs once as root on a clean Ubuntu 24.04: the C toolchain for the shim from apt, and the
# official ISPC release, pinned by version and SHA-256, in /opt/ispc.
set -euo pipefail
export DEBIAN_FRONTEND=noninteractive
apt-get update -qq
apt-get install -y -qq build-essential curl unzip ca-certificates >/dev/null

ISPC_VER=1.32.0
ISPC_TGZ="ispc-v$ISPC_VER-linux.tar.gz"
ISPC_URL="https://github.com/ispc/ispc/releases/download/v$ISPC_VER/$ISPC_TGZ"
ISPC_SHA=faf266bda2b702d68976ffd26bbd36c1ddba43424cc3c44f25b092cd1aa1f64a

grep -q -w avx2 /proc/cpuinfo || { echo "this server is compiled for AVX2, which this processor lacks"; exit 1; }
# Beside the destination, so that the checked toolchain goes in place with a rename.
tmp=$(mktemp -d /opt/.ispc.XXXXXX)
trap 'rm -rf "$tmp"' EXIT
curl -fsSL -o "$tmp/$ISPC_TGZ" "$ISPC_URL"
echo "$ISPC_SHA  $tmp/$ISPC_TGZ" | sha256sum -c -
mkdir "$tmp/ispc"
tar -xzf "$tmp/$ISPC_TGZ" -C "$tmp/ispc" --strip-components=1 --no-same-owner
test -x "$tmp/ispc/bin/ispc"
chmod 755 "$tmp/ispc"
rm -rf /opt/ispc
mv "$tmp/ispc" /opt/ispc
/opt/ispc/bin/ispc --version
