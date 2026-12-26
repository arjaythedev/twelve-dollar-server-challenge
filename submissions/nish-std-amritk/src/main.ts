// The twelve-dollar server challenge's feed API
// (https://github.com/arjaythedev/twelve-dollar-server-challenge), in Nish on
// its standard library: nish/net/http1-server, nish/sqlite, nish/json-tokenizer
// and nish/crypto's HMAC. README.md has the design and the measurements.
//
// Configured by SQLITE_PATH, JWT_SECRET, HOST and PORT (SPEC.md). A
// supervisor (nish/net/prefork, restarts off) starts the serving processes,
// which share the port with SO_REUSEPORT, and one checkpointer. Serving
// direct, every user holds a keep-alive connection. Where the kernel gives
// io_uring rings, connections live in ring slots rather than descriptors, so
// one serving process holds them all, past the 65,535 descriptors a process
// gets. Where it does not, five processes on descriptors hold SLOTS (60,000)
// each. README.md lists the other optional variables.
import { NET_LISTEN_RING, NET_LISTEN_RING_WIDE, NET_RING_RESERVE, NET_SO_RCVBUF, NET_TCP_QUICKACK, netRingState, netSetOption, pollCreate, pollWait, tcpListenFlags } from "nish:net"
import { openFd, readAt } from "./fd"
import { getenv, monotonicNanos } from "nish:process"
import { PREFORK_STOPPED, PreforkConfig, preforkWith } from "nish/net/prefork"
import { Database, OPEN_READWRITE, openDatabase } from "nish/sqlite"
import { FeedServer, ServerConfig } from "./server"

/** `tcpListenFlags`: SO_REUSEPORT, and TCP_NODELAY on every accepted socket. */
const LISTEN_FLAGS: i32 = 3

/** The argument that makes the program the ring probe instead of the server. */
const PROBE_ARG: string = "--feed-ring-probe"

/** libc's setpriority(2): `which` 0 is PRIO_PROCESS, `who` 0 this process. */
declare function setpriority(which: i32, who: u32, prio: i32): i32
/** libc's openat(2) and fsync(2), for the checkpointer's flush (-100 is AT_FDCWD). */
declare function openat(dirfd: i32, path: string, flags: i32): i32
declare function fsync(fd: i32): i32
/** libc's posix_fadvise(2): advice 4 is POSIX_FADV_DONTNEED. */
declare function posix_fadvise(fd: i32, off: i64, len: i64, advice: i32): i32
/**
 * libc's statvfs(3), which fills the 112 bytes at `buf`. `n`, the bytes it may
 * touch, is for the compiler; the C function takes two arguments and does not
 * read the register a third comes in.
 */
declare function statvfs(path: string, buf: u8[], n: u64): i32

/** A WAL frame's bytes: its 24-byte header and a 4,096-byte page. */
const WAL_FRAME: i64 = 4120
/** The most the log may take: 8 GiB. */
const WAL_MAX_BYTES: i64 = 8589934592
/**
 * The start of the log that stays in the page cache, and what the file is cut
 * to when the log starts again (`WAL_LIMIT_KIB`): 64 MiB. Frames are not whole
 * pages, so one written over a page that was dropped would first read it back
 * from the disk, in the serving loop; past this point a log that has started
 * again only ever writes new pages.
 */
const WAL_KEEP: i64 = 67108864

/** The little-endian 64-bit word at `b[at]`. */
const le64 = (b: u8[], at: i32): i64 => {
  let v: u64 = toU64(0)
  for (let k: i32 = 7; k >= 0; k--) {
    const i: i32 = at + k
    v = (v << toU64(8)) | (i >= 0 && i < toI32(b.length) ? toU64(b[i]) : toU64(0))
  }
  return toI64(v)
}

/**
 * How many frames the log may hold before writes wait for it to start again:
 * half the space free beside the database, at most 8 GiB, and never under
 * 16,384 frames (64 MiB), which is also the answer when the space is unknown.
 */
