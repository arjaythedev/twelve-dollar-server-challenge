#!/usr/bin/env bash
# Runs the WAL checkpoint sidecar, then the server in the foreground.
# Configured only by SPEC env vars (see README.md).
set -euo pipefail
cd "$(dirname "$0")"

# The WAL checkpoint sidecar: a separate process running
# PRAGMA wal_checkpoint(TRUNCATE) when the WAL file exceeds 1MB
# (busy_timeout 0 — it never waits on the server, and a checkpoint
# that cannot get locks is skipped). The fold runs OUTSIDE this
# process: a fold inside it raced the raw-B-tree read transactions
# and corrupted pages (torn reads through the mmap'd page cache —
# the 2026-12-03 corruption). TRUNCATE resets the WAL file to zero,
# keeping reads fast (a small wal-index) without rule-6 implications
# (synchronous=NORMAL still governs commit durability). The server's
# own reader-free window at the pass boundary is the fallback when
# the sidecar dies.
setsid python3 ckpt_sidecar.py &

exec ./target/release/feed-server
