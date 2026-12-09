#!/usr/bin/env bash
# Runs the server in the foreground. Reads SQLITE_PATH, JWT_SECRET, HOST and PORT (see SPEC.md).
set -euo pipefail
cd "$(dirname "$0")"

# For /health's uptime_s: the server's start time, shared by every request.
export APP_STARTED_AT="$(date +%s)"
# The configuration cache bakes in the environment (SQLITE_PATH, JWT_SECRET), only known now
frankenphp-php artisan config:cache

# Octane starts FrankenPHP (worker mode) with its own Caddyfile and stays in front of it. 4 workers, the count
# Laravel's benchmark settled on for 1 vCPU (config/octane.php there). Octane derives the admin API's port from the
# server's (2019 + PORT - 8000), negative below port 8000: Caddy's default instead.
exec frankenphp-php artisan octane:start --server=frankenphp --host="$HOST" --port="$PORT" --admin-port=2019 --workers=4 --max-requests=500
