#!/bin/bash
set -euo pipefail
apt-get update
# Ubuntu 24.04 upstream versions, accepting distribution security revisions.
apt-get install -y --no-install-recommends build-essential curl ca-certificates unzip \
    'liburing-dev=2.5-*' 'libjansson-dev=2.14-*' 'libssl-dev=3.0.13-*'
