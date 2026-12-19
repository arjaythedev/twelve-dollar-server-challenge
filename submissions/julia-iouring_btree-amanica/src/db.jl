# SQLite through its C API (build/libjr.so = the pinned amalgamation), plus the read-backend interface.

const LIBJR = normpath(joinpath(@__DIR__, "..", "build", "libjr.so"))

const CKPT_PAGES = 1000     # WAL size that wakes the checkpoint thread (SQLite's autocheckpoint default)
# WAL size at which writes wait until the checkpoint has caught up: 128 MB, only a cap behind the tail holds
# below (nish-std-amritk #606: 32,768; before them 15,000 as in fsharp-kestrel-delneg).
# JR_HOLD_PAGES overrides it for dev A/B (0: never hold).
const HOLD_PAGES = parse(Int, let env_value = get(ENV, "JR_HOLD_PAGES", ""); isempty(env_value) ? "32768" : env_value end)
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
# Reads through SQLite's own B-tree functions (csrc/btree.c), the default of this entry. JR_BACKEND=sql:
# the prepared statements of julia-iouring-amanica instead, for dev A/B.
const BTREE = get(ENV, "JR_BACKEND", "") != "sql"
# Closes the B-tree cursors: before every COMMIT/ROLLBACK of the loop's connection.
@inline bt_close() = (BTREE && ccall((:jr_bt_close, LIBJR), Cvoid, ()); nothing)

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
    pp = Ref{Ptr{Cvoid}}(C_NULL)
    rc = ccall((:sqlite3_prepare_v3, LIBJR), Cint,
        (Ptr{Cvoid}, Cstring, Cint, Cuint, Ref{Ptr{Cvoid}}, Ptr{Cvoid}), DB[], sql, -1, 0x01, pp, C_NULL)
    rc == 0 || error("sqlite prepare: $sql: $(db_errmsg())")
    pp[]
end

# SQLite's VFS for every connection (csrc/shim.c jr_set_vfs): unix-excl unless JR_VFS says otherwise
# (dev A/B only; dev/ct.sh VFS=default for SQLite's default VFS).
const VFS = let env_value = get(ENV, "JR_VFS", ""); isempty(env_value) ? "unix-excl" : env_value == "default" ? "" : env_value end
# The checkpoint thread's nice value (JR_CKNICE: dev A/B only, dev/ct.sh CKNICE=0; default 19).
# Tail holds (csrc/shim.c ck_tail): frames left after a checkpoint at or below which writes are held for the
# rest; 1,024 by default (nish-std-amritk #606), with JR_TAIL_MIN=16384 in csrc/shim.c. JR_TAIL_PAGES: dev A/B
# only (dev/ct.sh TAIL_PAGES=0: off, only the HOLD_PAGES holds).
const TAIL_PAGES = let env_value = get(ENV, "JR_TAIL_PAGES", ""); isempty(env_value) ? 1024 : parse(Int, env_value) end
const CKNICE = let env_value = get(ENV, "JR_CKNICE", ""); isempty(env_value) ? 19 : parse(Int, env_value) end

function db_open(path::String)
    # JR_WALBUF=on (dev A/B, csrc/shim.c): the VFS comes back wrapped in jr-walbuf (coalesced WAL writes).
    vfs = unsafe_string(ccall((:jr_set_vfs, LIBJR), Cstring, (Cstring,), VFS))
    pp = Ref{Ptr{Cvoid}}(C_NULL)
    rc = GC.@preserve vfs ccall((:sqlite3_open_v2, LIBJR), Cint, (Cstring, Ref{Ptr{Cvoid}}, Cint, Ptr{UInt8}),
        path, pp, 0x00000002 | 0x00008000, isempty(vfs) ? Ptr{UInt8}(C_NULL) : pointer(vfs))   # READWRITE | NOMUTEX
    DB[] = pp[]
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
    if BTREE
        msg = ccall((:jr_bt_init, LIBJR), Ptr{UInt8}, (Ptr{Cvoid},), DB[])
        msg == C_NULL || error("B-tree reads: unexpected schema or setup: $(unsafe_string(msg))")
    end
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
    bt_close()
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
    bt_close()
    TXN_WRITES[] = false
    ccall((:sqlite3_get_autocommit, LIBJR), Cint, (Ptr{Cvoid},), DB[]) == 0 ||
        error("group commit: the transaction was rolled back: $(db_errmsg())")
    rc = step(ST_COMMIT[])
    reset(ST_COMMIT[])
    rc == SQLITE_DONE || error("group commit failed: $(db_errmsg())")
    LAST_WCOMMIT[] = time_ns()
    @dbg MAX_WRITE_NS[] = max(MAX_WRITE_NS[], time_ns() - t0)
    nothing
