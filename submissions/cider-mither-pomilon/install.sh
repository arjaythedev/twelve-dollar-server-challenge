#!/usr/bin/env bash
# install.sh — runs once as root on clean Ubuntu 24.04
set -euo pipefail

export DEBIAN_FRONTEND=noninteractive
apt-get update -qq
apt-get install -y -qq --no-install-recommends \
  build-essential \
  cmake \
  git \
  curl \
  unzip \
  ca-certificates \
  libssl-dev

MITHER_DIR=/opt/mither-pomilon
MITHER_COMMIT=ff952f0d7098d5f2e99bda9e1f4f5922cd7136e7

if [ ! -x "$MITHER_DIR/target/release/mither" ]; then
  echo "== [Mither] Fetching and building Mither compiler from source..."
  rm -rf "$MITHER_DIR"
  git clone https://github.com/Pomilon/Mither.git "$MITHER_DIR"
  git -C "$MITHER_DIR" checkout -q "$MITHER_COMMIT"
  (cd "$MITHER_DIR" && cargo build --workspace --release)
fi

echo "== [Mither] Compiler built successfully at $MITHER_DIR/target/release/mither"

CIDER_DIR=/opt/cider-mither
CIDER_COMMIT=e54015ec83aa2b5fb814ed0e8ecac0c942688fb5

if [ ! -x "$CIDER_DIR/build/cider" ]; then
  echo "== [Cider] Fetching and building Cider compiler from source..."
  rm -rf "$CIDER_DIR"
  git clone https://github.com/Pomilon/Cider.git "$CIDER_DIR"
  git -C "$CIDER_DIR" checkout -q "$CIDER_COMMIT"
  cmake -S "$CIDER_DIR" -B "$CIDER_DIR/build" -DCMAKE_BUILD_TYPE=Release
  cmake --build "$CIDER_DIR/build" -j"$(nproc)"
fi

echo "== [Cider] Compiler built successfully at $CIDER_DIR/build/cider"
