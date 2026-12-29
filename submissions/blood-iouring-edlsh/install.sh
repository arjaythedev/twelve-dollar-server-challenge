#!/usr/bin/env bash
# Provision a clean Ubuntu 24.04 host as root. Everything else runs as a normal user.
set -euo pipefail
export DEBIAN_FRONTEND=noninteractive
apt-get update -qq
apt-get install -y -qq --no-install-recommends build-essential ca-certificates clang curl \
    libclang-rt-18-dev lld llvm unzip
case "$(uname -m)" in
  x86_64) arch=x86_64; sha=0c5e90877eda2a174500dbe02f37b35b0c5e771a7e60919b3eb42cb517fd7e84 ;;
  aarch64) arch=arm64; sha=68a0dd09f4386ee8a39c4120857e015fc94afa1830ca98341bb7a0fb294b2249 ;;
  *) echo "Blood 0.0.25 needs x86_64 or arm64" >&2; exit 1 ;;
esac
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
cd "$work"
curl -fsSL --retry 3 "https://github.com/anomalyco/blood/releases/download/v0.0.25/blood-0.0.25-linux-$arch.tar.gz" -o release.tar.gz
echo "$sha  release.tar.gz" | sha256sum -c -
mkdir -p /opt/edlsh-blood-0.0.25
tar -xzf release.tar.gz --no-same-owner -C /opt/edlsh-blood-0.0.25
chmod -R a+rX /opt/edlsh-blood-0.0.25
/opt/edlsh-blood-0.0.25/blood --version
