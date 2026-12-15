#!/usr/bin/env bash
set -euo pipefail

apt-get update
apt-get install -y --no-install-recommends build-essential ca-certificates curl git xz-utils

prefix=/opt/python-goroutines-h0rv
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
cd "$work"

uv='uv-x86_64-unknown-linux-gnu'
curl -fsSLO "https://github.com/astral-sh/uv/releases/download/0.13.15/$uv.tar.gz"
sha256sum -c <<< "0bfe1e1319fcf977189b2cae1e39de6525f9412714a580b5c6d209d03e7dceab  $uv.tar.gz"
tar -xzf "$uv.tar.gz"
install -Dm755 "$uv/uv" "$prefix/bin/uv"

rust='rust-1.99.1-x86_64-unknown-linux-gnu'
curl -fsSLO "https://static.rust-lang.org/dist/$rust.tar.xz"
sha256sum -c <<< "231fcae47ee950621374725b5fc3b5441d2fbda2955ac45dd7dc816d8876cfe7  $rust.tar.xz"
tar -xJf "$rust.tar.xz"
"./$rust/install.sh" --prefix="$prefix" --disable-ldconfig \
    --components=rustc,cargo,rust-std-x86_64-unknown-linux-gnu
