#!/bin/bash
# Keep libsqlite3-sys' feature macros and link flags. Compile our translation
# unit, which includes the verified SQLite file and application adapters.
set -euo pipefail
root=$(cd "$(dirname "$0")" && pwd)
src= obj= next= compile=0
args=()
for arg in "$@"; do
    if [[ $next == out ]]; then obj=$arg; next=; fi
    case "$arg" in
        -c) compile=1 ;;
        -o) next=out ;;
        */sqlite3.c|sqlite3.c) src=$arg; arg="$root/storage.c" ;;
        -w) continue ;;
    esac
    args+=("$arg")
done
if [[ $compile != 1 || -z $src ]]; then exec gcc "$@"; fi
[[ $obj == *.o && -f $src ]]
work=$(mktemp -d "$root/target/train.XXXXXXXX")
trap 'rm -rf -- "$work"' EXIT
# Generate a fresh profile on this build host using only a scratch database.
gcc "${args[@]}" -fprofile-generate="$work"
gcc -O2 -I"$root/vendor" -c "$root/train_sqlite.c" -o "$work/workload.o"
gcc "$work/workload.o" "$obj" -lgcov -lm -ldl -pthread -o "$work/train"
"$work/train" "$work/training.db" 2>"$work/metrics" || { cat "$work/metrics" >&2; exit 1; }
grep '^PGO reads=' "$work/metrics" > "$root/target/storage-training.txt"
gcc "${args[@]}" -fprofile-use="$work" -Werror=missing-profile -Werror=coverage-mismatch
nm "$obj" > "$work/symbols"
if grep -q __gcov "$work/symbols"; then echo "Instrumentation left in SQLite" >&2; exit 1; fi
sha256sum "$(realpath "$obj")" > "$root/target/sqlite-object.sum"
