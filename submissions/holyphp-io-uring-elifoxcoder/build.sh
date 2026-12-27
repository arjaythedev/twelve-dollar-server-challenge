#!/usr/bin/env bash
# Runs as a normal user (deploy); writes ONLY inside this submission folder.
# 1. Verifies stock unmodified SQLite 3.54.1 amalgamation against sqlite.org SHA-256.
# 2. Runs Rule-10 compliant on-box PGO training on a freshly generated synthetic
#    scratch database (deleting seeding .gcda files before driving the exact
#    load.js request mix) to produce PGO+LTO runtime archives under ./build/.
# 3. Compiles src/main.hphp at -O3 via the self-hosted HolyPHP v2 compiler
#    installed by install.sh into ./bin/server.
set -euo pipefail
cd "$(dirname "$0")"

HPHP_PREFIX="${HPHP_PREFIX:-/opt/holyphp}"
HPHP="${HPHP_BIN:-$HPHP_PREFIX/bin/hphp}"
[ -x "$HPHP" ] || HPHP="$(command -v hphp)"
HPHP_SRC="$HPHP_PREFIX/src"
RUNTIME_SCRIPT="$HPHP_SRC/scripts/build-runtime.sh"

SQLITE_VER="3540100"
SQLITE_ZIP="sqlite-amalgamation-${SQLITE_VER}.zip"
SQLITE_URL="https://sqlite.org/2026/${SQLITE_ZIP}"
SQLITE_ZIP_SHA256="0a9c8e34352dad46006aa82836d5383bff9dc6bc9ce5a60553c05aa30e6ad1f9"
SQLITE_C_SHA256="0c657666d819f261cc4007526ad57e1669de9949df7a8ea847aa284a2bf0ee52"

mkdir -p bin build
cleanup_build() {
  rm -rf "$PWD/build"
}
trap cleanup_build EXIT

# Verify stock unmodified SQLite 3.54.1 amalgamation (download + SHA-256 check
# when online, and always verify exact SHA-256 of the source compiled).
if [ -f "$HPHP_SRC/third_party/sqlite/sqlite3.c" ]; then
  echo "$SQLITE_C_SHA256  $HPHP_SRC/third_party/sqlite/sqlite3.c" | sha256sum -c -
  if command -v curl >/dev/null 2>&1 && command -v unzip >/dev/null 2>&1; then
    if curl -fsSL --retry 2 --connect-timeout 10 --max-time 60 -o "build/$SQLITE_ZIP" "$SQLITE_URL" 2>/dev/null; then
      echo "$SQLITE_ZIP_SHA256  build/$SQLITE_ZIP" | sha256sum -c -
      unzip -q -o "build/$SQLITE_ZIP" -d build/sqlite-upstream
      cmp -s "build/sqlite-upstream/sqlite-amalgamation-${SQLITE_VER}/sqlite3.c" \
             "$HPHP_SRC/third_party/sqlite/sqlite3.c"
      echo "sqlite: verified byte-for-byte match with upstream sqlite.org 3.54.1"
    fi
  fi
fi

OPT_FLAG="${HPHP_OPT_LEVEL:--O3}"
LD_EXTRA="${HPHP_LD_EXTRA:-}"
if [ -z "$LD_EXTRA" ] && [ -f "$HPHP_SRC/scripts/hot.lds" ]; then
  LD_EXTRA="-T $HPHP_SRC/scripts/hot.lds"
fi
PGO_MODE="${HPHP_PGO:-auto}"
CAN_PGO=0
if [ -f "$RUNTIME_SCRIPT" ] && grep -q "HPHP_PGO_GEN" "$RUNTIME_SCRIPT" && command -v python3 >/dev/null 2>&1; then
  CAN_PGO=1
fi

