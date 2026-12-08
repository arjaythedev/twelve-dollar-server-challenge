#!/usr/bin/env bash
# Runs as a normal user (deploy).
# 1. Downloads & SHA-256 verifies stock unmodified SQLite 3.54.1 amalgamation.
# 2. Compiles our 100% pure-FicshScript server (src/main.fsc) with ficshc -O3 --cpu=x86-64-v3 --memory=fast (default safety mode).
# 3. Compiles stock SQLite 3.54.1 into bin/libsqlite3td.so with -DSQLITE_PRIVATE= + GCC LTO + version-script
#    (exporting ONLY the 46 symbols imported by src/sqlite.fsc so LTO promotes all other ~1,170 internal SQLite
#    functions back to static linkage for full IPA/inlining & half the .so size — with ZERO custom C code!)
#    and on-box GCC PGO trained on a synthetic scratch DB (Rule 10 compliant).
set -euo pipefail
cd "$(dirname "$0")"

FICSHC="${FICSHC:-/opt/ficshscript/ficshc}"
[ -x "$FICSHC" ] || FICSHC="$(command -v ficshc)"

SQLITE="sqlite-amalgamation-3540100"
SQLITE_SHA256="0a9c8e34352dad46006aa82836d5383bff9dc6bc9ce5a60553c05aa30e6ad1f9"

mkdir -p bin deps
if [ ! -f "deps/$SQLITE/sqlite3.c" ]; then
  curl -fsSL --retry 3 --connect-timeout 15 --max-time 120 -o "deps/$SQLITE.zip" "https://sqlite.org/2026/$SQLITE.zip"
  echo "$SQLITE_SHA256  deps/$SQLITE.zip" | sha256sum -c -
  unzip -q -o "deps/$SQLITE.zip" -d deps
fi

SQLITE_CCFLAGS=(
  -O3 -march=x86-64-v3 -mtune=native -mprefer-vector-width=256
  -fPIC -fno-semantic-interposition -fno-plt -fno-stack-protector
  -fno-asynchronous-unwind-tables -fno-unwind-tables
  -fcf-protection=none -fno-stack-clash-protection -U_FORTIFY_SOURCE
  -fomit-frame-pointer -DNDEBUG
  -DSQLITE_PRIVATE=
  -DSQLITE_THREADSAFE=2
  -DSQLITE_DEFAULT_MEMSTATUS=0
  -DSQLITE_DEFAULT_LOOKASIDE=512,32
  -DSQLITE_DEFAULT_WAL_SYNCHRONOUS=1
  -DSQLITE_MAX_MMAP_SIZE=0
  -DSQLITE_DQS=0
  -DSQLITE_LIKE_DOESNT_MATCH_BLOBS
  -DSQLITE_MAX_EXPR_DEPTH=0
  -DSQLITE_TEMP_STORE=3
  -DSQLITE_USE_ALLOCA
  -DSQLITE_OMIT_DEPRECATED
  -DSQLITE_OMIT_PROGRESS_CALLBACK
  -DSQLITE_OMIT_SHARED_CACHE
  -DSQLITE_OMIT_LOAD_EXTENSION
  -DSQLITE_OMIT_AUTOINIT
  -DSQLITE_OMIT_UTF16
  -DSQLITE_OMIT_TRACE
  -DSQLITE_OMIT_COMPLETE
  -DSQLITE_OMIT_GET_TABLE
  -DSQLITE_OMIT_TCL_VARIABLE
  -DSQLITE_OMIT_DECLTYPE
  -DSQLITE_OMIT_JSON
  -DHAVE_FDATASYNC=1
  -DHAVE_POSIX_FALLOCATE=1
  -DHAVE_USLEEP=1
)

# Compile 100% pure-FicshScript server binary (~0.25s, default --memory=fast memory verification enabled)
"$FICSHC" -O3 --cpu=x86-64-v3 --memory=fast -I src src/main.fsc -o bin/server

# Linker version script: exports ONLY the 46 SQLite symbols imported by src/sqlite.fsc (+ __gcov_dump during PGO gen).
# Combined with -flto=auto, GCC LTO-WPA internalizes all ~1,170 other SQLite functions for full IPA/inlining & small .so!
PGO_DIR="$(mktemp -d)"
SRV_PID=""
cleanup() {
  [ -n "${SRV_PID:-}" ] && kill -TERM "$SRV_PID" 2>/dev/null && wait "$SRV_PID" 2>/dev/null || true
  rm -rf "$PGO_DIR" bin/train bin/sqlite3.o
}
trap cleanup EXIT

cat > "$PGO_DIR/sqlite.map" << 'MAP'
{
  global:
    sqlite3_initialize; sqlite3_config; sqlite3_open_v2; sqlite3_close_v2;
    sqlite3_exec; sqlite3_prepare_v3; sqlite3_step; sqlite3_reset; sqlite3_finalize;
    sqlite3_bind_int64; sqlite3_bind_text;
    sqlite3_column_int64; sqlite3_column_text; sqlite3_column_bytes;
    sqlite3_changes; sqlite3_last_insert_rowid; sqlite3_get_autocommit;
    sqlite3_errmsg; sqlite3_extended_errcode;
    sqlite3_wal_hook; sqlite3_wal_autocheckpoint; sqlite3_wal_checkpoint_v2;
    sqlite3_file_control; sqlite3_vfs_find; sqlite3_vfs_register;
    sqlite3_busy_timeout; sqlite3_malloc; sqlite3_free;
    sqlite3DbNameToBtree; sqlite3BtreeBeginTrans; sqlite3BtreeGetMeta;
    sqlite3BtreeCursorSize; sqlite3BtreeCursorZero; sqlite3BtreeCursor;
    sqlite3BtreeCloseCursor; sqlite3BtreeFirst; sqlite3BtreeLast;
    sqlite3BtreeNext; sqlite3BtreePrevious; sqlite3BtreeEof;
    sqlite3BtreeTableMoveto; sqlite3BtreeIndexMoveto;
    sqlite3BtreePayloadSize; sqlite3BtreePayloadFetch;
    sqlite3BtreeIntegerKey; sqlite3KeyInfoAlloc;
  local: *;
};
MAP

