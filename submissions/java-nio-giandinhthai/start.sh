#!/usr/bin/env bash
# Runs the server in the foreground. Raises the soft open-file limit to the hard limit first (a 65,535 soft limit
# would cap us at ~65k connections), then runs one event loop on a fixed heap (no heap-growth full GCs).
set -euo pipefail
cd "$(dirname "$0")"
ulimit -n "$(ulimit -Hn)" 2>/dev/null || true
JAVA_HOME="${JAVA_HOME_21:-/usr/lib/jvm/java-21-openjdk-amd64}"
[ -x "$JAVA_HOME/bin/java" ] || JAVA_HOME="$(dirname "$(dirname "$(readlink -f "$(command -v java)")")")"
exec "$JAVA_HOME/bin/java" --enable-preview --enable-native-access=ALL-UNNAMED -Dsqlite.lib=lib/libsqlite3.so \
  -XX:+UseSerialGC -XX:ActiveProcessorCount=1 -Xms160m -Xmx160m -Xmn40m -XX:+AlwaysPreTouch \
  -cp classes NioServer
