# SQLite through its C API (build/libjr.so = the pinned amalgamation), plus the read-backend interface.

const LIBJR = normpath(joinpath(@__DIR__, "..", "build", "libjr.so"))

const CKPT_PAGES = 1000     # WAL size that wakes the checkpoint thread (SQLite's autocheckpoint default)
# The WAL checkpoint settings below come as one set (nish-std-amritk #606, via julia-iouring_btree-amanica;
# PLAN 12.5): at 280k users p99 39/46/56 vs 1361/59/86 ms, at 310k 76 vs 380 ms (interleaved 5-minute pairs).
# Each env var is for dev A/B only.
# Tail holds (csrc/shim.c ck_tail): once the WAL has TAIL_MIN pages, the checkpoint thread keeps copying while
# writes go on until no more than TAIL_PAGES are left, then holds writes while it copies that tail and the WAL
# restarts: a short hold instead of a long one that waits for the whole backlog. JR_TAIL_PAGES=0: off.
const TAIL_PAGES = parse(Int, let value = get(ENV, "JR_TAIL_PAGES", ""); isempty(value) ? "1024" : value end)
const TAIL_MIN = parse(Int, let value = get(ENV, "JR_TAIL_MIN", ""); isempty(value) ? "16384" : value end)
# The cap: at this WAL size writes wait until the checkpoint has caught up, tail or not (JR_HOLD_PAGES=0: never).
const HOLD_PAGES = parse(Int, let value = get(ENV, "JR_HOLD_PAGES", ""); isempty(value) ? "32768" : value end)
# Every connection opens with SQLite's unix-excl VFS: the WAL index in process memory, no -shm file, no file
# locks per transaction (JR_VFS=default: SQLite's default VFS). The checkpoint thread runs at nice 19, so on
# one CPU its copies wait for the event loop (JR_CKNICE=0: unchanged). Both from rust-iouring-kensac #264.
const VFS = let value = get(ENV, "JR_VFS", ""); isempty(value) ? "unix-excl" : value == "default" ? "" : value end
const CKNICE = parse(Int, let value = get(ENV, "JR_CKNICE", ""); isempty(value) ? "19" : value end)
# WAL-write coalescing (csrc/shim.c jr_walcoal_register; idea: ficshscript-iouring-32bitx64bit, nish-std-amritk
# #607): the event loop's connection opens with "jr-wal" over VFS, which writes a commit's WAL frames with one
# pwrite instead of two a frame. Off: same CPU per request at 240k, p99 slightly lower in each of 5 pairs, uncapped
# and with the disk at 20 MB/s, never by much (PLAN 13.1, 13.11). JR_WALCOAL=on: dev A/B only (dev/ct.sh WALCOAL=on).
const WALCOAL = get(ENV, "JR_WALCOAL", "") == "on"
const SQLITE_ROW = Cint(100)
const SQLITE_DONE = Cint(101)

const DB = Ref{Ptr{Cvoid}}(C_NULL)
const ST_HEALTH = Ref{Ptr{Cvoid}}(C_NULL)
const ST_FEED = Ref{Ptr{Cvoid}}(C_NULL)
const ST_POST = Ref{Ptr{Cvoid}}(C_NULL)
const ST_EXISTS = Ref{Ptr{Cvoid}}(C_NULL)
const ST_INSERT_POST = Ref{Ptr{Cvoid}}(C_NULL)
const ST_INSERT_LIKE = Ref{Ptr{Cvoid}}(C_NULL)
const ST_FEED_IDS = Ref{Ptr{Cvoid}}(C_NULL)
const ST_FEED_RANGE = Ref{Ptr{Cvoid}}(C_NULL)
const ST_FEED_LIKES = Ref{Ptr{Cvoid}}(C_NULL)
const FEED_COUNTS = zeros(Int, 20)
# GET /feed by range scans when the 20 newest posts have contiguous ids (see feed!). JR_FEED=plain: always
# the single query, for dev A/B.
const FEED_RANGE = get(ENV, "JR_FEED", "") != "plain"
const ST_BEGIN = Ref{Ptr{Cvoid}}(C_NULL)
const ST_COMMIT = Ref{Ptr{Cvoid}}(C_NULL)

