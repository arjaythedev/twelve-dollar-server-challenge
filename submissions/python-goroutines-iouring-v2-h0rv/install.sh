#!/usr/bin/env bash
set -euo pipefail

apt-get update
apt-get install -y --no-install-recommends build-essential ca-certificates curl git xz-utils

# The challenge box is x86_64. The arm64 lines exist so the same scripts can be checked on an ARM machine.
case $(uname -m) in
    x86_64)
        triple=x86_64-unknown-linux-gnu
        uv_sha=0bfe1e1319fcf977189b2cae1e39de6525f9412714a580b5c6d209d03e7dceab
        rust_sha=231fcae47ee950621374725b5fc3b5441d2fbda2955ac45dd7dc816d8876cfe7
        ;;
    aarch64)
        triple=aarch64-unknown-linux-gnu
        uv_sha=9c7ffc5ef480251577f6388ef1c09b5d717a61df5b23bdbd03ebf63ee9102767
        rust_sha=a48fb1e853be56ce9b8e2751f5464dbd5e16440cd81e237920f3a5e7e806333e
        ;;
    *) echo "unsupported architecture $(uname -m)" >&2; exit 1 ;;
esac

prefix=/opt/python-goroutines-iouring-v2-h0rv
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
cd "$work"

uv="uv-$triple"
curl -fsSLO "https://github.com/astral-sh/uv/releases/download/0.13.15/$uv.tar.gz"
sha256sum -c <<< "$uv_sha  $uv.tar.gz"
tar -xzf "$uv.tar.gz"
install -Dm755 "$uv/uv" "$prefix/bin/uv"

rust="rust-1.99.1-$triple"
curl -fsSLO "https://static.rust-lang.org/dist/$rust.tar.xz"
sha256sum -c <<< "$rust_sha  $rust.tar.xz"
tar -xJf "$rust.tar.xz"
"./$rust/install.sh" --prefix="$prefix" --disable-ldconfig \
    --components="rustc,cargo,rust-std-$triple"