end

# Checkpoints on a background thread (csrc/shim.c): on a real disk they blocked the event loop ~65% of the
# time. Only for a transport that can hold writes (io_uring): otherwise the WAL would grow without limit, so
# epoll keeps SQLite's automatic checkpoint. JR_CKPT=auto forces that too (dev A/B only).
function ckpt_start(path::String)
    get(ENV, "JR_CKPT", "") == "auto" && return false
    restart = get(ENV, "JR_RESTART", "") == "loop" ? 0 : 1   # dev A/B only: who restarts the WAL after a hold
    rc = ccall((:jr_ckpt_start, LIBJR), Cint, (Ptr{Cvoid}, Cstring, Cint, Cint, Cint, Cint, Cint), write_db(), path, CKPT_PAGES, HOLD_PAGES, restart, CKNICE, TAIL_PAGES)
    rc == 0 || error("checkpoint thread: sqlite error $rc")
    true
end
@inline ckpt_hold() = ccall((:jr_ckpt_hold, LIBJR), Cint, ()) != 0
# Write window (fsharp-uring-delneg #437: writes commit at most once per 20 ms): a POST waits, as in a
# checkpoint hold, until the last commit that wrote is WWIN_NS old; the waiting POSTs then run in one pass and
# share one commit. A page that several of them change goes to the WAL once, not once per pass, so the
# checkpoint has fewer bytes to copy. Reads don't wait. JR_WWIN_MS: dev A/B only (dev/ct.sh WWIN_MS=0: off).
const WWIN_NS = let env_value = get(ENV, "JR_WWIN_MS", ""); (isempty(env_value) ? 20 : parse(Int, env_value)) * 1_000_000 end
const LAST_WCOMMIT = Ref{UInt64}(0)
@inline write_hold() = ckpt_hold() || (WWIN_NS > 0 && time_ns() - LAST_WCOMMIT[] < UInt64(WWIN_NS))

@inline step(stmt::Ptr{Cvoid}) = ccall((:sqlite3_step, LIBJR), Cint, (Ptr{Cvoid},), stmt)
@inline reset(stmt::Ptr{Cvoid}) = ccall((:sqlite3_reset, LIBJR), Cint, (Ptr{Cvoid},), stmt)
@inline bind_int(stmt::Ptr{Cvoid}, idx::Int, value::Int) =
    ccall((:sqlite3_bind_int64, LIBJR), Cint, (Ptr{Cvoid}, Cint, Int64), stmt, idx, value)
@inline bind_text(stmt::Ptr{Cvoid}, idx::Int, text::Ptr{UInt8}, nbytes::Int) =     # SQLITE_STATIC: text outlives the step
    ccall((:sqlite3_bind_text, LIBJR), Cint, (Ptr{Cvoid}, Cint, Ptr{UInt8}, Cint, Ptr{Cvoid}), stmt, idx, text, nbytes, C_NULL)
@inline col_int(stmt::Ptr{Cvoid}, col::Int) = Int(ccall((:sqlite3_column_int64, LIBJR), Int64, (Ptr{Cvoid}, Cint), stmt, col))
@inline col_text(stmt::Ptr{Cvoid}, col::Int) = ccall((:sqlite3_column_text, LIBJR), Ptr{UInt8}, (Ptr{Cvoid}, Cint), stmt, col)
@inline col_bytes(stmt::Ptr{Cvoid}, col::Int) = Int(ccall((:sqlite3_column_bytes, LIBJR), Cint, (Ptr{Cvoid}, Cint), stmt, col))
@inline db_changes() = Int(ccall((:sqlite3_changes, LIBJR), Cint, (Ptr{Cvoid},), DB[]))

@inline function put_text_col!(out::Buf, stmt::Ptr{Cvoid}, col::Int)
    text = col_text(stmt, col)             # text before bytes, as the SQLite docs recommend
    putjsonstr!(out, text, col_bytes(stmt, col))
end

# Post object from a POST_SELECT row.
function put_post_row!(out::Buf, stmt::Ptr{Cvoid})
    putstr!(out, "{\"id\":"); putint!(out, col_int(stmt, 0))
    putstr!(out, ",\"body\":"); put_text_col!(out, stmt, 1)
    putstr!(out, ",\"created_at\":"); put_text_col!(out, stmt, 2)
    putstr!(out, ",\"author\":"); put_text_col!(out, stmt, 3)
    putstr!(out, ",\"like_count\":"); putint!(out, col_int(stmt, 4))
    pushb!(out, UInt8('}'))
