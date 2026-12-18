# Rust + Laravel Rust

The same API as a Laravel Rust application, set up like the Laravel Rust app of Laravel's December 2026 framework
benchmark ([blog post](https://laravel.com/blog/laravel-rust-benchmark),
[code](https://github.com/laravel/laravel-framework-benchmarking-2026/tree/main/laravel-rust)): models with
relationships and eager loading, the framework's router, guards and validation. It's the counterpart of
`php-laravel-gnugat`, so nothing is tuned beyond what that setup does.

| | |
|---|---|
| Language | Rust 1.99.1 |
| Framework | [Laravel Rust](https://laravel.com/rust) 0.3.0 (on axum 0.8 and tokio 1.54) |
| Server | Laravel Rust's own (`serve`, the binary's default command), one process |
| SQLite driver | rusqlite 0.43 (SQLite 3.54.1, bundled), through Laravel Rust's database layer |
| **Nginx or direct** | **Direct**: the server listens on `HOST:PORT` itself (`0.0.0.0:80` on the droplet) |

Rust is pinned in `install.sh` (the official standalone installer, checksum-verified) and in `rust-toolchain.toml`.
Crates are pinned in `Cargo.lock`, and `build.sh` builds with `--locked`. Laravel's benchmark used Laravel Rust 0.1.0
with MySQL. This entry uses 0.3.0, for its `database-sqlite` feature.

## Running it

```bash
sudo bash install.sh   # Rust 1.99.1 and a C toolchain
bash build.sh          # cargo build --release --locked
SQLITE_PATH=... JWT_SECRET=... HOST=0.0.0.0 PORT=80 bash start.sh
```

## The application

- **Routing**: `src/routes/api.rs` without the `/api` prefix. Post ids are read with `Params<String>` and checked by
  hand: with route model binding, Laravel Rust answers 404 for `/posts/abc`, and the spec wants a 400.
- **Auth**: a `RequestGuard` service on `Authenticate::via`, which checks the HS256 JWT with `jsonwebtoken` (no
  leeway on `exp`) and gives a `TokenUser` from the payload, not looked up. Laravel Rust runs the guard's middleware
  before the handler parses the id, so `POST /posts/abc/like` without a token is a 401.
- **Input**: a `#[laravel::input(fills = Post)]` struct validated with `Valid<NewPost>` (`required`,
  `max_length(500)`, with the spec's messages). Laravel Rust's global `TrimStrings` and `ConvertEmptyStringsToNull`
  middleware trim the body first.
- **Reads**: `Post::query().with(Post::user).with_count(Post::likes)` for the feed, `find`, `load` and `load_count`
  for one post. The JSON comes from a `PostResource` struct, in the spec's key order.
- **Writes**: `create!(Post { user_id, ..input })`, which returns the row with its `created_at` default. A like is
  `db::table("likes").insert_or_ignore()`: the primary key turns a repeat into 0 rows inserted, a 200.
- **Errors**: the API's errors are an `ApiError` enum deriving `Status`. A responder registered in `with_errors`
  turns every error, the framework's included, into `{"error":...}`, and failed validation into a 400.
- **SQLite**: `journal_mode=wal`, `synchronous=normal` and `busy_timeout=5000` in the connection URL
  (`src/config/database.rs`), with Laravel Rust's default pool of 10 connections.
- **Hosts**: the `TrustHosts` middleware is removed. In production it answers 400 to any host other than
  `APP_URL`'s, and the load test reaches the droplet by its IP address. The API never builds absolute URLs.
- **Connections**: `start.sh` sets `SERVER_MAX_CONNECTIONS=0`, which lifts Laravel Rust's default cap of 8,192 open
  connections. With the cap, the server stops accepting new connections once 8,192 are open, and in a local load
  test past 8,000 users the load generator's connections timed out before the CPU was saturated.

## Setup taken from Laravel's benchmark

- The release profile: `lto = "thin"`, `codegen-units = 1`.
- `APP_ENV=production`, `APP_DEBUG=false`, logs to stderr at `warning`.
- Their app raised the MySQL pool to 20 connections. On SQLite, the writes queue for one lock whatever the pool
  size, so this entry keeps the default.