run_pgo_train() {
  local pgo_dir="$1"
  local rt_gen="$2"
  local rt_use="$3"
  local scratch
  scratch="$(mktemp -d)"
  trap 'rm -rf "$scratch"' RETURN

  local train_db="$scratch/train.db"
  local train_port
  train_port="$(python3 -c 'import socket; s=socket.socket(); s.bind(("127.0.0.1",0)); print(s.getsockname()[1]); s.close()')"
  local train_secs="${HPHP_PGO_SECS:-8}"

  echo "== PGO step 1/3: building instrumented runtime & training binary"
  rm -rf "$pgo_dir" "$rt_gen" "$rt_use"
  mkdir -p "$pgo_dir" "$rt_gen" "$rt_use"
  (
    cd "$HPHP_SRC"
    HPHP_RUNTIME_LIB_DIR="$rt_gen" \
    HPHP_PGO_GEN="$pgo_dir" \
    HPHP_SQLITE_OMIT_JSON=1 \
    bash scripts/build-runtime.sh
  )
  HPHP_RT_DIR="$rt_gen" "$HPHP" build "$OPT_FLAG" src/main.hphp -o build/server_pgo --no-cache

  echo "== PGO step 2/3: seeding synthetic scratch DB & training (${train_secs}s)"
  python3 - "$train_db" <<'PY'
import sqlite3, sys
db_path = sys.argv[1]
con = sqlite3.connect(db_path)
con.executescript("""
PRAGMA journal_mode=WAL;
PRAGMA synchronous=OFF;
CREATE TABLE users (
  id INTEGER PRIMARY KEY,
  username TEXT NOT NULL UNIQUE,
  created_at TEXT NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ', 'now'))
);
CREATE TABLE posts (
  id INTEGER PRIMARY KEY,
  user_id INTEGER NOT NULL REFERENCES users(id),
  body TEXT NOT NULL CHECK (length(body) BETWEEN 1 AND 500),
  created_at TEXT NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ', 'now'))
);
CREATE TABLE likes (
  user_id INTEGER NOT NULL REFERENCES users(id),
  post_id INTEGER NOT NULL REFERENCES posts(id),
  created_at TEXT NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ', 'now')),
  PRIMARY KEY (user_id, post_id)
);
CREATE INDEX posts_created_at_id_idx ON posts (created_at DESC, id DESC);
CREATE INDEX posts_user_id_idx ON posts (user_id);
CREATE INDEX likes_post_id_idx ON likes (post_id);
""")
users = [(i, f"pgo_user_{i}", "2025-12-01T00:00:00.000Z") for i in range(1, 2001)]
con.executemany("INSERT INTO users(id, username, created_at) VALUES (?, ?, ?)", users)
posts = [
    (i, ((i * 37) % 2000) + 1, f"Synthetic PGO training post #{i} with normal ASCII payload",
     f"2025-12-{(i // 1000) % 28 + 1:02d}T{(i // 3600) % 24:02d}:{(i // 60) % 60:02d}:{i % 60:02d}.{(i * 7) % 1000:03d}Z")
    for i in range(1, 20001)
]
con.executemany("INSERT INTO posts(id, user_id, body, created_at) VALUES (?, ?, ?, ?)", posts)
likes = []
for p in range(1, 20001):
    for k in range(4):
        u = ((p * 13 + k * 97) % 2000) + 1
        likes.append((u, p, "2025-12-31T23:59:00.000Z"))
con.executemany("INSERT OR IGNORE INTO likes(user_id, post_id, created_at) VALUES (?, ?, ?)", likes)
con.commit()
con.execute("PRAGMA wal_checkpoint(TRUNCATE)")
con.close()
PY

  # Rule 10: remove any seeding .gcda files before running the server workload
  find "$pgo_dir" -name '*.gcda' -delete

  SQLITE_PATH="$train_db" \
  JWT_SECRET="pgo-train-secret" \
  HOST="127.0.0.1" \
  PORT="$train_port" \
  HPHP_DIRECT="${HPHP_DIRECT:-1}" \
  HPHP_RINGS="${HPHP_RINGS:-2}" \
  HPHP_LISTENERS="${HPHP_LISTENERS:-2}" \
  HPHP_RECV_ZEROCOPY=1 \
  HPHP_PBUF_N=2048 \
  HPHP_RESP_ARENA=1 \
  HPHP_DEFER_ALL=1 \
  HPHP_SLO_SALVAGE=0 \
  HPHP_SELF_HEAL_QA=0 \
  HPHP_IDLE_SWEEP=0 \
  HPHP_ANSWER_BUDGET=192 \
  HPHP_BATCH_N=128 \
  HPHP_CUSTOM_PCACHE2=1 \
  HPHP_BG_CHECKPOINT=1 \
  HPHP_CKPT_HOLD_FRAMES=2097152 \
  HPHP_CKPT_FORCE_FRAMES=0 \
  HPHP_SQLITE_VFS="${HPHP_SQLITE_VFS-unix-excl}" \
  HPHP_SQLITE_WAL_COALESCE=1 \
  HPHP_SQLITE_PCACHE_SLOTS=4096 \
  HPHP_DBDROP_MS=0 \
  HPHP_SQLITE_WARM=1 \
  HPHP_WRITE_GROUP_MS=12 \
  HPHP_WRITE_BATCH_CAP=192 \
  ./build/server_pgo > "$scratch/pgo_server.log" 2>&1 &
  local spid=$!

  local ok=0
  for _ in $(seq 40); do
    if curl -sf "http://127.0.0.1:${train_port}/health" >/dev/null 2>&1; then
      ok=1; break
    fi
    sleep 0.25
  done
  if [ "$ok" -ne 1 ]; then
    kill "$spid" 2>/dev/null || true
    wait "$spid" 2>/dev/null || true
    echo "warning: PGO training server failed to become healthy; falling back to non-PGO build" >&2
    cat "$scratch/pgo_server.log" >&2 || true
    return 1
  fi

  # Drive exact bench/load.js mix: 46% feed, 45.7% post, 6.9% like, 0.9% create, 0.5% health/404
  python3 - "$train_port" "$train_secs" <<'PY'
import base64, hashlib, hmac, http.client, json, random, sys, time

port = int(sys.argv[1])
dur = float(sys.argv[2])
secret = b"pgo-train-secret"

def b64u(b: bytes) -> str:
    return base64.urlsafe_b64encode(b).rstrip(b"=").decode()

hdr = b64u(b'{"alg":"HS256","typ":"JWT"}')
now = int(time.time())
tokens = []
for u in range(1, 201):
    pay = b64u(json.dumps({"sub": str(u), "username": f"pgo_user_{u}", "iat": now, "exp": now + 3600}, separators=(",", ":")).encode())
    sig = b64u(hmac.new(secret, f"{hdr}.{pay}".encode(), hashlib.sha256).digest())
    tokens.append(f"Bearer {hdr}.{pay}.{sig}")

conn = http.client.HTTPConnection("127.0.0.1", port, timeout=5)
rng = random.Random(42)
deadline = time.monotonic() + dur
n = 0
while time.monotonic() < deadline:
    r = rng.random()
    if r < 0.460:
        conn.request("GET", "/feed")
    elif r < 0.917:
        pid = rng.randint(19981, 20000) if rng.random() < 0.8 else rng.randint(1, 20000)
        conn.request("GET", f"/posts/{pid}")
    elif r < 0.986:
        pid = rng.randint(19981, 20000)
        conn.request("POST", f"/posts/{pid}/like", headers={"Authorization": tokens[n % len(tokens)]})
    elif r < 0.995:
        body = json.dumps({"body": f"pgo training post {n}"}, separators=(",", ":"))
        conn.request("POST", "/posts", body=body, headers={"Authorization": tokens[n % len(tokens)], "Content-Type": "application/json"})
    else:
        conn.request("GET", "/health" if (n & 1) else "/posts/99999999")
    resp = conn.getresponse()
    resp.read()
    n += 1
conn.close()
print(f"pgo: trained {n} requests in {dur:.1f}s")
PY

  kill -TERM "$spid" 2>/dev/null || true
  wait "$spid" 2>/dev/null || true

  local gcda_cnt
  gcda_cnt="$(find "$pgo_dir" -name '*.gcda' | wc -l)"
  echo "pgo: collected ${gcda_cnt} .gcda profile files"
  if [ "$gcda_cnt" -eq 0 ]; then
    echo "warning: no .gcda profiles collected; falling back to non-PGO runtime" >&2
    return 1
  fi

  echo "== PGO step 3/3: rebuilding unified cross-archive LTO+PGO runtime (HPHP_LTO_BUNDLE=1)"
  (
    cd "$HPHP_SRC"
    HPHP_RUNTIME_LIB_DIR="$rt_use" \
    HPHP_PGO_USE="$pgo_dir" \
    HPHP_LTO_BUNDLE="${HPHP_LTO_BUNDLE:-1}" \
    HPHP_SQLITE_OMIT_JSON=1 \
    bash scripts/build-runtime.sh
  )
  return 0
}

