#!/usr/bin/env bash
set -euo pipefail

apt-get update
apt-get install -y --no-install-recommends ca-certificates curl gcc libc6-dev patch unzip \
    python3.12 python3.12-dev python3.12-venv

curl -fsSL --retry 3 https://sh.rustup.rs | \
    RUSTUP_HOME=/opt/alphaapi-rust CARGO_HOME=/opt/alphaapi-rustup \
    sh -s -- -y --profile minimal --default-toolchain 1.98.1 --no-modify-path
