#!/usr/bin/env bash
set -euo pipefail

cd "$(dirname "$0")"
export ALPHAAPI_TRANSPORT="${ALPHAAPI_TRANSPORT:-uring-registered}"
exec .venv/bin/python server.py
