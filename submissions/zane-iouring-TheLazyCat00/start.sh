#!/usr/bin/env bash
# Runs the server in the foreground. SQLITE_PATH, JWT_SECRET, HOST and PORT
# configure it.
exec "$(dirname "$0")/bin/feed"
