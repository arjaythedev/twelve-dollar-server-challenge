# Baseline transport: single-threaded, level-triggered epoll on raw fds (no libuv, no Tasks).
# Phase 4 replaces this with io_uring; it stays as the fallback.

const AF_INET = Cint(2)
const SOCK_STREAM = Cint(1)
const SOCK_NONBLOCK = Cint(0o4000)
const SOCK_CLOEXEC = Cint(0o2000000)
const SOL_SOCKET = Cint(1)
const SO_REUSEADDR = Cint(2)
const SO_RCVBUF = Cint(8)
const IPPROTO_TCP = Cint(6)
const TCP_NODELAY = Cint(1)
const TCP_DEFER_ACCEPT = Cint(9)
const TCP_QUICKACK = Cint(12)
# Listener options (ideas: ficshscript-iouring-32bitx64bit #592 TCP_DEFER_ACCEPT=1 and TCP_QUICKACK=0 after listen,
# nish-std-amritk #606 QUICKACK=0): an accept completes only once the first request is in (one wakeup, not two),
# and no bare ACKs. JR_DEFACC=1 / JR_QUICKACK0=1: dev A/B only (dev/ct.sh DEFACC= QUICKACK0=); empty: off.
const DEFACC = get(ENV, "JR_DEFACC", "") == "1"
const QUICKACK0 = get(ENV, "JR_QUICKACK0", "") == "1"
# JR_RCVBUF=<bytes>: listener SO_RCVBUF, set before bind so accepted sockets inherit it (and the window scale
# it implies). Dev A/B only (dev/ct.sh RCVBUF=); empty: kernel default.
const RCVBUF = something(tryparse(Int, get(ENV, "JR_RCVBUF", "")), 0)
const MSG_NOSIGNAL = Cint(0x4000)
const EPOLLIN = UInt32(0x001)
const EPOLLOUT = UInt32(0x004)
const EPOLLERR = UInt32(0x008)
const EPOLLHUP = UInt32(0x010)
const EPOLL_CTL_ADD = Cint(1)
const EPOLL_CTL_DEL = Cint(2)
const EPOLL_CTL_MOD = Cint(3)
const EAGAIN = 11
const EINTR = 4
const EMFILE = 24
const ENFILE = 23

const MAXEV = 1024
const RBUF_SHARED = 1 << 18     # one read buffer shared by all connections
const SPILL_SIZE = 16384        # pooled per-connection buffer, only while a request or a send is incomplete
const STATS_EVERY = 10.0        # seconds between "stats" lines in the log (JR_DEBUG=1 only)

# Per-connection state. An idle connection holds no buffers: inbuf/outbuf are EMPTY unless a partial
# request is waiting for more bytes or a response could not be sent in full.
mutable struct Conn
    fd::Cint
    inbuf::Vector{UInt8}
    inlen::Int
    outbuf::Vector{UInt8}
    outoff::Int
    outlen::Int
    pollout::Bool
    closing::Bool
end
const EMPTY = UInt8[]

const EVSCRATCH = zeros(UInt8, 12)

function ep_ctl(ep::Cint, op::Cint, fd::Cint, events::UInt32)
    ptr = pointer(EVSCRATCH)
    GC.@preserve EVSCRATCH begin
        unsafe_store!(Ptr{UInt32}(ptr), events)
        unsafe_store!(Ptr{UInt64}(ptr + 4), UInt64(fd))
        ccall(:epoll_ctl, Cint, (Cint, Cint, Cint, Ptr{UInt8}), ep, op, fd, ptr)
    end
end

function setopt(fd::Cint, level::Cint, opt::Cint, value::Cint)
    valref = Ref(value)
    ccall(:setsockopt, Cint, (Cint, Cint, Cint, Ref{Cint}, Cuint), fd, level, opt, valref, 4)
end