const walFrameLimit = (path: string): i32 => {
  const st: u8[] = new Array<u8>(256)
  if (statvfs(path, st, toU64(256)) !== 0) {
    return 16384
  }
  // f_frsize at byte 8, and f_bavail, in those units, at byte 32.
  const free: i64 = le64(st, 8) * le64(st, 32)
  const half: i64 = free / toI64(2)
  const frames: i64 = (half > WAL_MAX_BYTES ? WAL_MAX_BYTES : half) / WAL_FRAME
  return frames < toI64(16384) ? 16384 : toI32(frames)
}

/**
 * The ring probe, run as a child of the supervisor before any worker starts:
 * opens a ring listener on an ephemeral loopback port and exits 0 when it
 * accepts into rings, 1 when the kernel refused them (Docker's default
 * seccomp profile, a kernel without io_uring) and it would serve descriptors.
 * A child, so that the supervisor, whose workers fork from it, never makes a
 * ring of its own.
 */
const probeRings = (): i32 => {
  const fd: i32 = tcpListenFlags("127.0.0.1", 0, 1, NET_LISTEN_RING)
  const state: i32 = netRingState()
  if (fd < 0 || state !== 1) {
    console.log(`feed: no io_uring rings (${fd < 0 ? fd : state}), serving descriptors`)
    return 1
  }
  return 0
}

/** Whether a probe child got rings; false when it could not be run. */
const ringsWork = (): boolean => spawnSync([process.argv[0], PROBE_ARG]) === 0

/** The environment variable `name` as a positive number, or `fallback`. */
const envInt = (name: string, fallback: i32): i32 => {
  const v: string | null = getenv(name)
  if (v === null || v.length === 0 || v.length > 9) {
    return fallback
  }
  for (let k: i32 = 0; k < toI32(v.length); k++) {
    const c: i32 = toI32(v.charCodeAt(k))
    if (c < 48 || c > 57) {
      return fallback
    }
  }
  const n: i32 = parseInt(v)
  return n > 0 ? n : fallback
}

/**
 * Opens the database and applies `pragmas`; null, having said why, when it
 * cannot. The serving process, the checkpointer and the restarter open it at
 * the same moment, and the serving process's `journal_mode=WAL` needs the
 * database to itself, so each first waits up to 5 s for a lock another holds
 * (a `busy_timeout` in `pragmas`, applied after, sets the serving value).
 * Without the wait, a start on a replica of the box had the serving process
 * exit with "database is locked" and serve nothing.
 */
const open = (path: string, pragmas: string[]): Database | null => {
  const opened = openDatabase(path, OPEN_READWRITE)
  if (opened.isErr()) {
    console.log(`feed: cannot open ${path}: ${opened.error.message}`)
    return null
  }
  const db = opened.value
  const waited = db.exec("PRAGMA busy_timeout=5000")
  if (waited.isErr()) {
    console.log(`feed: PRAGMA busy_timeout=5000: ${db.error(waited.error).message}`)
    return null
  }
  for (let k: i32 = 0; k < toI32(pragmas.length); k++) {
    const r = db.exec(pragmas[k])
    if (r.isErr()) {
      console.log(`feed: ${pragmas[k]}: ${db.error(r.error).message}`)
      return null
    }
  }
  return db
}

/**
 * The checkpointer, so that no serving process runs a checkpoint, and its
 * fsync, inline. Every `everyMs` a PASSIVE checkpoint copies what the WAL
 * holds back into the database file without waiting for anyone. Under
 * steady writes that never copies everything (frames land while it runs),
 * so the log would never start again from its beginning; once it holds
 * `restartFrames`, a RESTART checkpoint holds new writers off (they find the
 * lock busy and retry on their next pass, server.ts `commitWrites`), copies
 * the rest and syncs, and the next write starts the log again. The database
 * file is synced just before each RESTART, so the RESTART holds the lock only
 * to copy and sync its last frames.
 */
