#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")"
export PATH=/opt/edlsh-blood-0.0.25:$PATH
[[ $(blood --version | awk '{print $2}') == 0.0.25 ]] || { echo 'Run install.sh first.' >&2; exit 1; }
mkdir -p bin build third_party

fetch() {
    if ! echo "$2  $1" | sha256sum --check --status 2>/dev/null; then
        curl -fsSL --retry 3 "$3" -o "$1.part"
        echo "$2  $1.part" | sha256sum -c -
        mv "$1.part" "$1"
    fi
}
(
    cd third_party
    fetch sqlite.zip 0a9c8e34352dad46006aa82836d5383bff9dc6bc9ce5a60553c05aa30e6ad1f9 \
        https://sqlite.org/2026/sqlite-amalgamation-3540100.zip
    fetch uring.tgz 8d052f2622dcb3678cbaee5ff582a87572672a6c0a56533cdda5b65cb636120a \
        https://github.com/axboe/liburing/archive/refs/tags/liburing-2.15.tar.gz
    if [[ ! -f sqlite3.c || sqlite.zip -nt sqlite3.c ]]; then
        unzip -oqj sqlite.zip '*/sqlite3.[ch]'
        touch sqlite3.c
    fi
    if [[ ! -f uring/src/liburing.a || uring.tgz -nt uring/src/liburing.a ]]; then
        mkdir -p uring
        tar xzf uring.tgz --exclude="*/man" --strip-components=1 -C uring
        (cd uring && ./configure && make -s -j2 -C src liburing.a) >uring.log 2>&1 || { tail -40 uring.log; exit 1; }
    fi
)
cp third_party/uring/src/liburing.a build/

# Compile C and Blood with the same LLVM and CPU so link-time optimization can
# inline across the two languages.
export BLOOD_CC BLOOD_CPU=native
BLOOD_CC=$(command -v clang)
compile=(clang -flto=full)
flags=(-std=gnu11 -O3 -march=native -Ithird_party -Ithird_party/uring/src/include
       -DSQLITE_THREADSAFE=2 -DSQLITE_DEFAULT_MEMSTATUS=0 -DSQLITE_OMIT_LOAD_EXTENSION
       -DSQLITE_OMIT_SHARED_CACHE -DSQLITE_DQS=0 -DSQLITE_USE_ALLOCA
       -DSQLITE_DEFAULT_WAL_SYNCHRONOUS=1 -DSQLITE_LIKE_DOESNT_MATCH_BLOBS
       -DHAVE_FDATASYNC=1 -DSQLITE_MAX_MMAP_SIZE=0 -DSQLITE_MAX_EXPR_DEPTH=0 -DSQLITE_OMIT_PROGRESS_CALLBACK
       -DSQLITE_OMIT_TRACE -DSQLITE_OMIT_DEPRECATED -DSQLITE_OMIT_AUTHORIZATION
       -DNDEBUG -fomit-frame-pointer -fno-stack-protector -fno-stack-clash-protection -U_FORTIFY_SOURCE)
[[ $(uname -m) == x86_64 ]] && flags+=(-fcf-protection=none)
platform() {
    for name in storage ring; do
        "${compile[@]}" "${flags[@]}" "$@" -c "native/$name.c" -o "build/$name.o"
    done
    rm -f build/libplatform.a
    llvm-ar rcs build/libplatform.a build/storage.o build/ring.o
}

# Profile an instrumented server under made-up traffic (src/train.blood) on a
# scratch database. Nothing from the run except branch counts is kept.
train() {
    local work=build/train port pid ok=0
    rm -rf "$work"
    mkdir -p "$work"
    platform -DTRAIN -fprofile-generate
    blood build --opt 3 --lto full --pgo generate -o "$work/server"
    blood build train.main --opt 1 --pgo generate -o "$work/client"
    : > "$work/feed.db"
    export SQLITE_PATH=$work/feed.db JWT_SECRET=training HOST=127.0.0.1
    env -u PORT LLVM_PROFILE_FILE=/dev/null timeout 120 "$work/client" || return 1
    for _ in {1..50}; do  # find a port that nobody answers on
        port=$((20000 + RANDOM % 12000))
        (exec 3<>"/dev/tcp/127.0.0.1/$port") 2>/dev/null || break
    done
    PORT=$port LLVM_PROFILE_FILE=$work/server.profraw "$work/server" & pid=$!
    for _ in {1..100}; do
        (exec 3<>"/dev/tcp/127.0.0.1/$port") 2>/dev/null && break
        sleep 0.1
    done
    kill -0 "$pid" && PORT=$port LLVM_PROFILE_FILE=/dev/null timeout 300 "$work/client" && ok=1
    kill -TERM "$pid" 2>/dev/null || ok=0
    for _ in {1..100}; do kill -0 "$pid" 2>/dev/null || break; sleep 0.1; done
    kill -KILL "$pid" 2>/dev/null || true
    wait "$pid" || ok=0
    ((ok)) && llvm-profdata merge -o build/server.profdata "$work/server.profraw"
}
rm -f build/server.profdata
if (train) && [[ -s build/server.profdata ]]; then
    platform -fprofile-use=build/server.profdata -Wno-backend-plugin
    blood build --opt 3 --lto full --pgo use=build/server.profdata -o bin/server
else
    # Without a profile, GCC makes better SQLite code than clang with LTO.
    echo 'warning: training failed, building without a profile' >&2
    compile=(cc -fno-plt)
    platform
    blood build --opt 3 -o bin/server
fi
rm -rf build/train