RT_OVERRIDE=""
if [ "$PGO_MODE" = "1" ] || { [ "$PGO_MODE" = "auto" ] && [ "$CAN_PGO" -eq 1 ]; }; then
  PGO_DIR="$PWD/build/pgo-data"
  RT_GEN="$PWD/build/rt-pgo-gen"
  RT_USE="$PWD/build/rt-pgo-use"
  if run_pgo_train "$PGO_DIR" "$RT_GEN" "$RT_USE"; then
    RT_OVERRIDE="$RT_USE"
  fi
fi

echo "== compiling src/main.hphp ($OPT_FLAG) via $HPHP${RT_OVERRIDE:+ (LTO-bundle+PGO)}${LD_EXTRA:+ (LD_EXTRA: $LD_EXTRA)}"
if [ -n "$RT_OVERRIDE" ]; then
  HPHP_RT_DIR="$RT_OVERRIDE" HPHP_LD_EXTRA="$LD_EXTRA" "$HPHP" build "$OPT_FLAG" src/main.hphp -o bin/server --no-cache
else
  HPHP_LD_EXTRA="$LD_EXTRA" "$HPHP" build "$OPT_FLAG" src/main.hphp -o bin/server --no-cache
fi
chmod +x bin/server
echo "built: $PWD/bin/server ($(stat -c %s bin/server) bytes)"
