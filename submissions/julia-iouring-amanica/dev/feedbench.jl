# Dev-only microbenchmark of GET /feed query variants, in-process on a copy of the seed (PLAN 5.5).
# Runs inside the dev container: dev/ct.sh feedbench. Each variant must give byte-identical JSON to the
# server's current feed!. Timings are hot-cache, one connection: they show how much work a query does,
# not the cold-cache cost under 175k connections.
include(joinpath(@__DIR__, "..", "src", "JuliaRaw.jl"))
const JR = JuliaRaw

const CALLS = 20_000

# The 20 newest ids, from the covering index only.
const IDS_SQL = "SELECT id FROM posts ORDER BY created_at DESC, id DESC LIMIT 20"
# Rows for a contiguous id range, newest id first: one range scan of the posts table.
const RANGE_SQL = JR.POST_SELECT * " WHERE p.id BETWEEN ?1 AND ?2 ORDER BY p.id DESC"
# Same, with the like counts from one range scan of likes_post_id_idx instead of 20 lookups.
const RANGE_LIKES_SQL = """
SELECT p.id, p.body, p.created_at, u.username, coalesce(c.n, 0)
  FROM posts p JOIN users u ON u.id = p.user_id
  LEFT JOIN (SELECT post_id, count(*) AS n FROM likes WHERE post_id BETWEEN ?1 AND ?2 GROUP BY post_id) c
         ON c.post_id = p.id
 WHERE p.id BETWEEN ?1 AND ?2 ORDER BY p.id DESC"""

# Newest-first ids contiguous (hi, hi-1, ..., hi-19)? Then hi, else -1.
function contiguous_hi(stmt)
    hi = -1; nids = 0
    while JR.step(stmt) == JR.SQLITE_ROW
        id = JR.col_int(stmt, 0)
        nids == 0 && (hi = id)
        id == hi - nids || (JR.reset(stmt); return -1)
        nids += 1
    end
    JR.reset(stmt)
    nids == 20 ? hi : -1
end

function feed_range!(buf::JR.Buf, ids, range)
    hi = contiguous_hi(ids)
    hi < 0 && return JR.feed_plain!(buf)               # fallback: the plain query
    JR.bind_int(range, 1, hi - 19); JR.bind_int(range, 2, hi)
    JR.putstr!(buf, "{\"posts\":[")
    nrows = 0
    while JR.step(range) == JR.SQLITE_ROW
        nrows > 0 && JR.pushb!(buf, UInt8(','))
        JR.put_post_row!(buf, range); nrows += 1
    end
    JR.reset(range)
    nrows == 20 || (JR.reset!(buf); return JR.feed_plain!(buf))   # a row went missing: fallback
    JR.putstr!(buf, "]}")
    true
end

# Posts + authors from one range scan, like counts from a second range scan of likes_post_id_idx
# (one descent instead of 20), merged here.
const RANGE_NOLIKES_SQL = "SELECT p.id, p.body, p.created_at, u.username FROM posts p JOIN users u ON u.id = p.user_id WHERE p.id BETWEEN ?1 AND ?2 ORDER BY p.id DESC"
const LIKES_RANGE_SQL = "SELECT post_id, count(*) FROM likes WHERE post_id BETWEEN ?1 AND ?2 GROUP BY post_id"
# PLAN 8.8 (from c-iouring-meros): the likes' post ids only, counted here instead of by GROUP BY.
const LIKES_ROWS_SQL = "SELECT post_id FROM likes WHERE post_id BETWEEN ?1 AND ?2"
const COUNTS = zeros(Int, 20)

function feed_two!(buf::JR.Buf, ids, rows, likes; count_here = false)
    hi = contiguous_hi(ids)
    hi < 0 && return JR.feed_plain!(buf)
    lo = hi - 19
    fill!(COUNTS, 0)
    JR.bind_int(likes, 1, lo); JR.bind_int(likes, 2, hi)
    while JR.step(likes) == JR.SQLITE_ROW
        if count_here
            COUNTS[JR.col_int(likes, 0) - lo + 1] += 1
        else
            COUNTS[JR.col_int(likes, 0) - lo + 1] = JR.col_int(likes, 1)
        end
    end
    JR.reset(likes)
    JR.bind_int(rows, 1, lo); JR.bind_int(rows, 2, hi)
    JR.putstr!(buf, "{\"posts\":[")
    nrows = 0
    while JR.step(rows) == JR.SQLITE_ROW
        nrows > 0 && JR.pushb!(buf, UInt8(','))
        id = JR.col_int(rows, 0)
        JR.putstr!(buf, "{\"id\":"); JR.putint!(buf, id)
        JR.putstr!(buf, ",\"body\":"); JR.put_text_col!(buf, rows, 1)
        JR.putstr!(buf, ",\"created_at\":"); JR.put_text_col!(buf, rows, 2)
        JR.putstr!(buf, ",\"author\":"); JR.put_text_col!(buf, rows, 3)
        JR.putstr!(buf, ",\"like_count\":"); JR.putint!(buf, COUNTS[id - lo + 1])
        JR.pushb!(buf, UInt8('}'))
        nrows += 1
    end
    JR.reset(rows)
    nrows == 20 || (JR.reset!(buf); return JR.feed_plain!(buf))
    JR.putstr!(buf, "]}")
    true
end

json(feed) = (buf = JR.Buf(); feed(buf); String(buf.data[1:buf.len]))

