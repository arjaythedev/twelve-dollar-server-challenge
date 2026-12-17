#!/usr/bin/env bash
set -euo pipefail

here=$(cd "$(dirname "$0")" && pwd)
exec "$here/.venv/bin/python" -X gil=0 "$here/server.py"
