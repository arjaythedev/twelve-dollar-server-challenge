#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")"
export PATH="/opt/python-goroutines-h0rv/bin:$PATH"
export UV_PYTHON_INSTALL_DIR="$PWD/.python"
uv venv --clear --managed-python --python 3.15.3t .venv
export UV_PYTHON="$PWD/.venv/bin/python"
export UV_BUILD_CONSTRAINT="$PWD/.venv/build-constraints.txt"
printf '%s\n' 'maturin==1.16.0' 'uv_build==0.13.0' > "$UV_BUILD_CONSTRAINT"

# Build TonIO from the revision required by goroutines. Use its Cargo.lock.
export CARGO_BUILD_JOBS=1
uv pip install --config-setting maturin.build-args=--locked \
    'tonio @ git+https://github.com/h0rv/tonio.git@d294ca02cce88e06cf8332ca53676518a486d4e7'
uv pip install --no-deps \
    'goroutines @ git+https://github.com/h0rv/python-goroutines.git@26e5e54fe73eb2cbef7d75be60b47b8b7fd7e4d8'
"$UV_PYTHON" -X gil=0 -c 'import goroutines, sqlite3, sys, tonio.colored.net.native; assert not sys._is_gil_enabled(); print(sys.version, sqlite3.sqlite_version)'
