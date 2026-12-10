#!/usr/bin/env bash
# Builds the app as a normal user: the release binary, from the dependencies pinned in Cargo.lock.
set -euo pipefail
cd "$(dirname "$0")"

cargo build --release --locked
