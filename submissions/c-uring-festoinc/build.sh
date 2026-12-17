#!/bin/bash
set -euo pipefail
cd "$(dirname "$0")"
mkdir -p build
cd build
src=sqlite-amalgamation-3540100
if ! test -f "$src/sqlite3.c"; then
  curl -fsSL --retry 3 "https://www.sqlite.org/2026/$src.zip" -o sqlite.zip
  echo '0a9c8e34352dad46006aa82836d5383bff9dc6bc9ce5a60553c05aa30e6ad1f9  sqlite.zip' | sha256sum -c -
  unzip -oq sqlite.zip
fi
gcc -O3 -march=native -I"$src" -DSQLITE_THREADSAFE=0 -DSQLITE_OMIT_LOAD_EXTENSION -DSQLITE_DEFAULT_MEMSTATUS=0 -DSQLITE_OMIT_SHARED_CACHE ../storage.c -c -o storage.o
g++ -std=c++20 -O3 -march=native -Wall -I"$src" ../app.cpp storage.o -luring -lcrypto -ljansson -o server
