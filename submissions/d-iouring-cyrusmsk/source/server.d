module server;

import during;
import db;
import jsonx;
import outbuf;

import core.atomic : atomicStore, MemoryOrder;
import core.stdc.stdlib : calloc, free, getenv, malloc, realloc;
import core.stdc.string : memcmp, memcpy, memmove, memset, strlen;
import core.stdc.stdio : fprintf, stderr;
import core.stdc.signal : SIG_IGN;
import core.sys.linux.errno : EAGAIN, EINTR, EINVAL, EOPNOTSUPP, ENFILE, EBUSY, ETIME, errno;
private enum int ENOBUFS = 105;
import core.sys.posix.arpa.inet : inet_addr, htons;
import core.sys.posix.netinet.in_ : sockaddr_in;
import core.sys.posix.netinet.tcp : TCP_NODELAY;
import core.sys.posix.signal : SIGINT, SIGTERM, SIGPIPE, signal, sigset_t;
import core.sys.posix.sys.mman : mmap, munmap, PROT_READ, PROT_WRITE, MAP_PRIVATE, MAP_FAILED;
import core.sys.posix.sys.resource : RLIMIT_NOFILE, getrlimit, rlimit, setrlimit;
import core.sys.posix.sys.socket : AF_INET, SOCK_STREAM, SO_REUSEADDR, SO_REUSEPORT, SOL_SOCKET, bind, listen, setsockopt, sockaddr, socklen_t, socket;
import core.sys.posix.sys.time : clock_gettime, timespec, CLOCK_REALTIME, CLOCK_MONOTONIC;

nothrow @nogc:

private enum int IPPROTO_TCP = 6;
private enum int SOCK_CLOEXEC = 0x80000;
private enum int MAP_ANONYMOUS = 0x20;
private enum int SHUT_RDWR = 2;

private enum uint SQ_ENTRIES = 4096;
private enum uint CQ_ENTRIES = 65536;
private enum uint BUF_SIZE = 2048;
private enum uint BUF_COUNT = 1024;
private enum uint READS_PER_PASS = 16384;
private enum uint ANSWERS_PER_PASS = 2048;
private enum uint MAX_RINGS = 16;
private enum uint LISTENERS = 8;
private enum uint ACCEPT_DEPTH = 512;
private enum uint WAIT_MIN = 256;
private enum long WAIT_NS = 1_000_000;

private enum uint OP_ACCEPT = 1;
private enum uint OP_RECV = 2;
private enum uint OP_SEND = 3;
private enum uint OP_SHUTDOWN = 4;
private enum uint OP_CLOSE = 5;
private enum uint OP_READ = 6;

private enum size_t MAX_HEAD = 16 * 1024;
private enum size_t MAX_BODY = 1024 * 1024;
private enum size_t MAX_BODY_CHARS = 500;

private enum int MAX_FDS = 1 << 20;

private __gshared bool running = true;

private extern (C) void stopSignal(int)
{
    running = false;
}

private struct AuthClaims
{
    long uid;
    const(ubyte)[] username;
}

private enum AuthStatus
{
    ok,
    missing,
    invalidToken,
    invalidPayload
}

private struct App
{
    Db db;
    HmacSha256 hmac;
    timespec started;
    ubyte[16384] jwtHeader;
    ubyte[16384] jwtPayload;
    ubyte[16384] jwtSig;
    ubyte[16384] jwtSub;
    ubyte[16384] jwtUser;
    ubyte[16384] authUsername;
    ubyte[MAX_BODY] createBody;
}

private __gshared App app;

private struct Conn
{
    ushort gen;
    bool open;
    bool closeAfter;
    bool held;
    bool eof;
    bool closing;
    bool sending;
    bool queued;
    bool recving;
    bool ready;
    bool inBatch;
    bool answered;
    uint batchMark;
    uint sent;
    Out resp;
    Out wire;
    Out partial;
}

private struct BufRing
{
    ubyte* ring;
    ushort tail;
    ubyte* mem;
}

private struct Ring
{
    Uring uring;
    BufRing bufs;
    Conn* conns;
    bool accepting;
    uint[LISTENERS] accepts;
    uint depth;
    bool full;
    uint open;
    uint margin;
    uint reads;
    uint sqEntries;
}

private struct QEntry
{
    uint slot;
    ushort gen;
    ubyte ring;
}

private struct Vec(T)
{
    T* data;
    size_t len;
    size_t cap;

    void push(T v)
    {
        if (len == cap)
        {
            size_t nc = cap ? cap * 2 : 64;
            auto p = cast(T*) realloc(data, nc * T.sizeof);
            if (p is null)
                return;
            data = p;
            cap = nc;
        }
        data[len++] = v;
    }

    void clear()
    {
        len = 0;
    }
}

private struct Deque(T)
{
    T* data;
    size_t head;
    size_t len;
    size_t cap;

    void pushBack(T v)
    {
        if (head + len == cap)
        {
            if (head > 0)
            {
                if (len)
                    memmove(data, data + head, len * T.sizeof);
                head = 0;
            }
            if (len == cap)
            {
                size_t nc = cap ? cap * 2 : 64;
                auto p = cast(T*) realloc(data, nc * T.sizeof);
                if (p is null)
                    return;
                data = p;
                cap = nc;
            }
        }
        data[head + len] = v;
        ++len;
    }

    bool popFront(out T v)
    {
        if (len == 0)
            return false;
        v = data[head++];
        --len;
        if (len == 0)
            head = 0;
        return true;
    }
}

private struct OutPool
{
    Out[POOL_MAX] items;
    size_t len;
}

private struct Server
{
    Ring*[MAX_RINGS] rings;
    int ringCount;
    uint slots;
    int[LISTENERS] listen;
    OutPool pool;
    Vec!QEntry touched;
    Vec!QEntry held;
    Deque!QEntry rq;
    Deque!QEntry ready;
    uint answersLeft;
    bool needRing;
    long spillAfterNs;
}

private __gshared Server srv;

private Out poolTake(OutPool* p)
{
    if (p.len > 0)
    {
        Out o = p.items[--p.len];
        p.items[p.len] = Out.init;
        return o;
    }
    Out o;
    return o;
}

private void giveOut(OutPool* p, ref Out o)
{
    if (o.data is null)
    {
        o = Out.init;
        return;
    }
    if (p.len < POOL_MAX && o.cap <= 4 * OUT_CAP)
    {
        o.len = 0;
        o.failed = false;
        p.items[p.len++] = o;
    }
    else
        free(o.data);
    o = Out.init;
}

private void ensureOutPool(ref Out o, OutPool* p)
{
    if (o.data is null)
        o = poolTake(p);
}

