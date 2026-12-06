import java.lang.foreign.Arena;
import java.lang.foreign.MemorySegment;
import java.nio.charset.StandardCharsets;
import static java.lang.foreign.ValueLayout.JAVA_BYTE;
import java.util.Arrays;

/**
 * Single-threaded NIO HTTP/1.1 server for SPEC.md: hand-written HTTP parser (keep-alive, pipelining, Content-Length
 * bodies), strict JSON parser, HS256 JWT check on every request, SQLite (libsqlite3 built from source, called through Java's foreign-function API) on the event-loop thread.
 * Config from the environment: SQLITE_PATH, JWT_SECRET, HOST, PORT.
 */
public class NioServer {
    static final byte[] EMPTY = new byte[0];
    static final long START = System.nanoTime();
    static final int MAX_HEAD = 16 * 1024, MAX_BODY = 1024 * 1024;

    // shared per-loop scratch (single thread, so no locking)
    static final byte[] in = new byte[65536];
    static final int MAX_SEND = 256 * 1024;                                       // one send never needs more staging than this
    static int genCounter;
    static final java.util.ArrayList<Client> retry = new java.util.ArrayList<>();  // sends that found every slab busy
    static byte[] ob = new byte[262144];
    static int ol;

    static final class Client {
        final int id;            // ring << 16 | slot in that ring's fixed-file table
        final int gen;           // tells a stale completion from one that belongs to the slot's new connection
        byte[] left = EMPTY;     // unparsed bytes carried over between reads
        byte[] out;              // response bytes waiting for the send in flight to finish
        boolean sending;         // one send at a time per connection keeps replies in order
        int sendLen, sendSlab, sendOff;
        boolean closeAfter, closed;
        boolean blocked;         // a write for this connection is on the writer thread: parse nothing until it is done
        Client(int id, int gen) { this.id = id; this.gen = gen; }
    }

    static final Client[] clients = new Client[Uring.MAX_RINGS << 16];           // indexed by ring << 16 | slot


    public static void main(String[] a) throws Exception {
        openDb();
        int port = a.length > 1 ? Integer.parseInt(a[1]) : Integer.parseInt(System.getenv().getOrDefault("PORT", "3000"));
        String host = System.getenv().getOrDefault("HOST", "127.0.0.1");
        Net.listen(host, port);
        System.out.println("listening on " + host + ":" + port + " threads=1 (io_uring)");
        Uring.init(Net.listenFd, Net.wakeFd);
        if (STATS) {                                         // diagnostics only: ring state even while the loop is idle
            Thread st = new Thread(() -> {
                while (true) {
                    try { Thread.sleep(5000); } catch (InterruptedException e) { return; }
                    System.err.println("ringstate t=" + (System.nanoTime() - START) / 1_000_000_000L + "s " + Uring.ringState());
                }
            }, "stats");
            st.setDaemon(true);
            st.start();
        }
        while (true) {
            drainCompletions();
            for (int i = retry.size() - 1; i >= 0; i--) { Client c = retry.remove(i); if (!c.closed && !c.sending && c.out != null) queueSend(c, EMPTY, 0, 0); }
            Uring.submitAndWait();
            long t0 = STATS ? System.nanoTime() : 0;
            Uring.reap();
            endReadTx();
            if (STATS) stat(t0);
        }
    }

    // Optional diagnostics (env STATS=1): the longest time one loop pass kept the thread busy, and slow background work.
    static final boolean STATS = System.getenv("STATS") != null;
    static long passMax, passSlow, passes, statAt = System.nanoTime(), lastCkpt, lastCommit;
    static volatile long ckptMax, commitMax;
    static void stat(long t0) {
        long now = System.nanoTime(), d = now - t0;
        passes++; if (d > passMax) passMax = d; if (d > 20_000_000L) passSlow++;
        if (now - statAt > 5_000_000_000L) {
            System.err.println("stats t=" + (now - START) / 1_000_000_000L + "s passes=" + passes + " passMax=" + passMax / 1000 + "us slow(>20ms)=" + passSlow
                    + " ckptMax=" + ckptMax / 1000 + "us commitMax=" + commitMax / 1000 + "us " + Uring.ringState());
            passMax = 0; passSlow = 0; passes = 0; ckptMax = 0; commitMax = 0; statAt = now;
        }
    }

    static void onAccept(int id) {
        Client cl = new Client(id, ++genCounter & 0xFFFF);
        clients[id] = cl;
        Uring.recvMulti(id, cl.gen);
    }

    /** A receive completion: bytes in the provided buffer (res > 0), end of stream (0) or an error. */
    static void onRecv(int id, int gen, int res, MemorySegment buf, long off, boolean more) {
        Client cl = clients[id];
        if (cl == null || cl.gen != gen) return;                    // the slot belongs to a newer connection
        try {
            if (res > 0) {
                onData(cl, buf, off, res);
                if (!more && !cl.closed) Uring.recvMulti(id, gen);   // the multishot ended (e.g. the buffer ring ran dry): arm again
            } else if (res == 0) close(cl);
            else if (res == -105) Uring.rearmRecvLater(id, gen);     // ENOBUFS: re-arm once buffers are back
            else if (res != -125) close(cl);                         // anything but "cancelled" ends the connection
        } catch (Throwable t) {
            close(cl);
        }
    }