# Group commit (io_uring only): the writes of one event-loop pass share one transaction, committed before the
# loop next submits to the kernel, so every reply waits for its commit (rule 6). JR_GROUP=off: one commit per
# write, for dev A/B.
const GROUP = get(ENV, "JR_GROUP", "") != "off"
const GROUP_ON = Ref(false)         # set by the transport that commits before it submits
const IN_TXN = Ref(false)
const TXN_WRITES = Ref(false)       # the open transaction has written (else it only reads)
# Reads share the pass's transaction too (PLAN 8.2; idea from crystal-epoll-faustinoaq and
# rust-epoll-scooter1337): one WAL read lock and snapshot per pass instead of one per statement, ~3 per
# GET /feed. dev/feedbench.jl, 64 feeds per transaction: 18-20 -> 12-13 us per feed. Each request still runs
# its own queries (rule 5). JR_READTXN=off: one autocommit read transaction per statement, for dev A/B.
const READ_TXN = get(ENV, "JR_READTXN", "") != "off"

const POST_SELECT = """
SELECT p.id, p.body, p.created_at, u.username,
       (SELECT count(*) FROM likes l WHERE l.post_id = p.id)
  FROM posts p JOIN users u ON u.id = p.user_id"""

db_errmsg() = unsafe_string(ccall((:sqlite3_errmsg, LIBJR), Cstring, (Ptr{Cvoid},), DB[]))

function db_exec(sql::String)
    rc = ccall((:sqlite3_exec, LIBJR), Cint, (Ptr{Cvoid}, Cstring, Ptr{Cvoid}, Ptr{Cvoid}, Ptr{Cvoid}),
        DB[], sql, C_NULL, C_NULL, C_NULL)
    rc == 0 || error("sqlite: $sql: $(db_errmsg())")
end

function db_prepare(sql::String)
    stmt_ref = Ref{Ptr{Cvoid}}(C_NULL)
    rc = ccall((:sqlite3_prepare_v3, LIBJR), Cint,
        (Ptr{Cvoid}, Cstring, Cint, Cuint, Ref{Ptr{Cvoid}}, Ptr{Cvoid}), DB[], sql, -1, 0x01, stmt_ref, C_NULL)
    rc == 0 || error("sqlite prepare: $sql: $(db_errmsg())")
    stmt_ref[]
end

function db_open(path::String)
    isempty(VFS) || ccall((:jr_set_vfs, LIBJR), Cvoid, (Cstring,), VFS)
    open_vfs = VFS
    if WALCOAL
        rc = ccall((:jr_walcoal_register, LIBJR), Cint, (Ptr{UInt8},), isempty(VFS) ? Ptr{UInt8}(C_NULL) : pointer(VFS))
        rc == 0 || error("jr-wal VFS: cannot register over " * VFS)
        open_vfs = "jr-wal"
        logln("sqlite: WAL writes coalesced (jr-wal over " * VFS * ")")
    end
    db_ref = Ref{Ptr{Cvoid}}(C_NULL)
    rc = GC.@preserve open_vfs ccall((:sqlite3_open_v2, LIBJR), Cint, (Cstring, Ref{Ptr{Cvoid}}, Cint, Ptr{UInt8}),
        path, db_ref, 0x00000002 | 0x00008000, isempty(open_vfs) ? Ptr{UInt8}(C_NULL) : pointer(open_vfs))   # READWRITE | NOMUTEX
    DB[] = db_ref[]
    rc == 0 || error("sqlite open $path: $(db_errmsg())")
    db_exec("PRAGMA journal_mode=WAL")
    db_exec("PRAGMA synchronous=NORMAL")
    db_exec("PRAGMA busy_timeout=5000")
    db_exec("PRAGMA cache_size=-65536")
    # No mmap (fsharp-kestrel-delneg): pages through SQLite's own cache. At 200k users ~4 points less CPU at
    # the same request rate than a 256 MB map (PLAN 8.15).
    db_exec("PRAGMA mmap_size=0")
    db_exec("PRAGMA temp_store=MEMORY")
    # dev A/B only (dev/ct.sh PRAGMAS=): extra statements after the defaults, e.g. "PRAGMA mmap_size=0".
    extra = get(ENV, "JR_PRAGMAS", "")
    isempty(extra) || db_exec(extra)
    ST_HEALTH[] = db_prepare("SELECT 1")
    ST_FEED[] = db_prepare(POST_SELECT * " ORDER BY p.created_at DESC, p.id DESC LIMIT 20")
    ST_FEED_IDS[] = db_prepare("SELECT id FROM posts ORDER BY created_at DESC, id DESC LIMIT 20")
    ST_FEED_RANGE[] = db_prepare("""SELECT p.id, p.body, p.created_at, u.username
        FROM posts p JOIN users u ON u.id = p.user_id WHERE p.id BETWEEN ?1 AND ?2 ORDER BY p.id DESC""")
    ST_FEED_LIKES[] = db_prepare("SELECT post_id, count(*) FROM likes WHERE post_id BETWEEN ?1 AND ?2 GROUP BY post_id")
    ST_POST[] = db_prepare(POST_SELECT * " WHERE p.id = ?1")
    ST_EXISTS[] = db_prepare("SELECT 1 FROM posts WHERE id = ?1")
    ST_INSERT_POST[] = db_prepare("INSERT INTO posts (user_id, body) VALUES (?1, ?2) RETURNING id, created_at")
    ST_INSERT_LIKE[] = db_prepare("INSERT INTO likes (user_id, post_id) VALUES (?1, ?2) ON CONFLICT (user_id, post_id) DO NOTHING")
    ST_BEGIN[] = db_prepare("BEGIN")
    ST_COMMIT[] = db_prepare("COMMIT")
    nothing