private ulong makeUd(uint op, int ri, ushort gen, uint slot)
{
    return (cast(ulong) op << 56) |
        (cast(ulong) cast(ubyte) ri << 48) |
        (cast(ulong) gen << 32) |
        cast(ulong) slot;
}

private void bufsAdd(BufRing* b, ushort bid)
{
    auto e = cast(io_uring_buf*) (b.ring + cast(size_t) (b.tail & (BUF_COUNT - 1)) * 16);
    e.addr = cast(ulong) (b.mem + cast(size_t) bid * BUF_SIZE);
    e.len = BUF_SIZE;
    e.bid = bid;
    b.tail = cast(ushort) (b.tail + 1);
}

private void bufsPublish(BufRing* b)
{
    atomicStore!(MemoryOrder.rel)(*cast(ushort*) (b.ring + 14), b.tail);
}

private const(ubyte)[] bufsGet(BufRing* b, ushort bid, int len)
{
    if (bid >= BUF_COUNT || len <= 0)
        return null;
    size_t l = cast(size_t) len;
    if (l > BUF_SIZE)
        l = BUF_SIZE;
    size_t off = cast(size_t) bid * BUF_SIZE;
    return b.mem[off .. off + l];
}

private bool initBufRing(BufRing* b, Uring* u)
{
    size_t bytes = cast(size_t) BUF_COUNT * 16;
    auto ring = mmap(null, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (ring == MAP_FAILED)
        return false;
    auto mem = cast(ubyte*) malloc(cast(size_t) BUF_COUNT * BUF_SIZE);
    if (mem is null)
    {
        munmap(ring, bytes);
        return false;
    }
    b.ring = cast(ubyte*) ring;
    b.mem = mem;
    b.tail = 0;

    io_uring_buf_reg reg;
    reg.ring_addr = cast(ulong) b.ring;
    reg.ring_entries = BUF_COUNT;
    reg.bgid = 0;
    reg.flags = 0;
    reg.min_left = 0;
    reg.resv[] = 0;

    int rc = u.registerBufRing(reg);
    if (rc < 0)
    {
        reg.resv[0] = 1;
        rc = u.registerBufRing(reg);
    }
    if (rc < 0)
    {
        munmap(ring, bytes);
        free(mem);
        b.ring = null;
        b.mem = null;
        return false;
    }

    foreach (i; 0 .. BUF_COUNT)
        bufsAdd(b, cast(ushort) i);
    bufsPublish(b);
    return true;
}

private uint queuedCount(Ring* r)
{
    size_t cap = r.uring.capacity();
    if (cap >= r.sqEntries)
        return 0;
    return cast(uint) (cast(size_t) r.sqEntries - cap);
}

private int enterNoWait(Ring* r, uint toSubmit)
{
    r.uring.flush();
    return io_uring_enter(r.uring.fd(), toSubmit, 0, EnterFlags.GETEVENTS,
        cast(const(sigset_t)*) null);
}

private int enterWait(Ring* r, uint toSubmit, uint minComplete, long timeoutNs)
{
    r.uring.flush();
    KernelTimespec ts;
    ts.tv_sec = 0;
    ts.tv_nsec = timeoutNs;
    io_uring_getevents_arg args;
    args.sigmask = 0;
    args.sigmask_sz = 0;
    args.min_wait_usec = 0;
    args.ts = cast(ulong) &ts;
    return io_uring_enter(r.uring.fd(), toSubmit, minComplete, EnterFlags.GETEVENTS, &args);
}

private bool ensureRoom(Ring* r, size_t room)
{
    int tries;
    while (r.uring.capacity() < room)
    {
        r.uring.flush();
        uint queued = queuedCount(r);
        int rc = io_uring_enter(r.uring.fd(), queued, 0, EnterFlags.GETEVENTS,
            cast(const(sigset_t)*) null);
        if (rc < 0)
        {
            int e = errno;
            if (e == EINTR || e == EBUSY || e == EAGAIN)
            {
                io_uring_enter(r.uring.fd(), 0, 0, EnterFlags.GETEVENTS,
                    cast(const(sigset_t)*) null);
            }
        }
        ++tries;
        if (tries >= 1000)
            return false;
    }
    return true;
}

private SubmissionEntry* newEntry(Ring* r)
{
    SubmissionEntry* e = &r.uring.next();
    (*e).clear();
    return e;
}

private void armRecv(Server* s, Ring* r, int ri, uint slot, ushort gen)
{
    if (!ensureRoom(r, 1))
        return;
    auto e = newEntry(r);
    (*e).prepRecvMultishot(cast(int) slot, cast(ushort) 0, BUF_SIZE, MsgFlags.NONE);
    (*e).flags = cast(SubmissionEntryFlags) (cast(ubyte) (*e).flags |
        cast(ubyte) SubmissionEntryFlags.FIXED_FILE);
    (*e).user_data = makeUd(OP_RECV, ri, gen, slot);
}

private void armRead(Server* s, Ring* r, int ri, uint slot, ushort gen)
{
    if (!ensureRoom(r, 1))
        return;
    auto e = newEntry(r);
    (*e).prepRecv(cast(int) slot, cast(ushort) 0, 0, MsgFlags.DONTWAIT);
    (*e).flags = cast(SubmissionEntryFlags) (cast(ubyte) (*e).flags |
        cast(ubyte) SubmissionEntryFlags.FIXED_FILE);
    (*e).user_data = makeUd(OP_READ, ri, gen, slot);
}

private void armSend(Server* s, Ring* r, int ri, uint slot, Conn* c)
{
    if (c.sent >= c.wire.len)
        return;
    if (!ensureRoom(r, 1))
        return;
    auto e = newEntry(r);
    (*e).prepSend(cast(int) slot, c.wire.data[c.sent .. c.wire.len], MsgFlags.NOSIGNAL);
    (*e).flags = cast(SubmissionEntryFlags) (cast(ubyte) (*e).flags |
        cast(ubyte) SubmissionEntryFlags.FIXED_FILE);
    (*e).user_data = makeUd(OP_SEND, ri, c.gen, slot);
}

private void armClose(Server* s, Ring* r, int ri, uint slot, Conn* c)
{
    c.closing = true;
    if (!ensureRoom(r, 2))
        return;
    auto e = newEntry(r);
    (*e).prepShutdown(cast(int) slot, SHUT_RDWR);
    (*e).flags = cast(SubmissionEntryFlags) (cast(ubyte) SubmissionEntryFlags.FIXED_FILE |
        cast(ubyte) SubmissionEntryFlags.IO_HARDLINK);
    (*e).user_data = makeUd(OP_SHUTDOWN, ri, c.gen, slot);
    auto e2 = newEntry(r);
    (*e2).prepCloseDirect(0, slot);
    (*e2).user_data = makeUd(OP_CLOSE, ri, c.gen, slot);
}

private void fillAccepts(Server* s, Ring* r, int ri)
{
    uint per = r.depth / LISTENERS;
    foreach (li; 0 .. LISTENERS)
    {
        while (r.accepts[li] < per)
        {
            if (!ensureRoom(r, 1))
                return;
            auto e = newEntry(r);
            (*e).prepRW(Operation.ACCEPT, s.listen[li], null, 0, 0);
            (*e).file_index = IORING_FILE_INDEX_ALLOC;
            (*e).user_data = makeUd(OP_ACCEPT, ri, 0, cast(uint) li);
            r.accepts[li]++;
        }
    }
}

private void armAccept(Server* s, Ring* r, int ri)
{
    r.accepting = true;
    fillAccepts(s, r, ri);
}

private Ring* createRing(Server* s)
{
    Ring* r = cast(Ring*) calloc(1, Ring.sizeof);
    if (r is null)
        return null;

    SetupParameters params;
    params.flags = cast(SetupFlags) (cast(uint) SetupFlags.SINGLE_ISSUER |
        cast(uint) SetupFlags.DEFER_TASKRUN |
        cast(uint) SetupFlags.SUBMIT_ALL |
        cast(uint) SetupFlags.CQSIZE);
    params.cq_entries = CQ_ENTRIES;
    int rc = setup(r.uring, SQ_ENTRIES, params);
    if (rc < 0)
    {
        Ring* r2 = cast(Ring*) calloc(1, Ring.sizeof);
        if (r2 is null)
            return null;
        rc = setup(r2.uring, SQ_ENTRIES, SetupFlags.NONE);
        if (rc < 0)
            return null;
        r = r2;
    }

    r.sqEntries = r.uring.params().sq_entries;

    int* fds = cast(int*) malloc(cast(size_t) s.slots * int.sizeof);
    if (fds is null)
        return null;
    memset(fds, 0xFF, cast(size_t) s.slots * int.sizeof);
    rc = r.uring.registerFiles(fds[0 .. s.slots]);
    free(fds);
    if (rc < 0)
        return null;

    if (!initBufRing(&r.bufs, &r.uring))
        return null;

    r.conns = cast(Conn*) calloc(s.slots, Conn.sizeof);
    if (r.conns is null)
        return null;

    uint depth = s.slots / 16;
    if (depth < LISTENERS)
        depth = LISTENERS;
    if (depth > ACCEPT_DEPTH)
        depth = ACCEPT_DEPTH;
    depth = (depth / LISTENERS) * LISTENERS;
    r.depth = depth;

    uint margin = s.slots / 8;
    uint lo = depth + 1;
    uint hi = 2 * ACCEPT_DEPTH;
    if (margin < lo)
        margin = lo;
    if (margin > hi)
        margin = hi;
    uint q = s.slots / 4;
    if (margin > q)
        margin = q;
    r.margin = margin;
    return r;
}

private void mark(Server* s, int ri, uint slot, Conn* c)
{
    if (!c.inBatch)
    {
        c.inBatch = true;
        c.batchMark = cast(uint) c.resp.len;
        QEntry e;
        e.slot = slot;
        e.gen = c.gen;
        e.ring = cast(ubyte) ri;
        s.touched.push(e);
    }
}

private size_t startResponse(ref Out resp, int status)
{
    switch (status)
    {
    case 200:
        resp.put("HTTP/1.1 200 OK\r\n");
        break;
    case 201:
        resp.put("HTTP/1.1 201 Created\r\n");
        break;
    case 400:
        resp.put("HTTP/1.1 400 Bad Request\r\n");
        break;
    case 401:
        resp.put("HTTP/1.1 401 Unauthorized\r\n");
        break;
    case 404:
        resp.put("HTTP/1.1 404 Not Found\r\n");
        break;
    case 503:
        resp.put("HTTP/1.1 503 Service Unavailable\r\n");
        break;
    default:
        resp.put("HTTP/1.1 500 Internal Server Error\r\n");
        break;
    }
    resp.put("Content-Type: application/json\r\nContent-Length: 0000\r\n\r\n");
    return resp.len;
}

private void finishResponse(ref Out resp, size_t bodyStart)
{
    size_t n = resp.len - bodyStart;
    size_t slot = bodyStart - 8;
    char[20] digits;
    size_t d = digits.length;
    size_t v = n;
    while (true)
    {
        --d;
        digits[d] = cast(char) ('0' + v % 10);
        v /= 10;
        if (v == 0)
            break;
    }
    size_t digitsLen = digits.length - d;
    if (digitsLen == 4)
    {
        memcpy(resp.data + slot, digits.ptr + d, 4);
        return;
    }

    ptrdiff_t delta = cast(ptrdiff_t) digitsLen - 4;
    size_t newStart = cast(size_t) (cast(ptrdiff_t) bodyStart + delta);
    if (delta > 0)
    {
        if (!resp.ensure(cast(size_t) delta))
            return;
        resp.len += cast(size_t) delta;
    }
    memmove(resp.data + newStart, resp.data + bodyStart, n);
    resp.len = newStart + n;
    memcpy(resp.data + slot, digits.ptr + d, digitsLen);
    memcpy(resp.data + slot + digitsLen, "\r\n\r\n".ptr, 4);
}

private void appendError(ref Out resp, int status, const(char)[] msg)
{
    auto b = startResponse(resp, status);
    resp.put(`{"error":"`);
    resp.put(msg);
    resp.put(`"}`);
    finishResponse(resp, b);
}

private struct Request
{
    const(ubyte)[] method;
    const(ubyte)[] path;
    const(ubyte)[] auth;
    const(ubyte)[] body;
    size_t used;
}

private enum ParseResult
{
    done,
    partial,
    bad,
}

private bool eqIgnoreCase(const(ubyte)[] a, const(char)[] lower)
{
    if (a.length != lower.length)
        return false;
    foreach (i; 0 .. a.length)
    {
        ubyte c = a[i];
        if (c >= 'A' && c <= 'Z')
            c = cast(ubyte) (c + ('a' - 'A'));
        if (c != cast(ubyte) lower[i])
            return false;
    }
    return true;
}

private const(ubyte)[] trimHeader(const(ubyte)[] s)
{
    size_t start;
    size_t end = s.length;
    while (start < end && (s[start] == ' ' || s[start] == '\t'))
        ++start;
    while (end > start && (s[end - 1] == ' ' || s[end - 1] == '\t'))
        --end;
    return s[start .. end];
}

private ParseResult parseHttp(const(ubyte)[] buf, out Request req)
{
    ParseResult partialResult()
    {
        return buf.length > MAX_HEAD ? ParseResult.bad : ParseResult.partial;
    }

    size_t nl = size_t.max;
    foreach (i; 0 .. buf.length)
    {
        if (buf[i] == '\n')
        {
            nl = i;
            break;
        }
    }
    if (nl == size_t.max)
        return partialResult();
    auto line = buf[0 .. nl];
    if (line.length && line[line.length - 1] == '\r')
        line = line[0 .. line.length - 1];

    size_t sp1 = size_t.max;
    foreach (i; 0 .. line.length)
    {
        if (line[i] == ' ')
        {
            sp1 = i;
            break;
        }
    }
    if (sp1 == size_t.max)
        return ParseResult.bad;
    auto method = line[0 .. sp1];
    auto rest = line[sp1 + 1 .. $];
    size_t sp2 = size_t.max;
    foreach (i; 0 .. rest.length)
    {
        if (rest[i] == ' ')
        {
            sp2 = i;
            break;
        }
    }
    if (sp2 == size_t.max)
        return ParseResult.bad;
    auto target = rest[0 .. sp2];
    auto proto = rest[sp2 + 1 .. $];
    static immutable char[7] httpPrefix = "HTTP/1.";
    if (proto.length < httpPrefix.length || method.length == 0 || target.length == 0)
        return ParseResult.bad;
    foreach (i; 0 .. httpPrefix.length)
    {
        if (proto[i] != cast(ubyte) httpPrefix[i])
            return ParseResult.bad;
    }
    auto path = target;
    foreach (i; 0 .. target.length)
    {
        if (target[i] == '?')
        {
            path = target[0 .. i];
            break;
        }
    }

    const(ubyte)[] auth;
    size_t contentLength;
    size_t pos = nl + 1;
    while (true)
    {
        size_t hn = size_t.max;
        foreach (i; pos .. buf.length)
        {
            if (buf[i] == '\n')
            {
                hn = i;
                break;
            }
        }
        if (hn == size_t.max)
            return partialResult();
        auto l = buf[pos .. hn];
        pos = hn + 1;
        if (l.length && l[l.length - 1] == '\r')
            l = l[0 .. l.length - 1];
        if (l.length == 0)
            break;
        size_t colon = size_t.max;
        foreach (i; 0 .. l.length)
        {
            if (l[i] == ':')
            {
                colon = i;
                break;
            }
        }
        if (colon == size_t.max)
            continue;
        auto name = l[0 .. colon];
        auto valueRaw = l[colon + 1 .. $];
        if (name.length == 13 && eqIgnoreCase(name, "authorization"))
            auth = trimHeader(valueRaw);
        else if (name.length == 14 && eqIgnoreCase(name, "content-length"))
        {
            auto value = trimHeader(valueRaw);
            if (value.length == 0 || value.length > 9)
                return ParseResult.bad;
            size_t parsed;
            foreach (ubyte c; value)
            {
                if (c < '0' || c > '9')
                    return ParseResult.bad;
                parsed = parsed * 10 + (c - '0');
            }
            if (parsed > MAX_BODY)
                return ParseResult.bad;
            contentLength = parsed;
        }
        else if (name.length == 17 && eqIgnoreCase(name, "transfer-encoding"))
            return ParseResult.bad;
    }
    if (buf.length < pos + contentLength)
        return ParseResult.partial;

    req.method = method;
    req.path = path;
    req.auth = auth;
    req.body = buf[pos .. pos + contentLength];
    req.used = pos + contentLength;
    return ParseResult.done;
}

private bool bytesEq(const(ubyte)[] s, const(char)[] text)
{
    if (s.length != text.length)
        return false;
    foreach (i; 0 .. s.length)
    {
        if (s[i] != cast(ubyte) text[i])
            return false;
    }
    return true;
}

private bool hasPrefix(const(ubyte)[] s, const(char)[] prefix)
{
    if (s.length < prefix.length)
        return false;
    foreach (i; 0 .. prefix.length)
    {
        if (s[i] != cast(ubyte) prefix[i])
            return false;
    }
    return true;
}

private bool stripSuffix(const(ubyte)[] s, const(char)[] suffix, out const(ubyte)[] rest)
{
    if (s.length < suffix.length)
        return false;
    size_t off = s.length - suffix.length;
    foreach (i; 0 .. suffix.length)
    {
        if (s[off + i] != cast(ubyte) suffix[i])
            return false;
    }
    rest = s[0 .. off];
    return true;
}

private bool containsSlash(const(ubyte)[] s)
{
    foreach (ubyte c; s)
    {
        if (c == '/')
            return true;
    }
    return false;
}

private double nowSecs()
{
    timespec ts;
    if (clock_gettime(CLOCK_REALTIME, &ts) != 0)
        return 0;
    return cast(double) ts.tv_sec + cast(double) ts.tv_nsec / 1_000_000_000.0;
}

private long uptimeSecs()
{
    timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
        return 0;
    long d = cast(long) ts.tv_sec - cast(long) app.started.tv_sec;
    return d < 0 ? 0 : d;
}

private long monoNs()
{
    timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
        return 0;
    return cast(long) ts.tv_sec * 1_000_000_000L + cast(long) ts.tv_nsec;
}

private AuthStatus authenticate(const(ubyte)[] header, double now, out AuthClaims claims)
{
    static immutable char[7] bearer = "Bearer ";
    if (header.length < bearer.length)
        return AuthStatus.missing;
    foreach (i; 0 .. bearer.length)
    {
        if (header[i] != cast(ubyte) bearer[i])
            return AuthStatus.missing;
    }
    auto token = header[bearer.length .. $];
    size_t dot1 = size_t.max;
    size_t dot2 = size_t.max;
    foreach (i; 0 .. token.length)
    {
        if (token[i] == '.')
        {
            if (dot1 == size_t.max)
                dot1 = i;
            else if (dot2 == size_t.max)
                dot2 = i;
            else
                return AuthStatus.invalidToken;
        }
    }
    if (dot1 == size_t.max || dot2 == size_t.max)
        return AuthStatus.invalidToken;

    size_t sigLen;
    if (!base64UrlDecode(cast(const(char)[]) token[dot2 + 1 .. $], app.jwtSig[], sigLen) || sigLen != 32)
        return AuthStatus.invalidToken;
    ubyte[32] expected;
    app.hmac.sign(token[0 .. dot2], null, &expected);
    if (!constantTimeEqual(expected[], app.jwtSig[0 .. 32]))
        return AuthStatus.invalidToken;

    size_t headerLen;
    if (!base64UrlDecode(cast(const(char)[]) token[0 .. dot1], app.jwtHeader[], headerLen))
        return AuthStatus.invalidToken;
    if (!parseJwtHeaderHS256(app.jwtHeader[0 .. headerLen]))
        return AuthStatus.invalidToken;

    size_t payloadLen;
    if (!base64UrlDecode(cast(const(char)[]) token[dot1 + 1 .. dot2], app.jwtPayload[], payloadLen))
        return AuthStatus.invalidToken;

    Buf sub;
    sub.init(app.jwtSub[]);
    Buf username;
    username.init(app.jwtUser[]);
    double expires;
    auto pr = parseJwtPayload(app.jwtPayload[0 .. payloadLen], sub, username, expires);
    if (pr == JwtPayloadResult.malformed)
        return AuthStatus.invalidToken;
    if (pr == JwtPayloadResult.badExpiry)
        return AuthStatus.invalidToken;
    if (pr == JwtPayloadResult.badPayload)
        return AuthStatus.invalidPayload;
    if (!(now < expires))
        return AuthStatus.invalidToken;

    long uid;
    if (!parsePositiveId(cast(const(char)[]) sub.data[0 .. sub.len], uid))
        return AuthStatus.invalidPayload;
    if (username.len > app.authUsername.length)
        return AuthStatus.invalidPayload;
    if (username.len)
        memcpy(app.authUsername.ptr, username.data, username.len);
    claims.uid = uid;
    claims.username = app.authUsername[0 .. username.len];
    return AuthStatus.ok;
}

private void appendAuthError(ref Out resp, AuthStatus status)
{
    switch (status)
    {
    case AuthStatus.missing:
        appendError(resp, 401, "missing bearer token");
        break;
    case AuthStatus.invalidToken:
        appendError(resp, 401, "invalid or expired token");
        break;
    default:
        appendError(resp, 401, "invalid token payload");
        break;
    }
}

private void handleHealth(ref Out resp)
{
    if (app.db.health())
    {
        auto b = startResponse(resp, 200);
        resp.put(`{"status":"ok","db":"ok","uptime_s":`);
        resp.putLong(uptimeSecs());
        resp.putByte('}');
        finishResponse(resp, b);
    }
    else
    {
        auto b = startResponse(resp, 503);
        resp.put(`{"status":"degraded","db":"unreachable","error":`);
        putJsonString(resp, cast(const(ubyte)[]) app.db.healthError());
        resp.putByte('}');
        finishResponse(resp, b);
    }
}

private void handleCreate(ref const Request req, ref Out resp)
{
    AuthClaims claims;
    auto ast = authenticate(req.auth, nowSecs(), claims);
    if (ast != AuthStatus.ok)
    {
        appendAuthError(resp, ast);
        return;
    }

    Buf bodyBuf;
    bodyBuf.init(app.createBody[]);
    auto parsed = parseCreateBody(req.body, bodyBuf);
    if (parsed == CreateBodyResult.malformed)
    {
        appendError(resp, 400, "malformed JSON body");
        return;
    }
    if (parsed == CreateBodyResult.missing || parsed == CreateBodyResult.notString)
    {
        appendError(resp, 400, "body is required");
        return;
    }

    const(char)[] text = cast(const(char)[]) bodyBuf.data[0 .. bodyBuf.len];
    text = trimJs(text);
    if (text.length == 0)
    {
        appendError(resp, 400, "body is required");
        return;
    }
    if (text.length > MAX_BODY_CHARS && codepointCount(text) > MAX_BODY_CHARS)
    {
        appendError(resp, 400, "body must be at most 500 characters");
        return;
    }

    long id;
    char[64] created;
    int createdLen;
    if (!app.db.insertPost(claims.uid, cast(const(ubyte)[]) text, id,
        cast(ubyte*) created.ptr, createdLen))
    {
        appendError(resp, 500, "internal server error");
        return;
    }

    auto b = startResponse(resp, 201);
    resp.put(`{"post":{"id":`);
    resp.putLong(id);
    resp.put(`,"body":`);
    putJsonString(resp, cast(const(ubyte)[]) text);
    resp.put(`,"created_at":`);
    putJsonString(resp, cast(const(ubyte)[]) created[0 .. createdLen]);
    resp.put(`,"author":`);
    putJsonString(resp, claims.username);
    resp.put(`,"like_count":0}}`);
    finishResponse(resp, b);
}

private void handleLike(ref const Request req, const(ubyte)[] idText, ref Out resp)
{
    AuthClaims claims;
    auto ast = authenticate(req.auth, nowSecs(), claims);
    if (ast != AuthStatus.ok)
    {
        appendAuthError(resp, ast);
        return;
    }

    long id;
    if (!parsePositiveId(cast(const(char)[]) idText, id))
    {
        appendError(resp, 400, "invalid post id");
        return;
    }
    int ex = app.db.postExists(id);
    if (ex == 0)
    {
        appendError(resp, 404, "post not found");
        return;
    }
    if (ex < 0)
    {
        appendError(resp, 500, "internal server error");
        return;
    }
    int created = app.db.insertLike(claims.uid, id);
    if (created < 0)
    {
        appendError(resp, 500, "internal server error");
        return;
    }
    auto b = startResponse(resp, created != 0 ? 201 : 200);
    if (created != 0)
        resp.put(`{"liked":true,"already_liked":false,"post_id":`);
    else
        resp.put(`{"liked":true,"already_liked":true,"post_id":`);
    resp.putLong(id);
    resp.putByte('}');
    finishResponse(resp, b);
}

private void handleRequest(ref const Request req, ref Out resp)
{
    auto p = req.path;
    if (bytesEq(req.method, "GET"))
    {
        if (bytesEq(p, "/feed"))
        {
            size_t markPos = resp.len;
            auto b = startResponse(resp, 200);
            if (!app.db.feed(resp))
            {
                resp.truncate(markPos);
                appendError(resp, 500, "internal server error");
                return;
            }
            finishResponse(resp, b);
        }
        else if (hasPrefix(p, "/posts/"))
        {
            auto rest = p[7 .. $];
            if (!containsSlash(rest))
            {
                long id;
                if (!parsePositiveId(cast(const(char)[]) rest, id))
                {
                    appendError(resp, 400, "invalid post id");
                    return;
                }
                size_t markPos = resp.len;
                auto b = startResponse(resp, 200);
                PostLookup result;
                if (!app.db.post(id, resp, result))
                {
                    resp.truncate(markPos);
                    appendError(resp, 500, "internal server error");
                    return;
                }
                if (result == PostLookup.missing)
                {
                    resp.truncate(markPos);
                    appendError(resp, 404, "post not found");
                    return;
                }
                finishResponse(resp, b);
                return;
            }
            appendError(resp, 404, "not found");
        }
        else if (bytesEq(p, "/health"))
            handleHealth(resp);
        else
            appendError(resp, 404, "not found");
    }
    else if (bytesEq(req.method, "POST"))
    {
        if (bytesEq(p, "/posts"))
            handleCreate(req, resp);
        else if (hasPrefix(p, "/posts/"))
        {
            auto rest = p[7 .. $];
            const(ubyte)[] idText;
            if (stripSuffix(rest, "/like", idText) && !containsSlash(idText))
                handleLike(req, idText, resp);
            else
                appendError(resp, 404, "not found");
        }
        else
            appendError(resp, 404, "not found");
    }
    else
        appendError(resp, 404, "not found");
}

private void queueRead(Server* s, Ring* r, int ri, uint slot, Conn* c)
{
    if (!c.queued)
    {
        c.queued = true;
        QEntry e;
        e.slot = slot;
        e.gen = c.gen;
        e.ring = cast(ubyte) ri;
        s.rq.pushBack(e);
    }
}

private void finishConn(Server* s, int ri, uint slot, Conn* c)
{
    if (c.held || c.ready)
        c.eof = true;
    else
    {
        c.closeAfter = true;
        mark(s, ri, slot, c);
    }
}

private void stash(Server* s, Conn* c, const(ubyte)[] data)
{
    if (c.partial.data is null)
        c.partial = poolTake(&s.pool);
    c.partial.putBytes(data);
}

private void received(Server* s, int ri, uint slot, Conn* c, const(ubyte)[] data)
{
    if (c.closeAfter)
        return;
    if (c.held || c.ready || s.answersLeft == 0)
    {
        stash(s, c, data);
        if (!c.held && !c.ready)
        {
            c.ready = true;
            QEntry e;
            e.slot = slot;
            e.gen = c.gen;
            e.ring = cast(ubyte) ri;
            s.ready.pushBack(e);
        }
    }
    else
    {
        if (s.answersLeft > 0)
            --s.answersLeft;
        serve(s, ri, slot, c, data);
    }
}

private void serve(Server* s, int ri, uint slot, Conn* c, const(ubyte)[] data)
{
    if (c.closeAfter)
        return;

    Out work;
    bool usingPartial;
    const(ubyte)[] buf;
    if (c.partial.data !is null && c.partial.len > 0)
    {
        work = c.partial;
        c.partial = Out.init;
        work.putBytes(data);
        if (work.failed)
        {
            giveOut(&s.pool, work);
            return;
        }
        buf = work.data[0 .. work.len];
        usingPartial = true;
    }
    else if (c.partial.data !is null)
    {
        giveOut(&s.pool, c.partial);
        c.partial = Out.init;
        if (data.length == 0)
            return;
        buf = data;
        usingPartial = false;
    }
    else
    {
        if (data.length == 0)
            return;
        buf = data;
        usingPartial = false;
    }

    size_t off;
    while (true)
    {
        Request req;
        auto pr = parseHttp(buf[off .. $], req);
        if (pr == ParseResult.done)
        {
            if (bytesEq(req.method, "POST") && app.db.writesHeld())
            {
                if (!c.held)
                {
                    c.held = true;
                    QEntry e;
                    e.slot = slot;
                    e.gen = c.gen;
                    e.ring = cast(ubyte) ri;
                    s.held.push(e);
                }
                break;
            }
            mark(s, ri, slot, c);
            c.answered = true;
            ensureOutPool(c.resp, &s.pool);
            handleRequest(req, c.resp);
            off += req.used;
            if (off == buf.length)
                break;
        }
        else if (pr == ParseResult.partial)
            break;
        else
        {
            mark(s, ri, slot, c);
            c.answered = true;
            ensureOutPool(c.resp, &s.pool);
            appendError(c.resp, 400, "bad request");
            c.closeAfter = true;
            off = buf.length;
            break;
        }
    }

    size_t restLen = buf.length - off;
    if (restLen == 0)
    {
        if (usingPartial)
            giveOut(&s.pool, work);
    }
    else if (!usingPartial)
    {
        Out p = poolTake(&s.pool);
        p.putBytes(buf[off .. $]);
        if (p.failed)
            giveOut(&s.pool, p);
        else
            c.partial = p;
    }
    else
    {
        memmove(work.data, work.data + off, restLen);
        work.len = restLen;
        c.partial = work;
    }
}

private size_t drain(Server* s, int ri)
{
    Ring* r = s.rings[ri];
    size_t n;
    while (!r.uring.empty())
    {
        auto cqe = r.uring.front;
        ulong u = cqe.user_data;
        int res = cqe.res;
        uint flags = cast(uint) cqe.flags;
        r.uring.popFront();
        ++n;

        uint op = cast(uint) (u >> 56);
        ushort gen = cast(ushort) ((u >> 32) & 0xFFFF);
        uint slot = cast(uint) u;
        bool hasBid = (flags & cast(uint) CQEFlags.BUFFER) != 0;
        ushort bid = cast(ushort) ((flags >> 16) & 0xFFFF);

        switch (op)
        {
        case OP_ACCEPT:
            if (slot < LISTENERS && r.accepts[slot] > 0)
                r.accepts[slot]--;
            if (res >= 0)
            {
                uint cslot = cast(uint) res;
                if (cslot < s.slots)
                {
                    Conn* c = &r.conns[cslot];
                    ushort g = cast(ushort) (c.gen + 1);
                    giveOut(&s.pool, c.resp);
                    giveOut(&s.pool, c.wire);
                    giveOut(&s.pool, c.partial);
                    memset(c, 0, Conn.sizeof);
                    c.gen = g;
                    c.open = true;
                    armRecv(s, r, ri, cslot, g);
                    r.open++;
                    if (r.open + r.margin >= s.slots)
                        r.full = true;
                }
            }
            else if (res == -ENFILE)
                r.full = true;
            break;

        case OP_RECV:
            if (slot >= s.slots)
            {
                if (hasBid)
                    bufsAdd(&r.bufs, bid);
                break;
            }
            {
                Conn* c = &r.conns[slot];
                if (c.gen != gen || !c.open || c.closing)
                {
                    if (hasBid)
                        bufsAdd(&r.bufs, bid);
                    break;
                }
                if (res > 0)
                {
                    if (hasBid)
                    {
                        received(s, ri, slot, c, bufsGet(&r.bufs, bid, res));
                        bufsAdd(&r.bufs, bid);
                    }
                    if ((flags & cast(uint) CQEFlags.MORE) == 0)
                        queueRead(s, r, ri, slot, c);
                }
                else if (res == -ENOBUFS)
                    queueRead(s, r, ri, slot, c);
                else
                {
                    if (hasBid)
                        bufsAdd(&r.bufs, bid);
                    finishConn(s, ri, slot, c);
                }
            }
            break;

        case OP_READ:
            if (r.reads > 0)
                --r.reads;
            if (slot >= s.slots)
            {
                if (hasBid)
                    bufsAdd(&r.bufs, bid);
                break;
            }
            {
                Conn* c = &r.conns[slot];
                if (c.gen != gen || !c.open || c.closing)
                {
                    if (hasBid)
                        bufsAdd(&r.bufs, bid);
                    break;
                }
                c.recving = false;
                if (res > 0)
                {
                    if (!hasBid)
                    {
                        queueRead(s, r, ri, slot, c);
                        break;
                    }
                    received(s, ri, slot, c, bufsGet(&r.bufs, bid, res));
                    bufsAdd(&r.bufs, bid);
                    if (cast(uint) res == BUF_SIZE)
                        queueRead(s, r, ri, slot, c);
                    else
                        armRecv(s, r, ri, slot, gen);
                }
                else if (res == -EAGAIN)
                    armRecv(s, r, ri, slot, gen);
                else if (res == -ENOBUFS)
                    queueRead(s, r, ri, slot, c);
                else
                {
                    if (hasBid)
                        bufsAdd(&r.bufs, bid);
                    finishConn(s, ri, slot, c);
                }
            }
            break;

        case OP_SEND:
            if (slot >= s.slots)
                break;
            {
                Conn* c = &r.conns[slot];
                if (c.gen != gen || !c.sending)
                    break;
                if (res < 0)
                {
                    c.sending = false;
                    giveOut(&s.pool, c.wire);
                    giveOut(&s.pool, c.resp);
                    c.closeAfter = true;
                    mark(s, ri, slot, c);
                }
                else
                {
                    c.sent += cast(uint) res;
                    if (cast(size_t) c.sent < c.wire.len)
                        armSend(s, r, ri, slot, c);
                    else
                    {
                        c.sending = false;
                        giveOut(&s.pool, c.wire);
                        if (c.resp.len > 0 || c.closeAfter)
                            mark(s, ri, slot, c);
                        else
                            giveOut(&s.pool, c.resp);
                    }
                }
            }
            break;

        case OP_CLOSE:
            if (slot < s.slots)
            {
                Conn* c = &r.conns[slot];
                if (c.gen == gen && c.open)
                {
                    ushort g = c.gen;
                    giveOut(&s.pool, c.resp);
                    giveOut(&s.pool, c.wire);
                    giveOut(&s.pool, c.partial);
                    memset(c, 0, Conn.sizeof);
                    c.gen = g;
                    r.open--;
                }
            }
            if (r.full && r.open + 2 * r.margin < s.slots)
            {
                r.full = false;
                r.accepting = true;
            }
            break;

        default:
            break;
        }
    }

    bufsPublish(&r.bufs);
    if (r.accepting)
    {
        if (r.full)
        {
            r.accepting = false;
            s.needRing = true;
        }
        else
            fillAccepts(s, r, ri);
    }
    return n;
}

private void runReady(Server* s)
{
    while (s.answersLeft > 0)
    {
        QEntry e;
        if (!s.ready.popFront(e))
            break;
        if (e.ring >= s.ringCount || e.slot >= s.slots)
            continue;
        Ring* r = s.rings[e.ring];
        Conn* c = &r.conns[e.slot];
        if (c.gen != e.gen || !c.open || c.closing)
            continue;
        c.ready = false;
        if (c.held)
            continue;
        --s.answersLeft;
        const(ubyte)[] empty;
        serve(s, e.ring, e.slot, c, empty);
        if (c.eof && !c.held)
        {
            c.closeAfter = true;
            mark(s, e.ring, e.slot, c);
        }
    }
}

private size_t issueReads(Server* s, size_t budget)
{
    size_t issued;
    size_t count = s.rq.len;
    for (size_t k; k < count; ++k)
    {
        if (issued == budget)
            break;
        QEntry e;
        if (!s.rq.popFront(e))
            break;
        if (e.ring >= s.ringCount || e.slot >= s.slots)
            continue;
        Ring* r = s.rings[e.ring];
        Conn* c = &r.conns[e.slot];
        if (c.gen != e.gen || !c.open || c.closing)
            continue;
        if (c.recving || r.reads >= BUF_COUNT)
        {
            s.rq.pushBack(e);
            continue;
        }
        c.queued = false;
        c.recving = true;
        r.reads++;
        issued++;
        armRead(s, r, e.ring, e.slot, e.gen);
    }
    return issued;
}

private void drainRings(Server* s, ref size_t n)
{
    for (int ri; ri < s.ringCount; ++ri)
        n += drain(s, ri);
}

private size_t readRounds(Server* s)
{
    size_t n;
    size_t budget = READS_PER_PASS;
    while (budget > 0 && s.rq.len > 0)
    {
        size_t k = issueReads(s, budget);
        if (k == 0)
            break;
        budget -= k;
        for (int ri; ri < s.ringCount; ++ri)
        {
            Ring* r = s.rings[ri];
            uint queued = queuedCount(r);
            if (queued > 0)
            {
                int rc = enterNoWait(r, queued);
                if (rc < 0)
                {
                    int e = errno;
                    if (e != EINTR && e != EBUSY && e != EAGAIN)
                    {
                    }
                }
            }
        }
        drainRings(s, n);
    }
    return n;
}

private void releaseHeld(Server* s)
{
    QEntry* data = s.held.data;
    size_t len = s.held.len;
    s.held.data = null;
    s.held.len = 0;
    s.held.cap = 0;
    foreach (k; 0 .. len)
    {
        QEntry e = data[k];
        if (e.ring >= s.ringCount || e.slot >= s.slots)
            continue;
        Ring* r = s.rings[e.ring];
        Conn* c = &r.conns[e.slot];
        if (c.gen != e.gen || !c.open || c.closing)
            continue;
        c.held = false;
        const(ubyte)[] empty;
        serve(s, e.ring, e.slot, c, empty);
        if (c.eof && !c.held)
        {
            c.closeAfter = true;
            mark(s, e.ring, e.slot, c);
        }
    }
    if (data !is null)
        free(data);
}

private bool spill(Server* s)
{
    foreach (ri; 0 .. s.ringCount)
    {
        if (s.rings[ri].accepting)
            return true;
    }
    foreach (ri; 0 .. s.ringCount)
    {
        if (!s.rings[ri].full)
        {
            armAccept(s, s.rings[ri], ri);
            return true;
        }
    }
    if (s.ringCount >= cast(int) MAX_RINGS)
    {
        fprintf(stderr, "connection limit reached (%u rings)\n", MAX_RINGS);
        return false;
    }
    Ring* r = createRing(s);
    if (r is null)
    {
        fprintf(stderr, "cannot add ring\n");
        return false;
    }
    int ri = s.ringCount;
    s.rings[ri] = r;
    s.ringCount++;
    armAccept(s, r, ri);
    fprintf(stderr, "ring %d added (%u slots each)\n", ri, s.slots);
    return true;
}

private void endBatch(Server* s)
{
    bool committed = app.db.commit();
    app.db.tick();
    foreach (k; 0 .. s.touched.len)
    {
        QEntry e = s.touched.data[k];
        if (e.ring >= s.ringCount || e.slot >= s.slots)
            continue;
        Ring* r = s.rings[e.ring];
        Conn* c = &r.conns[e.slot];
        if (!committed && c.answered)
        {
            ensureOutPool(c.resp, &s.pool);
            c.resp.truncate(c.batchMark);
            appendError(c.resp, 500, "internal server error");
            c.closeAfter = true;
        }
        c.inBatch = false;
        c.answered = false;
        if (!c.open || c.closing || c.sending)
            continue;
        if (c.resp.len > 0)
        {
            Out next = c.resp;
            c.resp = Out.init;
            if (c.wire.data !is null)
                giveOut(&s.pool, c.wire);
            c.wire = next;
            c.sent = 0;
            c.sending = true;
            armSend(s, r, e.ring, e.slot, c);
        }
        else if (c.closeAfter)
            armClose(s, r, e.ring, e.slot, c);
    }
    s.touched.clear();

    if (s.needRing)
    {
        long now = monoNs();
        if (now >= s.spillAfterNs)
        {
            s.needRing = !spill(s);
            if (s.needRing)
                s.spillAfterNs = now + 1_000_000_000L;
        }
    }
}

private const(char)* envC(const(char)* name, const(char)* fallback)
{
    auto v = getenv(name);
    if (v is null || v[0] == 0)
        return fallback;
    return v;
}

private bool parsePort(const(char)* text, out ushort port)
{
    if (text is null || text[0] == 0)
        return false;
    uint v;
    for (size_t i; text[i]; ++i)
    {
        char c = text[i];
        if (c < '0' || c > '9')
            return false;
        v = v * 10 + cast(uint) (c - '0');
        if (v > 65535)
            return false;
    }
    port = cast(ushort) v;
    return true;
}

private int makeListener(const(char)* host, ushort port)
{
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return -1;
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, cast(socklen_t) int.sizeof);
    if (setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &one, cast(socklen_t) int.sizeof) < 0)
        return -1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, cast(socklen_t) int.sizeof);
    sockaddr_in addr;
    memset(&addr, 0, addr.sizeof);
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = inet_addr(host);
    if (bind(fd, cast(sockaddr*) &addr, cast(socklen_t) addr.sizeof) < 0)
        return -1;
    if (listen(fd, 65535) < 0)
        return -1;
    return fd;
}