# Build stock SQLite 3.54.1 with on-box GCC LTO + PGO (PGO=0 skips training; falls back cleanly on error)
PGO="${PGO:-1}"
pgo_ok=0
if [ "$PGO" = "1" ]; then
  if gcc "${SQLITE_CCFLAGS[@]}" -fprofile-generate -fprofile-update=prefer-atomic -fprofile-dir="$PGO_DIR" \
      -c "deps/$SQLITE/sqlite3.c" -o bin/sqlite3.o && \
     gcc -shared -Wl,-Bsymbolic -Wl,-O1 -Wl,-u,__gcov_dump -fprofile-generate \
      -o bin/libsqlite3td.so bin/sqlite3.o -lpthread && \
     "$FICSHC" -O2 --cpu=x86-64-v3 --memory=fast -I src src/train.fsc -o bin/train; then
    TRAIN_DB="$PGO_DIR/train.db"
    TRAIN_PORT=$((18500 + ($$ % 1000)))
    if timeout 60 env LD_LIBRARY_PATH="$PWD/bin" TRAIN_MODE=seed SQLITE_PATH="$TRAIN_DB" ./bin/train; then
      # Discard seeding profile counts so GCC PGO reflects 100% live server workload (reads, writes, fsc-ck checkpoints)!
      rm -f "$PGO_DIR"/*.gcda
      LD_LIBRARY_PATH="$PWD/bin" SQLITE_PATH="$TRAIN_DB" JWT_SECRET="pgo-train-secret" \
        HOST="127.0.0.1" PORT="$TRAIN_PORT" PRE_RINGS=1 WWIN=20 WWIN_BATCH=96 CKPASS=2000 WALKICK_MB=2 OSSL_SHA=0 \
        ./bin/server > "$PGO_DIR/srv.log" 2>&1 &
      SRV_PID=$!
      ready=0
      for _ in $(seq 100); do
        if curl -sf --max-time 1 "http://127.0.0.1:$TRAIN_PORT/health" >/dev/null 2>&1; then ready=1; break; fi
        sleep 0.1
      done
      train_ok=0
      if [ "$ready" = "1" ]; then
        if timeout 30 env LD_LIBRARY_PATH="$PWD/bin" TRAIN_MODE=run PORT="$TRAIN_PORT" JWT_SECRET="pgo-train-secret" ./bin/train; then
          train_ok=1
        fi
      fi
      kill -TERM "$SRV_PID" 2>/dev/null || true
      wait "$SRV_PID" 2>/dev/null || true
      SRV_PID=""

      if [ "$train_ok" = "1" ] && [ -n "$(find "$PGO_DIR" -name '*.gcda' -print -quit)" ]; then
        # Try LTO + PGO + block-partitioning + version-script + -z,now + strip first; fall back cleanly if needed
        if gcc "${SQLITE_CCFLAGS[@]}" -flto=auto -fprofile-use -fprofile-dir="$PGO_DIR" -fprofile-partial-training -freorder-blocks-and-partition -Wno-missing-profile \
            -c "deps/$SQLITE/sqlite3.c" -o bin/sqlite3.o && \
           gcc "${SQLITE_CCFLAGS[@]}" -flto=auto -fprofile-use -fprofile-dir="$PGO_DIR" -fprofile-partial-training -freorder-blocks-and-partition -Wno-missing-profile \
            -shared -Wl,-Bsymbolic -Wl,-O1 -Wl,-z,now -Wl,-s -Wl,--version-script="$PGO_DIR/sqlite.map" \
            -o bin/libsqlite3td.so bin/sqlite3.o -lpthread; then
          pgo_ok=1
          echo "built bin/libsqlite3td.so (LTO+PGO, $(stat -c %s bin/libsqlite3td.so) bytes)"
        elif gcc "${SQLITE_CCFLAGS[@]}" -fprofile-use -fprofile-dir="$PGO_DIR" -fprofile-partial-training -freorder-blocks-and-partition -Wno-missing-profile \
            -c "deps/$SQLITE/sqlite3.c" -o bin/sqlite3.o && \
           gcc -shared -Wl,-Bsymbolic -Wl,-O1 -Wl,-z,now -Wl,-s -Wl,--version-script="$PGO_DIR/sqlite.map" \
            -o bin/libsqlite3td.so bin/sqlite3.o -lpthread; then
          pgo_ok=1
          echo "built bin/libsqlite3td.so (PGO, $(stat -c %s bin/libsqlite3td.so) bytes)"
        fi
      else
        rm -f "$PGO_DIR"/*.gcda
      fi
    fi
  fi
fi

if [ "$pgo_ok" != "1" ]; then
  gcc "${SQLITE_CCFLAGS[@]}" -flto=auto -shared -Wl,-Bsymbolic -Wl,-O1 -Wl,-z,now -Wl,-s -Wl,--version-script="$PGO_DIR/sqlite.map" \
    -o bin/libsqlite3td.so "deps/$SQLITE/sqlite3.c" -lpthread
  echo "built bin/libsqlite3td.so (LTO, $(stat -c %s bin/libsqlite3td.so) bytes)"
fi
echo "built bin/server ($(stat -c %s bin/server) bytes)"