const checkpointer = (path: string, everyMs: i32, restartFrames: i64, nice: i32, stats: boolean, restarts: boolean, holdFrames: i64, pageDrop: boolean, walDrop: boolean): i32 => {
  // On one CPU the checkpointer would take the server's core for its whole
  // copy; at a low priority it copies in the time the server leaves idle.
  if (nice > 0) {
    setpriority(0, toU32(0), nice)
  }
  // busy_timeout=0: a RESTART the server's read transaction blocks gives up
  // at once, letting go of the write lock, and is tried again a millisecond
  // later; SQLite's busy handler would sleep 1, 2, 5, 10, ... ms holding it.
  const db = open(path, ["PRAGMA cache_size=16"])
  if (db === null) {
    return 1
  }
  const tick: i32 = pollCreate()
  const ready: i32[] = new Array<i32>(2)
  // The database file, read-only, only to flush it: SQLite syncs it only at a
  // checkpoint that copied the whole log, which under steady writes is the
  // RESTART, so every page the PASSIVE copies since would be written out
  // while RESTART holds the write lock (measured: 70-125 ms a RESTART).
  // Flushed here first, the RESTART has only its last frames to sync.
  const dbFd: i32 = openat(-100, path, 0)
  // A fresh copy of the database is dirty in the page cache; written out now,
  // before load, rather than by the first RESTART's flush.
  if (dbFd >= 0) {
    fsync(dbFd)
  }
  const passive = db.prepare("PRAGMA wal_checkpoint(PASSIVE)").expect("checkpoint")
  const restart = db.prepare("PRAGMA wal_checkpoint(RESTART)").expect("checkpoint")
  db.exec("PRAGMA busy_timeout=0").expect("busy_timeout")
  const shmHead: u8[] = new Array<u8>(104)
  let shmFd: i32 = -1
  let nP: i64 = 0
  let pNs: i64 = 0
  let pMax: i64 = 0
  let nR: i64 = 0
  let rNs: i64 = 0
  let rMax: i64 = 0
  let rFail: i64 = 0
  let maxFrames: i64 = 0
  let sMax: i64 = 0
  let at: i64 = monotonicNanos()
  let urgent: boolean = false
  let drops: i64 = 0
  // The log, read-only, only to drop its copied frames from the page cache;
  // `walCut` is how far it has been dropped, a whole number of pages.
  let walFd: i32 = -1
  let walCut: i64 = WAL_KEEP
  while (true) {
    if (holdFrames > toI64(0)) {
      if (urgent) {
        pollWait(tick, ready, 2)
      } else {
        let slept: i32 = 0
        while (slept < everyMs) {
          const slice: i32 = everyMs - slept > 10 ? 10 : everyMs - slept
          pollWait(tick, ready, slice)
          slept += slice
          if (shmFd < 0) {
            shmFd = openFd(`${path}-shm`)
          }
          if (shmFd >= 0 && readAt(shmFd, shmHead, 0, 104, toI64(0)) === 104) {
            const mx: i64 = le32(shmHead, 16)
            const fl: i64 = le32(shmHead, 96)
            if (mx >= holdFrames && fl < mx) {
              break
            }
          }
        }
      }
    } else {
      pollWait(tick, ready, everyMs)
    }
    const t0: i64 = monotonicNanos()
    // One row: (busy, frames in the log, frames checkpointed).
    let frames: i64 = 0
    let filled: i64 = 0
    const r = passive.step()
    if (r.isOk() && r.value) {
      frames = passive.columnI64(1)
      filled = passive.columnI64(2)
    }
    const p = passive.reset()
    urgent = holdFrames > toI64(0) && frames >= holdFrames && filled < frames
    // A checkpoint that copied the whole log has synced the database file,
    // so its pages in the kernel's page cache are clean: dropped, they leave
    // the memory to the sockets instead of copies of pages the server's own
    // cache holds (`PAGE_DROP`, off by default: on the box it scored 230,000
    // against 285,000, and on the replica it doubled the checkpointer's disk
    // writes). Only the database here: the WAL's pages go
    // when the serving process cuts the file (`WAL_LIMIT_KIB`), since a WAL
    // frame is not a whole page and a write into a dropped page would read
    // it back from the disk first.
    if (pageDrop && dbFd >= 0 && p.isOk() && frames > toI64(0) && filled === frames) {
      if (posix_fadvise(dbFd, toI64(0), toI64(0), 4) === 0) {
        drops++
      }
    }
    // A log that is not started again every few seconds would keep every
    // frame ever written in the page cache, which the sockets need more.
    // Frames the checkpoint has copied are done with, and clean: it syncs the
    // log before it copies from it. Only whole pages of them are dropped.
    if (walDrop && p.isOk() && filled > toI64(0)) {
      if (walFd < 0) {
        walFd = openat(-100, `${path}-wal`, 0)
      }
      const upTo: i64 = ((toI64(32) + filled * WAL_FRAME) / toI64(4096)) * toI64(4096)
      if (upTo < walCut && walCut > WAL_KEEP) {
        walCut = WAL_KEEP
      }
      if (walFd >= 0 && upTo - walCut >= toI64(1048576) && posix_fadvise(walFd, walCut, upTo - walCut, 4) === 0) {
        walCut = upTo
      }
    }
    // Near the limit the database file is synced here, while writes go on, so
    // that the checkpoint they will wait for has little left to sync.
    if (holdFrames > toI64(0) && dbFd >= 0 && frames >= holdFrames - holdFrames / toI64(8) && frames - filled > toI64(0)) {
      fsync(dbFd)
    }
    const t1: i64 = monotonicNanos()
    nP++
    pNs += t1 - t0
    if (t1 - t0 > pMax) pMax = t1 - t0
    if (frames > maxFrames) maxFrames = frames
    if (stats && t1 - at >= toI64(10000) * toI64(1000000)) {
      const ms: i64 = toI64(1000000)
      console.log(`ckpt passive=${nP} ${pNs / ms}ms max=${pMax / ms}ms restart=${nR} ${rNs / ms}ms max=${rMax / ms}ms fail=${rFail} maxFrames=${maxFrames} stepMax=${sMax / ms}ms drops=${drops}`)
      sMax = 0
      nP = 0
      pNs = 0
      pMax = 0
      nR = 0
      rNs = 0
      rMax = 0
      rFail = 0
      maxFrames = 0
      at = t1
    }
    if (restarts && p.isOk() && frames >= restartFrames) {
      if (dbFd >= 0) {
        fsync(dbFd)
      }
      // One row: (1 when readers or a writer kept it from finishing, ...).
      let tries: i32 = 0
      let finished: boolean = false
      while (!finished && tries < 200) {
        const ts: i64 = monotonicNanos()
        const q = restart.step()
        if (monotonicNanos() - ts > sMax) sMax = monotonicNanos() - ts
        finished = q.isOk() && q.value && restart.columnI64(0) === toI64(0)
        const rr = restart.reset()
        finished = finished && rr.isOk()
        tries++
        if (!finished) {
          pollWait(tick, ready, 1)
        }
      }
      const t2: i64 = monotonicNanos()
      nR++
      rNs += t2 - t1
      if (t2 - t1 > rMax) rMax = t2 - t1
      if (!finished) {
        rFail++
      }
    }
  }
}

