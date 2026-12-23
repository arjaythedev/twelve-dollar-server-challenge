#!/usr/bin/env bash
# Builds bin/server: first vytoc, from github.com/vytolang/vyto at a pinned commit, then the app with
# it. SQLite is the amalgamation vendored in that commit, compiled into the binary.
set -euo pipefail
cd "$(dirname "$0")"
VYTO_REPO=https://github.com/vytolang/vyto.git
VYTO_REV=dc0f1538fb7f4119a85a2f353d09dfbef7ce72bb
mkdir -p bin deps
if [ ! -x deps/vyto/vytoc ] || [ "$(git -C deps/vyto rev-parse HEAD)" != "$VYTO_REV" ]; then
  rm -rf deps/vyto
  git init -q deps/vyto
  git -C deps/vyto fetch -q --depth 1 "$VYTO_REPO" "$VYTO_REV"
  git -C deps/vyto checkout -q FETCH_HEAD
  make -C deps/vyto vytoc
fi
# Compiled objects are cached under deps/, so nothing is written outside this folder.
VYTO_OBJ_CACHE="$PWD/deps/cache" deps/vyto/vytoc build server.vt --release -o bin/server
