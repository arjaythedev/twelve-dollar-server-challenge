#!/usr/bin/env bash
# Runs once as root on a clean Ubuntu 24.04 x86_64 box.
# Downloads the SHA-256-verified HolyPHP v2 source tarball and bootstraps the
# self-hosted native x86-64 compiler from C source (zero prebuilt binaries)
# into /opt/holyphp (override via HPHP_PREFIX for local dry runs).
set -euo pipefail

HPHP_PREFIX="${HPHP_PREFIX:-/opt/holyphp}"
HPHP_COMMIT="2110186cdbfe5da57d9c7b64abe81272e604c265"
HPHP_TAR="holyphp-${HPHP_COMMIT}.tar.gz"
HPHP_URL="https://github.com/Elifoxcoder/holyphp/archive/${HPHP_COMMIT}.tar.gz"
HPHP_SHA256="920c38b33c62554ba783726c0978e1c46c6efcfe54dacd8f7e57e5b058e4b976"

if [ "$(id -u)" -eq 0 ] && [ "${SKIP_APT:-0}" != "1" ]; then
  export DEBIAN_FRONTEND=noninteractive
  apt-get update -qq
  apt-get install -y -qq --no-install-recommends \
    build-essential \
    ca-certificates \
    curl \
    python3 \
    unzip
fi

TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT

echo "== downloading pinned HolyPHP v2 source (${HPHP_COMMIT:0:12})"
curl -fsSL --retry 3 --connect-timeout 15 --max-time 180 -o "$TMP/$HPHP_TAR" "$HPHP_URL"
echo "$HPHP_SHA256  $TMP/$HPHP_TAR" | sha256sum -c -

rm -rf "$HPHP_PREFIX"
mkdir -p "$HPHP_PREFIX/src" "$HPHP_PREFIX/bin"
tar -xzf "$TMP/$HPHP_TAR" -C "$HPHP_PREFIX/src" --strip-components=1

echo "== bootstrapping HolyPHP v2 from C source (Stage-0 -> Stage-1 -> Stage-2 == Stage-3)"
(
  cd "$HPHP_PREFIX/src"
  HPHP_OUT="$TMP/hphp-stage0" bash scripts/build.sh
  bash scripts/build-selfhost.sh --stage0 "$TMP/hphp-stage0" --rebuild-runtime
  install -m 0755 build/hphp-standalone "$HPHP_PREFIX/bin/hphp"
  rm -rf build
)

chmod -R a+rX,go-w "$HPHP_PREFIX"
if [ "$(id -u)" -eq 0 ] && [ "$HPHP_PREFIX" = "/opt/holyphp" ]; then
  ln -sf "$HPHP_PREFIX/bin/hphp" /usr/local/bin/hphp
fi

"$HPHP_PREFIX/bin/hphp" --version
