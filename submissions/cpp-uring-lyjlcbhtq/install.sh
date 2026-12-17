#!/usr/bin/env bash
set -euo pipefail
export DEBIAN_FRONTEND=noninteractive
apt-get update
apt-get install -y --no-install-recommends build-essential g++-13 python3 ca-certificates \
    libssl-dev liburing-dev=2.5-1build1
