#!/usr/bin/env bash
set -euo pipefail
export TRUX_HTTP_MEM_FLOOR_MB="${TRUX_HTTP_MEM_FLOOR_MB:-150}"
export TRUX_STARTED_AT_MS="${TRUX_STARTED_AT_MS:-$(date +%s%3N)}"
exec "$(dirname "$0")/bin/server"
