#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")"

SQLITE=sqlite-amalgamation-3550000
SQLITE_SHA256=c3408626159420e3096ff78825648787eb92e3e1250ecbae1ea096cfeb1fd782

export PATH="/opt/python-uvloop-btree-h0rv/bin:$PATH"
export UV_PYTHON_INSTALL_DIR="$PWD/.python"
uv venv --clear --managed-python --python 3.15.3t .venv
export UV_PYTHON="$PWD/.venv/bin/python"

# A pinned PyPI wheel, checked against the hashes in requirements.txt (x86_64 and aarch64 builds for 3.15t).
uv pip install --require-hashes --only-binary :all: -r requirements.txt

# btreedb is SQLite 3.55.0 plus a small read plan, compiled into one extension module. The checks fail the
# build if the source uses SQLite internals beyond the sqlite3Btree functions or assigns to a SQLite structure.
bash check_strict_api.sh btreedb.c default
mkdir -p .build
if [[ ! -f .build/$SQLITE/sqlite3.c ]]; then
    curl -fsSL --retry 3 "https://www.sqlite.org/2026/$SQLITE.zip" -o ".build/$SQLITE.zip"
    sha256sum -c <<< "$SQLITE_SHA256  .build/$SQLITE.zip"
    "$UV_PYTHON" -m zipfile -e ".build/$SQLITE.zip" .build
fi
grep -q '#define SQLITE_VERSION  *"3.55.0"' ".build/$SQLITE/sqlite3.h"
include=$("$UV_PYTHON" -c 'import sysconfig; print(sysconfig.get_path("include"))')
suffix=$("$UV_PYTHON" -c 'import sysconfig; print(sysconfig.get_config_var("EXT_SUFFIX"))')
cc -O3 -flto -DNDEBUG -fPIC -shared -fvisibility=hidden \
    -DSQLITE_THREADSAFE=2 -DSQLITE_OMIT_SHARED_CACHE -DSQLITE_OMIT_LOAD_EXTENSION \
    -DSQLITE_OMIT_DEPRECATED -DSQLITE_DEFAULT_MEMSTATUS=0 -DSQLITE_USE_ALLOCA \
    -I "$include" -I ".build/$SQLITE" -I . btreedb.c -o "btreedb$suffix"

"$UV_PYTHON" -X gil=0 -c 'import btreedb, uvloop, sys; assert not sys._is_gil_enabled(); print(sys.version, btreedb.sqlite_version)'
