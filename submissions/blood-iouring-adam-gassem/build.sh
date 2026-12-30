#!/usr/bin/env bash
# Builds bin/server as a normal user: SQLite (downloaded, pinned by its SHA-256, unmodified)
# and the C shim into build/libtds.a, then the Blood program. Blood's tests run first.
set -euo pipefail
cd "$(dirname "$0")"
BLOOD=${BLOOD:-/opt/blood/blood}
export PATH="$(dirname "$BLOOD"):$PATH"
mkdir -p third_party build bin

ZIP=sqlite-amalgamation-3540100
SHA256=0a9c8e34352dad46006aa82836d5383bff9dc6bc9ce5a60553c05aa30e6ad1f9
if [ ! -f third_party/sqlite3.c ]; then
  curl -fsSL -o "third_party/$ZIP.zip" "https://sqlite.org/2026/$ZIP.zip"
  echo "$SHA256  third_party/$ZIP.zip" | sha256sum -c -
  unzip -o -j -q "third_party/$ZIP.zip" "$ZIP/sqlite3.c" "$ZIP/sqlite3.h" -d third_party
fi

if [ ! -f build/libtds.a ] || [ csrc/shim.c -nt build/libtds.a ] || [ build.sh -nt build/libtds.a ]; then
  gcc -O2 -march=x86-64-v3 -Wall -Wno-unused-function -Ithird_party \
    -DSQLITE_THREADSAFE=2 -DSQLITE_DEFAULT_MEMSTATUS=0 -DSQLITE_DQS=0 -DSQLITE_USE_ALLOCA \
    -DSQLITE_LIKE_DOESNT_MATCH_BLOBS -DSQLITE_MAX_EXPR_DEPTH=0 -DSQLITE_OMIT_DEPRECATED \
    -DSQLITE_OMIT_LOAD_EXTENSION -DSQLITE_OMIT_PROGRESS_CALLBACK -DSQLITE_OMIT_SHARED_CACHE \
    -c csrc/shim.c -o build/shim.o
  rm -f build/libtds.a
  ar rcs build/libtds.a build/shim.o
fi

"$BLOOD" test
"$BLOOD" build --opt 3 -o bin/server
