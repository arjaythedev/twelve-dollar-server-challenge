#!/usr/bin/env bash
# Builds the app as a normal user: one binary, from the modules pinned in go.sum, built like Laravel's benchmark
# (pure Go, no debug information).
set -euo pipefail
cd "$(dirname "$0")"

CGO_ENABLED=0 go build -mod=readonly -trimpath -ldflags="-s -w" -o app .