function listen_tcp(host::String, port::Int)
    fd = ccall(:socket, Cint, (Cint, Cint, Cint), AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0)
    fd < 0 && error("socket: $(Libc.strerror(Libc.errno()))")
    setopt(fd, SOL_SOCKET, SO_REUSEADDR, Cint(1))
    setopt(fd, IPPROTO_TCP, TCP_NODELAY, Cint(1))         # inherited by accepted sockets
    RCVBUF > 0 && setopt(fd, SOL_SOCKET, SO_RCVBUF, Cint(RCVBUF))
    addr = zeros(UInt8, 16)                               # struct sockaddr_in
    addr[1] = 0x02                                        # AF_INET, little endian
    addr[3] = (port >> 8) % UInt8
    addr[4] = port % UInt8
    ok = GC.@preserve addr ccall(:inet_pton, Cint, (Cint, Cstring, Ptr{UInt8}), AF_INET, host, pointer(addr, 5))
    ok == 1 || error("HOST must be an IPv4 address, got $host")
    ccall(:bind, Cint, (Cint, Ptr{UInt8}, Cuint), fd, addr, 16) == 0 ||
        error("bind $host:$port: $(Libc.strerror(Libc.errno()))")
    ccall(:listen, Cint, (Cint, Cint), fd, 65535) == 0 || error("listen: $(Libc.strerror(Libc.errno()))")
    DEFACC && setopt(fd, IPPROTO_TCP, TCP_DEFER_ACCEPT, Cint(1))
    QUICKACK0 && setopt(fd, IPPROTO_TCP, TCP_QUICKACK, Cint(0))
    fd
end

mutable struct Loop
    ep::Cint
    lfd::Cint
    listening::Bool             # false while accept is paused after EMFILE/ENFILE
    resume_at::Float64
    conns::Vector{Union{Nothing,Conn}}
    pool::Vector{Conn}
    spill::Vector{Vector{UInt8}}
    nconns::Int
    rbuf::Vector{UInt8}
    out::Buf
end

function take_spill!(loop::Loop, need::Int)
    need > SPILL_SIZE && return Vector{UInt8}(undef, need)          # rare: big request or response
    isempty(loop.spill) ? Vector{UInt8}(undef, SPILL_SIZE) : pop!(loop.spill)
end
@inline give_spill!(loop::Loop, spill::Vector{UInt8}) = (length(spill) == SPILL_SIZE && push!(loop.spill, spill); nothing)

function close_conn!(loop::Loop, conn::Conn)
    ccall(:close, Cint, (Cint,), conn.fd)
    loop.conns[conn.fd+1] = nothing
    @dbg loop.nconns -= 1
    conn.inbuf !== EMPTY && give_spill!(loop, conn.inbuf)
    conn.outbuf !== EMPTY && give_spill!(loop, conn.outbuf)
    conn.fd = -1; conn.inbuf = EMPTY; conn.inlen = 0; conn.outbuf = EMPTY; conn.outoff = 0; conn.outlen = 0
    conn.pollout = false; conn.closing = false
    push!(loop.pool, conn)
    nothing
end

function accept_all!(loop::Loop)
    while true
        fd = ccall(:accept4, Cint, (Cint, Ptr{Cvoid}, Ptr{Cvoid}, Cint), loop.lfd, C_NULL, C_NULL,
            SOCK_NONBLOCK | SOCK_CLOEXEC)
        if fd < 0
            err = Libc.errno()
            if err == EMFILE || err == ENFILE      # out of fds: stop polling the listener for a moment, or the
                ep_ctl(loop.ep, EPOLL_CTL_DEL, loop.lfd, UInt32(0))  # level-triggered event would spin the loop
                loop.listening = false
                loop.resume_at = time() + 0.1
            end
            return nothing
        end
        if fd + 1 > length(loop.conns)
            old = length(loop.conns)
            resize!(loop.conns, 2 * (fd + 1))
            fill!(view(loop.conns, old+1:length(loop.conns)), nothing)
        end
        conn = isempty(loop.pool) ? Conn(fd, EMPTY, 0, EMPTY, 0, 0, false, false) : pop!(loop.pool)
        conn.fd = fd
        loop.conns[fd+1] = conn
        @dbg loop.nconns += 1
        ep_ctl(loop.ep, EPOLL_CTL_ADD, fd, EPOLLIN)
    end
end

