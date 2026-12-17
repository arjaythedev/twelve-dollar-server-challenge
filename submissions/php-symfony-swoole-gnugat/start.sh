#!/usr/bin/env bash
# Runs the server in the foreground. Reads SQLITE_PATH, JWT_SECRET, HOST and PORT (see SPEC.md).
set -euo pipefail
cd "$(dirname "$0")"

# For /health's uptime_s: the server's start time, shared by every request.
export APP_STARTED_AT="$(date +%s)"
# The app's php.ini settings, after the default scan folder (the leading ":" keeps it); they read APP_DIR
export APP_DIR="$PWD" PHP_INI_SCAN_DIR=":$PWD/php.d"
# runtime/swoole's server address (its other settings are in composer.json's extra.runtime)
export SWOOLE_HOST="$HOST" SWOOLE_PORT="$PORT"
# Tells Symfony it serves web requests from a long-lived worker, as symfony/runtime's FrankenPHP runner does:
# without it, Symfony reads the CLI SAPI as console mode (kernel.runtime_mode.web = false)
export APP_RUNTIME_MODE='web=1&worker=1'

# symfony/runtime runs the app with App\Runtime\SwooleRuntime (composer.json's extra.runtime.class), which starts
# Swoole's HTTP server and hands each request to the Symfony kernel
exec php public/index.php