# feed wrapped so that every batch calls share one BEGIN ... COMMIT (end_txn() closes the last one).
autocommit() = ccall((:sqlite3_get_autocommit, JR.LIBJR), Cint, (Ptr{Cvoid},), JR.DB[]) != 0
end_txn() = autocommit() || JR.db_exec("COMMIT")
function in_txn(feed, batch)
    calls = Ref(0)
    buf -> begin
        autocommit() && (JR.db_exec("BEGIN"); calls[] = 0)
        feed(buf)
        (calls[] += 1) == batch && JR.db_exec("COMMIT")
        true
    end
end

function bench(name, feed, ref)
    buf = JR.Buf()
    for _ in 1:1000; JR.reset!(buf); feed(buf); end           # warm up
    start = time_ns()
    for _ in 1:CALLS; JR.reset!(buf); feed(buf); end
    us = (time_ns() - start) / CALLS / 1000
    JR.reset!(buf); bytes = @allocated feed(buf)              # bytes for one call, warm
    check = ref === nothing ? "" : json(feed) == ref ? "same JSON" : "DIFFERENT JSON"
    println(rpad(name, 24), lpad(string(round(us; digits = 2)), 8), " µs/feed  ", lpad(string(bytes), 5), " B   ", check)
    check == "DIFFERENT JSON" && println("  got: ", first(json(feed), 300), "\n  ref: ", first(ref, 300))
end

function run_all(label)
    println("== ", label)
    ids = JR.db_prepare(IDS_SQL); range = JR.db_prepare(RANGE_SQL); range_likes = JR.db_prepare(RANGE_LIKES_SQL)
    ref = json(buf -> JR.feed_plain!(buf))
    println("contiguous: ", contiguous_hi(ids) > 0)
    bench("current (feed!)", buf -> JR.feed_plain!(buf), ref)
    bench("ids only (index)", buf -> (contiguous_hi(ids); true), nothing)
    bench("ids + range", buf -> feed_range!(buf, ids, range), ref)
    bench("ids + range + likes", buf -> feed_range!(buf, ids, range_likes), ref)
    range_nolikes = JR.db_prepare(RANGE_NOLIKES_SQL); likes_range = JR.db_prepare(LIKES_RANGE_SQL)
    bench("ids + range, likes apart", buf -> feed_two!(buf, ids, range_nolikes, likes_range), ref)
    lrows = JR.db_prepare(LIKES_ROWS_SQL)
    bench("  likes counted here", buf -> feed_two!(buf, ids, range_nolikes, lrows; count_here = true), ref)
    bench("ids + range, likes apart", buf -> feed_two!(buf, ids, range_nolikes, likes_range), ref)
    ccall((:sqlite3_finalize, JR.LIBJR), Cint, (Ptr{Cvoid},), lrows)
    bench("current (again)", buf -> JR.feed_plain!(buf), ref)
    bench("server feed! (src/db.jl)", buf -> JR.feed!(JR.READ, buf), ref)
    # PLAN 8.2: the same feeds, 64 to one explicit read transaction (as one event-loop pass would share),
    # instead of one autocommit read transaction per statement.
    bench("  64 per read txn", in_txn(buf -> JR.feed!(JR.READ, buf), 64), ref)
    end_txn()
    # Where the time goes (different JSON on purpose): without like counts, without the users join.
    nolikes = JR.db_prepare("SELECT p.id, p.body, p.created_at, u.username, 0 FROM posts p JOIN users u ON u.id = p.user_id ORDER BY p.created_at DESC, p.id DESC LIMIT 20")
    nousers = JR.db_prepare("SELECT p.id, p.body, p.created_at, 'x', (SELECT count(*) FROM likes l WHERE l.post_id = p.id) FROM posts p ORDER BY p.created_at DESC, p.id DESC LIMIT 20")
    norows = JR.db_prepare("SELECT p.id, p.body, p.created_at, 'x', 0 FROM posts p ORDER BY p.created_at DESC, p.id DESC LIMIT 20")
    rows!(stmt) = buf -> begin
        while JR.step(stmt) == JR.SQLITE_ROW; JR.put_post_row!(buf, stmt); end
        JR.reset(stmt); true
    end
    bench("  without like counts", rows!(nolikes), nothing)
    bench("  without users join", rows!(nousers), nothing)
    bench("  posts only", rows!(norows), nothing)
    for stmt in (ids, range, range_likes, range_nolikes, likes_range, nolikes, nousers, norows)
        ccall((:sqlite3_finalize, JR.LIBJR), Cint, (Ptr{Cvoid},), stmt)
    end
end

path = ARGS[1]
JR.db_open(path)
JR.db_exec("PRAGMA wal_autocheckpoint=0")      # keep the WAL, like the server between checkpoints
run_all("empty WAL")
# WALs like the server's between checkpoints (it holds writes at 15,000 pages): likes on recent posts and
# some new posts, committed in small groups like the event loop's passes.
frames() = filesize(path * "-wal") ÷ (4096 + 24)
let nlikes = 0
    for target in (7_500, 15_000)
        while frames() < target
            JR.db_exec("BEGIN")
            for _ in 1:20
                nlikes += 1
                JR.db_exec("INSERT OR IGNORE INTO likes (user_id, post_id) VALUES ($(rand(1:50_000)), $(rand(499_000:500_000)))")
                nlikes % 50 == 0 && JR.db_exec("INSERT INTO posts (user_id, body) VALUES ($(rand(1:50_000)), 'bench post $nlikes')")
            end
            JR.db_exec("COMMIT")
        end
        run_all("WAL with ~$(frames()) frames")
    end
end