@inline function arm_out!(loop::Loop, conn::Conn, on::Bool)
    conn.pollout == on && return nothing
    conn.pollout = on
    ep_ctl(loop.ep, EPOLL_CTL_MOD, conn.fd, on ? (EPOLLIN | EPOLLOUT) : EPOLLIN)
    nothing
end

# Sends ptr[1:nbytes] (or queues it behind an incomplete earlier send). Returns false if the connection closed.
function send_or_queue!(loop::Loop, conn::Conn, ptr::Ptr{UInt8}, nbytes::Int)
    if conn.outlen > conn.outoff                      # earlier bytes still queued: keep the order
        need = conn.outlen + nbytes
        need > length(conn.outbuf) && resize!(conn.outbuf, max(need, 2 * length(conn.outbuf)))
        GC.@preserve conn unsafe_copyto!(pointer(conn.outbuf, conn.outlen + 1), ptr, nbytes)
        conn.outlen = need
        return true
    end
    sent = 0
    while sent < nbytes
        nsent = ccall(:send, Cssize_t, (Cint, Ptr{UInt8}, Csize_t, Cint), conn.fd, ptr + sent, nbytes - sent, MSG_NOSIGNAL)
        if nsent > 0
            sent += nsent
            continue
        end
        err = Libc.errno()
        err == EINTR && continue
        if err == EAGAIN
            rem = nbytes - sent
            conn.outbuf = take_spill!(loop, rem)
            GC.@preserve conn unsafe_copyto!(pointer(conn.outbuf), ptr + sent, rem)
            conn.outoff = 0; conn.outlen = rem
            arm_out!(loop, conn, true)
            return true
        end
        close_conn!(loop, conn)
        return false
    end
    if conn.closing
        close_conn!(loop, conn)
        return false
    end
    true
end

function on_writable!(loop::Loop, conn::Conn)
    while conn.outoff < conn.outlen
        nsent = GC.@preserve conn ccall(:send, Cssize_t, (Cint, Ptr{UInt8}, Csize_t, Cint),
            conn.fd, pointer(conn.outbuf, conn.outoff + 1), conn.outlen - conn.outoff, MSG_NOSIGNAL)
        if nsent > 0
            conn.outoff += nsent
            continue
        end
        err = Libc.errno()
        err == EINTR && continue
        err == EAGAIN && return true
        close_conn!(loop, conn)
        return false
    end
    give_spill!(loop, conn.outbuf)
    conn.outbuf = EMPTY; conn.outoff = 0; conn.outlen = 0
    arm_out!(loop, conn, false)
    if conn.closing
        close_conn!(loop, conn)
        return false
    end
    true
end

const REQ = Req()
const BADREQ = Buf(64)
const NREQ = Ref(0)

# Handles the complete requests in data[1:len], appending responses to out. Returns the index of the first
# unconsumed byte (a partial request).
function process!(conn::Conn, data::Vector{UInt8}, len::Int, out::Buf)
    pos = 1
    while pos <= len && !conn.closing
        parsed = parse_req!(REQ, data, pos, len)
        parsed == 0 && break
        if parsed < 0
            err!(BADREQ, 400, "bad request")
            write_response!(out, 400, BADREQ, false)
            conn.closing = true
            return len + 1
        end
        handle!(out, data, REQ)
        @dbg NREQ[] += 1
        pos = REQ.next
        REQ.keepalive || (conn.closing = true)
    end
    pos
end

function on_readable!(loop::Loop, conn::Conn)
    rbuf = loop.rbuf
    filled = 0
    if conn.inlen > 0                              # partial request from before goes first
        copyto!(rbuf, 1, conn.inbuf, 1, conn.inlen)
        filled = conn.inlen
        give_spill!(loop, conn.inbuf)
        conn.inbuf = EMPTY; conn.inlen = 0
    end
    while true
        room = length(rbuf) - filled
        if room == 0                            # request larger than the shared buffer: out of scope
            close_conn!(loop, conn)
            return
        end
        nread = GC.@preserve rbuf ccall(:read, Cssize_t, (Cint, Ptr{UInt8}, Csize_t), conn.fd, pointer(rbuf, filled + 1), room)
        if nread > 0
            filled += nread
            break
        elseif nread == 0
            close_conn!(loop, conn)
            return
        end
        err = Libc.errno()
        err == EINTR && continue
        err == EAGAIN && break
        close_conn!(loop, conn)
        return
    end
    out = loop.out
    reset!(out)
    pos = process!(conn, rbuf, filled, out)
    rest = filled - pos + 1
    if rest > 0 && !conn.closing
        conn.inbuf = take_spill!(loop, rest)
        copyto!(conn.inbuf, 1, rbuf, pos, rest)
        conn.inlen = rest
    end
    if out.len > 0
        GC.@preserve out send_or_queue!(loop, conn, pointer(out.data), out.len)
    elseif conn.closing && conn.outlen == conn.outoff
        close_conn!(loop, conn)
    end
    nothing
