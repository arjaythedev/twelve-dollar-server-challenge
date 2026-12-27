#!/bin/bash
set -euo pipefail
# Preserve the launch directory so relative SQLITE_PATH values work too.
exec "$(dirname "$0")/target/release/queue-feed"
