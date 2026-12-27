#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")"

# Pinned library revisions. Change them here only.
TONIO_REV=795f037cd56bff034d012e3a3a2c9b87a6028e31
GOROUTINES_REV=ef5b43c93457953c1ba5ffd19ad914958455f2ee
TONIO_GIT=${TONIO_GIT:-https://github.com/h0rv/tonio.git}
GOROUTINES_GIT=${GOROUTINES_GIT:-https://github.com/h0rv/python-goroutines.git}

SQLITE=sqlite-amalgamation-3550000
SQLITE_SHA256=c3408626159420e3096ff78825648787eb92e3e1250ecbae1ea096cfeb1fd782

export PATH="/opt/python-goroutines-iouring-v3-h0rv/bin:$PATH"
export UV_PYTHON_INSTALL_DIR="$PWD/.python"
uv venv --clear --managed-python --python 3.15.3t .venv
export UV_PYTHON="$PWD/.venv/bin/python"
export UV_BUILD_CONSTRAINT="$PWD/.venv/build-constraints.txt"
printf '%s\n' 'maturin==1.16.0' 'uv_build==0.13.0' > "$UV_BUILD_CONSTRAINT"

# TonIO compiles from source with its Cargo.lock, which also pins the httparse crate used by tonio.http.
# One job keeps the build inside the memory of a small box.
export CARGO_BUILD_JOBS=1
uv pip install --config-setting maturin.build-args=--locked "tonio @ git+$TONIO_GIT@$TONIO_REV"
uv pip install --no-deps "goroutines @ git+$GOROUTINES_GIT@$GOROUTINES_REV"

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
flags=(-O3 -flto -DNDEBUG -fPIC -shared -fvisibility=hidden
    -DSQLITE_THREADSAFE=2 -DSQLITE_OMIT_SHARED_CACHE -DSQLITE_OMIT_LOAD_EXTENSION
    -DSQLITE_OMIT_DEPRECATED -DSQLITE_DEFAULT_MEMSTATUS=0 -DSQLITE_USE_ALLOCA
    -I "$include" -I ".build/$SQLITE" -I . btreedb.c -o "btreedb$suffix")

# The module is compiled twice. The first build records which paths run while pgo_train.py reads and writes a
# small database it makes itself. The second build uses that record. The build fails if the record is missing.
rm -rf .build/prof .build/train.db*
mkdir -p .build/prof
cc "${flags[@]}" -fprofile-generate="$PWD/.build/prof" -fprofile-update=atomic
"$UV_PYTHON" -X gil=0 pgo_train.py .build/train.db
[[ -n $(find .build/prof -name '*.gcda' -print -quit) ]]
cc "${flags[@]}" -fprofile-use="$PWD/.build/prof" -fprofile-correction
rm -rf .build/prof .build/train.db*

"$UV_PYTHON" -X gil=0 -c 'import btreedb, goroutines, sys, tonio.colored.net.native, tonio.colored.net.uring; assert not sys._is_gil_enabled(); print(sys.version, btreedb.sqlite_version)'
