#!/usr/bin/env bash
set -euo pipefail

cd "$(dirname "$0")"
python3.12 -m venv .venv
.venv/bin/python -m pip install --disable-pip-version-check -r requirements.txt

mkdir -p .build
alphaapi_archive=.build/alphaapi-0.3.0b0.tar.gz
if [[ ! -f "$alphaapi_archive" ]]; then
    curl -fsSL --retry 3 https://files.pythonhosted.org/packages/d8/d1/e5cb6354b6c188d26a19bd0a19d63e33af7fbacddbb78e7c4bdc3e0762c2/alphaapi-0.3.0b0.tar.gz -o "$alphaapi_archive.tmp"
    mv "$alphaapi_archive.tmp" "$alphaapi_archive"
fi
echo "07d15bbd6913a51fd91fbd2e52ee12fa97d00be0a39a4079dfe89db77382f4a1  $alphaapi_archive" | sha256sum -c -
alphaapi_src=$(mktemp -d "$PWD/.build/alphaapi.XXXXXX")
trap 'rm -rf -- "$alphaapi_src"' EXIT
tar -xf "$alphaapi_archive" -C "$alphaapi_src" --strip-components=1
cp "$alphaapi_src/src/jwt.rs" "$alphaapi_src/src/jwt.rs.orig"
patch --batch -d "$alphaapi_src" -p1 < alphaapi-registered.patch || true
# AlphaAPI 0.3.0b0 has a stricter minimum JWT secret. Restore the file and
# apply the version-specific hunk that lets the challenge's 23-byte secret work.
mv "$alphaapi_src/src/jwt.rs.orig" "$alphaapi_src/src/jwt.rs"
patch --batch -d "$alphaapi_src" -p1 < alphaapi-jwt-030.patch

pyaio_archive=.build/pyaio-0.1.0.crate
if [[ ! -f "$pyaio_archive" ]]; then
    curl -fsSL --retry 3 https://static.crates.io/crates/pyaio/pyaio-0.1.0.crate -o "$pyaio_archive.tmp"
    mv "$pyaio_archive.tmp" "$pyaio_archive"
fi
echo "4b87dc4f355641d38d75efe36ccd55178f9a54780a438430bca1e9ccf648e048  $pyaio_archive" | sha256sum -c -
mkdir "$alphaapi_src/pyaio"
tar -xf "$pyaio_archive" -C "$alphaapi_src/pyaio" --strip-components=1
# The packaged crate can contain CRLF in this file; normalize it before applying our LF patch.
sed -i 's/\r$//' "$alphaapi_src/pyaio/src/lib.rs"
patch --batch -d "$alphaapi_src/pyaio" -p1 < pyaio-overflow.patch
patch --batch -d "$alphaapi_src" -p1 < alphaapi-serialize-fast.patch

rust_bin=/opt/alphaapi-rust/toolchains/1.98.1-x86_64-unknown-linux-gnu/bin
if [[ -x "$rust_bin/cargo" ]]; then
    export PATH="$rust_bin:$PATH"
fi
export PYO3_PYTHON="$PWD/.venv/bin/python"
export CARGO_PROFILE_RELEASE_LTO=fat
export CARGO_PROFILE_RELEASE_PANIC=abort
export RUSTFLAGS="${RUSTFLAGS:-} -C target-cpu=native"
alphaapi_target="$PWD/.build/alphaapi-target"
cargo build --locked --release --lib --manifest-path "$alphaapi_src/Cargo.toml" --target-dir "$alphaapi_target"
alphaapi_package=$(.venv/bin/python -c 'import sysconfig; print(sysconfig.get_path("platlib"))')/alphaapi
install -m 755 "$alphaapi_target/release/lib_core.so" "$alphaapi_package/_core.abi3.so"
install -m 644 "$alphaapi_src/python/alphaapi/"{auth.py,_core.pyi} "$alphaapi_package/"

sqlite=sqlite-amalgamation-3540100
if [[ ! -f ".build/$sqlite/sqlite3.c" ]]; then
    curl -fsSL --retry 3 "https://sqlite.org/2026/$sqlite.zip" -o ".build/$sqlite.zip"
    echo "0a9c8e34352dad46006aa82836d5383bff9dc6bc9ce5a60553c05aa30e6ad1f9  .build/$sqlite.zip" | sha256sum -c -
    unzip -qo ".build/$sqlite.zip" -d .build
fi
suffix=$(.venv/bin/python -c 'import sysconfig; print(sysconfig.get_config_var("EXT_SUFFIX"))')
headers=$(.venv/bin/python -c 'import sysconfig; print(sysconfig.get_path("include"))')
cc -O3 -march=native -flto -DNDEBUG -fPIC -shared -fvisibility=hidden \
    -DSQLITE_THREADSAFE=0 -DSQLITE_DEFAULT_MEMSTATUS=0 -DSQLITE_OMIT_LOAD_EXTENSION \
    -I "$headers" -I ".build/$sqlite" btree.c -o "_btree$suffix"