    static void onSend(int id, int gen, int res, MemorySegment slabSeg, int slabIdx) {
        Client cl = clients[id];
        if (cl == null || cl.gen != gen) return;
        try {
            cl.sending = false;
            if (res < 0) { close(cl); return; }
            if (res < cl.sendLen) {                                 // short send: what is left goes out first
                int rest = cl.sendLen - res;
                byte[] more = new byte[rest + (cl.out == null ? 0 : cl.out.length)];
                MemorySegment.copy(slabSeg, JAVA_BYTE, cl.sendOff + res, more, 0, rest);
                if (cl.out != null) System.arraycopy(cl.out, 0, more, rest, cl.out.length);
                cl.out = more;
            }
            if (cl.out != null && cl.out.length > 0) { queueSend(cl, EMPTY, 0, 0); return; }
            cl.out = null;
            afterSend(cl);
        } catch (Throwable t) {
            close(cl);
        }
    }

    // One read transaction per loop pass: starting and ending a WAL read lock costs ~2 us per statement, so all reads
    // of a pass share one. Every read still runs against SQLite, with a snapshot taken after the last commit that any
    // reply in this pass could depend on (write replies are only sent at the start of a pass).
    static Sqlite.Stmt psBegin, psCommit;
    static boolean rtx;
    // /feed and /posts/:id are read through SQLite's B-tree cursors (csrc/btread.c); the SQL below is the fallback.
    static final int BT_CAP = 65536;
    static final MemorySegment btBuf = Arena.global().allocate(BT_CAP, 8);
    static boolean btOk, btTx;

    static void readTx() {
        if (rtx) return;
        try { psBegin.step(); rtx = true; } catch (Throwable t) { t.printStackTrace(); }
        finally { try { psBegin.reset(); } catch (Throwable ignored) { } }
    }

    static void endReadTx() {
        if (btTx) { btTx = false; Sqlite.btEnd(); }
        if (!rtx) return;
        rtx = false;
        try { psCommit.step(); } catch (Throwable t) { t.printStackTrace(); }
        finally { try { psCommit.reset(); } catch (Throwable ignored) { } }
    }

    static void close(Client cl) {
        if (cl.closed) return;
        cl.closed = true;
        clients[cl.id] = null;
        Uring.closeConn(cl.id);                              // cancels its receive and closes its slot
    }

    /**
     * Sends b[off..off+len) on the connection. One send is in flight per connection (so replies keep their order); bytes
     * that arrive meanwhile wait in cl.out and go out when the send completes. The data is copied once into a staging
     * slab that stays valid until the completion.
     */
    static void queueSend(Client cl, byte[] b, int off, int len) {
        if (cl.sending) { appendOut(cl, b, off, len); return; }
        byte[] src = b; int so = off, n = len;
        if (cl.out != null) {                                        // older bytes first (a failed earlier attempt, or a short send)
            if (len > 0) appendOut(cl, b, off, len);
            src = cl.out; so = 0; n = cl.out.length;
        } else if (len == 0) return;
        int m = Math.min(n, MAX_SEND);
        long a = Uring.alloc(m);
        if (a < 0) { if (cl.out == null) appendOut(cl, b, off, len); retry.add(cl); return; }
        int slab = (int) (a >>> 32), slabOff = (int) a;
        MemorySegment.copy(src, so, Uring.slab(slab), JAVA_BYTE, slabOff, m);
        if (src == cl.out) cl.out = m < n ? Arrays.copyOfRange(src, m, n) : null;
        else if (m < n) cl.out = Arrays.copyOfRange(src, so + m, so + n);
        cl.sending = true; cl.sendLen = m; cl.sendOff = slabOff;
        Uring.send(cl.id, cl.gen, slab, slabOff, m);
    }

    static void appendOut(Client cl, byte[] b, int off, int len) {
        if (len == 0) return;
        if (cl.out == null) { cl.out = Arrays.copyOfRange(b, off, off + len); return; }
        byte[] all = Arrays.copyOf(cl.out, cl.out.length + len);
        System.arraycopy(b, off, all, cl.out.length, len);
        cl.out = all;
    }

    /** Nothing is in flight any more: close if asked to, otherwise parse what the client sent meanwhile. */
    static void afterSend(Client cl) {
        if (cl.closed || cl.sending || cl.out != null) return;
        if (cl.closeAfter && !cl.blocked) { close(cl); return; }
        if (cl.left.length > 0 && !cl.blocked) { byte[] l = cl.left; cl.left = EMPTY; handle(cl, l, l.length); }
    }

    /** Bytes received in a provided buffer: src[off..off+len). */
    static void onData(Client cl, MemorySegment src, long off, int len) {
        if (cl.blocked) {                           // keep the bytes; they are parsed when the write is done
            if (cl.left.length + len > MAX_HEAD + MAX_BODY) { close(cl); return; }
            byte[] all = Arrays.copyOf(cl.left, cl.left.length + len);
            MemorySegment.copy(src, JAVA_BYTE, off, all, cl.left.length, len);
            cl.left = all;
            return;
        }
        if (cl.left.length == 0) {                 // fast path: parse straight out of the shared array
            MemorySegment.copy(src, JAVA_BYTE, off, in, 0, len);
            handle(cl, in, len);
        } else {                                    // a request was split across reads
            byte[] all = Arrays.copyOf(cl.left, cl.left.length + len);
            MemorySegment.copy(src, JAVA_BYTE, off, all, cl.left.length, len);
            cl.left = EMPTY;
            if (all.length > MAX_HEAD + MAX_BODY) { close(cl); return; }
            handle(cl, all, all.length);
        }
    }

