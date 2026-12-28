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
flags=(-std=gnu11 -O3 -march=native -fno-plt -Ithird_party -Ithird_party/uring/src/include
       -DSQLITE_THREADSAFE=2 -DSQLITE_DEFAULT_MEMSTATUS=0 -DSQLITE_OMIT_LOAD_EXTENSION
       -DSQLITE_OMIT_SHARED_CACHE -DSQLITE_DQS=0 -DSQLITE_USE_ALLOCA
       -DSQLITE_DEFAULT_WAL_SYNCHRONOUS=1 -DSQLITE_LIKE_DOESNT_MATCH_BLOBS)
for name in storage ring; do
    obj="build/$name.o"
    if [[ ! -f $obj || native/$name.c -nt $obj || build.sh -nt $obj || third_party/sqlite3.c -nt $obj ]]; then
        cc "${flags[@]}" -c "native/$name.c" -o "$obj"
    fi
done
ar rcs build/libplatform.a build/storage.o build/ring.o
cp third_party/uring/src/liburing.a build/
blood build --opt 3 -o bin/server
