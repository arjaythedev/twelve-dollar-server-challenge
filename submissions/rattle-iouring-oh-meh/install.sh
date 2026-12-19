#!/usr/bin/env bash
# Runs once as root on a clean Ubuntu 24.04: the C toolchain for the shim from apt,
# and the Rattle compiler with its standard library in /opt/rattle.
#
# Rattle is published as source only, and bootstrapping its compiler takes hours on a
# machine with 32 GiB of memory, so it cannot be built on the box. This installs an
# unofficial build of upstream's unchanged source at a pinned commit, checked against
# a pinned SHA-256. The README says who built it, how, and what that means.
set -euo pipefail
export DEBIAN_FRONTEND=noninteractive
apt-get update -qq
apt-get install -y -qq build-essential curl unzip ca-certificates >/dev/null

RT_TGZ=rattle-3237c14-x86_64-linux.tar.gz
RT_URL="https://github.com/oh-meh/rattle-unofficial-build/releases/download/3237c14-1/$RT_TGZ"
RT_SHA=4d1c2af7b9edb14b70ed5a2db8db6e2b75b8c9723425e0686201b0b14277f7ad

grep -q -w avx2 /proc/cpuinfo || { echo "Rattle's compiler needs AVX2, which this processor lacks"; exit 1; }
# Beside the destination, so that the checked toolchain goes in place with a rename.
tmp=$(mktemp -d /opt/.rattle.XXXXXX)
trap 'rm -rf "$tmp"' EXIT
curl -fsSL -o "$tmp/$RT_TGZ" "$RT_URL"
echo "$RT_SHA  $tmp/$RT_TGZ" | sha256sum -c -
tar -xzf "$tmp/$RT_TGZ" -C "$tmp"
test -x "$tmp/rattle/bin/rattle"
test -f "$tmp/rattle/lib/std.rti"
rm -rf /opt/rattle
mv "$tmp/rattle" /opt/rattle
sha256sum /opt/rattle/bin/rattle
