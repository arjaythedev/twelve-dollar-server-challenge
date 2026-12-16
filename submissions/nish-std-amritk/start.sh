#!/usr/bin/env bash
# Runs the server in the foreground. Configured by SQLITE_PATH, JWT_SECRET,
# HOST and PORT; README.md lists the optional tuning variables.
set -euo pipefail
DIR="$(cd "$(dirname "$0")" && pwd)"
# One descriptor per keep-alive connection, as many as the service allows.
ulimit -n "$(ulimit -Hn)"
# glibc's malloc asks for transparent huge pages (madvise) for its heap,
# where SQLite's page cache lives: about 40% fewer data-TLB misses a
# request on the replica. An allocator setting of this process only;
# a GLIBC_TUNABLES already set wins.
export GLIBC_TUNABLES="${GLIBC_TUNABLES:-glibc.malloc.hugetlb=1}"
exec "$DIR/bin/feed"
