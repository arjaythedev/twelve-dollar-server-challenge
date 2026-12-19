#!/usr/bin/env bash
# Runs the server in the foreground, configured by SQLITE_PATH, JWT_SECRET, HOST and PORT
# (plus the RATTLE_*_OVERRIDE test-only knobs, which are never set on the box).
exec "$(dirname "$0")/bin/server"
