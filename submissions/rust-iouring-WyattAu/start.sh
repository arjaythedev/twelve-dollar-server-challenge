#!/usr/bin/env bash
# Runs the server in the foreground.
# Configured only by SPEC env vars (see README.md).
set -euo pipefail
cd "$(dirname "$0")"

# The server bounds its own WAL: refresh_snapshot runs a TRUNCATE
# checkpoint in the reader-free window when the WAL file exceeds 16MB
# (see store.rs). No sidecar: an external checkpoint process holds the
# wal-index write lock and stalls the writer's queries (the
# two-concurrent-checkpointers failure, 2026-12-03).
exec ./target/release/feed-server
