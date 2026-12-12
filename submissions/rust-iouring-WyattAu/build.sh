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
# PGO: the training profile (pgo/merged.profdata) was generated on the
# $12 box shape with the full request mix (36k feeds + posts/likes/gets
# + auth) — branch/inline decisions follow the real workload. Machine-
# independent (branch counts, unlike -march=native). If the file is
# missing, build without it (PGO is an optimization, not a dependency).
PGO_PROFILE="$PWD/pgo/merged.profdata"
if [ -f "$PGO_PROFILE" ]; then
  export RUSTFLAGS="-C target-cpu=native -Cprofile-use=$PGO_PROFILE"
else
  export RUSTFLAGS="-C target-cpu=native"
fi
cargo build --release --locked --features mimalloc -p feed-server

test -x target/release/feed-server
echo "build ok"
