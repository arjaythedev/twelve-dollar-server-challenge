# PHP + Symfony (Swoole)

The same Symfony application as [`php-symfony-gnugat`](../php-symfony-gnugat), served by Swoole instead of
FrankenPHP. Only the server changes: the controllers, the SQL, the security and the configuration are those of
`php-symfony-gnugat`, whose README describes the application and how each change was measured.

| | |
|---|---|
| Language | PHP 8.5.13 (NTS), from the [ondrej/php PPA](https://launchpad.net/~ondrej/+archive/ubuntu/php) |
| Framework | Symfony 8.2 (FrameworkBundle 8.2.0, SecurityBundle, JsonStreamer, Runtime) |
| Server | [Swoole](https://github.com/swoole/swoole-src) 6.3.1's HTTP server, through [`runtime/swoole`](https://github.com/php-runtime/swoole) 1.0 |
| SQLite driver | PDO SQLite (SQLite 3.45.1) via Doctrine DBAL 4.6 (DoctrineBundle 3.4) |
| **Nginx or direct** | **Direct**: Swoole serves `HOST:PORT` itself (`0.0.0.0:80` on the droplet) |

`install.sh` adds the PPA with its Launchpad signing key, checked against the key's fingerprint, and installs PHP 8.5
from it. The PPA only keeps each PHP version's latest release, so only the minor version is pinned. Swoole is built
from its release's source tarball, checksum-verified: the PPA's `php8.5-swoole` is an older 6.2. Composer is pinned by
its checksum, and PHP dependencies in `composer.lock`.

## Running it

```bash
sudo bash install.sh   # PHP 8.5 from the PPA, Swoole built from source, Composer
bash build.sh          # composer install --no-dev --classmap-authoritative, dump-env prod, cache:warmup
SQLITE_PATH=... JWT_SECRET=... HOST=0.0.0.0 PORT=80 bash start.sh
```

## What changes from the FrankenPHP version

- **The runtime**: `symfony/runtime` picks `App\Runtime\SwooleRuntime` (`extra.runtime.class` in `composer.json`), and
  `start.sh` runs `php public/index.php`. `public/index.php` is unchanged. `SwooleRuntime` extends `runtime/swoole`'s
  runtime and hands the kernel to `App\Runtime\SwooleRunner`, which starts Swoole's HTTP server, turns each Swoole
  request into a Symfony `Request` (with `runtime/swoole`'s bridge), has the kernel handle it, writes the `Response`
  back and terminates the kernel. Symfony resets its services between requests, as in FrankenPHP's worker mode.
  Two things from `symfony/runtime`'s FrankenPHP runner, missing from `runtime/swoole`'s runner, are added here:
  - after each response, `SwooleRunner` collects garbage cycles once PHP's buffer of possible cycles is half full, so PHP doesn't
    stop in the middle of a request to collect them;
  - `start.sh` sets `APP_RUNTIME_MODE=web=1&worker=1`: in PHP's command line, Symfony otherwise takes the app for a
    console command (`kernel.runtime_mode.web` false).
- **Swoole's settings** (`extra.runtime`), one process for one CPU:
  - `mode: 1` (`SWOOLE_BASE`): the worker accepts, reads and answers its own connections. In Swoole's default
    process mode, a master process reads the sockets and passes each request to a worker process and back.
  - `worker_num: 1`: a single worker. It's set because Swoole would otherwise count the host's CPUs in a container.
  - `enable_coroutine: false`: the worker handles one request at a time, from start to end, like a FrankenPHP worker.
    Symfony's services and request stack are shared by everything a worker runs, so two requests can't interleave in
    one worker.
  - `backlog: 4096`: up to 4,096 new connections wait to be accepted while the worker is busy, the kernel's limit
    (`net.core.somaxconn`) and what Go's listener asks for in FrankenPHP. With Swoole's default of 512, a few users
    got their connection reset during the ramp-up (677 requests out of 1.6 million at 44,000 users).

  On one core throttled to a quarter, with 50,000 users running the real mix of requests (more than any of the three
  could serve), base mode with 1 worker served 3,636 and 3,611 requests per second in two runs, base mode with 2
  workers 3,478 and 3,474, and process mode with 2 workers 3,263 and 3,296. Past its limit, process mode kept every
  user waiting about as long (p99 4 s, against 23 to 31 s in base mode, where some connections waited a minute), but
  a score is set where the p95 reaches 500 ms, before that point. The two other Swoole entries, `php-swoole-mattsplat`
  and `php-swoole-tzimpel`, use base mode with one worker too. The worker is never restarted, Swoole's default.
- **php.ini**: the same settings (`php.d`), plus `opcache.enable_cli=1`. The server runs in PHP's command line, where
  OPcache, and with it preloading and the JIT, is off by default.
- **SQLite connections**: one, the worker's, kept open between requests.

## License

MIT, under the repo's [license](../../LICENSE).