end

# Before a read: opens the pass's transaction (deferred: a read lock at the first statement). If BEGIN
# fails, the reads run in autocommit as before.
@inline function read_begin!()
    (READ_TXN && GROUP_ON[] && !IN_TXN[]) || return
    rc = step(ST_BEGIN[])
    reset(ST_BEGIN[])
    rc == SQLITE_DONE && (IN_TXN[] = true; TXN_WRITES[] = false)
    nothing
end

# Ends a transaction that has only read. Should COMMIT fail, ROLLBACK, so that no stale snapshot outlives
# the pass.
function end_read!()
    IN_TXN[] = false
    ccall((:sqlite3_get_autocommit, LIBJR), Cint, (Ptr{Cvoid},), DB[]) == 0 || return
    rc = step(ST_COMMIT[])
    reset(ST_COMMIT[])
    rc == SQLITE_DONE || db_exec("ROLLBACK")
    nothing
end

# Before a write: opens the pass's transaction when grouping. false on a database error.
# A transaction that has only read is ended first and a new one begun: upgrading an old read snapshot to a
# write fails (SQLITE_BUSY_SNAPSHOT) if the checkpoint thread's connection wrote since (its WAL restart).
@inline function txn_begin!()
    GROUP_ON[] || return true
    if IN_TXN[]
        TXN_WRITES[] && return true
        end_read!()
    end
    rc = step(ST_BEGIN[])
    reset(ST_BEGIN[])
    rc == SQLITE_DONE || return false
    IN_TXN[] = true
    TXN_WRITES[] = true
    true
end

# Commits the open transaction. Replies already written claim these rows, so if the commit fails (or an
# error rolled the transaction back early) the process stops before submitting them: no reply then claims a
# write that isn't committed.
function txn_commit!()
    @dbg t0 = time_ns()
    TXN_WRITES[] || return end_read!()     # only reads: nothing for a reply to wait for
    IN_TXN[] = false
    TXN_WRITES[] = false
    ccall((:sqlite3_get_autocommit, LIBJR), Cint, (Ptr{Cvoid},), DB[]) == 0 ||
        error("group commit: the transaction was rolled back: $(db_errmsg())")
    rc = step(ST_COMMIT[])
    reset(ST_COMMIT[])
    rc == SQLITE_DONE || error("group commit failed: $(db_errmsg())")
    WWIN_NS > 0 && (LAST_WCOMMIT[] = time_ns())
    @dbg MAX_WRITE_NS[] = max(MAX_WRITE_NS[], time_ns() - t0)
    nothing
end