end

# ---- reads, through SQLite's public API only (prepared statements). Each writes response JSON straight into out. ----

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
function feed!(backend::SqlBackend, out::Buf)
    read_begin!()
    FEED_RANGE || return feed_plain!(out)
    ids = ST_FEED_IDS[]
    hi = -1; count = 0
    while true
        rc = step(ids)
        rc == SQLITE_ROW || (reset(ids); rc == SQLITE_DONE || return false; break)
        id = col_int(ids, 0)
        count == 0 && (hi = id)
        id == hi - count || (reset(ids); return feed_plain!(out))
        count += 1
    end
    count == 20 || return feed_plain!(out)
    lo = hi - 19
    fill!(FEED_COUNTS, 0)
    stmt = ST_FEED_LIKES[]
    bind_int(stmt, 1, lo); bind_int(stmt, 2, hi)
    while true
        rc = step(stmt)
        rc == SQLITE_ROW || (reset(stmt); rc == SQLITE_DONE || return false; break)
        @inbounds FEED_COUNTS[col_int(stmt, 0) - lo + 1] = col_int(stmt, 1)
    end
    stmt = ST_FEED_RANGE[]
    bind_int(stmt, 1, lo); bind_int(stmt, 2, hi)
    start = out.len
    putstr!(out, "{\"posts\":[")
    nrows = 0
    while true
        rc = step(stmt)
        rc == SQLITE_ROW || (reset(stmt); rc == SQLITE_DONE || return false; break)
        nrows > 0 && pushb!(out, UInt8(','))
        id = col_int(stmt, 0)
        putstr!(out, "{\"id\":"); putint!(out, id)
        putstr!(out, ",\"body\":"); put_text_col!(out, stmt, 1)
        putstr!(out, ",\"created_at\":"); put_text_col!(out, stmt, 2)
        putstr!(out, ",\"author\":"); put_text_col!(out, stmt, 3)
        putstr!(out, ",\"like_count\":"); @inbounds putint!(out, FEED_COUNTS[id - lo + 1])
        pushb!(out, UInt8('}'))
        nrows += 1
    end
    nrows == 20 || (out.len = start; return feed_plain!(out))
    putstr!(out, "]}")
    true
end

function feed_plain!(out::Buf)
    read_begin!()
    stmt = ST_FEED[]
    putstr!(out, "{\"posts\":[")
    first = true
    while true
        rc = step(stmt)
        rc == SQLITE_ROW || (reset(stmt); return rc == SQLITE_DONE && (putstr!(out, "]}"); true))
        first || pushb!(out, UInt8(','))
        first = false
        put_post_row!(out, stmt)
    end
end

# {"post":{...}} -> 1 found, 0 not found, -1 error.
function post!(::SqlBackend, out::Buf, id::Int)
    read_begin!()
    stmt = ST_POST[]
    bind_int(stmt, 1, id)
    rc = step(stmt)
    if rc == SQLITE_ROW
        putstr!(out, "{\"post\":")
        put_post_row!(out, stmt)
        pushb!(out, UInt8('}'))
        reset(stmt)
        return 1
    end
    reset(stmt)
    rc == SQLITE_DONE ? 0 : -1
end

# 1 exists, 0 not found, -1 error.
function post_exists(::SqlBackend, id::Int)
    read_begin!()
    stmt = ST_EXISTS[]
    bind_int(stmt, 1, id)
    rc = step(stmt)
    reset(stmt)
    rc == SQLITE_ROW ? 1 : rc == SQLITE_DONE ? 0 : -1
end

# ---- reads through SQLite's B-tree functions (csrc/btree.c) ----

struct BtreeBackend <: ReadBackend end

struct JRow                         # jr_row in csrc/btree.c
    id::Int64
    likes::Int64
    body::Ptr{UInt8}
    ca::Ptr{UInt8}
    au::Ptr{UInt8}
    blen::Int32
    clen::Int32
    alen::Int32
    pad::Int32
end
const FEED_ROWS = Vector{JRow}(undef, 20)
const ONE_ROW = Ref{JRow}()

# The B-tree reads run inside a transaction begun with BEGIN (csrc/btree.c: COMMIT must not end the read
# transaction under the cursors): the pass's, else (no group commit, JR_READTXN=off) one of their own.
@inline function bt_enter()
    read_begin!()
    IN_TXN[] && return false
    rc = step(ST_BEGIN[])
    reset(ST_BEGIN[])
    true                            # if BEGIN failed, the read fails (autocommit) and bt_leave has nothing to end
end
@inline bt_leave(own::Bool) = (own && end_read!(); nothing)

