#!/usr/bin/env bash
# Runs once as root on a clean Ubuntu 24.04: a C compiler (vytoc compiles to C) and git, which
# build.sh uses to fetch the Vyto compiler at a pinned commit.
set -euo pipefail
export DEBIAN_FRONTEND=noninteractive
apt-get update
apt-get install -y --no-install-recommends build-essential git ca-certificates
gcc --version | head -1