# Checkpoints on a background thread (csrc/shim.c): on a real disk they blocked the event loop ~65% of the
# time. Only for a transport that can hold writes (io_uring): otherwise the WAL would grow without limit, so
# epoll keeps SQLite's automatic checkpoint. JR_CKPT=auto forces that too (dev A/B only).
function ckpt_start(path::String)
    get(ENV, "JR_CKPT", "") == "auto" && return false
    restart = get(ENV, "JR_RESTART", "") == "loop" ? 0 : 1   # dev A/B only: who restarts the WAL after a hold
    TAIL_PAGES > 0 && ccall((:jr_ckpt_set_tail, LIBJR), Cvoid, (Cint, Cint), TAIL_PAGES, TAIL_MIN)
    CKNICE != 0 && ccall((:jr_ckpt_set_nice, LIBJR), Cvoid, (Cint,), CKNICE)
    rc = ccall((:jr_ckpt_start, LIBJR), Cint, (Ptr{Cvoid}, Cstring, Cint, Cint, Cint), write_db(), path, CKPT_PAGES, HOLD_PAGES, restart)
    rc == 0 || error("checkpoint thread: sqlite error $rc")
    true
end
# Write window (idea: fsharp-kestrel-delneg #437): POSTs also wait while the last write commit is under
# WWIN_NS old, so the waiting ones share one commit: hot pages reach the WAL once per window, not once per
# pass. Under a 20 MB/s disk cap at 220k: WAL bytes -10-15%, hold time -30%, p99 614-3596 -> 364-470 ms,
# CPU 59-80 -> 57% (PLAN 9.8). Reads never wait. JR_WWIN_MS: dev A/B only (dev/ct.sh WWIN_MS=; 0: off).
const WWIN_NS = let value = get(ENV, "JR_WWIN_MS", ""); isempty(value) ? 20_000_000 : 1_000_000 * parse(Int, value) end
const LAST_WCOMMIT = Ref{UInt64}(0)
@inline write_hold() = ccall((:jr_ckpt_hold, LIBJR), Cint, ()) != 0 ||
    (WWIN_NS > 0 && time_ns() - LAST_WCOMMIT[] < WWIN_NS)

@inline step(st::Ptr{Cvoid}) = ccall((:sqlite3_step, LIBJR), Cint, (Ptr{Cvoid},), st)
@inline reset(st::Ptr{Cvoid}) = ccall((:sqlite3_reset, LIBJR), Cint, (Ptr{Cvoid},), st)
@inline bind_int(st::Ptr{Cvoid}, param::Int, value::Int) =
    ccall((:sqlite3_bind_int64, LIBJR), Cint, (Ptr{Cvoid}, Cint, Int64), st, param, value)
@inline bind_text(st::Ptr{Cvoid}, param::Int, text::Ptr{UInt8}, len::Int) =   # SQLITE_STATIC: text outlives the step
    ccall((:sqlite3_bind_text, LIBJR), Cint, (Ptr{Cvoid}, Cint, Ptr{UInt8}, Cint, Ptr{Cvoid}), st, param, text, len, C_NULL)
@inline col_int(st::Ptr{Cvoid}, col::Int) = Int(ccall((:sqlite3_column_int64, LIBJR), Int64, (Ptr{Cvoid}, Cint), st, col))
@inline col_text(st::Ptr{Cvoid}, col::Int) = ccall((:sqlite3_column_text, LIBJR), Ptr{UInt8}, (Ptr{Cvoid}, Cint), st, col)
@inline col_bytes(st::Ptr{Cvoid}, col::Int) = Int(ccall((:sqlite3_column_bytes, LIBJR), Cint, (Ptr{Cvoid}, Cint), st, col))
@inline db_changes() = Int(ccall((:sqlite3_changes, LIBJR), Cint, (Ptr{Cvoid},), DB[]))

# Post object {"id":..,"body":..,"created_at":..,"author":..,"like_count":..}: one capacity check for the whole
# row, then the pointer-level writers (src/buf.jl; julia-iouring_btree-amanica's put_jrow!).
function put_row!(buf::Buf, id::Int, body::Ptr{UInt8}, body_len::Int, created::Ptr{UInt8}, created_len::Int,
                  author::Ptr{UInt8}, author_len::Int, likes::Int)
    reserve!(buf, 6 * (body_len + created_len + author_len) + 120)
    data = buf.data
    GC.@preserve data begin
        start = pointer(data, buf.len + 1)
        dst = wlit(start, "{\"id\":")
        dst = wint(dst, id)
        dst = wlit(dst, ",\"body\":")
        dst = wjson(dst, body, body_len)
        dst = wlit(dst, ",\"created_at\":")
        dst = wjson(dst, created, created_len)
        dst = wlit(dst, ",\"author\":")
        dst = wjson(dst, author, author_len)
        dst = wlit(dst, ",\"like_count\":")
        dst = wint(dst, likes)
        unsafe_store!(dst, UInt8('}'))
        buf.len += Int(dst + 1 - start)
    end
    nothing