end

mutable struct Stats
    at::Float64
    reqs::Int
    bytes::Int64
    gc_ns::UInt64
    pauses::Int
end

# One "stats" line per STATS_EVERY seconds: allocation per request is the number Phase 3 drives to zero.
function log_stats!(stats::Stats, conns::Int, spill::Int, now::Float64, extra::String = "")
    bytes = Base.gc_bytes()
    gcnum = Base.gc_num()
    dreq = NREQ[] - stats.reqs
    per = dreq > 0 ? (bytes - stats.bytes) ÷ dreq : 0
    logln("stats conns=$conns reqs=$dreq alloc_per_req=$per" *
        " gc_ms=$((gcnum.total_time - stats.gc_ns) ÷ 1_000_000) gc_pauses=$(gcnum.pause - stats.pauses)" *
        " max_pause_ms=$(gcnum.max_pause ÷ 1_000_000) spill_pool=$spill" * extra)
    stats.at = now; stats.reqs = NREQ[]; stats.bytes = Base.gc_bytes(); stats.gc_ns = gcnum.total_time; stats.pauses = gcnum.pause
    nothing
end

function serve(lfd::Cint)
    ep = ccall(:epoll_create1, Cint, (Cint,), SOCK_CLOEXEC)
    ep < 0 && error("epoll_create1: $(Libc.strerror(Libc.errno()))")
    loop = Loop(ep, lfd, true, 0.0, Vector{Union{Nothing,Conn}}(nothing, 65536), Conn[], Vector{UInt8}[], 0,
        Vector{UInt8}(undef, RBUF_SHARED), Buf(1 << 16))
    ep_ctl(ep, EPOLL_CTL_ADD, lfd, EPOLLIN)
    evs = zeros(UInt8, 12 * MAXEV)
    @dbg (gcnum = Base.gc_num(); stats = Stats(time(), NREQ[], Base.gc_bytes(), gcnum.total_time, gcnum.pause))
    while true
        nevents = GC.@preserve evs ccall(:epoll_wait, Cint, (Cint, Ptr{UInt8}, Cint, Cint), ep, evs, MAXEV,
            loop.listening ? 1000 : 100)
        if nevents < 0
            Libc.errno() == EINTR && continue
            error("epoll_wait: $(Libc.strerror(Libc.errno()))")
        end
        for k in 0:nevents-1
            ptr = pointer(evs) + 12k
            events, fd = GC.@preserve evs (unsafe_load(Ptr{UInt32}(ptr)), (unsafe_load(Ptr{UInt64}(ptr + 4)) % Cint))
            if fd == lfd
                accept_all!(loop)
                continue
            end
            fd + 1 <= length(loop.conns) || continue
            conn = loop.conns[fd+1]
            conn === nothing && continue
            if events & (EPOLLERR | EPOLLHUP) != 0 && events & EPOLLIN == 0
                close_conn!(loop, conn)
                continue
            end
            if events & EPOLLOUT != 0
                on_writable!(loop, conn) || continue
            end
            events & EPOLLIN != 0 && on_readable!(loop, conn)
        end
        if !loop.listening && time() >= loop.resume_at
            ep_ctl(ep, EPOLL_CTL_ADD, lfd, EPOLLIN)
            loop.listening = true
        end
        @dbg begin
            now = time()
            now - stats.at >= STATS_EVERY && log_stats!(stats, loop.nconns, length(loop.spill), now)
        end
    end
end
