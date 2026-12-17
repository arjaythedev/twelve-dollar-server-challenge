#!/usr/bin/env bash
# Builds bin/server as a normal user:
#  1. SQLite 3.54.1's amalgamation (pinned, SHA-256 checked), unmodified, #included by src/trusted/db.c;
#  2. the trusted C layer (src/trusted/*.c: io_uring, OS calls, SQLite) with the Safe C package's clang, unchecked;
#  3. the checked Safe C files (src/*.c) with safecc (-fsafe-c): the compile fails on any memory-safety rule they
#     break, and they get run-time bounds checks wherever an index isn't proven at compile time;
#  4. one link (safecc: its own lld and compiler-rt) with full LTO. The checks are made by the compiler's front end,
#     before LTO, so LTO only inlines across the boundary. The two sides meet only through src/types/td.h, a Safe C
#     types file whose declarations are the trusted layer's contract.
set -euo pipefail
cd "$(dirname "$0")"

SAFEC_VER=0.5.22
SAFEC_DIR="${SAFEC_DIR:-/opt/safe-c-$SAFEC_VER}"
[ -x "$SAFEC_DIR/bin/safecc" ] || { echo "no Safe C at $SAFEC_DIR: run install.sh (as root) first" >&2; exit 1; }
SAFECC="$SAFEC_DIR/bin/safecc"
CLANG="$SAFEC_DIR/bin/clang"

SQLITE=sqlite-amalgamation-3540100
SQLITE_SHA256=0a9c8e34352dad46006aa82836d5383bff9dc6bc9ce5a60553c05aa30e6ad1f9
mkdir -p deps build bin
if [ ! -f "deps/$SQLITE/sqlite3.c" ]; then
  curl -fsSL --retry 3 -o "deps/$SQLITE.zip" "https://sqlite.org/2026/$SQLITE.zip"
  echo "$SQLITE_SHA256  deps/$SQLITE.zip" | sha256sum -c -
  unzip -q -o "deps/$SQLITE.zip" -d deps
fi

ARCH_FLAGS="${ARCH_FLAGS:--march=native}"
OPT="-O3 $ARCH_FLAGS -fno-plt -fno-semantic-interposition ${LTO_FLAGS--flto=full}"
SQLITE_FLAGS="-DSQLITE_THREADSAFE=2 -DSQLITE_DEFAULT_MEMSTATUS=0 -DSQLITE_DEFAULT_WAL_SYNCHRONOUS=1 -DSQLITE_DQS=0 \
 -DSQLITE_LIKE_DOESNT_MATCH_BLOBS -DSQLITE_MAX_EXPR_DEPTH=0 -DSQLITE_TEMP_STORE=3 -DSQLITE_USE_ALLOCA \
 -DSQLITE_OMIT_DEPRECATED -DSQLITE_OMIT_PROGRESS_CALLBACK -DSQLITE_OMIT_SHARED_CACHE -DSQLITE_OMIT_LOAD_EXTENSION \
 -DSQLITE_OMIT_AUTOINIT -DSQLITE_OMIT_UTF16 -DSQLITE_OMIT_TRACE -DSQLITE_OMIT_COMPLETE -DSQLITE_OMIT_GET_TABLE \
 -DSQLITE_OMIT_TCL_VARIABLE -DHAVE_FDATASYNC=1 -DHAVE_USLEEP=1"
# The trusted layer is plain C: safec.h turns the contract's annotations into nothing for it.
TRUSTED="$CLANG $OPT -std=gnu17 -include $SAFEC_DIR/share/safe-c-std/safec.h -w"

$TRUSTED $SQLITE_FLAGS -I"deps/$SQLITE" -c src/trusted/db.c -o build/db.o
$TRUSTED -c src/trusted/uring.c -o build/uring.o
$TRUSTED -c src/trusted/os.c -o build/os.o

for f in json jwt record server main; do
  "$SAFECC" $OPT -std=gnu17 -Isrc/types -c "src/$f.c" -o "build/$f.o"
done

"$SAFECC" $OPT -o bin/server build/main.o build/server.o build/json.o build/jwt.o build/record.o \
  build/db.o build/uring.o build/os.o -lpthread -lm
echo "built bin/server"