    // ------------------------------------------------------------------ HTTP parsing
    /** Answers every complete request in buf[0..len), keeps the incomplete tail, writes all answers with one write. */
    static void handle(Client cl, byte[] buf, int len) {
        ol = 0;
        curClient = cl;
        int pos = 0;
        while (pos < len && !cl.closeAfter) {
            int he = headEnd(buf, pos, len);
            if (he < 0) {
                if (len - pos > MAX_HEAD) { close(cl); return; }
                break;
            }
            // request line
            int sp1 = indexOf(buf, (byte) ' ', pos, he), sp2 = sp1 < 0 ? -1 : indexOf(buf, (byte) ' ', sp1 + 1, he);
            int eol = indexOf(buf, (byte) '\r', pos, he + 2);
            if (sp1 < 0 || sp2 < 0 || eol < 0) { close(cl); return; }
            // headers
            long contentLength = 0;
            tokS = -1;
            boolean close = Http10(buf, sp2 + 1, eol);
            for (int ls = eol + 2; ls < he + 2; ) {
                int le = indexOf(buf, (byte) '\r', ls, he + 2);
                if (le < 0) break;
                int c0 = buf[ls] | 0x20;
                if (c0 == 'c' && startsWithIgnoreCase(buf, ls, le, "content-length:")) {
                    contentLength = parseLong(buf, skipWs(buf, ls + 15, le), le);
                } else if (c0 == 'a' && startsWithIgnoreCase(buf, ls, le, "authorization:")) {
                    int v = skipWs(buf, ls + 14, le);
                    if (le - v >= 7 && startsWith(buf, v, "Bearer ")) {
                        tokS = v + 7; tokE = le;
                        while (tokE > tokS && (buf[tokE - 1] == ' ' || buf[tokE - 1] == '\t')) tokE--;
                    }
                } else if (c0 == 'c' && startsWithIgnoreCase(buf, ls, le, "connection:")) {
                    int v = skipWs(buf, ls + 11, le);
                    if (startsWithIgnoreCase(buf, v, le, "close")) close = true;
                    else if (startsWithIgnoreCase(buf, v, le, "keep-alive")) close = false;
                } else if (c0 == 't' && startsWithIgnoreCase(buf, ls, le, "transfer-encoding:")) {
                    contentLength = -1;                  // chunked bodies are not supported
                }
                ls = le + 2;
            }
            if (contentLength < 0 || contentLength > MAX_BODY) { close(cl); return; }
            int bodyStart = he + 4;
            if (len - bodyStart < contentLength) break;                      // wait for the rest of the body
            int q = indexOf(buf, (byte) '?', sp1 + 1, sp2);
            route(buf, pos, sp1, sp1 + 1, q >= 0 ? q : sp2, close, bodyStart, (int) contentLength);
            if (close) cl.closeAfter = true;
            pos = bodyStart + (int) contentLength;
            if (dispatched) { dispatched = false; cl.blocked = true; break; }   // the rest waits for the reply (keeps order)
        }
        if (pos < len) cl.left = Arrays.copyOfRange(buf, pos, len);
        if (ol > 0) queueSend(cl, ob, 0, ol);
        else if (cl.closeAfter && !cl.blocked && !cl.sending && cl.out == null) close(cl);
    }

    // ------------------------------------------------------------------ writer thread (group commit)
    // Likes and creates run on a second thread with its own SQLite connection, so a slow commit (disk) never blocks
    // the event loop's reads. The writer takes every queued job, runs them in ONE transaction (BEGIN IMMEDIATE ...
    // COMMIT), and only after the COMMIT hands the replies back: a 201 always means the row is committed (rule 6).
    static final class Job {
        final Client cl; final boolean like, close; final long uid, id; final String name, body;
        Job(Client cl, boolean like, boolean close, long uid, long id, String name, String body) {
            this.cl = cl; this.like = like; this.close = close; this.uid = uid; this.id = id; this.name = name; this.body = body;
        }
    }
    static final class Done {
        final Client cl; final byte[] bytes;
        Done(Client cl, byte[] bytes) { this.cl = cl; this.bytes = bytes; }
    }
    static final java.util.concurrent.LinkedBlockingQueue<Job> jobs = new java.util.concurrent.LinkedBlockingQueue<>();
    static final java.util.concurrent.ConcurrentLinkedQueue<Done> completed = new java.util.concurrent.ConcurrentLinkedQueue<>();
    static Client curClient;
    static boolean dispatched;

    static void submit(Job j) { jobs.add(j); dispatched = true; }

    static void drainCompletions() {
        Done d;
        while ((d = completed.poll()) != null) {
            Client c = d.cl;
            c.blocked = false;
            if (c.closed) continue;                                     // the client went away meanwhile
            try {
                queueSend(c, d.bytes, 0, d.bytes.length);
                afterSend(c);                                           // also parses what the client sent meanwhile
            } catch (Throwable t) {
                close(c);
            }
        }
    }

