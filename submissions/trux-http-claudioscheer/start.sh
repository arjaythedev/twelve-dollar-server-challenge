#!/usr/bin/env bash
set -euo pipefail
export TRUX_HTTP_MEM_FLOOR_MB="${TRUX_HTTP_MEM_FLOOR_MB:-150}"
exec "$(dirname "$0")/bin/server"
