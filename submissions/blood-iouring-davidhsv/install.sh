#!/usr/bin/env bash
set -euo pipefail

BLOOD_VER="0.0.25"
BLOOD_SHA256="0c5e90877eda2a174500dbe02f37b35b0c5e771a7e60919b3eb42cb517fd7e84"
BLOOD_URL="https://github.com/anomalyco/blood/releases/download/v${BLOOD_VER}/blood-${BLOOD_VER}-linux-x86_64.tar.gz"
BLOOD_DIR="/opt/blood"

export DEBIAN_FRONTEND=noninteractive
apt-get update -qq
apt-get install -y -qq --no-install-recommends \
    clang \
    lld \
    llvm \
    libclang-rt-18-dev \
    curl \
    ca-certificates \
    unzip

if [ -x "${BLOOD_DIR}/blood" ] && "${BLOOD_DIR}/blood" --version 2>/dev/null | grep -q "^blood ${BLOOD_VER}"; then
    echo "blood ${BLOOD_VER} already installed at ${BLOOD_DIR}/blood"
else
    tmp="$(mktemp -d)"
    trap 'rm -rf "$tmp"' EXIT
    echo "Downloading blood ${BLOOD_VER}..."
    curl -fsSL --retry 3 --retry-delay 2 "$BLOOD_URL" -o "$tmp/blood.tar.gz"
    echo "${BLOOD_SHA256}  $tmp/blood.tar.gz" | sha256sum -c -
    rm -rf "${BLOOD_DIR}.new"
    mkdir -p "${BLOOD_DIR}.new"
    tar --no-same-owner -xzf "$tmp/blood.tar.gz" -C "${BLOOD_DIR}.new"
    chmod -R a+rX "${BLOOD_DIR}.new"
    chmod 0755 "${BLOOD_DIR}.new/blood"
    rm -rf "${BLOOD_DIR}"
    mv "${BLOOD_DIR}.new" "${BLOOD_DIR}"
fi

ln -sfn "${BLOOD_DIR}/blood" /usr/local/bin/blood
/usr/local/bin/blood --version
