#!/usr/bin/env bash
# Builds the server as a normal user. Downloads the two pinned C dependencies
# (checksum-verified) and compiles the shim with the SQLite amalgamation. Then the
# Rattle compiler builds and runs the self-test, compiles the server crate, and
# joins it to the image that the system's linker made of the shim and libc.
set -euo pipefail
cd "$(dirname "$0")"
RATTLE="${RATTLE:-/opt/rattle/bin/rattle}"
RATTLE_LIB="${RATTLE_LIB:-/opt/rattle/lib}"
[ -x "$RATTLE" ] || { echo "rattle not found at $RATTLE (run install.sh)"; exit 1; }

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
if [ ! -f "$TP/shim.o" ] || [ src/shim.c -nt "$TP/shim.o" ] || [ "$TP/sqlite3.c" -nt "$TP/shim.o" ] || [ build.sh -nt "$TP/shim.o" ]; then
  echo "== shim + sqlite"
  gcc $CFLAGS -I"$TP" -I"$TP/liburing/src/include" $SQ_FLAGS -c src/shim.c -o "$TP/shim.o"
fi

# The standard library's crates, in dependency order, as the toolchain ships them:
# .rti and .rtc are a crate's interfaces, .rtb its MIR, .rtg its exports and .rto its
# machine code.
CRATES="core os access heap global alloc std"
LIBRARY="--library-crates ${CRATES// /,}"
BUILT=(); INTERFACES=(); BODIES=(); EXPORTS=(); OBJECTS=()
for c in $CRATES; do
  BUILT+=("$c=$RATTLE_LIB/$c.rti")
  INTERFACES+=(--interface "$RATTLE_LIB/$c.rti" --codegen-interface "$RATTLE_LIB/$c.rtc")
  BODIES+=("$RATTLE_LIB/$c.rtb")
  EXPORTS+=("$RATTLE_LIB/$c.rtg")
  OBJECTS+=("$RATTLE_LIB/$c.rto")
done

# Every step below runs with --unproved or writes code that no theorem covers:
# the box checks no proofs (see the README), and Rattle says so on stderr.
echo "== selftest"
"$RATTLE" build --unproved $LIBRARY --crate-name selftest --output bin/selftest \
  "${BUILT[@]}" selftest=src/selftest.rt,core,std
./bin/selftest

echo "== rattle"
"$RATTLE" bodies $LIBRARY --crate-name server --output build/server.rtb --export-output build/server.rtg \
  "${INTERFACES[@]}" src/main.rt
# -O3 reserves about 9 GiB of address space for its tables, the largest of them 1,926 MiB
# in one block, and touches some 70 MB. A kernel with the default overcommit setting
# refuses a block larger than the machine's memory, so a 2 GB machine may or may not
# allow it. If the -O3 step fails, for that reason or another, the dev level compiles
# the same code with fewer passes; a fault in the source would stop that step too.
LEVEL="-O3"
if ! "$RATTLE" object $LIBRARY --crate-name server --output build/server.rto -O3 build/server.rtb "${BODIES[@]}"; then
  echo "== the -O3 step failed (its message is above); compiling at the dev level"
  LEVEL="the dev level"
  rm -f build/server.rto
  "$RATTLE" object $LIBRARY --crate-name server --output build/server.rto build/server.rtb "${EXPORTS[@]}"
fi
# The image is an ordinary executable with the foreign code and libc: the imports
# name the C functions the crate calls, and `rattle link` adds the Rattle code to it.
"$RATTLE" imports $LIBRARY --crate-name server --output build/imports.o "${OBJECTS[@]}" build/server.rto
gcc build/imports.o "$TP/shim.o" "$TP/liburing/src/liburing.a" -lm -lpthread -o build/image
"$RATTLE" link --unproved $LIBRARY --crate-name server --output bin/server --image build/image \
  "${OBJECTS[@]}" build/server.rto
ls -la bin/server
echo "== built at $LEVEL"