end

# Post object from a row whose columns 0-3 are id, body, created_at, author; likes given.
@inline function put_post_cols!(buf::Buf, st::Ptr{Cvoid}, likes::Int)
    body = col_text(st, 1); body_len = col_bytes(st, 1)        # text before bytes, as the SQLite docs recommend
    created = col_text(st, 2); created_len = col_bytes(st, 2)
    author = col_text(st, 3); author_len = col_bytes(st, 3)
    put_row!(buf, col_int(st, 0), body, body_len, created, created_len, author, author_len, likes)
end

# Post object from a POST_SELECT row (column 4: like_count).
put_post_row!(buf::Buf, st::Ptr{Cvoid}) = put_post_cols!(buf, st, col_int(st, 4))

# ---- reads, through SQLite's public API only (prepared statements). Each writes response JSON straight into buf. ----

abstract type ReadBackend end
struct SqlBackend <: ReadBackend end

# {"posts":[...]} -> true, or false on a database error.
#
# Fast path: the 20 newest ids come from the covering index (created_at DESC, id DESC). Usually they are
# hi, hi-1, ..., hi-19 (ids and created_at both grow with each insert); then the same posts in the same order
# are `id BETWEEN hi-19 AND hi ORDER BY id DESC`, and their like counts one range scan of likes_post_id_idx:
# 1 descent instead of 20 for the counts. Measured (dev/feedbench.jl, WAL of 7.5k-15k frames): 25-31 ->
# 18-20 us per feed, same JSON. Otherwise, or if a row is missing, the plain query. All three statements
# read the same data: only this thread writes, and not in between.
function feed!(::SqlBackend, buf::Buf)
    read_begin!()
    FEED_RANGE || return feed_plain!(buf)
    ids = ST_FEED_IDS[]
    hi = -1; nids = 0
    while true
        rc = step(ids)
        rc == SQLITE_ROW || (reset(ids); rc == SQLITE_DONE || return false; break)
        id = col_int(ids, 0)
        nids == 0 && (hi = id)
        id == hi - nids || (reset(ids); return feed_plain!(buf))
        nids += 1
    end
    nids == 20 || return feed_plain!(buf)
    lo = hi - 19
    fill!(FEED_COUNTS, 0)
    st = ST_FEED_LIKES[]
    bind_int(st, 1, lo); bind_int(st, 2, hi)
    while true
        rc = step(st)
        rc == SQLITE_ROW || (reset(st); rc == SQLITE_DONE || return false; break)
        @inbounds FEED_COUNTS[col_int(st, 0) - lo + 1] = col_int(st, 1)
    end
    st = ST_FEED_RANGE[]
    bind_int(st, 1, lo); bind_int(st, 2, hi)
    start = buf.len
    putstr!(buf, "{\"posts\":[")
    nrows = 0
    while true
        rc = step(st)
        rc == SQLITE_ROW || (reset(st); rc == SQLITE_DONE || return false; break)
        nrows > 0 && pushb!(buf, UInt8(','))
        id = col_int(st, 0)
        @inbounds put_post_cols!(buf, st, FEED_COUNTS[id - lo + 1])
        nrows += 1
    end
    nrows == 20 || (buf.len = start; return feed_plain!(buf))
    putstr!(buf, "]}")
    true
end

function feed_plain!(buf::Buf)
    read_begin!()
    st = ST_FEED[]
    putstr!(buf, "{\"posts\":[")
    first = true
    while true
        rc = step(st)
        rc == SQLITE_ROW || (reset(st); return rc == SQLITE_DONE && (putstr!(buf, "]}"); true))
        first || pushb!(buf, UInt8(','))
        first = false
        put_post_row!(buf, st)
    end
end

