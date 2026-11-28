#!/usr/bin/env bash
set -euo pipefail
DIR="$(cd "$(dirname "$0")" && pwd)"
cd "$DIR"
mkdir -p "$DIR/bin" "$DIR/vendor" "$DIR/build/gen"

CIDER_BIN="${CIDER_BIN:-/opt/cider-mither/build/cider}"
CIDER_LIB="${CIDER_LIB:-/opt/cider-mither/modules}"
export CIDER_LIB
export CIDER="$CIDER_BIN"

[[ -x "$CIDER_BIN" ]] || { echo "Cider compiler not found at $CIDER_BIN" >&2; exit 1; }
[[ -d "$CIDER_LIB" ]] || { echo "Cider modules not found at $CIDER_LIB" >&2; exit 1; }

SQLITE_VER=sqlite-amalgamation-3540100
SQLITE_SHA256=0a9c8e34352dad46006aa82836d5383bff9dc6bc9ce5a60553c05aa30e6ad1f9

if [ ! -f "$DIR/vendor/$SQLITE_VER/sqlite3.c" ]; then
  echo "== [SQLite] Downloading official pinned SQLite amalgamation ($SQLITE_VER)..."
  curl -fsSL --retry 3 -o "$DIR/vendor/$SQLITE_VER.zip" "https://sqlite.org/2026/$SQLITE_VER.zip"
  echo "$SQLITE_SHA256  $DIR/vendor/$SQLITE_VER.zip" | sha256sum -c -
  unzip -q -o "$DIR/vendor/$SQLITE_VER.zip" -d "$DIR/vendor"
fi

echo "== [Mither] Using committed emitted Cider modules..."
for spec in \
  "http_line.cid:mither_http_line" \
  "json_shape.cid:mither_json_shape" \
  "jwt_shape.cid:mither_jwt_shape" \
  "response_plan.cid:mither_response_plan"; do
  file="${spec%%:*}"; sym="${spec##*:}"
  [[ -f "$DIR/src/$file" ]] || { echo "missing $DIR/src/$file" >&2; exit 1; }
  grep -q "export func $sym" "$DIR/src/$file" || { echo "missing $sym in $file" >&2; exit 1; }
done

echo "== [SQLite] Compiling multi-thread SQLite3 + B-tree read plans..."
gcc -O3 -march=native \
    -DSQLITE_THREADSAFE=2 \
    -DSQLITE_DEFAULT_MEMSTATUS=0 \
    -DSQLITE_DQS=0 \
    -DSQLITE_OMIT_LOAD_EXTENSION \
    -DSQLITE_OMIT_DEPRECATED \
    -DSQLITE_OMIT_SHARED_CACHE \
    -DSQLITE_OMIT_PROGRESS_CALLBACK \
    -DSQLITE_USE_ALLOCA \
    -DHAVE_FDATASYNC=1 \
    -c "$DIR/src/btree.c" -o "$DIR/bin/sqlite3.o"

echo "== [Cider] Compiling emitted Mither modules and the shim with --codegen=fast..."
"$CIDER_BIN" compile -c --codegen=fast "$DIR/src/main.cid" -o "$DIR/src/main.o"
gcc -O3 -march=native -c "$DIR/src/fast.c" -o "$DIR/src/fast.o"

echo "== [Link] Linking bin/server..."
gcc -nostartfiles "$DIR/src/main.o" "$DIR/src/fast.o" "$DIR/bin/sqlite3.o" \
  -o "$DIR/bin/server" -lcrypto -lpthread -lm -lc

echo "== Build complete: $DIR/bin/server"