/**
 * The RESTART half of a split checkpointer (`CKPT_SPLIT`), at the serving
 * process's own priority. A RESTART holds the write lock while it copies the
 * log's last frames; run by the low-priority checkpointer on a saturated CPU
 * it was starved while holding it (2-3 s, the serving loop's writes waiting
 * on it). This process only reads the WAL index's header every `everyMs`:
 * `mxFrame`, the frames in the log, and `nBackfill`, those already copied
 * (read, never written; a torn read only moves the decision a poll). Once the
 * log holds `restartFrames` and the low-priority checkpointer has copied all
 * but `tailFrames` of it, or the log holds twice `restartFrames`, it syncs
 * the database file without the lock and runs the RESTART, which then copies
 * only that tail.
 */
const restarter = (path: string, everyMs: i32, restartFrames: i64, tailFrames: i64, stats: boolean): i32 => {
  const db = open(path, ["PRAGMA cache_size=16"])
  if (db === null) {
    return 1
  }
  const tick: i32 = pollCreate()
  const ready: i32[] = new Array<i32>(2)
  const dbFd: i32 = openat(-100, path, 0)
  const restart = db.prepare("PRAGMA wal_checkpoint(RESTART)").expect("checkpoint")
  db.exec("PRAGMA busy_timeout=0").expect("busy_timeout")
  const head: u8[] = new Array<u8>(104)
  let shm: i32 = -1
  let nR: i64 = 0
  let rNs: i64 = 0
  let rMax: i64 = 0
  let rFail: i64 = 0
  let at: i64 = monotonicNanos()
  while (true) {
    pollWait(tick, ready, everyMs)
    if (shm < 0) {
      shm = openFd(`${path}-shm`)
      if (shm < 0) {
        continue
      }
    }
    if (readAt(shm, head, 0, 104, toI64(0)) !== 104) {
      continue
    }
    // WalIndexHdr.mxFrame at byte 16; WalCkptInfo.nBackfill at byte 96, after
    // the header's two 48-byte copies (both in the machine's byte order).
    const mx: i64 = le32(head, 16)
    const filled: i64 = le32(head, 96)
    const t0: i64 = monotonicNanos()
    if (stats && t0 - at >= toI64(10000) * toI64(1000000)) {
      const ms: i64 = toI64(1000000)
      console.log(`rst restart=${nR} ${rNs / ms}ms max=${rMax / ms}ms fail=${rFail} frames=${mx} filled=${filled}`)
      nR = 0
      rNs = 0
      rMax = 0
      rFail = 0
      at = t0
    }
    if (mx < restartFrames || (mx - filled > tailFrames && mx < restartFrames * toI64(2))) {
      continue
    }
    if (dbFd >= 0) {
      fsync(dbFd)
    }
    const ts: i64 = monotonicNanos()
    let tries: i32 = 0
    let finished: boolean = false
    while (!finished && tries < 200) {
      const q = restart.step()
      finished = q.isOk() && q.value && restart.columnI64(0) === toI64(0)
      const rr = restart.reset()
      finished = finished && rr.isOk()
      tries++
      if (!finished) {
        pollWait(tick, ready, 1)
      }
    }
    const took: i64 = monotonicNanos() - ts
    nR++
    rNs += took
    if (took > rMax) rMax = took
    if (!finished) {
      rFail++
    }
  }
}

