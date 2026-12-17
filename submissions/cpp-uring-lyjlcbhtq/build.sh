#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")"
mkdir -p build
python3 deps.py build
common=(-O3 -DNDEBUG -march=native -fno-plt -Ibuild -pthread)
gcc-13 -std=gnu11 "${common[@]}" -c sqlite_unit.c -o build/sqlite.o
gcc-13 -std=gnu11 "${common[@]}" -c build/yyjson.c -o build/yyjson.o
g++-13 -std=c++20 "${common[@]}" -Wall -Wextra main.cpp app.cpp uring.cpp \
    build/sqlite.o build/yyjson.o -luring -lcrypto -lm -ldl -o build/winnow
