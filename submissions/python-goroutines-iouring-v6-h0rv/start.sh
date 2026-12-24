#!/usr/bin/env bash
set -euo pipefail

here=$(cd "$(dirname "$0")" && pwd)
# Python and the C library ask for large pages for their own memory. This changes no setting of the machine.
export MIMALLOC_ALLOW_LARGE_OS_PAGES=1 GLIBC_TUNABLES=glibc.malloc.hugetlb=1
exec "$here/.venv/bin/python" -X gil=0 "$here/server.py"
