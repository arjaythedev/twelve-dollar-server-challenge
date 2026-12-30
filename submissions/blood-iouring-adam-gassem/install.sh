#!/usr/bin/env bash
# Runs once as root on a clean Ubuntu 24.04. Installs a C compiler, the Clang and LLD that
# Blood generates machine code with, and the official Blood release, pinned by its SHA-256,
# in /opt/blood.
set -euo pipefail
export DEBIAN_FRONTEND=noninteractive
apt-get update -qq
apt-get install -y -qq gcc libc6-dev binutils clang lld curl unzip ca-certificates > /dev/null

VERSION=0.0.26
SHA256=48d8559540831112ae35d5699db990eec5176566eee8e3ac29505fd34e62c1e6
TGZ="blood-$VERSION-linux-x86_64.tar.gz"

grep -qw avx2 /proc/cpuinfo || { echo "this build needs a processor with AVX2"; exit 1; }
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
curl -fsSL -o "$tmp/$TGZ" "https://github.com/anomalyco/blood/releases/download/v$VERSION/$TGZ"
echo "$SHA256  $tmp/$TGZ" | sha256sum -c -
rm -rf /opt/blood
mkdir -p /opt/blood
tar -xzf "$tmp/$TGZ" -C /opt/blood --no-same-owner
chmod -R a+rX /opt/blood
/opt/blood/blood --version