    static byte[] http(int code, String body, boolean close) {
        byte[] b = body.getBytes(StandardCharsets.UTF_8), h = head(code), end = close ? CLOSE_END : END;
        byte[] len = Integer.toString(b.length).getBytes(StandardCharsets.US_ASCII);
        byte[] r = new byte[h.length + len.length + end.length + b.length];
        int o = 0;
        System.arraycopy(h, 0, r, o, h.length); o += h.length;
        System.arraycopy(len, 0, r, o, len.length); o += len.length;
        System.arraycopy(end, 0, r, o, end.length); o += end.length;
        System.arraycopy(b, 0, r, o, b.length);
        return r;
    }
    static byte[] httpError(int code, String msg, boolean close) { return http(code, "{\"error\":\"" + msg + "\"}", close); }

    static final long WRITE_WINDOW_MS = Long.parseLong(System.getenv().getOrDefault("WRITE_WINDOW_MS", "10"));
    static final long CKPT_MS = Long.parseLong(System.getenv().getOrDefault("CKPT_MS", "1000"));

    static void startWriter(String path) {
        Sqlite.Db wdb = Sqlite.Db.open(path);
        wdb.exec("PRAGMA synchronous=NORMAL");
        wdb.exec("PRAGMA wal_autocheckpoint=0");
        wdb.exec("PRAGMA cache_size=-65536");                // 64 MB: the like/create pages stay in our own memory too
        Sqlite.Stmt begin = wdb.prepare("BEGIN IMMEDIATE"), commit = wdb.prepare("COMMIT");
        Sqlite.Stmt insPost = wdb.prepare("INSERT INTO posts (user_id, body) VALUES (?, ?) RETURNING id, created_at");
        Sqlite.Stmt insLike = wdb.prepare("INSERT INTO likes (user_id, post_id) SELECT ?, ? WHERE EXISTS (SELECT 1 FROM posts WHERE id = ?) "
                + "ON CONFLICT (user_id, post_id) DO NOTHING");
        Sqlite.Stmt exists = wdb.prepare("SELECT 1 FROM posts WHERE id = ?");
        Thread t = new Thread(() -> {
            java.util.ArrayList<Job> batch = new java.util.ArrayList<>(256);
            byte[][] out = new byte[4096][];
            while (true) {
                try {
                    batch.clear();
                    batch.add(jobs.take());
                    // Let more writes arrive before committing: one transaction, one wake-up of the event loop and one round of
                    // dirty pages for several writes instead of one each. A write waits at most this much longer.
                    if (WRITE_WINDOW_MS > 0 && jobs.size() < 512) Thread.sleep(WRITE_WINDOW_MS);
                    jobs.drainTo(batch, 4095);
                    boolean ok = true;
                    try { begin.step(); begin.reset(); } catch (Throwable e) { ok = false; e.printStackTrace(); }
                    for (int i = 0; i < batch.size(); i++) {
                        Job j = batch.get(i);
                        try {
                            out[i] = ok ? (j.like ? runLike(wdb, insLike, exists, j) : runCreate(insPost, j)) : httpError(500, "internal server error", j.close);
                        } catch (Throwable e) {
                            e.printStackTrace();
                            out[i] = httpError(500, "internal server error", j.close);
                        }
                    }
                    if (ok) {
                        long c0 = System.nanoTime();
                        try { commit.step(); commit.reset(); long cd = System.nanoTime() - c0; if (cd > commitMax) commitMax = cd; }
                        catch (Throwable e) {
                            ok = false;
                            e.printStackTrace();
                            try { commit.reset(); wdb.exec("ROLLBACK"); } catch (Throwable ignored) { }
                        }
                    }
                    for (int i = 0; i < batch.size(); i++) {
                        Job j = batch.get(i);
                        completed.add(new Done(j.cl, ok ? out[i] : httpError(500, "internal server error", j.close)));   // never claim success for uncommitted rows
                        out[i] = null;
                    }
                    Net.wake();
                    // Checkpoint here, on the thread that writes, right after its replies are out. SQLite only restarts the WAL
                    // (reuses it from the start) when a write begins just after a checkpoint copied every frame; a checkpoint
                    // on a separate timer never gets that, and the WAL grew without limit (2 GB in 3 minutes under load).
                    long now = System.nanoTime();
                    if (now - lastCkpt > CKPT_MS * 1_000_000L) {
                        try { wdb.exec("PRAGMA wal_checkpoint(PASSIVE)"); } catch (Throwable e) { e.printStackTrace(); }
                        lastCkpt = System.nanoTime();
                        long kd = lastCkpt - now; if (kd > ckptMax) ckptMax = kd;
                    }
                } catch (Throwable e) { e.printStackTrace(); }
            }
        }, "sqlite-writer");
        t.setDaemon(true);
        t.start();
    }

    static byte[] runLike(Sqlite.Db wdb, Sqlite.Stmt insLike, Sqlite.Stmt exists, Job j) {
        insLike.bindLong(1, j.uid);
        insLike.bindLong(2, j.id);
        insLike.bindLong(3, j.id);
        boolean added;
        try {
            insLike.step();
            added = wdb.changes() > 0;                                   // first like: one statement does the existence check and the insert
        } finally { insLike.reset(); }
        if (added) return http(201, "{\"liked\":true,\"already_liked\":false,\"post_id\":" + j.id + "}", j.close);
        exists.bindLong(1, j.id);                                        // nothing inserted: either already liked, or no such post
        boolean ex;
        try { ex = exists.step() == Sqlite.ROW; } finally { exists.reset(); }
        if (!ex) return httpError(404, "post not found", j.close);
        return http(200, "{\"liked\":true,\"already_liked\":true,\"post_id\":" + j.id + "}", j.close);
    }

