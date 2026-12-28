#!/usr/bin/env bash
set -euo pipefail

DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$DIR"

# Locate Blood compiler
BLOOD="${BLOOD:-}"
if [ -z "$BLOOD" ]; then
    if command -v blood >/dev/null 2>&1; then
        BLOOD="$(command -v blood)"
    elif [ -x /opt/blood/blood ]; then
        BLOOD="/opt/blood/blood"
    elif [ -x "$HOME/.blood/bin/blood" ]; then
        BLOOD="$HOME/.blood/bin/blood"
    else
        echo "error: blood compiler not found (run install.sh or set BLOOD=...)" >&2
        exit 1
    fi
fi

CLANG="${CLANG:-clang}"
LLVM_AR="${LLVM_AR:-llvm-ar}"
LLVM_PROFDATA="${LLVM_PROFDATA:-llvm-profdata}"

# Stock unmodified SQLite 3.54.1 amalgamation
SQLITE_URL="https://sqlite.org/2026/sqlite-amalgamation-3540100.zip"
SQLITE_ZIP_SHA256="0a9c8e34352dad46006aa82836d5383bff9dc6bc9ce5a60553c05aa30e6ad1f9"
SQLITE_C_SHA256="0c657666d819f261cc4007526ad57e1669de9949df7a8ea847aa284a2bf0ee52"
SQLITE_DIR="$DIR/vendor/sqlite3"
SQLITE_C="$SQLITE_DIR/sqlite3.c"
LIB_DIR="$DIR/vendor/lib"

mkdir -p "$SQLITE_DIR" "$LIB_DIR"

if [ ! -f "$SQLITE_C" ]; then
    if [ -n "${SQLITE_SRC_DIR:-}" ] && [ -f "${SQLITE_SRC_DIR}/sqlite3.c" ]; then
        cp "${SQLITE_SRC_DIR}/sqlite3.c" "${SQLITE_SRC_DIR}/sqlite3.h" "$SQLITE_DIR/"
    else
        ZIP_PATH="$SQLITE_DIR/sqlite-amalgamation-3540100.zip"
        if [ ! -f "$ZIP_PATH" ]; then
            echo "Downloading stock SQLite 3.54.1 amalgamation..."
            curl -fsSL --retry 3 --retry-delay 2 "$SQLITE_URL" -o "$ZIP_PATH"
        fi
        echo "${SQLITE_ZIP_SHA256}  $ZIP_PATH" | sha256sum -c -
        unzip -qo -j "$ZIP_PATH" -d "$SQLITE_DIR"
    fi
fi
echo "${SQLITE_C_SHA256}  $SQLITE_C" | sha256sum -c - >/dev/null

SQLITE_CFLAGS=(
    --target=x86_64-unknown-linux-gnu
    -O3
    -march=native
    -mprefer-vector-width=256
    -flto=full
    -fno-semantic-interposition
    -fno-plt
    -fno-stack-protector
    -fno-asynchronous-unwind-tables
    -fno-unwind-tables
    -fcf-protection=none
    -fno-stack-clash-protection
    -U_FORTIFY_SOURCE
    -fomit-frame-pointer
    -DNDEBUG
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
    -DSQLITE_DISABLE_PAGECACHE_OVERFLOW_STATS
    -DSQLITE_OMIT_INCRBLOB
    -DSQLITE_OMIT_DESERIALIZE
    -DSQLITE_OMIT_AUTHORIZATION
    -DSQLITE_OMIT_GENERATED_COLUMNS
    -DSQLITE_OMIT_FOREIGN_KEY
    -DSQLITE_UNTESTABLE
    -DHAVE_FDATASYNC=1
    -DHAVE_POSIX_FALLOCATE=1
    -DHAVE_USLEEP=1
    -Wno-everything
)

compile_sqlite() {
    local extra_flag="${1:-}"
    local obj="$LIB_DIR/sqlite3.o"
    local lib="$LIB_DIR/libsqlite3td.a"
    rm -f "$obj" "$lib"
    if [ -n "$extra_flag" ]; then
        "$CLANG" "${SQLITE_CFLAGS[@]}" "$extra_flag" -c "$SQLITE_C" -o "$obj"
    else
        "$CLANG" "${SQLITE_CFLAGS[@]}" -c "$SQLITE_C" -o "$obj"
    fi
    "$LLVM_AR" rcs "$lib" "$obj"
    rm -f "$obj"
}

export BLOOD_CPU="${BLOOD_CPU:-native}"

if [ "${NO_PGO:-0}" = "1" ]; then
    if [ "${REBUILD_SQLITE:-0}" = "1" ] || [ ! -f "$LIB_DIR/libsqlite3td.a" ] || [ ! -f "$LIB_DIR/.nopgo" ]; then
        echo "Building stock SQLite 3.54.1 (LLVM Full LTO, no PGO)..."
        compile_sqlite ""
        touch "$LIB_DIR/.nopgo"
    fi
    echo "Building Blood server (LLVM Full LTO, no PGO)..."
    "$BLOOD" build --release --opt 3 --lto full -o "$DIR/server"
    echo "Built $DIR/server (NO_PGO=1)"
    exit 0
fi
rm -f "$LIB_DIR/.nopgo"

# 2-pass unified cross-language LLVM Full LTO + PGO build
PGO_DIR="$DIR/pgo"
rm -rf "$PGO_DIR"
mkdir -p "$PGO_DIR"

echo "Pass 1/2: Building instrumented stock SQLite 3.54.1 + Blood server..."
compile_sqlite "-fprofile-generate=$PGO_DIR"
"$BLOOD" build --release --opt 3 --lto full --pgo "generate=$PGO_DIR" -o "$DIR/server-pgo"

echo "Running on-box synthetic PGO training..."
rm -f "$PGO_DIR"/*.profraw
if LLVM_PROFILE_FILE="$PGO_DIR/train_%p_%m.profraw" "$DIR/server-pgo" --train "$PGO_DIR"; then
    shopt -s nullglob
    profraws=("$PGO_DIR"/*.profraw)
    shopt -u nullglob
    if [ "${#profraws[@]}" -gt 0 ]; then
        "$LLVM_PROFDATA" merge -output="$PGO_DIR/merged.profdata" "${profraws[@]}"
        echo "Pass 2/2: Rebuilding stock SQLite 3.54.1 + Blood server with unified PGO + Full LTO..."
        compile_sqlite "-fprofile-use=$PGO_DIR/merged.profdata"
        "$BLOOD" build --release --opt 3 --lto full --pgo "use=$PGO_DIR/merged.profdata" -o "$DIR/server"
        rm -rf "$DIR/server-pgo" "$PGO_DIR"
        echo "Built $DIR/server (Full LTO + Unified PGO)"
        exit 0
    fi
fi

echo "Warning: PGO training did not produce profiles; falling back to single-pass Full LTO..."
rm -rf "$DIR/server-pgo" "$PGO_DIR"
compile_sqlite ""
"$BLOOD" build --release --opt 3 --lto full -o "$DIR/server"
echo "Built $DIR/server (Full LTO fallback)"