# One capacity check for the whole row, then the pointer-level writers (src/buf.jl).
function put_jrow!(out::Buf, row::JRow)
    reserve!(out, 6 * (Int(row.blen) + Int(row.clen) + Int(row.alen)) + 120)
    data = out.data
    GC.@preserve data begin
        start = pointer(data, out.len + 1)
        dst = wlit(start, "{\"id\":")
        dst = wint(dst, Int(row.id))
        dst = wlit(dst, ",\"body\":")
        dst = wjson(dst, row.body, Int(row.blen))
        dst = wlit(dst, ",\"created_at\":")
        dst = wjson(dst, row.ca, Int(row.clen))
        dst = wlit(dst, ",\"author\":")
        dst = wjson(dst, row.au, Int(row.alen))
        dst = wlit(dst, ",\"like_count\":")
        dst = wint(dst, Int(row.likes))
        unsafe_store!(dst, UInt8('}'))
        out.len += Int(dst + 1 - start)
    end
    nothing
end

function feed!(::BtreeBackend, out::Buf)
    own = bt_enter()
    nrows = Int(GC.@preserve FEED_ROWS ccall((:jr_bt_feed, LIBJR), Cint, (Ptr{JRow},), FEED_ROWS))
    if nrows < 0
        bt_leave(own)                               # -2: a post without its user, which the join skips;
        return nrows == -2 ? feed_plain!(out) : feed!(SqlBackend(), out)    # -1: a B-tree error, the SQL query
    end
    putstr!(out, "{\"posts\":[")
    for k in 1:nrows
        k > 1 && pushb!(out, UInt8(','))
        put_jrow!(out, @inbounds FEED_ROWS[k])
    end
    putstr!(out, "]}")
    bt_leave(own)
    true
end

function post!(::BtreeBackend, out::Buf, id::Int)
    own = bt_enter()
    result = Int(ccall((:jr_bt_post, LIBJR), Cint, (Int64, Ref{JRow}), id, ONE_ROW))
    if result == 1                       # the row points into the cursors' pages: write it before they close
        putstr!(out, "{\"post\":")
        put_jrow!(out, ONE_ROW[])
        pushb!(out, UInt8('}'))
    end
    bt_leave(own)
    result < 0 ? post!(SqlBackend(), out, id) : result      # a B-tree error: the SQL query answers instead
end

function post_exists(::BtreeBackend, id::Int)
    own = bt_enter()
    result = Int(ccall((:jr_bt_exists, LIBJR), Cint, (Int64,), id))
    bt_leave(own)
    result < 0 ? post_exists(SqlBackend(), id) : result
end

const READ = BTREE ? BtreeBackend() : SqlBackend()

# ---- writes (always SQL) ----

# {"post":{...}} for a new post: created_at created_ptr[1:created_len], body body_ptr[1:body_len], author author_ptr[1:author_len].
function put_post_created!(out::Buf, id::Int, created_ptr::Ptr{UInt8}, created_len::Int, body_ptr::Ptr{UInt8}, body_len::Int, author_ptr::Ptr{UInt8}, author_len::Int)
    putstr!(out, "{\"post\":{\"id\":"); putint!(out, id)
    putstr!(out, ",\"body\":"); putjsonstr!(out, body_ptr, body_len)
    putstr!(out, ",\"created_at\":"); putjsonstr!(out, created_ptr, created_len)
    putstr!(out, ",\"author\":"); putjsonstr!(out, author_ptr, author_len)
    putstr!(out, ",\"like_count\":0}}")
end

# Inserts a post and writes {"post":{...}}. Returns false on a database error.
function create_post!(out::Buf, uid::Int, body_ptr::Ptr{UInt8}, body_len::Int, author::Buf)
    @dbg t0 = time_ns()
    txn_begin!() || return false
    stmt = ST_INSERT_POST[]
    bind_int(stmt, 1, uid)
    bind_text(stmt, 2, body_ptr, body_len)
    rc = step(stmt)
    if rc != SQLITE_ROW
        reset(stmt)
        return false
    end
    created_ptr = col_text(stmt, 1)
    GC.@preserve author put_post_created!(out, col_int(stmt, 0), created_ptr, col_bytes(stmt, 1), body_ptr, body_len, pointer(author.data), author.len)
    # The feed from the table's tail (csrc/btree.c, JR_FEED_TAIL) stays on only while created_at never steps back.
    BTREE && ccall((:jr_bt_note_post, LIBJR), Cvoid, (Int64, Ptr{UInt8}, Cint), col_int(stmt, 0), created_ptr, col_bytes(stmt, 1))
    rc = step(stmt)                   # run to completion: the autocommit happens here
    reset(stmt)
    @dbg MAX_WRITE_NS[] = max(MAX_WRITE_NS[], time_ns() - t0)
    rc == SQLITE_DONE