# {"post":{...}} -> 1 found, 0 not found, -1 error.
function post!(::SqlBackend, buf::Buf, id::Int)
    read_begin!()
    st = ST_POST[]
    bind_int(st, 1, id)
    rc = step(st)
    if rc == SQLITE_ROW
        putstr!(buf, "{\"post\":")
        put_post_row!(buf, st)
        pushb!(buf, UInt8('}'))
        reset(st)
        return 1
    end
    reset(st)
    rc == SQLITE_DONE ? 0 : -1
end

# 1 exists, 0 not found, -1 error.
function post_exists(::SqlBackend, id::Int)
    read_begin!()
    st = ST_EXISTS[]
    bind_int(st, 1, id)
    rc = step(st)
    reset(st)
    rc == SQLITE_ROW ? 1 : rc == SQLITE_DONE ? 0 : -1
end

const READ = SqlBackend()

# ---- writes (always SQL) ----

# {"post":{...}} for a new post: created_at, body and author as (pointer, length).
function put_post_created!(buf::Buf, id::Int, created::Ptr{UInt8}, created_len::Int, text::Ptr{UInt8}, text_len::Int,
                           author::Ptr{UInt8}, author_len::Int)
    putstr!(buf, "{\"post\":")
    put_row!(buf, id, text, text_len, created, created_len, author, author_len, 0)
    pushb!(buf, UInt8('}'))
end

# Inserts a post and writes {"post":{...}}. Returns false on a database error.
function create_post!(buf::Buf, uid::Int, text::Ptr{UInt8}, text_len::Int, author::Buf)
    @dbg t0 = time_ns()
    txn_begin!() || return false
    st = ST_INSERT_POST[]
    bind_int(st, 1, uid)
    bind_text(st, 2, text, text_len)
    rc = step(st)
    if rc != SQLITE_ROW
        reset(st)
        return false
    end
    created = col_text(st, 1)
    GC.@preserve author put_post_created!(buf, col_int(st, 0), created, col_bytes(st, 1), text, text_len,
        pointer(author.data), author.len)
    rc = step(st)                   # run to completion: the autocommit happens here
    reset(st)
    @dbg MAX_WRITE_NS[] = max(MAX_WRITE_NS[], time_ns() - t0)
    rc == SQLITE_DONE
end

const MAX_WRITE_NS = Ref(UInt64(0))     # --debug: longest single write on the event loop in this stats window

# 1 new like, 2 already liked, -1 error.
function insert_like(uid::Int, pid::Int)
    @dbg t0 = time_ns()
    txn_begin!() || return -1
    st = ST_INSERT_LIKE[]
    bind_int(st, 1, uid)
    bind_int(st, 2, pid)
    rc = step(st)
    reset(st)
    @dbg MAX_WRITE_NS[] = max(MAX_WRITE_NS[], time_ns() - t0)
    rc == SQLITE_DONE || return -1
    db_changes() == 1 ? 1 : 2
end

# ---- writer thread (io_uring only; csrc/shim.c) ----
# POSTs are validated on the event loop, then queued in a batch that the writer thread commits on its own
# connection; their replies are written when it signals the batch done (uring.jl). One batch is in flight
# while the next one fills. Off by default (PLAN 5.9: a draw against group commit on the loop, +3-4 points of
# CPU); JR_WRITER=on turns it on, for dev A/B.

const WRITER = get(ENV, "JR_WRITER", "") == "on"
const W_ON = Ref(false)             # set by the transport that runs the writer
const DEFER = 0                     # handler status: the reply waits for the writer

struct WJob                         # jr_job in csrc/shim.c
    kind::Int64                     # 1 post, 2 like
    uid::Int64
    pid::Int64
    off::Int64                      # post body in the batch's bytes (0-based)
    len::Int64
    id::Int64                       # out: new post id
    rc::Int32                       # out: post 1; like 1 new, 2 already liked; -1 error
    tlen::Int32                     # out: created_at
    ts::NTuple{32,UInt8}
end
const WJOB_TS = 56                  # byte offset of ts
const WJOB_TS0 = ntuple(_ -> 0x00, 32)

mutable struct WBatch
    njobs::Int
    jobs::Vector{WJob}
    bytes::Buf                      # post bodies and their authors
    aoff::Vector{Int}               # author in bytes (0-based)
    alen::Vector{Int}
    ring::Vector{Int}               # the connection to answer
    slot::Vector{Int}
    gen::Vector{UInt32}
    ka::Vector{Bool}
