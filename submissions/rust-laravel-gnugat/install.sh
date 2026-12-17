#!/usr/bin/env bash
# Runs once as root on a clean Ubuntu 24.04: installs Rust (the version rust-toolchain.toml names, from the official
# standalone installer, checksum-verified) and a C toolchain for linking.
set -euo pipefail

RUST_VERSION=1.99.1
case "$(uname -m)" in
  x86_64) RUST_TARGET=x86_64-unknown-linux-gnu; RUST_SHA256=231fcae47ee950621374725b5fc3b5441d2fbda2955ac45dd7dc816d8876cfe7 ;;
  aarch64) RUST_TARGET=aarch64-unknown-linux-gnu; RUST_SHA256=a48fb1e853be56ce9b8e2751f5464dbd5e16440cd81e237920f3a5e7e806333e ;;
  *) echo "unsupported architecture: $(uname -m)"; exit 1 ;;
esac

apt-get update
apt-get install -y --no-install-recommends build-essential ca-certificates curl xz-utils

curl -fsSL -o /tmp/rust.tar.xz "https://static.rust-lang.org/dist/rust-${RUST_VERSION}-${RUST_TARGET}.tar.xz"
echo "${RUST_SHA256}  /tmp/rust.tar.xz" | sha256sum -c -
mkdir -p /tmp/rust
tar -xJf /tmp/rust.tar.xz --strip-components=1 -C /tmp/rust
/tmp/rust/install.sh --prefix=/usr/local --without=rust-docs
rm -rf /tmp/rust /tmp/rust.tar.xz
rustc --version