    static byte[] runCreate(Sqlite.Stmt insPost, Job j) {
        insPost.bindLong(1, j.uid);
        insPost.bindText(2, j.body);
        long id; String createdAt;
        try {
            insPost.step();
            id = insPost.colLong(0);
            createdAt = insPost.colString(1);
            insPost.step();                                              // run to DONE
        } finally { insPost.reset(); }
        StringBuilder sb = new StringBuilder(j.body.length() + 160).append("{\"post\":{\"id\":").append(id).append(",\"body\":");
        quote(sb, j.body);
        sb.append(",\"created_at\":");
        quote(sb, createdAt);
        sb.append(",\"author\":");
        quote(sb, j.name);
        sb.append(",\"like_count\":0}}");
        return http(201, sb.toString(), j.close);
    }

    // ------------------------------------------------------------------ database
    static Sqlite.Stmt psHealth, psFeed, psOne;
    // SQLite builds the response JSON itself: one native call and one column per request instead of ~100 JNI calls.
    static final String POST_OBJ = "json_object('id',p.id,'body',p.body,'created_at',p.created_at,'author',u.username,"
            + "'like_count',(SELECT count(*) FROM likes l WHERE l.post_id = p.id))";
    static final String FEED_SQL = "SELECT json_object('posts', json_group_array(json_object('id',id,'body',body,'created_at',created_at,"
            + "'author',username,'like_count',lc))) FROM (SELECT p.id AS id, p.body AS body, p.created_at AS created_at, "
            + "u.username AS username, (SELECT count(*) FROM likes l WHERE l.post_id = p.id) AS lc "
            + "FROM posts p JOIN users u ON u.id = p.user_id ORDER BY p.created_at DESC, p.id DESC LIMIT 20)";
    static final String ONE_SQL = "SELECT json_object('post', " + POST_OBJ + ") FROM posts p JOIN users u ON u.id = p.user_id WHERE p.id = ?";

    static void openDb() {
        String path = System.getenv("SQLITE_PATH");
        Sqlite.Db db = Sqlite.Db.open(path);
        db.exec("PRAGMA journal_mode=WAL");
        db.exec("PRAGMA synchronous=NORMAL");
        db.exec("PRAGMA wal_autocheckpoint=0");          // never checkpoint (fsync) inside a commit on the event loop
        // SQLite's own page cache lives in our process, so the kernel cannot evict it when the cgroup is full. With the
        // default 2 MB, hot pages were dropped by the OS and re-read from a busy disk, blocking the event loop for seconds.
        db.exec("PRAGMA cache_size=-98304");               // 96 MB for the reading connection
        startWriter(path);
        psHealth = db.prepare("SELECT 1");
        psFeed = db.prepare(FEED_SQL);
        psOne = db.prepare(ONE_SQL);
        psBegin = db.prepare("BEGIN");
        psCommit = db.prepare("COMMIT");
        btOk = db.btInit() == 0;
    }

    // ------------------------------------------------------------------ routing
    static void route(byte[] b, int ms, int me, int ps, int pe, boolean close, int bs, int bl) {
        try {
            int mlen = me - ms, plen = pe - ps;
            if (mlen == 3 && b[ms] == 'G' && b[ms + 1] == 'E' && b[ms + 2] == 'T') {
                if (eq(b, ps, pe, "/feed")) { feed(close); return; }
                if (eq(b, ps, pe, "/health")) { health(close); return; }
                if (plen >= 7 && startsWith(b, ps, "/posts/") && indexOf(b, (byte) '/', ps + 7, pe) < 0) { getPost(parseId(b, ps + 7, pe), close); return; }
            } else if (mlen == 4 && b[ms] == 'P' && b[ms + 1] == 'O' && b[ms + 2] == 'S' && b[ms + 3] == 'T') {
                if (eq(b, ps, pe, "/posts")) {
                    if (authFail(b, close)) return;
                    createPost(b, bs, bl, close);
                    return;
                }
                if (plen >= 12 && startsWith(b, ps, "/posts/") && eq(b, pe - 5, pe, "/like") && indexOf(b, (byte) '/', ps + 7, pe - 5) < 0) {
                    if (authFail(b, close)) return;
                    like(parseId(b, ps + 7, pe - 5), close);
                    return;
                }
            }
            error(404, "not found", close);
        } catch (Throwable t) {
            t.printStackTrace();
            error(500, "internal server error", close);
        }
    }

    static boolean eq(byte[] b, int s, int e, String lit) {
        if (e - s != lit.length()) return false;
        for (int i = 0; i < lit.length(); i++) if (b[s + i] != lit.charAt(i)) return false;
        return true;
    }

