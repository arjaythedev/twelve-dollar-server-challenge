#!/usr/bin/env bash
# Builds the server from source with GCC (-O3, -march=native, LTO) and optional two-pass PGO
# trained on a small mixed loopback workload. Falls back to a plain optimized build on any failure.
set -euo pipefail
cd "$(dirname "$0")"
ROOT="$(cd ../.. && pwd)"
CC="${CC:-gcc}"
CXX="${CXX:-g++}"

SQ=sqlite-amalgamation-3540100
SQ_SHA=0a9c8e34352dad46006aa82836d5383bff9dc6bc9ce5a60553c05aa30e6ad1f9
if [ ! -f vendor/sqlite3.c ]; then
  mkdir -p vendor
  curl -fsSL --retry 3 -o "vendor/$SQ.zip" "https://www.sqlite.org/2026/$SQ.zip"
  echo "$SQ_SHA  vendor/$SQ.zip" | sha256sum -c -
  (cd vendor && unzip -qo "$SQ.zip" && mv "$SQ/sqlite3.c" "$SQ/sqlite3.h" . && rm -rf "$SQ" "$SQ.zip")
fi

B=build
rm -rf "$B"
mkdir -p "$B"
HOSTCXXFLAGS=(-std=c++23 -O3 -march=native -fno-plt -fno-semantic-interposition -fomit-frame-pointer
  -fno-stack-protector -falign-functions=32 -falign-loops=32 -mprefer-vector-width=256 -DNDEBUG
  -I. -Isrc -Ivendor)
HOSTCFLAGS=(-std=c11 -O3 -march=native -fno-plt -fno-semantic-interposition -fomit-frame-pointer
  -fno-stack-protector -DNDEBUG -Ivendor -Isrc)
SQLITE_DEFS=(-D_GNU_SOURCE -DSQLITE_THREADSAFE=2 -DSQLITE_DEFAULT_MEMSTATUS=0
  -DSQLITE_DEFAULT_LOOKASIDE=512,32 -DSQLITE_DEFAULT_WAL_SYNCHRONOUS=1 -DSQLITE_MAX_MMAP_SIZE=0
  -DSQLITE_DQS=0 -DSQLITE_LIKE_DOESNT_MATCH_BLOBS -DSQLITE_MAX_EXPR_DEPTH=0 -DSQLITE_TEMP_STORE=3
  -DSQLITE_USE_ALLOCA -DSQLITE_OMIT_DEPRECATED -DSQLITE_OMIT_PROGRESS_CALLBACK
  -DSQLITE_OMIT_SHARED_CACHE -DSQLITE_OMIT_LOAD_EXTENSION -DSQLITE_OMIT_AUTOINIT
  -DSQLITE_OMIT_UTF16 -DSQLITE_OMIT_TRACE -DSQLITE_OMIT_COMPLETE -DSQLITE_OMIT_GET_TABLE
  -DSQLITE_OMIT_TCL_VARIABLE -DHAVE_FDATASYNC=1 -DHAVE_USLEEP=1)
LDLIBS=(-lpthread -ldl -lm)
LTO=(-flto=auto)
LINKER=()
if command -v mold >/dev/null 2>&1; then LINKER=(-fuse-ld=mold); fi

# build_server <extra cflag>...  -> build/server
build_server() {
  local extra=("$@")
  local fail=0 pids=()
  "$CC" "${HOSTCFLAGS[@]}" "${SQLITE_DEFS[@]}" "${extra[@]}" -c src/shim.c -o "$B/shim.o" &
  pids+=($!)
  "$CXX" "${HOSTCXXFLAGS[@]}" "${extra[@]}" -c main.cpp -o "$B/main.o" &
  pids+=($!)
  for f in db http json jwt; do
    "$CXX" "${HOSTCXXFLAGS[@]}" "${extra[@]}" -c "src/$f.cpp" -o "$B/$f.o" &
    pids+=($!)
  done
  for p in "${pids[@]}"; do wait "$p" || fail=1; done
  [ "$fail" = 0 ] || return 1
  "$CXX" "${LTO[@]}" "${LINKER[@]}" "${extra[@]}" "$B"/*.o "${LDLIBS[@]}" -o "$B/server"
}

PGO="${PGO:-1}"
built=0
if [ "$PGO" = 1 ] && [ -f "$ROOT/seed/feed.db" ]; then
  PGO_DIR="/tmp/tdsc-pgo-$$"
  rm -rf "$PGO_DIR"
  mkdir -p "$PGO_DIR"
  echo "== PGO pass 1 (generate)"
  if build_server "-fprofile-generate=$PGO_DIR" && \
     "$CXX" -std=c++23 -O2 -pthread tools/train.cpp -o "$B/train"; then
    TD="$(mktemp -d)"
    cp "$ROOT/seed/feed.db" "$TD/feed.db"
    rm -f "$TD/feed.db-wal" "$TD/feed.db-shm"
    PORT=$(( 18500 + ($$ % 1000) ))
    ( ulimit -n 2048; SQLITE_PATH="$TD/feed.db" JWT_SECRET=twelve-dollar-challenge HOST=127.0.0.1 PORT="$PORT" \
      exec "$B/server" ) > "$TD/srv.log" 2>&1 &
    SPID=$!
    TOK="$(grep -o '"token":"[^"]*"' "$ROOT/seed/tokens.json" 2>/dev/null | head -1 | cut -d'"' -f4 || true)"
    ready=0
    for _ in $(seq 60); do
      if (echo >/dev/tcp/127.0.0.1/"$PORT") >/dev/null 2>&1; then ready=1; break; fi
      sleep 0.1
    done
    if [ "$ready" = 1 ] && [ -n "${TOK:-}" ]; then
      echo "== PGO training"
      ( ulimit -n 4096; timeout 40 "$B/train" 127.0.0.1 "$PORT" "$TOK" 6000 2000 ) || true
    fi
    kill -TERM "$SPID" 2>/dev/null || true
    wait "$SPID" 2>/dev/null || true
    rm -rf "$TD"
    if find "$PGO_DIR" -name '*.gcda' -print -quit | grep -q . ; then
      echo "== PGO pass 2 (use)"
      if build_server "-fprofile-use=$PGO_DIR -fprofile-correction -fprofile-partial-training" \
           -Wno-missing-profile; then
        built=1
      else
        echo "== PGO use-pass failed; falling back to plain build" >&2
      fi
    fi
  fi
  rm -rf "$PGO_DIR"
fi
if [ "$built" != 1 ]; then
  echo "== plain optimized build"
  build_server
fi
cp "$B/server" ./server
ls -l ./server