/** The unsigned 32-bit little-endian word at `b[at, at + 4)`. */
const le32 = (b: u8[], at: i32): i64 =>
  toI64(b[at]) | (toI64(b[at + 1]) << toI64(8)) | (toI64(b[at + 2]) << toI64(16)) | (toI64(b[at + 3]) << toI64(24))

export const main = (): i32 => {
  if (toI32(process.argv.length) === 2 && process.argv[1] === PROBE_ARG) {
    return probeRings()
  }
  const cfg = new ServerConfig()
  cfg.sqlitePath = getenv("SQLITE_PATH") ?? ""
  cfg.jwtSecret = getenv("JWT_SECRET") ?? ""
  if (cfg.sqlitePath.length === 0 || cfg.jwtSecret.length === 0) {
    console.log("feed: SQLITE_PATH and JWT_SECRET must be set")
    return 2
  }
  cfg.host = getenv("HOST") ?? "0.0.0.0"
  cfg.port = envInt("PORT", 3000)
  cfg.cursors = (getenv("CURSORS") ?? "1") !== "0"
  cfg.authorCursors = (getenv("AUTHOR_CURSORS") ?? "1") !== "0"
  cfg.likeSeek = (getenv("LIKE_SEEK") ?? "1") !== "0"
  cfg.oneTx = (getenv("ONE_TX") ?? "1") !== "0"
  cfg.trimMs = (getenv("TRIM_MS") ?? "15000") === "0" ? 0 : envInt("TRIM_MS", 15000)
  cfg.stamp = (getenv("STAMP") ?? "1") !== "0"
  cfg.postCursors = (getenv("POST_CURSORS") ?? "1") !== "0"
  cfg.authorAfter = (getenv("AUTHOR_AFTER") ?? "0") === "0" ? 0 : envInt("AUTHOR_AFTER", 0)
  cfg.idSlots = (getenv("ID_SLOTS") ?? "1") !== "0"
  cfg.stats = (getenv("STATS") ?? "0") === "1"
  cfg.batchMin = envInt("BATCH_MIN", 128)
  cfg.passRounds = envInt("PASS_ROUNDS", 1)
  cfg.acceptMax = (getenv("ACCEPT_MAX") ?? "0") === "0" ? 0 : envInt("ACCEPT_MAX", 0)
  cfg.exitAfterMs = envInt("EXIT_AFTER_MS", 0)
  cfg.lifoDepth = envInt("LIFO_DEPTH", 0)
  cfg.queueAlways = (getenv("QUEUE_ALWAYS") ?? "0") === "1"
  cfg.lifoAgeMs = envInt("LIFO_AGE_MS", 0)
  cfg.queueAgeMs = (getenv("QUEUE_AGE_MS") ?? "8000") === "0" ? 0 : envInt("QUEUE_AGE_MS", 8000)
  cfg.batchUs = (getenv("BATCH_US") ?? "2000") === "0" ? 0 : envInt("BATCH_US", 2000)
  cfg.batchMs = (getenv("BATCH_MS") ?? "1") === "0" ? 0 : envInt("BATCH_MS", 1)
  const mmapMib: i32 = envInt("MMAP_MIB", 0)
  // RING=0 keeps the descriptors. Otherwise a child probes for rings; the
  // workers fork after it, so every one listens the same way.
  const rings: boolean = (getenv("RING") ?? "1") !== "0" && ringsWork()
  const workers: i32 = envInt("WORKERS", rings ? 1 : 5)
  cfg.feedTail = workers === 1 && (getenv("FEED_TAIL") ?? "1") !== "0"
  cfg.walHoldFrames = workers === 1 && (getenv("WAL_HOLD_FRAMES") ?? "1") !== "0" ? toI64(envInt("WAL_HOLD_FRAMES", walFrameLimit(cfg.sqlitePath))) : toI64(0)
  cfg.walHoldMaxMs = envInt("WAL_HOLD_MAX_MS", 400)
  cfg.writeWinMs = workers === 1 ? envInt("WRITE_WIN_MS", 12) : 0
  cfg.keepReadMs = workers === 1 ? ((getenv("KEEP_READ_MS") ?? "20") === "0" ? 0 : envInt("KEEP_READ_MS", 20)) : 0
  cfg.slots = envInt("SLOTS", rings ? 350000 : 60000)
  // One process on rings keeps a 64 MiB page cache, which measured 2.4% less
  // CPU a request than 16 MiB; five on descriptors keep 16 MiB each.
  cfg.cacheKib = envInt("CACHE_KIB", rings ? 65536 : 16384)
  const prefork = new PreforkConfig()
  // When passive-only WAL restart (`walHoldFrames > 0`) is enabled, one low-
  // priority PASSIVE checkpointer is enough: past the soft watermark the
  // serving loop briefly holds writes (reads go on) until the checkpointer
  // backfills the last frames, and the next normal write restarts the WAL at
  // frame 1 without ever taking a RESTART checkpoint lock.
  const passiveRestart: boolean = cfg.walHoldFrames > toI64(0)
  const split: boolean = !passiveRestart && (getenv("CKPT_SPLIT") ?? "1") !== "0"
  prefork.workers = workers + (split ? 2 : 1)
  prefork.restart = false
  // The checkpointer starts the log again once it holds `restartFrames`. A
  // serving process's own autocheckpoint is only a backstop, kept well above
  // that: one that fires runs inside a commit, syncing the log and the
  // database in the serving loop (measured 100-450 ms a commit when it sat at
  // RESTART_FRAMES).
  const restartFrames: i32 = envInt("RESTART_FRAMES", 16384)
  // With a log that may grow to `walHoldFrames` it sits a quarter above that.
  const soft: i32 = toI32(cfg.walHoldFrames)
  const backstop: i32 = 4 * restartFrames > soft + soft / 4 ? 4 * restartFrames : soft + soft / 4
  const autocheckpoint: i32 = envInt("AUTOCHECKPOINT", backstop)
  const index: i32 = preforkWith(process.argv, prefork)
  if (index < 0) {
    return index === PREFORK_STOPPED ? 0 : 1
  }
  if (index === workers) {
    return checkpointer(cfg.sqlitePath, envInt("CHECKPOINT_MS", 2000), toI64(restartFrames), envInt("CHECKPOINT_NICE", 10), (getenv("STATS") ?? "0") === "1", !split && !passiveRestart, cfg.walHoldFrames, (getenv("PAGE_DROP") ?? "0") === "1", (getenv("WAL_DROP") ?? "1") !== "0")
  }
  if (split && index === workers + 1) {
    return restarter(cfg.sqlitePath, envInt("RESTART_POLL_MS", 50), toI64(restartFrames), toI64(envInt("TAIL_FRAMES", 1024)), (getenv("STATS") ?? "0") === "1")
  }
  // WAL with synchronous=NORMAL: a commit is in the log before it is
  // answered (rule 6). busy_timeout=0: a group that finds the write lock
  // taken waits for the next pass instead of sleeping in SQLite.
  // journal_size_limit: the first commit after the log starts again cuts the
  // WAL file to this size, which takes its pages out of the kernel's page
  // cache and gives its space back (`WAL_LIMIT_KIB`; -1 keeps the file whole).
  const walLimit: i64 = (getenv("WAL_LIMIT_KIB") ?? "") === "-1"
    ? toI64(-1)
    : (getenv("WAL_LIMIT_KIB") ?? "") === "0" ? toI64(0) : toI64(envInt("WAL_LIMIT_KIB", 65536)) * toI64(1024)
  const db = open(cfg.sqlitePath, [
    `PRAGMA journal_size_limit=${walLimit}`,
    "PRAGMA journal_mode=WAL",
    "PRAGMA synchronous=NORMAL",
    "PRAGMA busy_timeout=0",
    `PRAGMA cache_size=-${cfg.cacheKib}`,
    "PRAGMA temp_store=MEMORY",
    `PRAGMA mmap_size=${toI64(mmapMib) * 1048576}`,
    `PRAGMA wal_autocheckpoint=${autocheckpoint}`,
  ])
  if (db === null) {
    return 1
  }
  // One listener: Nish 0.54.0's NET_LISTEN_RING_SPREAD (eight SO_REUSEPORT
  // listeners) admits a ramp's whole burst at once and measured worse tails
  // on a replica of the box (README.md).
  const ringFlags: i32 = NET_LISTEN_RING | NET_LISTEN_RING_WIDE
  const listener: i32 = tcpListenFlags(cfg.host, cfg.port, 4096, rings ? LISTEN_FLAGS | ringFlags : LISTEN_FLAGS)
  if (listener < 0) {
    console.log(`feed: cannot listen on ${cfg.host}:${cfg.port} (${listener})`)
    return 1
  }
  // Accepted sockets inherit the listener's options. A fixed receive buffer
  // (`RCVBUF` bytes; Linux keeps twice that) bounds each connection's socket
  // memory; the size is from runs on the benchmark box (README.md).
  // `QUICKACK=0` lets the kernel carry an ACK on the response rather than
  // send it alone.
  const rcvbuf: i32 = (getenv("RCVBUF") ?? "16384") === "0" ? 0 : envInt("RCVBUF", 16384)
  if (rcvbuf > 0) {
    netSetOption(listener, NET_SO_RCVBUF, rcvbuf)
  }
  if ((getenv("QUICKACK") ?? "0") === "0") {
    netSetOption(listener, NET_TCP_QUICKACK, 0)
  }
  // Pre-allocate 5 x 65,535-slot rings (327,675 slots) at startup so crossing
  // 262,140 connections during the 60 s ramp never stalls accept() on
  // io_uring_setup + io_uring_register_files (without allocating an empty 6th ring).
  const ringReserve: i32 = (getenv("RING_RESERVE") ?? "327000") === "0" ? 0 : envInt("RING_RESERVE", 327000)
  if (rings && ringReserve > 0) {
    netSetOption(listener, NET_RING_RESERVE, ringReserve)
  }
  if (index === 0) {
    const kind: string = rings && netRingState() === 1 ? "io_uring slots" : "descriptors"
    console.log(`feed: ${workers} workers on ${cfg.host}:${cfg.port}, ${cfg.slots} connections each in ${kind}`)
  }
  return new FeedServer(cfg, listener, db).run()
}