    static void health(boolean close) {
        try {
            psHealth.step();
            psHealth.reset();
            respond(200, ("{\"status\":\"ok\",\"db\":\"ok\",\"uptime_s\":" + (System.nanoTime() - START) / 1_000_000_000L + "}").getBytes(), close);
        } catch (Sqlite.SqlException e) {
            StringBuilder sb = new StringBuilder("{\"status\":\"degraded\",\"db\":\"unreachable\",\"error\":");
            quote(sb, String.valueOf(e.getMessage()));
            respond(503, sb.append('}').toString().getBytes(StandardCharsets.UTF_8), close);
        }
    }

    static void feed(boolean close) {
        if (btOk) {
            btTx = true;
            int n = Sqlite.btFeed(btBuf, BT_CAP);
            if (n >= 0) { respond(200, btBuf.asSlice(0, n), close); return; }
        }
        readTx();
        try {
            psFeed.step();
            respond(200, psFeed.colText(0), close);
        } finally { psFeed.reset(); }
    }

    static void getPost(long id, boolean close) {
        if (id < 0) { error(400, "invalid post id", close); return; }
        if (btOk) {
            btTx = true;
            int n = Sqlite.btPost(id, btBuf, BT_CAP);
            if (n > 0) { respond(200, btBuf.asSlice(0, n), close); return; }
            if (n == 0) { error(404, "post not found", close); return; }
        }
        readTx();
        psOne.bindLong(1, id);
        try {
            if (psOne.step() != Sqlite.ROW) { error(404, "post not found", close); return; }
            respond(200, psOne.colText(0), close);
        } finally { psOne.reset(); }
    }

    static void like(long id, boolean close) {
        if (id < 0) { error(400, "invalid post id", close); return; }
        submit(new Job(curClient, true, close, authUid, id, null, null));
    }

    static long parseId(byte[] b, int from, int to) {
        if (to <= from || to - from > 15) return -1;
        long v = 0;
        for (int i = from; i < to; i++) {
            int c = b[i];
            if (c < '0' || c > '9') return -1;
            v = v * 10 + (c - '0');
        }
        return v > 0 ? v : -1;
    }

    static long parseId(String s, int from, int to) {
        if (to <= from || to - from > 15) return -1;
        long v = 0;
        for (int i = from; i < to; i++) {
            char c = s.charAt(i);
            if (c < '0' || c > '9') return -1;
            v = v * 10 + (c - '0');
        }
        return v > 0 ? v : -1;
    }

    static void error(int code, String msg, boolean close) { respond(code, ("{\"error\":\"" + msg + "\"}").getBytes(), close); }



    // ------------------------------------------------------------------ JWT (HS256), verified on every request
    static int tokS = -1, tokE;                 // bearer token location in the current request buffer
    static long authUid; static String authName; // set by a successful authenticate()
    static final javax.crypto.Mac MAC = newMac();
    static javax.crypto.Mac newMac() {
        try {
            javax.crypto.Mac m = javax.crypto.Mac.getInstance("HmacSHA256");
            m.init(new javax.crypto.spec.SecretKeySpec(System.getenv().getOrDefault("JWT_SECRET", "twelve-dollar-challenge").getBytes(StandardCharsets.UTF_8), "HmacSHA256"));
            return m;
        } catch (Exception e) { throw new IllegalStateException(e); }
    }
    static final int OK = 0, INVALID_TOKEN = 1, INVALID_PAYLOAD = 2;

    /** Sends the 401 and returns true when the request has no valid token. */
    static boolean authFail(byte[] buf, boolean close) {
        if (tokS < 0) { error(401, "missing bearer token", close); return true; }
        int r = authenticate(buf, tokS, tokE);
        if (r == OK) return false;
        error(401, r == INVALID_TOKEN ? "invalid or expired token" : "invalid token payload", close);
        return true;
    }

    static int authenticate(byte[] b, int s, int e) {
        int d1 = indexOf(b, (byte) '.', s, e);
        int d2 = d1 < 0 ? -1 : indexOf(b, (byte) '.', d1 + 1, e);
        if (d2 < 0 || indexOf(b, (byte) '.', d2 + 1, e) >= 0) return INVALID_TOKEN;
        try {
            java.util.Base64.Decoder dec = java.util.Base64.getUrlDecoder();
            Json h = new Json(new String(dec.decode(Arrays.copyOfRange(b, s, d1)), StandardCharsets.UTF_8));
            h.parseDocument();
            if (!"HS256".equals(h.top.get("alg"))) return INVALID_TOKEN;
            MAC.update(b, s, d2 - s);
            byte[] want = MAC.doFinal();
            byte[] got = dec.decode(Arrays.copyOfRange(b, d2 + 1, e));
            if (!java.security.MessageDigest.isEqual(want, got)) return INVALID_TOKEN;
            Json pl = new Json(new String(dec.decode(Arrays.copyOfRange(b, d1 + 1, d2)), StandardCharsets.UTF_8));
            pl.parseDocument();
            Object exp = pl.top.get("exp");
            if (exp != null && (!(exp instanceof Double d) || d <= System.currentTimeMillis() / 1000.0)) return INVALID_TOKEN;
            Object sub = pl.top.get("sub"), name = pl.top.get("username");
            long uid = sub instanceof String ss ? parseId(ss, 0, ss.length()) : -1;
            if (uid < 0 || !(name instanceof String)) return INVALID_PAYLOAD;
            authUid = uid; authName = (String) name;
            return OK;
        } catch (Json.Bad | IllegalArgumentException ex) {
            return INVALID_TOKEN;
        }
    }

