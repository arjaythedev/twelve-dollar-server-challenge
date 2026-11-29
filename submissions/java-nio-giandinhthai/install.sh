#!/usr/bin/env bash
# Run once as root on a clean Ubuntu 24.04. The JDK runs the server; gcc compiles SQLite from source.
set -euo pipefail
apt-get update
apt-get install -y --no-install-recommends openjdk-21-jdk-headless build-essential ca-certificates curl unzip
