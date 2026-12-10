# PHP + Laravel (Octane, FrankenPHP)

A regular Laravel application, set up like the Laravel PHP app of Laravel's December 2026 framework benchmark
([blog post](https://laravel.com/blog/laravel-rust-benchmark),
[code](https://github.com/laravel/laravel-framework-benchmarking-2026/tree/main/laravel-php)): Laravel 13 with
Eloquent, served by Octane on FrankenPHP with 4 workers. It's the baseline of a comparison, so nothing is tuned beyond
what that setup does.

| | |
|---|---|
| Language | PHP 8.5.13 (ZTS), built into [FrankenPHP's release binary](https://github.com/php/frankenphp/releases/tag/v1.13.6) |
| Framework | Laravel 13.46 (Eloquent, API resources, form requests), Laravel Octane 2.27 |
| Server | FrankenPHP 1.13.6 (Caddy 2.11.9) in worker mode, started by `artisan octane:start --server=frankenphp` |
| SQLite driver | PDO SQLite (SQLite 3.45.2) via Laravel's database layer |
| **Nginx or direct** | **Direct**: FrankenPHP serves `HOST:PORT` itself (`0.0.0.0:80` on the droplet) |

FrankenPHP and Composer are pinned in `install.sh`: FrankenPHP verified by its GitHub build attestation (its release
binaries are rebuilt every night, so their checksum changes), Composer by its checksum. PHP dependencies are pinned in
`composer.lock`. FrankenPHP 1.14 ships PHP 8.6 in its release binaries, so this entry stays on 1.13.

## Running it

```bash
sudo bash install.sh   # FrankenPHP's release binary (PHP built in) and Composer, pinned and verified
bash build.sh          # composer install --no-dev --optimize-autoloader, .env with an APP_KEY, route:cache, event:cache
SQLITE_PATH=... JWT_SECRET=... HOST=0.0.0.0 PORT=80 bash start.sh   # config:cache, then octane:start
```

`config:cache` runs in `start.sh` rather than `build.sh`: Laravel writes the environment's values into the cached
configuration, and `SQLITE_PATH` and `JWT_SECRET` are only known when the server starts.

## The application

- **Routing**: `routes/api.php` without the `/api` prefix, invokable and resource-style controllers, route model
  binding for `{post}`. `Post::resolveRouteBinding()` answers 400 for an id that isn't a positive integer, before
  Eloquent looks it up (a missing post is then a 404).
- **Auth**: a `jwt` guard registered with `Auth::viaRequest()`, on the `auth:jwt` middleware. Laravel runs
  authentication before route model binding, so `POST /posts/abc/like` without a token is a 401. The guard checks the
  HS256 signature (`hash_hmac` + `hash_equals`), `exp` and, when present, `nbf`, and gives a `User` model filled from
  the token's payload, not looked up. It's hand-written because firebase/php-jwt 7 and lcobucci/jwt refuse HMAC keys
  shorter than 256 bits (RFC 7518), and the challenge's secret is 23 bytes.
- **Input**: a `StorePostRequest` form request (`required`, `string`, `max:500`, with the spec's messages). Laravel's
  global `TrimStrings` and `ConvertEmptyStringsToNull` middleware trim the body first. Laravel reads a malformed JSON
  body as an empty one, so the form request checks it with `json_validate()`.
- **Reads**: Eloquent with eager loading. `GET /feed` is `Post::with('user')->withCount('likes')->latest()`, two
  queries (the posts with their like counts, then their users). `GET /posts/{id}` is three: the route binding, then
  `load('user')` and `loadCount('likes')`. JSON comes from a `PostResource` and a `PostCollection`, wrapped in `post`
  and `posts`.
- **Writes**: `$user->posts()->create()`, with Eloquent's timestamps in the schema's format (`$dateFormat` with
  milliseconds, no `updated_at`). A like is `Like::insertOrIgnore()`: the primary key turns a repeat into 0 rows
  inserted, a 200.
- **Errors**: `withExceptions()` in `bootstrap/app.php` renders every exception as `{"error":...}`.
- **SQLite**: `journal_mode=wal`, `synchronous=normal` and `busy_timeout=5000` in `config/database.php`, so the 4
  workers wait for the write lock instead of failing. Octane keeps each worker's connection open between requests.
- **No data is cached across requests**: Octane resets Laravel's state between requests. What persists is the booted
  application in each worker, and SQLite's page cache.

## Setup taken from Laravel's benchmark

- Octane with FrankenPHP, 4 workers (`--workers=4`): Laravel tried 2, 4, 8 and 45 workers on 1 vCPU and kept 4.
- Octane's default `max_requests` (500) and Caddyfile (compression, `try_files`).
- `APP_ENV=production`, `APP_DEBUG=false`, logs to stderr at `warning`, routes cached. Their app ran
  `config:cache` and `route:cache`, this one also caches events.
- No php.ini: FrankenPHP's release binary defaults, OPcache included. Laravel Cloud's PHP settings aren't public.