    // ------------------------------------------------------------------ POST /posts
    static void createPost(byte[] buf, int bs, int bl, boolean close) {
        Json j = new Json(new String(buf, bs, bl, StandardCharsets.UTF_8));
        try { j.parseDocument(); } catch (Json.Bad e) { error(400, "malformed JSON body", close); return; }
        Object b = j.top.get("body");
        String body = b instanceof String str ? str.strip() : "";
        if (body.isEmpty()) { error(400, "body is required", close); return; }
        if (body.codePointCount(0, body.length()) > 500) { error(400, "body must be at most 500 characters", close); return; }
        submit(new Job(curClient, false, close, authUid, 0, authName, body));
    }

    /** Appends s as a JSON string literal. */
    static void quote(StringBuilder sb, String s) {
        sb.append('"');
        for (int i = 0; i < s.length(); i++) {
            char c = s.charAt(i);
            switch (c) {
                case '"' -> sb.append("\\\"");
                case '\\' -> sb.append("\\\\");
                case '\n' -> sb.append("\\n");
                case '\r' -> sb.append("\\r");
                case '\t' -> sb.append("\\t");
                case '\b' -> sb.append("\\b");
                case '\f' -> sb.append("\\f");
                default -> { if (c < 0x20) sb.append(String.format("\\u%04x", (int) c)); else sb.append(c); }
            }
        }
        sb.append('"');
    }

    /** Strict JSON validator that captures the top-level "body" member (last duplicate wins). */
    static final class Json {
        static final class Bad extends RuntimeException { Bad() { super(null, null, false, false); } }
        final String s; int i;
        static final Object OTHER = new Object(), NULL = new Object();
        final java.util.HashMap<String, Object> top = new java.util.HashMap<>(8);   // top-level members: String, Double, Boolean, NULL, OTHER
        Json(String s) { this.s = s; }

        void parseDocument() { ws(); value(0); ws(); if (i != s.length()) throw new Bad(); }
        char peek() { if (i >= s.length()) throw new Bad(); return s.charAt(i); }
        void ws() { while (i < s.length()) { char c = s.charAt(i); if (c == ' ' || c == '\t' || c == '\n' || c == '\r') i++; else break; } }
        void expect(char c) { if (peek() != c) throw new Bad(); i++; }

        void value(int depth) {
            if (depth > 100) throw new Bad();
            char c = peek();
            if (c == '{') object(depth);
            else if (c == '[') array(depth);
            else if (c == '"') string();
            else if (c == '-' || (c >= '0' && c <= '9')) number();
            else if (s.startsWith("true", i)) i += 4;
            else if (s.startsWith("false", i)) i += 5;
            else if (s.startsWith("null", i)) i += 4;
            else throw new Bad();
        }

        Object capture(int depth) {
            char c = peek();
            if (c == '"') return string();
            if (c == '-' || (c >= '0' && c <= '9')) {
                int st = i; number();
                try { return Double.valueOf(s.substring(st, i)); } catch (NumberFormatException e) { return OTHER; }
            }
            if (s.startsWith("true", i)) { i += 4; return Boolean.TRUE; }
            if (s.startsWith("false", i)) { i += 5; return Boolean.FALSE; }
            if (s.startsWith("null", i)) { i += 4; return NULL; }
            value(depth + 1);
            return OTHER;
        }

        void object(int depth) {
            i++; ws();
            if (peek() == '}') { i++; return; }
            while (true) {
                ws();
                if (peek() != '"') throw new Bad();
                String k = string();
                ws(); expect(':'); ws();
                if (depth == 0) top.put(k, capture(depth)); else value(depth + 1);
                ws();
                char c = peek(); i++;
                if (c == ',') continue;
                if (c == '}') return;
                throw new Bad();
            }
        }

        void array(int depth) {
            i++; ws();
            if (peek() == ']') { i++; return; }
            while (true) {
                ws(); value(depth + 1); ws();
                char c = peek(); i++;
                if (c == ',') continue;
                if (c == ']') return;
                throw new Bad();
            }
        }

        void number() {
            if (peek() == '-') i++;
            char c = peek();
            if (c == '0') i++;
            else if (c >= '1' && c <= '9') { while (i < s.length() && Character.isDigit(s.charAt(i)) && s.charAt(i) < 128) i++; }
            else throw new Bad();
            if (i < s.length() && s.charAt(i) == '.') { i++; digits(); }
            if (i < s.length() && (s.charAt(i) == 'e' || s.charAt(i) == 'E')) {
                i++;
                if (i < s.length() && (s.charAt(i) == '+' || s.charAt(i) == '-')) i++;
                digits();
            }
        }
        void digits() {
            int st = i;
            while (i < s.length() && s.charAt(i) >= '0' && s.charAt(i) <= '9') i++;
            if (i == st) throw new Bad();
        }