end
WBatch() = WBatch(0, Vector{WJob}(undef, 1024), Buf(1 << 20), zeros(Int, 1024), zeros(Int, 1024),
    zeros(Int, 1024), zeros(Int, 1024), zeros(UInt32, 1024), fill(false, 1024))
const WB = Ref{WBatch}()            # filling
const WB_FLY = Ref{WBatch}()        # with the writer thread
const W_BUSY = Ref(false)
const W_EFD = Ref{Cint}(-1)

function w_start(path::String)
    WRITER || return false
    fd = ccall((:jr_w_start, LIBJR), Cint, (Cstring,), path)
    fd >= 0 || error("writer thread: failed to start")
    W_EFD[] = fd
    WB[] = WBatch(); WB_FLY[] = WBatch()
    W_ON[] = true
    true
end
# The connection that commits: the checkpoint thread's WAL hook goes on it.
write_db() = W_ON[] ? ccall((:jr_w_db, LIBJR), Ptr{Cvoid}, ()) : DB[]

function w_grow!(batch::WBatch)
    capacity = 2 * length(batch.jobs)
    resize!(batch.jobs, capacity); resize!(batch.aoff, capacity); resize!(batch.alen, capacity)
    resize!(batch.ring, capacity); resize!(batch.slot, capacity); resize!(batch.gen, capacity); resize!(batch.ka, capacity)
    nothing
end

# Queues a job; the transport then fills in the connection (w_conn!).
function w_add!(kind::Int, uid::Int, pid::Int, text::Ptr{UInt8}, text_len::Int, author::Buf)
    batch = WB[]
    batch.njobs == length(batch.jobs) && w_grow!(batch)
    job = batch.njobs += 1
    off = batch.bytes.len
    putraw!(batch.bytes, text, text_len)
    @inbounds batch.aoff[job] = batch.bytes.len
    @inbounds batch.alen[job] = author.len
    putbuf!(batch.bytes, author)
    @inbounds batch.jobs[job] = WJob(kind, uid, pid, off, text_len, 0, Int32(0), Int32(0), WJOB_TS0)
    DEFER
end
w_add_post!(uid::Int, text::Ptr{UInt8}, text_len::Int, author::Buf) = w_add!(1, uid, 0, text, text_len, author)
w_add_like!(uid::Int, pid::Int) = w_add!(2, uid, pid, Ptr{UInt8}(C_NULL), 0, EMPTY_BUF)
const EMPTY_BUF = Buf(0)

@inline function w_conn!(ring::Int, slot::Int, gen::UInt32, ka::Bool)
    batch = WB[]; job = batch.njobs
    @inbounds (batch.ring[job] = ring; batch.slot[job] = slot; batch.gen[job] = gen; batch.ka[job] = ka)
    nothing
end

# Hands the filling batch to the writer if it is idle.
function w_kick!()
    (W_BUSY[] || WB[].njobs == 0) && return nothing
    batch = WB[]; WB[] = WB_FLY[]; WB_FLY[] = batch
    W_BUSY[] = true
    GC.@preserve batch ccall((:jr_w_submit, LIBJR), Cvoid, (Ptr{WJob}, Clong, Ptr{UInt8}), batch.jobs, batch.njobs, batch.bytes.data)
    nothing
end

# Reply body for job `job` of a finished batch; returns the status.
function w_reply!(body::Buf, batch::WBatch, job::Int)
    done = @inbounds batch.jobs[job]
    reset!(body)
    done.rc < 0 && return err!(body, 500, "internal server error")
    if done.kind == 1
        bytes = pointer(batch.bytes.data)
        GC.@preserve batch put_post_created!(body, Int(done.id), Ptr{UInt8}(pointer(batch.jobs, job)) + WJOB_TS, Int(done.tlen),
            bytes + done.off, Int(done.len), bytes + batch.aoff[job], batch.alen[job])
        return 201
    end
    put_like!(body, Int(done.rc), Int(done.pid))
end

function health_ok()
    st = ST_HEALTH[]
    rc = step(st)
    reset(st)
    rc == SQLITE_ROW
end
