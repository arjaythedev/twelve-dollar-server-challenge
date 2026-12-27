#!/bin/bash
# Called as root on the challenge's Ubuntu 24.04 x86-64 image.
set -euo pipefail
export DEBIAN_FRONTEND=noninteractive
apt-get update
apt-get install -y --no-install-recommends build-essential ca-certificates curl unzip xz-utils pkg-config
rust=rust-1.94.0-x86_64-unknown-linux-gnu
dest=/opt/td-rust-keaneDonal/1.94.0
if [[ ! -x "$dest/bin/cargo" ]]; then
    work=$(mktemp -d)
    trap 'rm -rf -- "$work"' EXIT
    cd "$work"
    curl -fsSL --retry 3 "https://static.rust-lang.org/dist/$rust.tar.xz" -o rust.tar.xz
    echo "e8fa4185f3ef6ae32725ff638b1ecdbff28f5d651dc0b3111e2539350d03b15a  rust.tar.xz" | sha256sum -c -
    tar -xf rust.tar.xz
    "$rust/install.sh" --prefix="$dest" --components=rustc,cargo,rust-std-x86_64-unknown-linux-gnu --disable-ldconfig
fi
