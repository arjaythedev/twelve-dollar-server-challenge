#!/usr/bin/env bash
# Builds the server as a normal user. Downloads the two pinned C dependencies
# (checksum-verified), compiles the shim with the SQLite amalgamation, then compiles the
# unit tests and the server with ISPC, runs the tests and links the server.
set -euo pipefail
cd "$(dirname "$0")"
ISPC="${ISPC:-/opt/ispc/bin/ispc}"
[ -x "$ISPC" ] || { echo "ispc not found at $ISPC (run install.sh)"; exit 1; }

TP=third_party
mkdir -p "$TP" bin build

SQ_VER=3540100
SQ_ZIP="sqlite-amalgamation-$SQ_VER.zip"
SQ_URL="https://sqlite.org/2026/$SQ_ZIP"
SQ_SHA=0a9c8e34352dad46006aa82836d5383bff9dc6bc9ce5a60553c05aa30e6ad1f9
LU_VER=2.15
LU_TGZ="liburing-$LU_VER.tar.gz"
LU_URL="https://github.com/axboe/liburing/archive/refs/tags/$LU_TGZ"
LU_SHA=8d052f2622dcb3678cbaee5ff582a87572672a6c0a56533cdda5b65cb636120a

if [ ! -f "$TP/sqlite3.c" ]; then
  curl -fsSL -o "$TP/$SQ_ZIP" "$SQ_URL"
  echo "$SQ_SHA  $TP/$SQ_ZIP" | sha256sum -c -
  unzip -o -j -q "$TP/$SQ_ZIP" -d "$TP" "sqlite-amalgamation-$SQ_VER/sqlite3.c" "sqlite-amalgamation-$SQ_VER/sqlite3.h"
fi
if [ ! -f "$TP/liburing/src/liburing.a" ]; then
  curl -fsSL -o "$TP/$LU_TGZ" "$LU_URL"
  echo "$LU_SHA  $TP/$LU_TGZ" | sha256sum -c -
  rm -rf "$TP/liburing"
  tar -xzf "$TP/$LU_TGZ" -C "$TP"
  mv "$TP/liburing-liburing-$LU_VER" "$TP/liburing"
  (cd "$TP/liburing" && ./configure && make -C src -j"$(nproc)" liburing.a) > "$TP/liburing-build.log" 2>&1 \
    || { tail -30 "$TP/liburing-build.log"; echo "liburing build failed"; exit 1; }
fi

SQ_FLAGS="-DSQLITE_THREADSAFE=2 -DSQLITE_DEFAULT_MEMSTATUS=0 -DSQLITE_OMIT_LOAD_EXTENSION \
  -DSQLITE_DQS=0 -DSQLITE_LIKE_DOESNT_MATCH_BLOBS -DSQLITE_MAX_EXPR_DEPTH=0 -DSQLITE_OMIT_DEPRECATED \
  -DSQLITE_OMIT_PROGRESS_CALLBACK -DSQLITE_OMIT_SHARED_CACHE -DSQLITE_USE_ALLOCA \
  -DSQLITE_DEFAULT_WAL_SYNCHRONOUS=1"
CFLAGS="${CFLAGS:--O3 -march=native -fno-plt}"

# $SQ_FLAGS and $CFLAGS are unquoted on purpose: they are lists of flags.
if [ ! -f build/shim.o ] || [ -n "$(find src/shim.c src/text.h "$TP/sqlite3.c" build.sh -newer build/shim.o)" ]; then
  echo "== shim + sqlite"
  gcc $CFLAGS -I"$TP" -I"$TP/liburing/src/include" $SQ_FLAGS -c src/shim.c -o build/shim.o
fi

# One gang is 32 lanes of a byte each on x86-64 (AVX2), 16 on arm64.
case "$(uname -m)" in
  x86_64) TARGET=avx2-i8x32 ;;
  aarch64) TARGET=neon-i8x16 ;;
  *) echo "no ISPC target chosen for $(uname -m)"; exit 1 ;;
esac
# --wno-perf: it warns of slow divisions, but the only ones are by constants, which become multiplications.
compile() { "$ISPC" -O3 --target="$TARGET" --pic --werror --wno-perf "$1" -o "$2"; }
link() { gcc -o "$@" build/shim.o "$TP/liburing/src/liburing.a" -lpthread -lm; }

echo "== ispc: tests"
compile src/tests.ispc build/tests.o
link build/tests build/tests.o src/test_text.c
build/tests
echo "== ispc: server"
compile src/server.ispc build/server.o
link bin/server build/server.o
ls -la bin/server
