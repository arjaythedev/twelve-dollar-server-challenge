#!/usr/bin/env bash
# Builds the server as a normal user. Pinned dependencies:
# - crates via Cargo.lock (committed)
# - uring-kit/sqlite-btree/uring-http via crates.io version pins in Cargo.toml
# - SQLite amalgamation: vendored UNMODIFIED source at
#   crates/sqlite-ffi/csrc/sqlite3.c (compiled from source by build.rs,
#   rule 10; no prebuilt binaries)
set -euo pipefail
cd "$(dirname "$0")"

export PATH="/usr/local/bin:$HOME/.cargo/bin:$PATH"

# -O3 via the release profile; target-cpu=native (built on the box, rule 10)
# PGO, rule-10 compliant: the profile is recorded ON THIS BOX during this
# build (#163/#165 precedent). Instrumented build -> a scratch-DB training
# load (never the benchmark's $SQLITE_PATH) -> llvm-profdata merge ->
# the final profile-use build. The training server exits(0) after
# PGO_EXIT_AFTER_REQUESTS requests (the atexit flushes the LLVM counters;
# SIGTERM skips it). Any failure falls back to the plain build.
NATIVE="-C target-cpu=native"
PGO_TRAIN="/tmp/feed-pgo-$$"
PROF_DIR="$PGO_TRAIN/prof"
PGO_PROFILE="$PGO_TRAIN/merged.profdata"
PROFDATA_BIN="$(find "$(rustc --print sysroot)/lib/rustlib" -name llvm-profdata -type f 2>/dev/null | head -1)"
SEED_DB="../../seed/feed.db"
TPORT=$((20000 + $$ % 20000))
pgo_ok=0

if [ -f "$SEED_DB" ] && [ -n "$PROFDATA_BIN" ]; then
  echo "pgo: training on-box"
  # the random port (20000 + pid % 20000) avoids collisions; a stale
  # training server from an interrupted build is harmless (it holds a
  # scratch fd in /tmp and dies with the box)
  export RUSTFLAGS="$NATIVE -Cprofile-generate=$PROF_DIR"
  if cargo build --release --locked --features mimalloc -p feed-server &&
     mkdir -p "$PROF_DIR" "$PGO_TRAIN/run" &&
     cp "$SEED_DB" "$PGO_TRAIN/run/scratch.db"; then
    BIN="$PWD/target/release/feed-server"
    (
      cd "$PGO_TRAIN/run"
      export JWT_SECRET=twelve-dollar-challenge
      export SQLITE_PATH="$PGO_TRAIN/run/scratch.db"
      export HOST=127.0.0.1
      export PORT="$TPORT"
      export PGO_EXIT_AFTER_REQUESTS=600
      export LLVM_PROFILE_FILE="$PROF_DIR/feed-%p.profraw"
      # exec: the subshell BECOMES the server — the kill below reaps it
      exec "$BIN" > server.log 2>&1
    ) &
    SVR=$!
    for i in $(seq 1 30); do
      curl -s --max-time 2 "http://127.0.0.1:$TPORT/health" > /dev/null && break
      sleep 1
    done
    b64url() { openssl base64 -A | tr '+/' '-_' | tr -d '='; }
    HDR=$(printf '{"alg":"HS256","typ":"JWT"}' | b64url)
    NOW=$(date +%s)
    PAY=$(printf '{"sub":1,"username":"pgo_train","exp":%d}' $((NOW + 600)) | b64url)
    SIG=$(printf '%s.%s' "$HDR" "$PAY" | openssl dgst -sha256 -hmac "twelve-dollar-challenge" -binary | b64url)
    TOKEN="$HDR.$PAY.$SIG"
    for i in $(seq 1 300); do curl -s -o /dev/null --max-time 5 "http://127.0.0.1:$TPORT/feed" || true; done
    for i in $(seq 1 100); do curl -s -o /dev/null --max-time 5 -X POST -H "Authorization: Bearer $TOKEN" -H "Content-Type: application/json" -d "{\"body\":\"pgo training post $i\"}" "http://127.0.0.1:$TPORT/posts" || true; done
    for i in $(seq 1 150); do curl -s -o /dev/null --max-time 5 -X POST -H "Authorization: Bearer $TOKEN" "http://127.0.0.1:$TPORT/posts/$((i + 100))/like" || true; done
    for i in $(seq 1 100); do curl -s -o /dev/null --max-time 5 "http://127.0.0.1:$TPORT/posts/$i" || true; done
    for i in $(seq 1 60); do kill -0 "$SVR" 2>/dev/null || break; sleep 1; done
    if [ -n "$PROFDATA_BIN" ] && ls "$PROF_DIR"/*.profraw > /dev/null 2>&1 &&
       "$PROFDATA_BIN" merge -output="$PGO_PROFILE" "$PROF_DIR"/*.profraw 2>/dev/null &&
       [ -s "$PGO_PROFILE" ]; then
      pgo_ok=1
    fi
    kill "$SVR" 2>/dev/null || true
    wait "$SVR" 2>/dev/null || true
  fi
fi

if [ "$pgo_ok" = 1 ] && [ -s "$PGO_PROFILE" ]; then
  echo "pgo: profile recorded on-box; profile-use build"
  export RUSTFLAGS="$NATIVE -Cprofile-use=$PGO_PROFILE"
  cargo build --release --locked --features mimalloc -p feed-server
else
  echo "pgo: unavailable; the plain build"
  export RUSTFLAGS="$NATIVE"
  cargo build --release --locked --features mimalloc -p feed-server
fi

test -x target/release/feed-server
echo "build ok"
