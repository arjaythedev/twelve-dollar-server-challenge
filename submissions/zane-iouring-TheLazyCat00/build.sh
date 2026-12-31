#!/usr/bin/env bash
# Builds the server as a normal user: fetches SQLite and Zane's standard
# library, both pinned, and compiles all of it into bin/feed.
#   build.sh --check   type-checks the Zane code only
#   build.sh --quick   builds without optimization, in half the time
set -euo pipefail
cd "$(dirname "$0")"
ZANEC=${ZANEC:-/opt/zane-v0.81/bin/zanec}
STD=28d2433089752c47e456c27554802dfed8024bbf # v0.33
SQLITE=sqlite-amalgamation-3540100
SQLITE_SHA=0a9c8e34352dad46006aa82836d5383bff9dc6bc9ce5a60553c05aa30e6ad1f9

if [ ! -f src/sqlite/vendor/sqlite3.c ]; then
	TMP=$(mktemp -d)
	curl -fsSL --retry 3 -o "$TMP/sqlite.zip" "https://www.sqlite.org/2026/$SQLITE.zip"
	echo "$SQLITE_SHA  $TMP/sqlite.zip" | sha256sum -c -
	unzip -q "$TMP/sqlite.zip" -d "$TMP"
	mkdir -p src/sqlite/vendor
	mv "$TMP/$SQLITE/sqlite3.h" "$TMP/$SQLITE/sqlite3.c" src/sqlite/vendor/
	rm -rf "$TMP"
fi
if [ ! -d std/$STD ]; then
	mkdir -p std/new
	curl -fsSL --retry 3 "https://github.com/zane-lang/std/archive/$STD.tar.gz" | tar -xz -C std/new --strip-components=1
	mv std/new std/$STD
fi

PACKAGES=(--package "feed=$PWD/src/feed" --package "net=$PWD/src/net" --package "sqlite=$PWD/src/sqlite")
for name in core env hash json math; do PACKAGES+=(--package "$name=$PWD/std/$STD/lib/$name"); done
mkdir -p bin
case "${1:-}" in
--check) "$ZANEC" --check --root "${PACKAGES[@]}" ;;
--quick) "$ZANEC" --build bin/feed --root "${PACKAGES[@]}" ;;
*) "$ZANEC" --build bin/feed --optimize --root "${PACKAGES[@]}" ;;
esac
