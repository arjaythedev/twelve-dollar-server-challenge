#!/usr/bin/env bash
# Runs the server in the foreground. Reads SQLITE_PATH, JWT_SECRET, HOST and PORT (see SPEC.md).
set -euo pipefail
cd "$(dirname "$0")"

# Laravel Go's names for the listening address
export SERVER_HOST="$HOST" SERVER_PORT="$PORT"
# Served directly, the server holds one keep-alive connection per user (up to ~15,000, SPEC.md). Laravel Go caps
# them at 8,192 by default, and makes the next ones wait to be accepted: no cap, the open files limit is the real one.
export SERVER_MAX_CONNECTIONS=0
# The production settings of Laravel's benchmark: its pool of 40 connections, Go's runtime left at its defaults
export APP_ENV=production APP_DEBUG=false LOG_CHANNEL=stderr LOG_LEVEL=warning DB_MAX_CONNECTIONS=40

exec ./app
