# Go + Laravel Go

The same API as a Laravel Go application, set up like the Laravel Go app of Laravel's December 2026 framework
benchmark ([blog post](https://laravel.com/blog/laravel-rust-benchmark),
[code](https://github.com/laravel/laravel-framework-benchmarking-2026/tree/main/laravel-go)): models with
relationships and eager loading, the framework's router, a request guard and validation. It's the counterpart of
`php-laravel-gnugat` and `rust-laravel-gnugat`, so nothing is tuned beyond what that setup does.

| | |
|---|---|
| Language | Go 1.27.5 |
| Framework | [Laravel Go](https://laravel.com/go) 0.3.0 (on Go's `net/http`) |
| Server | Laravel Go's own (the binary's default command), one process |
| SQLite driver | modernc.org/sqlite 1.62 (SQLite 3.54.1, translated to Go), through Laravel Go's database layer |
| **Nginx or direct** | **Direct**: the server listens on `HOST:PORT` itself (`0.0.0.0:80` on the droplet) |

Go is pinned in `install.sh` (the official tarball, checksum-verified) and in `go.mod`. Modules are pinned in `go.sum`,
and `build.sh` builds with `-mod=readonly`. Laravel's benchmark used Laravel Go 0.1.1 with MySQL. This entry uses
0.3.0, the first release with a SQLite driver.

## Running it

```bash
sudo bash install.sh   # Go 1.27.5
bash build.sh          # CGO_ENABLED=0 go build, into ./app
SQLITE_PATH=... JWT_SECRET=... HOST=0.0.0.0 PORT=80 bash start.sh
```

## The application

- **Routing**: `routes/api.go`, the API routes mounted at `/` rather than `/api`. The post id is checked by hand
  before `FromRoute`: Laravel Go reads an id it can't parse as a post that doesn't exist, a 404, and the spec wants a
  400.
- **Auth**: `auth.Via` with a request guard (`tokens.Verifier`), which checks the HS256 JWT with golang-jwt (HS256
  only, `exp` required, no leeway) and gives a `tokens.User` from the payload, not looked up. The guard is a service,
  built once from `JWT_SECRET`. The middleware runs before the handler reads the id, so `POST /posts/abc/like`
  without a token is a 401.
- **Input**: a `NewPost` struct validated with `r.Validate` (`rule.Required`, `rule.Max(500)`, and `Invalid` for a
  body that isn't a string, with the spec's messages). Laravel Go's global `TrimStrings` and `ConvertEmptyStrings`
  middleware trim the body first.
- **Reads**: `model.Query[models.Post]().With("user").WithCount("likes")` for the feed, and the same with `FromRoute`
  for one post. The JSON comes from a `Resource` struct, in the spec's key order.
- **Writes**: `model.Create`, which reads the `created_at` default back. A like is
  `db.Table("likes").InsertOrIgnore()`: the primary key turns a repeat into 0 rows inserted, a 200.
- **Errors**: the API's own errors are `problems.Problem` values with a status. A `Render` function in
  `bootstrap/app.go` turns every error, the framework's included, into `{"error":...}`, and failed validation into a
  400.
- **SQLite**: Laravel Go's driver sets `journal_mode=wal` and `busy_timeout=5000`. `synchronous=normal` is added in
  the connection URL (`bootstrap/app.go`).
- **Hosts**: the `TrustHosts` middleware is removed. In production it answers 400 to any host other than
  `APP_URL`'s, and the load test reaches the droplet by its IP address. The API never builds absolute URLs.
- **Connections**: `start.sh` sets `SERVER_MAX_CONNECTIONS=0`, which lifts Laravel Go's default cap of 8,192 open
  connections. With the cap, the server stops accepting new connections once 8,192 are open, while served directly
  it can get up to ~15,000.
- **Models**: a model needs a single key, its `ID` field, and `likes` has a two-column primary key. `Like` maps its
  `ID` to `post_id`, so that `Post`'s `likes` relationship can count the rows. Likes are only written with the query
  builder.

## Setup taken from Laravel's benchmark

- The build: `CGO_ENABLED=0 go build -mod=readonly -trimpath -ldflags="-s -w"`.
- `APP_ENV=production`, `APP_DEBUG=false`, logs to stderr at `warning`.
- `DB_MAX_CONNECTIONS=40`, the pool size of their app.
- `GOMAXPROCS`, `GOGC` and `GOMEMLIMIT` left unset, as their README says.