end

const MAX_WRITE_NS = Ref(UInt64(0))     # --debug: longest single write on the event loop in this stats window

# 1 new like, 2 already liked, -1 error.
function insert_like(uid::Int, pid::Int)
    @dbg t0 = time_ns()
    txn_begin!() || return -1
    stmt = ST_INSERT_LIKE[]
    bind_int(stmt, 1, uid)
    bind_int(stmt, 2, pid)
    rc = step(stmt)
    reset(stmt)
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
    count::Int
    jobs::Vector{WJob}
    bytes::Buf                      # post bodies and their authors
    aoff::Vector{Int}               # author in bytes (0-based)
    alen::Vector{Int}
    ring::Vector{Int}               # the connection to answer
    slot::Vector{Int}
    gen::Vector{UInt32}
    keepalive::Vector{Bool}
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
    BTREE && ccall((:jr_bt_tail_off, LIBJR), Cvoid, ())    # its inserts bypass create_post!'s check
    true
end
# The connection that commits: the checkpoint thread's WAL hook goes on it.
write_db() = W_ON[] ? ccall((:jr_w_db, LIBJR), Ptr{Cvoid}, ()) : DB[]

function w_grow!(batch::WBatch)
    newsize = 2 * length(batch.jobs)
    resize!(batch.jobs, newsize); resize!(batch.aoff, newsize); resize!(batch.alen, newsize)
    resize!(batch.ring, newsize); resize!(batch.slot, newsize); resize!(batch.gen, newsize); resize!(batch.keepalive, newsize)
    nothing
end

# Queues a job; the transport then fills in the connection (w_conn!).
function w_add!(kind::Int, uid::Int, pid::Int, body_ptr::Ptr{UInt8}, body_len::Int, author::Buf)
    batch = WB[]
    batch.count == length(batch.jobs) && w_grow!(batch)
    idx = batch.count += 1
    off = batch.bytes.len
    putraw!(batch.bytes, body_ptr, body_len)
    @inbounds batch.aoff[idx] = batch.bytes.len
    @inbounds batch.alen[idx] = author.len
    putbuf!(batch.bytes, author)
    @inbounds batch.jobs[idx] = WJob(kind, uid, pid, off, body_len, 0, Int32(0), Int32(0), WJOB_TS0)
    DEFER
end
w_add_post!(uid::Int, body_ptr::Ptr{UInt8}, body_len::Int, author::Buf) = w_add!(1, uid, 0, body_ptr, body_len, author)
w_add_like!(uid::Int, pid::Int) = w_add!(2, uid, pid, Ptr{UInt8}(C_NULL), 0, EMPTY_BUF)
const EMPTY_BUF = Buf(0)

@inline function w_conn!(ring::Int, slot::Int, gen::UInt32, keepalive::Bool)
    batch = WB[]; idx = batch.count
    @inbounds (batch.ring[idx] = ring; batch.slot[idx] = slot; batch.gen[idx] = gen; batch.keepalive[idx] = keepalive)
    nothing
end

# Hands the filling batch to the writer if it is idle.
function w_kick!()
    (W_BUSY[] || WB[].count == 0) && return nothing
    batch = WB[]; WB[] = WB_FLY[]; WB_FLY[] = batch
    W_BUSY[] = true
    GC.@preserve batch ccall((:jr_w_submit, LIBJR), Cvoid, (Ptr{WJob}, Clong, Ptr{UInt8}), batch.jobs, batch.count, batch.bytes.data)
    nothing
end

# Reply body for job idx of a finished batch; returns the status.
function w_reply!(out::Buf, batch::WBatch, idx::Int)
    job = @inbounds batch.jobs[idx]
    reset!(out)
    job.rc < 0 && return err!(out, 500, "internal server error")
    if job.kind == 1
        bytes_ptr = pointer(batch.bytes.data)
        GC.@preserve batch put_post_created!(out, Int(job.id), Ptr{UInt8}(pointer(batch.jobs, idx)) + WJOB_TS, Int(job.tlen),
            bytes_ptr + job.off, Int(job.len), bytes_ptr + batch.aoff[idx], batch.alen[idx])
        return 201
    end
    put_like!(out, Int(job.rc), Int(job.pid))
end

function health_ok()
    stmt = ST_HEALTH[]
    rc = step(stmt)
    reset(stmt)
    rc == SQLITE_ROW
end
