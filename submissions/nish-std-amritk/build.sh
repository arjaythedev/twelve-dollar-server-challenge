#!/usr/bin/env bash
# Builds the server as a normal user -> bin/feed, with the compiler and LLVM
# install.sh put in place. Everything the program imports is Nish's standard
# library; SQLite is the amalgamation the compiler vendors.
#
# Profile-guided: an instrumented build first serves a short burst of the
# load test's request mix (train/train.mjs) on loopback, against a synthetic
# database made here and tokens signed with a throwaway secret, and the final
# build is optimised with what it recorded. If any step of that fails, the
# server is built without a profile instead. PGO=0 skips the training.
set -euo pipefail
cd "$(dirname "$0")"
NISH="${NISH:-/opt/nish/bin/nish}"
[ -x "$NISH" ] || NISH=nish   # local development: nish on PATH
export CC="${CC:-clang-18}"
NODE="${NODE:-/opt/node/bin/node}"
[ -x "$NODE" ] || NODE=node
# The compiler merges and reads profiles with `llvm-profdata` by that name;
# Ubuntu's llvm-18 keeps the unsuffixed tools in /usr/lib/llvm-18/bin.
[ -d /usr/lib/llvm-18/bin ] && export PATH="$PATH:/usr/lib/llvm-18/bin"
PROFDATA=llvm-profdata
mkdir -p bin build
export NISH_SQLITE_CFLAGS="${NISH_SQLITE_CFLAGS:--march=x86-64-v3 -DSQLITE_DEFAULT_LOOKASIDE=512,32 -DSQLITE_TEMP_STORE=3}"
# --allow-panics: since 0.44.0 the compiler refuses a site it cannot prove
# never panics (an index, an overflow); with the flag such a site is checked at
# run time, as every earlier release did.
build() { "$NISH" --allow-panics src/main.ts -o build/ --cpu x86-64-v3 --link "$@"; }

PORT_TRAIN=39217
SECRET_TRAIN=pgo-training-secret-not-the-real-one
train() {
  local dir=build/pgo pid ok=0 ok_exit=0
  rm -rf "$dir"
  mkdir -p "$dir"
  build build/feed-train --pgo-generate > "$dir/build.log" 2>&1 || return 1
  "$NODE" train/train.mjs db "$dir/train.db" 2> "$dir/db.log" || return 1
  # The serving process returns from its loop after EXIT_AFTER_MS, so it
  # exits normally and writes its profile; the rest are stopped after.
  setsid env SQLITE_PATH="$dir/train.db" JWT_SECRET="$SECRET_TRAIN" HOST=127.0.0.1 PORT="$PORT_TRAIN" \
    EXIT_AFTER_MS=14000 LLVM_PROFILE_FILE="$PWD/$dir/feed-%p.profraw" build/feed-train > "$dir/server.log" 2>&1 &
  pid=$!
  for _ in $(seq 1 100); do
    if curl -fs -o /dev/null "http://127.0.0.1:$PORT_TRAIN/health"; then ok=1; break; fi
    sleep 0.1
  done
  # Profiles written by now (the ring probe's); the serving process adds one
  # when it exits.
  local before
  before=$(find "$dir" -name 'feed-*.profraw' | wc -l)
  if [ "$ok" = 1 ]; then
    "$NODE" train/train.mjs load "$PORT_TRAIN" "$SECRET_TRAIN" 10 > "$dir/load.log" 2>&1 || ok=0
  fi
  # Wait for the serving process's own exit, then stop the supervisor and
  # the checkpointer.
  ok_exit=0
  for _ in $(seq 1 300); do
    if [ "$(find "$dir" -name 'feed-*.profraw' | wc -l)" -gt "$before" ]; then ok_exit=1; break; fi
    sleep 0.1
  done
  sleep 0.5
  kill -TERM -- -"$pid" 2>/dev/null || true
  wait "$pid" 2>/dev/null || true
  [ "$ok" = 1 ] && [ "$ok_exit" = 1 ] || return 1
  "$PROFDATA" merge -o "$dir/feed.profdata" "$dir"/feed-*.profraw 2> "$dir/merge.log" || return 1
  build bin/feed --pgo-use "$PWD/$dir/feed.profdata"
}

if [ "${PGO:-1}" != 0 ] && command -v "$PROFDATA" >/dev/null && command -v curl >/dev/null && train; then
  echo "built with a training profile ($(grep -o '[0-9]* requests' build/pgo/load.log))"
else
  echo "built without a training profile"
  build bin/feed
fi
