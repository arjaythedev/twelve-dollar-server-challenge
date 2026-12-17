// Profile-guided training for build.sh, run with the Node.js install.sh puts
// in place. Never touches the seed or any database but its own.
//
//   node train/train.mjs db <path>                    a synthetic database with
//                                                     the challenge's schema
//   node train/train.mjs load <port> <secret> <secs>  drive the server on
//                                                     127.0.0.1:<port> with the
//                                                     load test's request mix
//
// The data is made up here (users, posts of varied length with characters
// JSON escapes, likes), and the load signs its own tokens with the secret it
// is given, so the instrumented server runs the paths the real load runs:
// feeds, single posts, likes, new posts, and a few of each error.
import { createHmac } from "node:crypto"
import http from "node:http"

const SCHEMA = `
CREATE TABLE users (
  id          INTEGER PRIMARY KEY,
  username    TEXT NOT NULL UNIQUE,
  created_at  TEXT NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ', 'now'))
);
CREATE TABLE posts (
  id          INTEGER PRIMARY KEY,
  user_id     INTEGER NOT NULL REFERENCES users(id),
  body        TEXT NOT NULL CHECK (length(body) BETWEEN 1 AND 500),
  created_at  TEXT NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ', 'now'))
);
CREATE TABLE likes (
  user_id     INTEGER NOT NULL REFERENCES users(id),
  post_id     INTEGER NOT NULL REFERENCES posts(id),
  created_at  TEXT NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ', 'now')),
  PRIMARY KEY (user_id, post_id)
);
CREATE INDEX posts_created_at_id_idx ON posts (created_at DESC, id DESC);
CREATE INDEX posts_user_id_idx       ON posts (user_id);
CREATE INDEX likes_post_id_idx       ON likes (post_id);
`

const USERS = 2000
const POSTS = 20000
const LIKES = 80000

// A fixed generator, so every build trains on the same data.
let seed = 0x2545f491
const rand = () => {
  seed ^= seed << 13
  seed ^= seed >>> 17
  seed ^= seed << 5
  return (seed >>> 0) / 4294967296
}
const pick = (n) => Math.floor(rand() * n)
const WORDS = ["load", "steal", "kernel", "socket", "keepalive", "pool", "ring", "page", "cache", "feed", "post", "like"]
const ODD = ['"quoted"', "back\\slash", "tab\there", "naïve", "日本語", "emoji 🚀"]

const body = () => {
  const n = 3 + pick(40)
  const w = []
  for (let k = 0; k < n; k++) w.push(rand() < 0.05 ? ODD[pick(ODD.length)] : WORDS[pick(WORDS.length)])
  return w.join(" ").slice(0, 500)
}

const iso = (ms) => new Date(ms).toISOString()

const makeDb = async (path) => {
  const { DatabaseSync } = await import("node:sqlite")
  const db = new DatabaseSync(path)
  db.exec("PRAGMA journal_mode=WAL")
  db.exec(SCHEMA)
  db.exec("BEGIN")
  const t0 = Date.UTC(2026, 0, 1)
  const u = db.prepare("INSERT INTO users (id, username, created_at) VALUES (?, ?, ?)")
  for (let i = 1; i <= USERS; i++) u.run(i, `user${i}`, iso(t0 + i * 1000))
  const p = db.prepare("INSERT INTO posts (id, user_id, body, created_at) VALUES (?, ?, ?, ?)")
  for (let i = 1; i <= POSTS; i++) p.run(i, 1 + pick(USERS), body(), iso(t0 + USERS * 1000 + i * 1000))
  const l = db.prepare("INSERT OR IGNORE INTO likes (user_id, post_id, created_at) VALUES (?, ?, ?)")
  for (let i = 0; i < LIKES; i++) l.run(1 + pick(USERS), 1 + pick(POSTS), iso(t0 + (USERS + POSTS) * 1000 + i))
  db.exec("COMMIT")
  db.close()
}

const token = (secret, id) => {
  const b = (s) => Buffer.from(s).toString("base64url")
  const head = b(JSON.stringify({ alg: "HS256", typ: "JWT" }))
  const now = Math.floor(Date.now() / 1000)
  const pay = b(JSON.stringify({ sub: String(id), username: `user${id}`, iat: now, exp: now + 3600 }))
  const sig = createHmac("sha256", secret).update(`${head}.${pay}`).digest("base64url")
  return `${head}.${pay}.${sig}`
}

const load = async (port, secret, secs) => {
  const agent = new http.Agent({ keepAlive: true, maxSockets: 64 })
  const req = (method, path, auth, data) =>
    new Promise((resolve) => {
      const headers = {}
      if (auth) headers.Authorization = `Bearer ${auth}`
      if (data !== undefined) headers["Content-Type"] = "application/json"
      const r = http.request({ host: "127.0.0.1", port, method, path, headers, agent }, (res) => {
        const parts = []
        res.on("data", (c) => parts.push(c))
        res.on("end", () => resolve({ status: res.statusCode, text: Buffer.concat(parts).toString() }))
      })
      r.on("error", () => resolve({ status: 0, text: "" }))
      if (data !== undefined) r.write(data)
      r.end()
    })
  const end = Date.now() + secs * 1000
  let done = 0
  const user = async (id) => {
    const auth = token(secret, id)
    while (Date.now() < end) {
      const feed = await req("GET", "/feed")
      done++
      let ids = []
      try {
        ids = JSON.parse(feed.text).posts.map((p) => p.id)
      } catch {}
      const post = ids.length > 0 ? ids[pick(ids.length)] : 1 + pick(POSTS)
      await req("GET", `/posts/${post}`)
      done++
      if (rand() < 0.15) {
        await req("POST", `/posts/${post}/like`, auth)
        done++
      }
      if (rand() < 0.02) {
        await req("POST", "/posts", auth, JSON.stringify({ body: body() }))
        done++
      }
      if (rand() < 0.01) {
        // The error paths, so they are not laid out as if they never run.
        await req("GET", "/posts/abc")
        await req("GET", `/posts/${POSTS * 10}`)
        await req("POST", "/posts", auth, '{"body":""}')
        await req("POST", "/posts", "x.y.z", '{"body":"hi"}')
        await req("POST", `/posts/${post}/like`)
        await req("GET", "/nope")
        await req("GET", "/health")
        done += 7
      }
    }
  }
  const users = []
  for (let k = 0; k < 64; k++) users.push(user(1 + pick(USERS)))
  await Promise.all(users)
  agent.destroy()
  console.log(`train: ${done} requests in ${secs} s`)
}

const [mode, a, b, c] = process.argv.slice(2)
if (mode === "db") {
  await makeDb(a)
} else if (mode === "load") {
  await load(Number(a), b, Number(c))
} else {
  console.error("usage: train.mjs db <path> | load <port> <secret> <secs>")
  process.exit(2)
}
