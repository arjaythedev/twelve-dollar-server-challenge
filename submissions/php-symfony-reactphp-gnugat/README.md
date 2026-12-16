# PHP + Symfony (ReactPHP)

The same Symfony application as [`php-symfony-gnugat`](../php-symfony-gnugat), served by ReactPHP instead of
FrankenPHP. Only the server changes: the controllers, the SQL, the security and the configuration are those of
`php-symfony-gnugat`, whose README describes the application and how each change was measured.

| | |
|---|---|
| Language | PHP 8.5.13 (NTS), from the [ondrej/php PPA](https://launchpad.net/~ondrej/+archive/ubuntu/php) |
| Framework | Symfony 8.2 (FrameworkBundle 8.2.0, SecurityBundle, JsonStreamer, Runtime) |
| Server | An HTTP/1.1 server on [ReactPHP](https://reactphp.org/)'s sockets (`react/socket` 1.17, `src/Runtime/ReactRunner.php`), on its event loop (`react/event-loop` 1.6) with the [`ev`](https://pecl.php.net/package/ev) 1.3.1 extension |
| SQLite driver | PDO SQLite (SQLite 3.45.1) via Doctrine DBAL 4.6 (DoctrineBundle 3.4) |
| **Nginx or direct** | **Direct**: ReactPHP serves `HOST:PORT` itself (`0.0.0.0:80` on the droplet) |

`install.sh` adds the PPA with its Launchpad signing key, checked against the key's fingerprint, and installs PHP 8.5
from it. The PPA only keeps each PHP version's latest release, so only the minor version is pinned. `ev` is built and
enabled by [PIE](https://github.com/php/pie) 1.6.4 (`osmanov/pecl-ev` 1.3.1): the PPA has no `ev`, `event` or `uv`
package for PHP 8.5. PIE and Composer are pinned by their checksums, and PHP dependencies in `composer.lock`.

## Running it

```bash
sudo bash install.sh   # PHP 8.5 from the PPA, PIE and ev, Composer
bash build.sh          # composer install --no-dev --classmap-authoritative, dump-env prod, cache:warmup
SQLITE_PATH=... JWT_SECRET=... HOST=0.0.0.0 PORT=80 bash start.sh
```

## What changes from the FrankenPHP version

- **The runtime**: `symfony/runtime` picks `App\Runtime\ReactRuntime` (`extra.runtime.class` in `composer.json`), and
  `start.sh` runs `php public/index.php`. `public/index.php` is unchanged. `ReactRuntime` extends Symfony's runtime and
  hands the kernel to `App\Runtime\ReactRunner`, which listens on `HOST:PORT` with ReactPHP's `SocketServer`. Symfony
  resets its services between requests, as in FrankenPHP's worker mode. As with `symfony/runtime`'s FrankenPHP runner,
  `start.sh` sets `APP_RUNTIME_MODE=web=1&worker=1`: in PHP's command line, Symfony otherwise takes the app for a
  console command (`kernel.runtime_mode.web` false).
- **HTTP**: `ReactRunner` reads HTTP/1.1 itself, on ReactPHP's connections, instead of using ReactPHP's HTTP server
  (`react/http`). It buffers each connection's data until a request's headers and `Content-Length` bytes of body have
  arrived, builds the Symfony `Request` from them (headers as PHP's SAPIs pass them, in `HTTP_*` keys), has the kernel
  handle it, writes the status line, headers and content as one string and terminates the kernel. Connections are
  kept alive (HTTP/1.1, unless the client sends `Connection: close`), and requests sent back to back on one
  connection are answered in order. It answers 400 to a malformed request, 431 to headers over 8 KiB, 413 to a body
  over 64 KiB and 501 to a chunked body, then closes the connection.
  With `react/http` 1.12, each request also went through a PSR-7 request and response, ReactPHP's middleware (body
  buffering and parsing) and its own header parsing. On one core throttled to a quarter, with 35,000 users, `react/http`
  used all its CPU to serve 2,876 and 2,892 requests per second (p95 766 and 544 ms), and this server served the
  2,910 and 2,908 the users sent with 20% of the core (p95 1.8 and 1.6 ms).
- **Writes**: `ReactRunner` writes each response with `fwrite()` straight to the connection's socket, which takes it
  whole unless the client's receive window is full. ReactPHP's `write()` would buffer it, have the event loop watch the
  socket until it's writable, write it on the loop's next pass and stop watching. When the socket takes only part of a
  response, the rest goes through ReactPHP's buffer, and so does everything after it on that connection, so responses
  stay in order. The socket is `react/socket`'s `Connection::$stream`, public but marked `@internal`: a later
  `react/socket` release could change it. With 50,000 users (more than it can serve), direct writes served 3,858 and
  3,855 requests per second, against 3,715 and 3,709 with ReactPHP's `write()`, at the same CPU.
- **Garbage cycles**: `ReactRunner` turns PHP's cycle collector off (`gc_disable()`) and only collects cycles after a
  response once memory use passes 1 GiB, then again each time it grows by 256 MiB. A collection walks through every
  object that might be in a cycle, and ReactPHP keeps several objects alive for each open connection. Measured with
  `react/http`, on one core throttled to a quarter, with 35,000 users (more than it could serve): collecting when PHP's
  buffer of possible cycles was half full, as `symfony/runtime`'s FrankenPHP runner does, served 2,434 requests per
  second, and its 1,258 collections took 27 ms each and freed about 30 objects each. PHP's own collector served 2,617
  requests per second, and with collection off, 2,874. Memory then grew by about 110 bytes per request.
- **One process**: ReactPHP's event loop accepts and reads every connection, and the kernel handles one request at a
  time, from start to end: the database calls block.
- **The event loop**: ReactPHP picks `ExtEvLoop` when the `ev` extension is loaded. Without an event extension, it
  uses `stream_select()`, which can't watch more than 1,024 connections, and each user keeps one open. With `uv`
  (`amphp/uv` 0.3.1, on Ubuntu's libuv 1.48) in its place, measured with `react/http` at 35,000 users, it served
  1,551 and 1,489 requests per second, against 2,456 and 2,439 with `ev`.
- **The listening socket's backlog**: up to 4,096 new connections wait to be accepted while the server is busy, the
  kernel's limit (`net.core.somaxconn`) and what Go's listener asks for in FrankenPHP.
- **php.ini**: the same settings (`php.d`), plus `opcache.enable_cli=1`. The server runs in PHP's command line, where
  OPcache, and with it the JIT, is off by default. Symfony's preload file returns at once in the command line, so
  nothing is preloaded: the process loads each class once, on its first request.
- **SQLite connections**: one, the process's, kept open between requests.

## License

MIT, under the repo's [license](../../LICENSE).