        String string() {
            i++;                                   // opening quote
            StringBuilder sb = null; int start = i;
            while (true) {
                if (i >= s.length()) throw new Bad();
                char c = s.charAt(i);
                if (c == '"') { String r = sb == null ? s.substring(start, i) : sb.append(s, start, i).toString(); i++; return r; }
                if (c < 0x20) throw new Bad();
                if (c == '\\') {
                    if (sb == null) sb = new StringBuilder();
                    sb.append(s, start, i); i++;
                    char e = peek();
                    switch (e) {
                        case '"' -> sb.append('"'); case '\\' -> sb.append('\\'); case '/' -> sb.append('/');
                        case 'b' -> sb.append('\b'); case 'f' -> sb.append('\f'); case 'n' -> sb.append('\n');
                        case 'r' -> sb.append('\r'); case 't' -> sb.append('\t');
                        case 'u' -> {
                            if (i + 4 >= s.length()) throw new Bad();
                            int v = 0;
                            for (int k = 1; k <= 4; k++) { int d = Character.digit(s.charAt(i + k), 16); if (d < 0) throw new Bad(); v = v * 16 + d; }
                            sb.append((char) v); i += 4;
                        }
                        default -> throw new Bad();
                    }
                    i++; start = i;
                } else i++;
            }
        }
    }

    // ------------------------------------------------------------------ response writer (into shared buffer `ob`)
    static final byte[][] HEAD = new byte[600][];
    static byte[] head(int code) {
        byte[] h = HEAD[code];
        if (h == null) {
            String reason = switch (code) { case 200 -> "OK"; case 201 -> "Created"; case 400 -> "Bad Request"; case 401 -> "Unauthorized"; case 404 -> "Not Found"; case 503 -> "Service Unavailable"; default -> "Internal Server Error"; };
            h = HEAD[code] = ("HTTP/1.1 " + code + " " + reason + "\r\nContent-Type: application/json\r\nContent-Length: ").getBytes(StandardCharsets.US_ASCII);
        }
        return h;
    }
    static { for (int c : new int[]{200, 201, 400, 401, 404, 500, 503}) head(c); }
    static final byte[] CLOSE_END = "\r\nConnection: close\r\n\r\n".getBytes(StandardCharsets.US_ASCII);
    static final byte[] END = "\r\n\r\n".getBytes(StandardCharsets.US_ASCII);

    static void respond(int code, byte[] body, boolean close) {
        byte[] h = head(code), end = close ? CLOSE_END : END;
        int need = h.length + 10 + end.length + body.length;
        if (ol + need > ob.length) ob = Arrays.copyOf(ob, Math.max(ob.length * 2, ol + need));
        System.arraycopy(h, 0, ob, ol, h.length); ol += h.length;
        ol += putInt(ob, ol, body.length);
        System.arraycopy(end, 0, ob, ol, end.length); ol += end.length;
        System.arraycopy(body, 0, ob, ol, body.length); ol += body.length;
    }

    /** Same as respond(), but the body is copied straight from SQLite's native result buffer. */
    static void respond(int code, MemorySegment body, boolean close) {
        byte[] h = head(code), end = close ? CLOSE_END : END;
        int n = (int) body.byteSize();
        int need = h.length + 10 + end.length + n;
        if (ol + need > ob.length) ob = Arrays.copyOf(ob, Math.max(ob.length * 2, ol + need));
        System.arraycopy(h, 0, ob, ol, h.length); ol += h.length;
        ol += putInt(ob, ol, n);
        System.arraycopy(end, 0, ob, ol, end.length); ol += end.length;
        MemorySegment.copy(body, JAVA_BYTE, 0, ob, ol, n); ol += n;
    }

    static int putInt(byte[] b, int off, int v) {
        int digits = v >= 100000 ? 6 : v >= 10000 ? 5 : v >= 1000 ? 4 : v >= 100 ? 3 : v >= 10 ? 2 : 1;
        for (int i = digits - 1; i >= 0; i--) { b[off + i] = (byte) ('0' + v % 10); v /= 10; }
        return digits;
    }

    // ------------------------------------------------------------------ byte helpers
    static int headEnd(byte[] b, int from, int to) {
        for (int i = from; i + 3 < to; i++)
            if (b[i] == '\r' && b[i + 1] == '\n' && b[i + 2] == '\r' && b[i + 3] == '\n') return i;
        return -1;
    }
    static int indexOf(byte[] b, byte c, int from, int to) { for (int i = from; i < to; i++) if (b[i] == c) return i; return -1; }
    static int skipWs(byte[] b, int i, int to) { while (i < to && (b[i] == ' ' || b[i] == '\t')) i++; return i; }
    static boolean startsWith(byte[] b, int off, String s) {
        for (int i = 0; i < s.length(); i++) if (b[off + i] != s.charAt(i)) return false;
        return true;
    }
    static boolean startsWithIgnoreCase(byte[] b, int off, int end, String lower) {
        if (end - off < lower.length()) return false;
        for (int i = 0; i < lower.length(); i++) if (Character.toLowerCase((char) (b[off + i] & 0xff)) != lower.charAt(i)) return false;
        return true;
    }
    static long parseLong(byte[] b, int from, int to) {
        long v = 0; boolean any = false;
        for (int i = from; i < to; i++) {
            if (b[i] == ' ') break;
            if (b[i] < '0' || b[i] > '9') return -1;
            v = v * 10 + (b[i] - '0'); any = true;
            if (v > Integer.MAX_VALUE) return -1;
        }
        return any ? v : -1;
    }
    static boolean Http10(byte[] b, int off, int end) { return end - off >= 8 && b[off + 7] == '0'; }
}
