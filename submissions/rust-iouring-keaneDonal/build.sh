#!/bin/bash
set -euo pipefail
cd "$(dirname "$0")"
export PATH="/opt/td-rust-keaneDonal/1.94.0/bin:$PATH"
[[ $(rustc --version) == "rustc 1.94.0 "* ]]
export CARGO_HOME="${CARGO_HOME:-$PWD/.cargo-home}" CARGO_BUILD_JOBS=1
export CARGO_TARGET_DIR="$PWD/target"
mkdir -p target vendor
if [[ ! -f vendor/sqlite3.c || ! -f vendor/sqlite3.h ]]; then
    curl -fsSL --retry 3 https://sqlite.org/2026/sqlite-amalgamation-3540100.zip -o target/sqlite.zip
    echo '0a9c8e34352dad46006aa82836d5383bff9dc6bc9ce5a60553c05aa30e6ad1f9  target/sqlite.zip' | sha256sum -c -
    unzip -jo target/sqlite.zip sqlite-amalgamation-3540100/sqlite3.{c,h} -d vendor
fi
verify_sqlite() {
    sha256sum --check <<'HASHES'
0c657666d819f261cc4007526ad57e1669de9949df7a8ea847aa284a2bf0ee52  vendor/sqlite3.c
d6c84557261893439b341d2e6c35187ae3ea24fbfd843ad94616f72d89242b8c  vendor/sqlite3.h
HASHES
}
verify_sqlite
cargo fetch --locked --target "$(rustc -vV | sed -n 's/^host: //p')"
export CARGO_NET_OFFLINE=true
export CC="$PWD/sqlite-cc.sh" RUSTFLAGS="-C target-cpu=native"
# cc-rs tracks CFLAGS. Include local sources so an incremental build cannot
# silently reuse an old libsqlite3-sys object after adapter changes.
id=$(cat storage.c cursor.c vfs.c sqlite-cc.sh train_sqlite.c workload.h | sha256sum | cut -c1-16)
# The server does not query SQLite's global page allocation statistics.
export CFLAGS="-O3 -march=native -fno-plt -DTD_REV=0x$id -DSQLITE_DEFAULT_MEMSTATUS=0 -DSQLITE_DISABLE_PAGECACHE_OVERFLOW_STATS -DSQLITE_OMIT_SHARED_CACHE -DSQLITE_OMIT_PROGRESS_CALLBACK"
cargo test --release --locked --features cursor -- --test-threads=1
cargo build --release --locked --features cursor
sha256sum -c target/sqlite-object.sum
cat target/storage-training.txt
verify_sqlite
sha256sum target/release/queue-feed
