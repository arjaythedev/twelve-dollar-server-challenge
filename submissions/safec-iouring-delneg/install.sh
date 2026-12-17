#!/usr/bin/env bash
# Runs once as root on a clean Ubuntu 24.04: the Safe C compiler (safecc, a fork of Clang) from the Safe C project's
# official release tarball, v0.5.22, pinned by SHA-256, into /opt/safe-c-0.5.22. The package brings its own clang,
# lld and compiler-rt; apt adds the C library's dev files and kernel headers (linux/io_uring.h), the libraries the
# compiler itself links against, and curl/unzip for build.sh's SQLite download.
set -euo pipefail
export DEBIAN_FRONTEND=noninteractive
VER=0.5.22
DEST=/opt/safe-c-$VER
case "$(uname -m)" in
  x86_64)  PKG=safe-c-linux-x86_64; SHA=41c0fc540f07e19bb5490b4398ed22caca5afe0a38fbc8471fed99223101e7ef ;;
  aarch64) PKG=safe-c-linux-arm64;  SHA=bc87f12fa99c47de3f469ac60f962113d1c070b3ed07778c0d892fffca6c9541 ;;
  *) echo "unsupported architecture $(uname -m)" >&2; exit 1 ;;
esac

apt-get update -q
apt-get install -y -q --no-install-recommends ca-certificates curl unzip libc6-dev linux-libc-dev \
  zlib1g libzstd1 libstdc++6 libgcc-s1

if [ ! -x "$DEST/bin/safecc" ]; then
  TMP="$(mktemp -d)"
  curl -fsSL --retry 3 -o "$TMP/safe-c.tar.gz" \
    "https://github.com/safe-c-project/safe-c/releases/download/safe-c-v$VER/$PKG.tar.gz"
  echo "$SHA  $TMP/safe-c.tar.gz" | sha256sum -c -
  mkdir -p "$DEST"
  tar -xzf "$TMP/safe-c.tar.gz" -C "$DEST" --strip-components=1
  rm -rf "$TMP"
fi
"$DEST/bin/clang" --version | head -1
