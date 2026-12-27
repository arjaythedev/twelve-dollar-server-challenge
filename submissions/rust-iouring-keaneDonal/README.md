# Rust with io_uring and age-based read scheduling

**Direct HTTP/1.1 on `0.0.0.0:80`.** No Nginx. Rust 1.94.0, io-uring 0.7.15, httparse 1.10.1, rusqlite 0.37.0 and SQLite 3.54.1. The target is Ubuntu 24.04 x86-64 with io_uring enabled. All dependency versions are in [Cargo.lock](Cargo.lock).

The question behind this entry is how to serve a burst of new connections when the oldest requests are already late and the next group commit is due.

## From accept to reply

- One event loop rotates between eight rings. [Admission](src/admission.rs) reserves a fixed file slot before a single-shot accept and links the first receive where supported. Either completion can arrive first. A failed accept cannot release the slot while a cancelled receive still owns it. Unsupported linking falls back to separate submission.
- [Transport](src/transport.rs) uses provided receive buffers, sparse file tables, compact per-slot state and batched sends. A response remains owned through partial sends and completion. Backpressure preserves HTTP order on each connection.
- [Scheduling](src/policy.rs) separates independent reads from the FIFO of mutations. A full write batch can wait for commit while reads on other connections continue. Within a 192-answer turn, the scheduler reserves capacity for old reads and fills spare slots with eligible recent work. At 925 ms of queue age, the oldest share drops from 48 to eight. It rises again in stages from 5.5 seconds and reaches FIFO at eight seconds. A previously delayed connection can yield immediate priority once. There is no intentional request shedding.
- Under overload this can keep more requests fast at the cost of a long wait for some clients. Eight seconds is a scheduling threshold, never a latency guarantee.

## What SQLite does

[storage.c](storage.c) includes the unmodified SQLite amalgamation and the application adapters in the same translation unit. [build.sh](build.sh) checks both the source and header hashes before and after compilation. The repository has no engine patches, patched Rust crates or custom B-tree. The cursor adapter depends on the specified SQLite version.

Each read fetches its data from SQLite. The event loop opens a short read transaction for a set of ready requests. [cursor.c](cursor.c) uses SQLite's own read-only cursor operations and fetches posts, authors and like counts for each request. When the chronological index proves that its first 20 entries are exactly the consecutive table suffix in descending order, later feed requests in **that same snapshot** can walk those rows again in table order. Only the access-path decision survives between reads in the transaction. Closing the cursors discards it before the next snapshot. No row, author, count, JWT verification or response is cached across requests.

The common JSON path validates simple strings and writes directly into the request's output buffer. After the chronological check, a feed can use a narrower loop when its entire ID range is above the last liked post. Each request checks both endpoints in SQLite again, fetches all 20 live rows and seeks all 20 authors. The ordinary path counts likes through the index when the ranges overlap. Escaped text, Unicode, overflow records and unsupported layouts have checked fallbacks, including ordinary SQL. [Authentication](src/api.rs) checks the token signature and expiry on every authenticated request.

Writes use SQLite SQL, immediate foreign keys, WAL and `synchronous=NORMAL`. The server releases successful responses only after the transaction commits. [The VFS](vfs.c) wraps SQLite's Unix VFS using `sqlite3_vfs_register`. During a writer commit it joins up to 30 contiguous 4 KiB WAL frames. The commit frame drains the buffer before returning to SQLite. File syncs, locks, recovery and main-file writes go through the underlying VFS. Main-file writes always report errors synchronously.

[The checkpoint worker](src/wal.rs) normally starts a passive checkpoint at 12,000 outstanding frames. It accounts for partial progress, can defer a copy briefly under pressure and lets SQLite reset the WAL. It issues writeback and clean-page eviction hints on the application's own database files. It borrows the Unix database descriptor for advice only. No schema, kernel, CPU affinity or system limit changes are required.

## Build and test

From the repository root, with the challenge test dependencies and seed available, run

```sh
sudo bash submissions/rust-iouring-keaneDonal/install.sh
bash test/run.sh submissions/rust-iouring-keaneDonal
```

The installer pins the Rust distribution and installs build prerequisites. The non-root build uses a locked dependency graph. [sqlite-cc.sh](sqlite-cc.sh) compiles the application translation unit in place of the binding's bundled SQLite input, retaining its platform and feature flags. It generates a compiler profile on the build host using a temporary synthetic database, checks the release object for leftover instrumentation and removes the scratch directory. The release tests cover SQL equivalence, ordering, cancellation, rollback, partial checkpoints, short writes and abrupt process exit.

[Training](train_sqlite.c) runs only at build time. It resets GCC's counters after seeding and warmup. It uses the serving VFS, grouped JSON cursor reads, SQL fallback, WAL group commits and a second connection for passive checkpoints between transactions. The build checks that adjacent frames were grouped and database pages were checkpointed. It records counts in `target/storage-training.txt`. The profile covers the C storage translation unit. Rust networking and request scheduling do not run during training.

For a separate launch, run `bash build.sh` inside this directory, then `bash start.sh` with `SQLITE_PATH`, `JWT_SECRET`, `HOST` and `PORT` set. The process stays in the foreground. Give it a writable copy of the challenge database and permission to bind the requested port.

## Prior work

I studied [Kensac's #264](https://github.com/arjaythedev/twelve-dollar-server-challenge/pull/264) for SQLite cursor reads, [#437](https://github.com/arjaythedev/twelve-dollar-server-challenge/pull/437) for batching and [#621](https://github.com/arjaythedev/twelve-dollar-server-challenge/pull/621) for scheduling and checkpoint behaviour. An earlier private prototype was based on #264. This entry uses a separate Rust implementation. The challenge schema is included for tests. The code is under the repository's [MIT license](LICENSE).
