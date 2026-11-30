#!/usr/bin/env bash
# Builds as a normal user: compiles SQLite 3.46.1 from the official source (pinned URL + SHA-256) into
# lib/libsqlite3.so, then compiles the server. Java's foreign-function API is a preview feature in Java 21.
set -euo pipefail
cd "$(dirname "$0")"
# Use the JDK 21 that install.sh installs, not whatever java is first on PATH (a newer default JDK rejects --release 21 --enable-preview).
JAVA_HOME="${JAVA_HOME_21:-/usr/lib/jvm/java-21-openjdk-amd64}"
[ -x "$JAVA_HOME/bin/javac" ] || JAVA_HOME="$(dirname "$(dirname "$(readlink -f "$(command -v javac)")")")"
VER=3460100
SHA=77823cb110929c2bcb0f5d48e4833b5c59a8a6e40cdea3936b99e199dbbe5784
mkdir -p lib classes build
if [ ! -f lib/libsqlite3.so ] || [ csrc/btread.c -nt lib/libsqlite3.so ]; then
  curl -fsSL --retry 3 -o build/sqlite.zip "https://www.sqlite.org/2024/sqlite-amalgamation-$VER.zip"
  echo "$SHA  build/sqlite.zip" | sha256sum -c - >/dev/null
  unzip -q -o build/sqlite.zip -d build
  gcc -O2 -fPIC -shared -o lib/libsqlite3.so csrc/btread.c -I"build/sqlite-amalgamation-$VER" \
    -DSQLITE_THREADSAFE=2 -DSQLITE_DEFAULT_MEMSTATUS=0 -DSQLITE_OMIT_SHARED_CACHE -DSQLITE_DQS=0 \
    -DSQLITE_OMIT_DEPRECATED -DSQLITE_DEFAULT_WAL_SYNCHRONOUS=1 -DSQLITE_MAX_EXPR_DEPTH=0 \
    -DSQLITE_LIKE_DOESNT_MATCH_BLOBS -DSQLITE_USE_ALLOCA -lm -lpthread -ldl
fi
"$JAVA_HOME/bin/javac" --enable-preview --release 21 -d classes NioServer.java Sqlite.java Net.java 2>&1 | grep -v "^Note:" || true
test -f classes/NioServer.class
