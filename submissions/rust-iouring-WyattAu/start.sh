#!/usr/bin/env bash
# Runs the server plus the WAL checkpoint sidecar in the foreground.
# Configured only by SPEC env vars (see README.md).
set -euo pipefail
cd "$(dirname "$0")"

export SQLITE_PATH="${SQLITE_PATH:?SQLITE_PATH must be set}"
export JWT_SECRET="${JWT_SECRET:?JWT_SECRET must be set}"
export HOST="${HOST:-0.0.0.0}"
export PORT="${PORT:-8080}"

# The WAL checkpoint sidecar (rule: checkpoints are legal; the fold
# must not run inside this process — see ckpt_sidecar.py's doc).
setsid python3 "$(dirname "$0")/ckpt_sidecar.py" &

exec ./target/release/feed-server
