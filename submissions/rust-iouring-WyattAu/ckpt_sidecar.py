#!/usr/bin/env python3
"""WAL checkpoint sidecar: TRUNCATE-checkpoints the server's WAL every 2s.

Started alongside the server by start.sh. busy_timeout 0 (connect
timeout=0): never waits on the server — if the server holds locks the
checkpoint is SKIPPED and retried next tick. TRUNCATE resets the WAL
file to zero on success, so the file size is a true signal (a PASSIVE
fold never shrinks the file — the in-process checkpoint experiments
starved the writer with back-to-back folds, 7% like failures).

Runs as a separate process: sqlite's checkpoint fold copies WAL frames
into the database file, and a fold that races THIS server's raw-B-tree
read transactions corrupted pages (torn reads through the mmap'd page
cache) — the fold is safe from outside the process.
"""
import os, sqlite3, time

db = os.environ.get("SQLITE_PATH")
if not db:
    raise SystemExit("ckpt_sidecar: SQLITE_PATH must be set (start.sh exports it)")

c = sqlite3.connect(f"file:{db}", timeout=0, uri=True)
while True:
    try:
        c.execute("PRAGMA wal_checkpoint(TRUNCATE)")
    except Exception:
        pass
    time.sleep(2)
