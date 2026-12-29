#!/usr/bin/env bash
set -euo pipefail
export DEBIAN_FRONTEND=noninteractive
apt-get update
apt-get install -y --no-install-recommends build-essential liburing-dev ca-certificates curl unzip
gcc --version | head -1
g++ --version | head -1
dpkg -s liburing-dev | grep '^Version'
