#!/usr/bin/env python3
"""Checkpoint sidecar: TRUNCATE-checkpoints the server's WAL, gated on
the WAL file size (checkpoint only when it exceeds 1MB — the TRUNCATE
resets the file, so the stat gate closes properly, unlike a PASSIVE
fold which never shrinks the file). busy_timeout 0: never waits on the
server. Checks every 200ms so the gate is checked promptly under
write load; the fsync cost lands only when the gate actually opens.

Reads SQLITE_PATH from the environment (start.sh exports it).
"""
import os, sqlite3, time

db = os.environ.get("SQLITE_PATH")
if not db:
    raise SystemExit("ckpt_sidecar: SQLITE_PATH must be set (start.sh exports it)")
wal = db + "-wal"
c = sqlite3.connect(f"file:{db}", timeout=0, uri=True)
while True:
    try:
        size = os.stat(wal).st_size if os.path.exists(wal) else 0
        if size > 1024 * 1024:
            c.execute("PRAGMA wal_checkpoint(TRUNCATE)")
    except Exception:
        pass
    time.sleep(0.2)