private uint descriptorSlots()
{
    rlimit rl;
    if (getrlimit(RLIMIT_NOFILE, &rl) != 0)
        return 65536;
    rl.rlim_cur = rl.rlim_max;
    setrlimit(RLIMIT_NOFILE, &rl);
    getrlimit(RLIMIT_NOFILE, &rl);
    ulong cur = cast(ulong) rl.rlim_cur;
    if (cur > MAX_FDS)
        cur = MAX_FDS;
    if (cur < 1024)
        cur = 1024;
    return cast(uint) cur;
}

public int pgoTrain()
{
    return 0;
}

public int run()
{
    const(char)* hostC = envC("HOST", "0.0.0.0");
    const(char)* portC = envC("PORT", "80");
    const(char)* dbC = envC("SQLITE_PATH", "/app/feed.db");
    const(char)* secretC = envC("JWT_SECRET", "twelve-dollar-challenge");

    ushort port;
    if (!parsePort(portC, port))
        return 2;

    signal(SIGPIPE, SIG_IGN);
    signal(SIGINT, cast(void function(int)) &stopSignal);
    signal(SIGTERM, cast(void function(int)) &stopSignal);

    char[512] err;
    if (!app.db.open(dbC, err.ptr, cast(int) err.length))
    {
        fprintf(stderr, "database: %s\n", err.ptr);
        return 1;
    }
    const(char)[] secret = secretC[0 .. strlen(secretC)];
    app.hmac.init(secret);
    clock_gettime(CLOCK_MONOTONIC, &app.started);

    Server* s = &srv;
    s.slots = descriptorSlots();
    s.spillAfterNs = monoNs();

    foreach (li; 0 .. LISTENERS)
    {
        s.listen[li] = makeListener(hostC, port);
        if (s.listen[li] < 0)
        {
            fprintf(stderr, "listen %s:%u failed\n", hostC, cast(uint) port);
            return 1;
        }
    }

    Ring* r = createRing(s);
    if (r is null)
    {
        fprintf(stderr, "io_uring setup failed\n");
        return 1;
    }
    s.rings[0] = r;
    s.ringCount = 1;
    armAccept(s, r, 0);
    fprintf(stderr, "listening on %s:%u; io_uring, %u direct descriptors per ring\n",
        hostC, cast(uint) port, s.slots);

    while (running)
    {
        bool busy = s.rq.len > 0 || s.ready.len > 0;
        for (int ri = s.ringCount - 1; ri >= 0; --ri)
        {
            Ring* ring = s.rings[ri];
            uint queued = queuedCount(ring);
            int rc;
            if (ri == 0 && !busy)
                rc = enterWait(ring, queued, WAIT_MIN, WAIT_NS);
            else
                rc = enterNoWait(ring, queued);
            if (rc < 0)
            {
                int e = errno;
                if (e != EINTR && e != ETIME && e != EBUSY && e != EAGAIN)
                {
                }
            }
        }
        s.answersLeft = ANSWERS_PER_PASS;
        size_t n;
        drainRings(s, n);
        runReady(s);
        n += readRounds(s);
        if (s.held.len > 0 && !app.db.writesHeld())
            releaseHeld(s);
        endBatch(s);
    }
    return 0;
}
