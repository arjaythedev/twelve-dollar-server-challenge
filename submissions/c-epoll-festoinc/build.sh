#!/usr/bin/env bash
# Builds bin/server. Downloads the pinned SQLite amalgamation on first use.
set -euo pipefail
cd "$(dirname "$0")"

SQLITE=sqlite-amalgamation-3540100
SHA=0a9c8e34352dad46006aa82836d5383bff9dc6bc9ce5a60553c05aa30e6ad1f9

mkdir -p build bin deps
if [ ! -f "deps/$SQLITE/sqlite3.c" ]; then
  if [ ! -f "deps/$SQLITE.zip" ]; then
    curl -fsSL --retry 3 --connect-timeout 10 \
      -o "deps/$SQLITE.zip" "https://www.sqlite.org/2026/$SQLITE.zip"
  fi
  echo "$SHA  deps/$SQLITE.zip" | sha256sum -c -
  unzip -qo "deps/$SQLITE.zip" -d deps
fi

SQLITE_OPTS="-DSQLITE_THREADSAFE=0 -DSQLITE_DEFAULT_MEMSTATUS=0 -DSQLITE_DQS=0 \
 -DSQLITE_OMIT_DEPRECATED -DSQLITE_OMIT_SHARED_CACHE -DSQLITE_OMIT_PROGRESS_CALLBACK \
 -DSQLITE_OMIT_AUTOINIT -DSQLITE_OMIT_LOAD_EXTENSION -DSQLITE_LIKE_DOESNT_MATCH_BLOBS \
 -DSQLITE_MAX_EXPR_DEPTH=0 -DSQLITE_USE_ALLOCA -DHAVE_USLEEP=1 -DHAVE_FDATASYNC=1 \
 -DSQLITE_DEFAULT_WAL_SYNCHRONOUS=1"

# The challenge builds on the scoring box, so tune for that CPU by default.
# Override MARCH=-march=x86-64-v2 (or MARCH=) for a portable CI binary.
if [ -z "${MARCH:-}" ]; then
  MARCH=""
  if [ "$(uname -m)" = "x86_64" ]; then
    if gcc -march=native -E -x c /dev/null >/dev/null 2>&1; then
      MARCH="-march=native"
    else
      MARCH="-march=x86-64-v2"
    fi
  fi
fi

# server.c includes the amalgamation, so the internal B-tree API is visible in
# the same translation unit. One -O3 compile of the two together; no LTO
# (static functions are already visible across the whole unit).
CFLAGS="-O3 $MARCH -fno-plt -fno-semantic-interposition -fomit-frame-pointer -w -I deps/$SQLITE"

# Profile-guided optimisation. The challenge builds on the scoring box, so we
# can train on a temporary copy of the seed with the same request mix. If the
# seed or tokens are unavailable, or training fails, fall back to a plain build.
PGO_OK=0
ROOT="$(cd ../.. && pwd)"
if [ "${PGO:-1}" != "0" ] && [ -f "$ROOT/seed/feed.db" ] && [ -f "$ROOT/seed/tokens.json" ]; then
  echo "PGO: instrumented build"
  rm -rf build/pgo
  mkdir -p build/pgo
  if gcc $CFLAGS -fprofile-generate=build/pgo $SQLITE_OPTS server.c -o build/server-pgo -lm 2>/dev/null &&
     gcc -O2 $MARCH -o build/bench_c bench_c.c -lm 2>/dev/null; then
    TMP="$(mktemp -d)"
    cp "$ROOT/seed/feed.db" "$TMP/feed.db"
    PORT=$((30000 + RANDOM % 20000))
    SQLITE_PATH="$TMP/feed.db" JWT_SECRET=twelve-dollar-challenge       HOST=127.0.0.1 PORT=$PORT WORKERS=1 build/server-pgo >"$TMP/log" 2>&1 &
    PID=$!
    READY=0
    for _ in $(seq 1 100); do
      if curl -sf "http://127.0.0.1:$PORT/health" >/dev/null 2>&1; then READY=1; break; fi
      sleep 0.1
    done
    if [ "$READY" = "1" ]; then
      TOKENS="$ROOT/seed/tokens.json" LIKE_RANDOM=1         build/bench_c 200 3 x "127.0.0.1:$PORT" >/dev/null 2>&1 || true
    fi
    kill "$PID" 2>/dev/null || true
    wait "$PID" 2>/dev/null || true
    sleep 0.2
    rm -rf "$TMP"
    if gcc $CFLAGS -fprofile-use=build/pgo -fprofile-correction \
         -Wno-missing-profile $SQLITE_OPTS server.c -o bin/server -lm 2>/dev/null; then
      PGO_OK=1
    fi
  fi
fi

if [ "$PGO_OK" = "1" ]; then
  echo "built bin/server (PGO)"
else
  echo "PGO: plain build"
  gcc $CFLAGS $SQLITE_OPTS server.c -o bin/server -lm
  echo "built bin/server"
fi
