# io_uring transport: raw syscalls, no liburing. One thread drives one or more rings.
#
# - Sockets are direct descriptors: accept places each one in a ring's registered file table
#   (IORING_FILE_INDEX_ALLOC), not in the process fd table, so LimitNOFILE does not cap connections.
#   A table holds at most RLIMIT_NOFILE slots, so a new ring is opened when the current ones are full.
# - Receives are multishot into a provided-buffer ring: an idle connection holds no buffer.
# - Responses are copied into arenas that stay untouched until every send pointing into them completes.
# - Close = SHUTDOWN hard-linked to CLOSE of the direct descriptor (wakes the pending receive).
# Every completion carries (op, ring, arena, generation, slot) in its user_data; a generation that no
# longer matches the slot means the completion belongs to an earlier connection and is dropped.

const SYS_IO_URING_SETUP = 425
const SYS_IO_URING_ENTER = 426
const SYS_IO_URING_REGISTER = 427

const OP_ACCEPT = 0x0d
const OP_CLOSE = 0x13
const OP_SEND = 0x1a
const OP_RECV = 0x1b
const OP_READ = 0x16
const OP_SHUTDOWN = 0x22

const SQE_FIXED_FILE = 0x01
const SQE_IO_HARDLINK = 0x08
const SQE_BUFFER_SELECT = 0x20
const SQE_CQE_SKIP_SUCCESS = 0x40

const SETUP_CQSIZE = UInt32(1) << 3
const SETUP_SUBMIT_ALL = UInt32(1) << 7
const SETUP_COOP_TASKRUN = UInt32(1) << 8
const SETUP_SINGLE_ISSUER = UInt32(1) << 12
const SETUP_DEFER_TASKRUN = UInt32(1) << 13
const SETUP_TASKRUN_FLAG = UInt32(1) << 9
const SQ_CQ_OVERFLOW = UInt32(2)
const SQ_TASKRUN = UInt32(4)
# Secondary rings are entered only when they have SQEs, deferred work (the kernel sets IORING_SQ_TASKRUN with
# SETUP_TASKRUN_FLAG) or overflowed completions, and at least every 8th pass (idea: ficshscript-iouring-32bitx64bit
# #583, ring_needs_enter). Each idle enter was a syscall per ring per pass. With PRE_RINGS=5 at 280k for 5 min
# (2 runs each): 5 rings alone passed 1 of 2, with this 2 of 2 (max pass 40-81 ms, no ENOBUFS, p99 74-114 ms).
# But on julia-iouring-amanica (same loop) 5 rings alone passed 2 of 2 too, with less CPU (83% vs 88-90%), and
# here CPU was 73/86% without vs 81/89% with: at this load the kernel nearly always flags work, so the flag
# only adds cost. Off by default. JR_TASKRUN_SKIP: dev A/B only (dev/ct.sh TASKRUN_SKIP=on); empty: off.
const TASKRUN_SKIP = get(ENV, "JR_TASKRUN_SKIP", "") == "on"
const SKIP_ON = Ref(false)      # TASKRUN_SKIP, and the rings were set up with SETUP_TASKRUN_FLAG
const FEAT_SINGLE_MMAP = UInt32(1)
const FEAT_EXT_ARG = UInt32(1) << 8

const ENTER_GETEVENTS = UInt32(1)
const ENTER_EXT_ARG = UInt32(8)
const REGISTER_FILES2 = 13
const REGISTER_PBUF_RING = 22
const RSRC_REGISTER_SPARSE = UInt32(1)
const FILE_INDEX_ALLOC = 0xffffffff
const RECV_MULTISHOT = UInt16(2)
const CQE_F_BUFFER = UInt32(1)
const CQE_F_MORE = UInt32(2)

const ENOBUFS = 105
const ETIME = 62

const U_ACCEPT = UInt64(1)
const U_RECV = UInt64(2)
const U_SEND = UInt64(3)
const U_CLOSE = UInt64(4)
const U_WAKE = UInt64(5)        # the writer thread finished a batch (eventfd read)
const OWN_ARENA = 0xff          # a send from the slot's own buffer, not from an arena

const SQ_ENTRIES = 4096
const CQ_ENTRIES = 65536
# Provided receive buffers per ring (16 MB): every completion not yet handled
# JR_NBUF: dev A/B only (dev/ct.sh NBUF=), a power of two; empty means the default.
const NBUF = let env_value = get(ENV, "JR_NBUF", ""); isempty(env_value) ? 16384 : parse(Int, env_value) end
const BUFSZ = 1024              # holds one; a request is a few hundred bytes, longer ones arrive in parts
const ACCEPTS = 4096            # single-shot accepts in flight: refilled once per pass, so this is the most a
                                # pass can accept. 256 overflowed the 4096-entry listen backlog during ramp-up
                                # (dropped SYNs, clients retrying after 1 s / 3 s)
const PASS_CAP = 1024           # completions handled per pass, so accepts and sends go out at least that often
# Completions ring 0 waits for before a pass starts, or the 1 ms timeout (idea: fsharp-kestrel-delneg, which
# waits for 32): bigger passes keep caches and branch predictors warm. User cycles per request at 200k users:
# 1: 66-68k, 32: 60k, 64: 56-57k (PLAN 9.3). JR_WAITN: dev A/B only (dev/ct.sh WAITN=); empty: 64.
const WAITN = let env_value = get(ENV, "JR_WAITN", ""); isempty(env_value) ? 64 : parse(Int, env_value) end
# The timeout of that wait, ns. JR_WAIT_NS: dev A/B only (dev/ct.sh WAIT_NS=); empty: 1 ms.
const WAIT_NS = let env_value = get(ENV, "JR_WAIT_NS", ""); isempty(env_value) ? 1_000_000 : parse(Int, env_value) end
const ARENA_SIZE = 1 << 20
const MAX_RINGS = 8
# Rings opened at startup (idea: ficshscript-iouring-32bitx64bit #583, PRE_RINGS=6). Opening one mid-ramp (a 16 MB
# buffer pool, the slot arrays, the mmaps) on the loop thread, while connections pour in, was where a 5-min 280k
# run lost it: passes of 400-660 ms, ENOBUFS storms, connects timing out (PLAN). Rings with no connection, accept
# or SQE are not entered. At 280k for 5 min, rings opened on demand failed 2 of 2 (passes up to 1.5 s, 164-568k
# ENOBUFS, client timeouts). 5 rings: 327k slots at RLIMIT_NOFILE 65535; their buffer pools are only touched
# once used. JR_PRE_RINGS: dev A/B only (dev/ct.sh PRE_RINGS=); empty: 5.
const PRE_RINGS = let env_value = get(ENV, "JR_PRE_RINGS", ""); isempty(env_value) ? 5 : clamp(parse(Int, env_value), 1, MAX_RINGS) end
const ACCEPT_ERR_SHOWN = Ref(false)
const RING_FAILED = Ref(false)  # opening a ring mid-run failed once: don't try again
const FAIL_RING = let env_value = get(ENV, "JR_FAIL_RING", ""); isempty(env_value) ? typemax(Int) : parse(Int, env_value) end  # dev only

@inline ud(op, ring, arena, gen, slot) = (UInt64(op) << 60) | (UInt64(ring) << 56) | (UInt64(arena) << 48) |
                                         (UInt64(gen % UInt32) << 16) | UInt64(slot)
@inline ud_op(userdata::UInt64) = userdata >> 60
@inline ud_ring(userdata::UInt64) = Int((userdata >> 56) & 0x0f)
@inline ud_arena(userdata::UInt64) = Int((userdata >> 48) & 0xff)
@inline ud_gen(userdata::UInt64) = UInt32((userdata >> 16) & 0xffffffff)
@inline ud_slot(userdata::UInt64) = Int(userdata & 0xffff)

# syscall(2) is variadic; ccall needs literal arguments, so one method per arity.
@inline sys(nr, arg1, arg2) = ccall(:syscall, Clong, (Clong, Clong...), nr, arg1, arg2)
@inline sys(nr, arg1, arg2, arg3, arg4) = ccall(:syscall, Clong, (Clong, Clong...), nr, arg1, arg2, arg3, arg4)
@inline sys(nr, arg1, arg2, arg3, arg4, arg5, arg6) = ccall(:syscall, Clong, (Clong, Clong...), nr, arg1, arg2, arg3, arg4, arg5, arg6)
@inline pu8!(ptr::Ptr{UInt8}, off, value) = unsafe_store!(ptr + off, value % UInt8)
@inline pu16!(ptr::Ptr{UInt8}, off, value) = unsafe_store!(Ptr{UInt16}(ptr + off), value % UInt16)
@inline pu32!(ptr::Ptr{UInt8}, off, value) = unsafe_store!(Ptr{UInt32}(ptr + off), value % UInt32)
@inline pu64!(ptr::Ptr{UInt8}, off, value) = unsafe_store!(Ptr{UInt64}(ptr + off), value % UInt64)
@inline gu32(ptr::Ptr{UInt8}, off) = unsafe_load(Ptr{UInt32}(ptr + off))

function mmap_or_fail(len, prot, flags, fd, off)
    addr = ccall(:mmap, Ptr{UInt8}, (Ptr{Cvoid}, Csize_t, Cint, Cint, Cint, Int64), C_NULL, len, prot, flags, fd, off)
    addr == Ptr{UInt8}(typemax(UInt)) && error("mmap: $(Libc.strerror(Libc.errno()))")
    addr
end

mutable struct Arena
    data::Vector{UInt8}
    len::Int
    refs::Int                   # sends in flight that point into data
end

mutable struct Ring
    idx::Int
    fd::Cint
    sqes::Ptr{UInt8}
    sq_tail_p::Ptr{UInt32}
    sq_head_p::Ptr{UInt32}
    sq_mask::UInt32
    sq_tail::UInt32             # local tail, published before each enter
    to_submit::Int
    cq_head_p::Ptr{UInt32}
    cq_tail_p::Ptr{UInt32}
    cq_mask::UInt32
    cqes::Ptr{UInt8}
    # provided-buffer ring (buffer group 0 of this ring)
    bufs::Vector{UInt8}
    bring::Ptr{UInt8}
    btail::UInt16
    # per-slot connection state (struct of arrays, indexed by direct descriptor + 1)
    slots::Int
    open::Int
    accepts::Int                # accepts in flight
    accepting::Bool
    gen::Vector{UInt32}
    live::Vector{Bool}
    recving::Vector{Bool}
    closing::Vector{Bool}
    sending::Vector{Bool}
    sptr::Vector{Ptr{UInt8}}    # in-flight send: next byte, bytes left, arena
    slen::Vector{Int}
    sarena::Vector{Int}
    own::Vector{Vector{UInt8}}  # the slot's own send buffer (OWN_ARENA)
    pend::Vector{Vector{UInt8}} # responses waiting for the in-flight send
    pendlen::Vector{Int}
    inbuf::Vector{Vector{UInt8}}# a partial request waiting for more bytes
    inlen::Vector{Int}
    held::Vector{Bool}          # waits in uring.held: a POST in its inbuf until the write hold ends
    waiting::Vector{Bool}       # its reply waits for the writer thread: later requests stay in inbuf
    sq_flags_p::Ptr{UInt32}
    skipped::Int                # passes since this ring was last entered (TASKRUN_SKIP)
end

# Whether a secondary ring needs an enter this pass.
@inline function needs_enter(ring::Ring)
    ring.to_submit > 0 && return true
    (ring.open > 0 || ring.accepts > 0) || return false
    SKIP_ON[] || return true
    sq_flags = unsafe_load(ring.sq_flags_p, 1, :acquire)
    (sq_flags & (SQ_TASKRUN | SQ_CQ_OVERFLOW) != 0 || ring.skipped >= 8) && return true
    ring.skipped += 1
    false
end

mutable struct Uring
    lfd::Cint
    rings::Vector{Ring}
    acc::Int                    # ring that accepts new connections
    flags::UInt32               # setup flags that worked
    arenas::Vector{Arena}
    cur::Int
    out::Buf                    # one connection's responses, before they are copied into an arena
    spill::Vector{Vector{UInt8}}
    limbo::Dict{UInt64,Vector{UInt8}}  # own buffers of closed slots, kept alive until their send completes
    rearm::Vector{Tuple{Int,Int,UInt32}}   # receives that found no buffer, re-armed in order as buffers return
    rearm_head::Int
    returned::Int                          # buffers given back this pass
    held::Vector{Tuple{Int,Int,UInt32}}    # connections with a POST waiting for the write hold to end
    held2::Vector{Tuple{Int,Int,UInt32}}
    timeout::Vector{Int64}      # struct __kernel_timespec + struct io_uring_getevents_arg
    evarg::Vector{UInt64}
    nslots::Int
    passes_total::Int
    conns::Int                  # --debug only: open connections, passes and completions since the last stats line
    passes::Int
    ncqes::Int
    max_pass_ns::UInt64
    ring_cqes::Vector{Int}
    nobufs::Int
    backlogs::Int
    wait_ns::UInt64             # time blocked in io_uring_enter waiting for completions
    wbuf::Vector{UInt64}        # the eventfd read of the writer thread
end

function nofile_limit()
    rl = zeros(UInt64, 2)
    ccall(:getrlimit, Cint, (Cint, Ptr{UInt64}), 7, rl) == 0 || return 1024   # RLIMIT_NOFILE
    Int(min(rl[1], 65535))
end

# Creates a ring with a sparse direct-descriptor table of `nslots` and a provided-buffer ring.
function Ring(idx::Int, nslots::Int, flags::UInt32)
    params = zeros(UInt8, 120)                               # struct io_uring_params
    GC.@preserve params ring_setup(params, pointer(params), idx, nslots, flags)
end

function ring_setup(params::Vector{UInt8}, params_ptr::Ptr{UInt8}, idx::Int, nslots::Int, flags::UInt32)
    idx >= FAIL_RING && error("io_uring_setup: dev fault (JR_FAIL_RING)")
    fd = -1
    for try_flags in (flags, flags & ~(SETUP_DEFER_TASKRUN | SETUP_SINGLE_ISSUER), SETUP_CQSIZE)
        fill!(params, 0x00)
        pu32!(params_ptr, 4, CQ_ENTRIES)
        pu32!(params_ptr, 8, try_flags)
        fd = GC.@preserve params sys(SYS_IO_URING_SETUP, SQ_ENTRIES, Clong(UInt(params_ptr)))
        if fd >= 0
            flags = try_flags
            break
        end
    end
    fd < 0 && error("io_uring_setup: $(Libc.strerror(Libc.errno()))")
    fd = Cint(fd)
    feat = gu32(params_ptr, 20)
    (feat & FEAT_SINGLE_MMAP != 0 && feat & FEAT_EXT_ARG != 0) || error("io_uring: kernel too old (features $feat)")
    sq_entries = gu32(params_ptr, 0)
    cq_entries = gu32(params_ptr, 4)
    sq_off = 40; cq_off = 80
    sq_size = gu32(params_ptr, sq_off + 24) + 4 * sq_entries       # sq_off.array + entries * u32
    cq_size = gu32(params_ptr, cq_off + 20) + 16 * cq_entries      # cq_off.cqes + entries * cqe
    rsize = max(sq_size, cq_size)
    ring_ptr = mmap_or_fail(rsize, 3, 0x01 | 0x8000, fd, 0)       # PROT_READ|WRITE, MAP_SHARED|POPULATE
    sqes = mmap_or_fail(64 * sq_entries, 3, 0x01 | 0x8000, fd, 0x10000000)
    sq_array = Ptr{UInt32}(ring_ptr + gu32(params_ptr, sq_off + 24))
    for i in 0:sq_entries-1                                  # identity mapping: index i holds sqe i
        unsafe_store!(sq_array + 4i, UInt32(i))
    end

    # sparse fixed-file table
    reg = zeros(UInt64, 4)                                   # struct io_uring_rsrc_register
    reg_ptr = Ptr{UInt8}(pointer(reg))
    pu32!(reg_ptr, 0, nslots); pu32!(reg_ptr, 4, RSRC_REGISTER_SPARSE)
    ret = GC.@preserve reg sys(SYS_IO_URING_REGISTER, fd, REGISTER_FILES2, Clong(UInt(reg_ptr)), 32)
    ret < 0 && error("io_uring register files ($nslots): $(Libc.strerror(Libc.errno()))")

    # provided-buffer ring
    bring = mmap_or_fail(16 * NBUF, 3, 0x02 | 0x20, -1, 0)   # MAP_PRIVATE|ANONYMOUS, page aligned
    breg = zeros(UInt64, 5)                                  # struct io_uring_buf_reg
    breg_ptr = Ptr{UInt8}(pointer(breg))
    pu64!(breg_ptr, 0, UInt(bring)); pu32!(breg_ptr, 8, NBUF); pu16!(breg_ptr, 12, 0)
    ret = GC.@preserve breg sys(SYS_IO_URING_REGISTER, fd, REGISTER_PBUF_RING, Clong(UInt(breg_ptr)), 1)
    if ret < 0
        # Ubuntu 6.8.0-147 and related builds check the struct's reserved words the wrong way round: they refuse
        # zeroes and accept anything else (Launchpad #2162843). A correct kernel refuses non-zero, so this
        # second try only succeeds where the first failed for that reason.
        pu64!(breg_ptr, 16, 1)
        ret = GC.@preserve breg sys(SYS_IO_URING_REGISTER, fd, REGISTER_PBUF_RING, Clong(UInt(breg_ptr)), 1)
        ret < 0 && error("io_uring register buffer ring: $(Libc.strerror(Libc.errno()))")
        idx == 0 && logln("io_uring: buffer ring registered with resv[0]=1 (kernel with the inverted check)")
    end
    bufs = Vector{UInt8}(undef, NBUF * BUFSZ)

    ring = Ring(idx, fd, sqes,
        Ptr{UInt32}(ring_ptr + gu32(params_ptr, sq_off + 4)), Ptr{UInt32}(ring_ptr + gu32(params_ptr, sq_off + 0)),
        unsafe_load(Ptr{UInt32}(ring_ptr + gu32(params_ptr, sq_off + 8))), UInt32(0), 0,
        Ptr{UInt32}(ring_ptr + gu32(params_ptr, cq_off + 0)), Ptr{UInt32}(ring_ptr + gu32(params_ptr, cq_off + 4)),
        unsafe_load(Ptr{UInt32}(ring_ptr + gu32(params_ptr, cq_off + 8))), ring_ptr + gu32(params_ptr, cq_off + 20),
        bufs, bring, UInt16(0),
        nslots, 0, 0, true,
        zeros(UInt32, nslots), fill(false, nslots), fill(false, nslots), fill(false, nslots), fill(false, nslots),
        fill(Ptr{UInt8}(0), nslots), zeros(Int, nslots), zeros(Int, nslots),
        fill(EMPTY, nslots), fill(EMPTY, nslots), zeros(Int, nslots), fill(EMPTY, nslots), zeros(Int, nslots), fill(false, nslots), fill(false, nslots),
        Ptr{UInt32}(ring_ptr + gu32(params_ptr, sq_off + 16)), 0)
    ring.sq_tail = unsafe_load(ring.sq_tail_p)
    for bid in 0:NBUF-1
        give_buf!(ring, bid)
    end
    publish_bufs!(ring)
    ring, flags
end

# ---- submission

# The kernel reads new SQEs only here, so committing first means no queued reply leaves before its write is
# committed (group commit, src/db.jl).
@inline function enter(ring::Ring, min_complete::Integer, flags::UInt32, arg::Ptr{Cvoid} = C_NULL, argsz = 0)
    IN_TXN[] && txn_commit!()
    unsafe_store!(ring.sq_tail_p, ring.sq_tail, 1, :release)
    nsubmit = ring.to_submit
    ret = sys(SYS_IO_URING_ENTER, ring.fd, nsubmit, min_complete, flags, Clong(UInt(arg)), argsz)
    if ret >= 0
        ring.to_submit = max(nsubmit - Int(ret), 0)
    end
    ret
end

@inline function sqe!(ring::Ring)
    if ring.sq_tail - unsafe_load(ring.sq_head_p, 1, :acquire) >= ring.sq_mask + 1   # full: submit what we have
        enter(ring, 0, UInt32(0))
    end
    sqe = ring.sqes + 64 * Int(ring.sq_tail & ring.sq_mask)
    for k in 0:8:56
        unsafe_store!(Ptr{UInt64}(sqe + k), UInt64(0))
    end
    ring.sq_tail += UInt32(1)
    ring.to_submit += 1
    sqe
end

function submit_accept!(uring::Uring, ring::Ring)
    sqe = sqe!(ring)
    pu8!(sqe, 0, OP_ACCEPT)
    pu32!(sqe, 4, uring.lfd)                                       # accept flags 0: SOCK_CLOEXEC is EINVAL for a direct descriptor
    pu32!(sqe, 44, FILE_INDEX_ALLOC)
    pu64!(sqe, 32, ud(U_ACCEPT, ring.idx, 0, 0, 0))
    ring.accepts += 1
    nothing
end

function submit_recv!(ring::Ring, slot::Int)
    sqe = sqe!(ring)
    pu8!(sqe, 0, OP_RECV)
    pu8!(sqe, 1, SQE_FIXED_FILE | SQE_BUFFER_SELECT)
    pu16!(sqe, 2, RECV_MULTISHOT)
    pu32!(sqe, 4, slot)
    pu16!(sqe, 40, 0)                                          # buffer group
    pu64!(sqe, 32, ud(U_RECV, ring.idx, 0, ring.gen[slot+1], slot))
    ring.recving[slot+1] = true
    nothing
end

function submit_send!(ring::Ring, slot::Int)
    sqe = sqe!(ring)
    pu8!(sqe, 0, OP_SEND)
    pu8!(sqe, 1, SQE_FIXED_FILE)
    pu32!(sqe, 4, slot)
    pu64!(sqe, 16, UInt(ring.sptr[slot+1]))
    pu32!(sqe, 24, ring.slen[slot+1])
    pu32!(sqe, 28, MSG_NOSIGNAL)
    pu64!(sqe, 32, ud(U_SEND, ring.idx, ring.sarena[slot+1], ring.gen[slot+1], slot))
    nothing
end

# Reads the writer thread's eventfd (a plain fd, not a direct descriptor) on ring 0.
function submit_wake!(uring::Uring, ring::Ring)
    sqe = sqe!(ring)
    pu8!(sqe, 0, OP_READ)
    pu32!(sqe, 4, W_EFD[])
    pu64!(sqe, 16, UInt(pointer(uring.wbuf)))
    pu32!(sqe, 24, 8)
    pu64!(sqe, 32, ud(U_WAKE, ring.idx, 0, 0, 0))
    nothing
end

function submit_close!(ring::Ring, slot::Int)
    sqe = sqe!(ring)
    pu8!(sqe, 0, OP_SHUTDOWN)
    pu8!(sqe, 1, SQE_FIXED_FILE | SQE_IO_HARDLINK | SQE_CQE_SKIP_SUCCESS)
    pu32!(sqe, 4, slot)
    pu32!(sqe, 24, 2)                                          # SHUT_RDWR
    pu64!(sqe, 32, ud(U_CLOSE, ring.idx, 0, 0, slot))
    sqe = sqe!(ring)
    pu8!(sqe, 0, OP_CLOSE)
    pu8!(sqe, 1, SQE_CQE_SKIP_SUCCESS)
    pu32!(sqe, 44, slot + 1)                                   # direct descriptor to close
    pu64!(sqe, 32, ud(U_CLOSE, ring.idx, 0, 0, slot))
    nothing
end

# ---- provided buffers

@inline function give_buf!(ring::Ring, bid::Int)
    entry = ring.bring + 16 * Int(ring.btail & UInt16(NBUF - 1))
    pu64!(entry, 0, UInt(pointer(ring.bufs)) + bid * BUFSZ)   # (entry 0's last 2 bytes are the ring tail: not written)
    pu32!(entry, 8, BUFSZ)
    pu16!(entry, 12, bid)
    ring.btail += UInt16(1)
    nothing
end
@inline publish_bufs!(ring::Ring) = unsafe_store!(Ptr{UInt16}(ring.bring + 14), ring.btail, 1, :release)

# ---- buffers for partial requests and own sends

function take_spill!(uring::Uring, need::Int)
    need > SPILL_SIZE && return Vector{UInt8}(undef, need)
    isempty(uring.spill) ? Vector{UInt8}(undef, SPILL_SIZE) : pop!(uring.spill)
end
@inline give_spill!(uring::Uring, spill::Vector{UInt8}) = (length(spill) == SPILL_SIZE && push!(uring.spill, spill); nothing)

# An arena with room for nbytes bytes (the current one, or a free / new one).
function arena_for!(uring::Uring, nbytes::Int)
    arena = uring.arenas[uring.cur]
    arena.len + nbytes <= ARENA_SIZE && return uring.cur
    for i in eachindex(uring.arenas)
        if uring.arenas[i].refs == 0
            uring.arenas[i].len = 0
            uring.cur = i
            return i
        end
    end
    length(uring.arenas) >= OWN_ARENA && return 0           # out of arena ids: caller uses an own buffer
    push!(uring.arenas, Arena(Vector{UInt8}(undef, ARENA_SIZE), 0, 0))
    uring.cur = length(uring.arenas)
    uring.cur
end

# ---- connection lifecycle

function close_slot!(uring::Uring, ring::Ring, slot::Int)
    i = slot + 1
    ring.live[i] || return nothing
    ring.live[i] = false
    ring.open -= 1
    @dbg uring.conns -= 1
    if ring.own[i] !== EMPTY
        if ring.sending[i] && ring.sarena[i] == OWN_ARENA          # the kernel may still read it
            uring.limbo[ud(0, ring.idx, 0, ring.gen[i], slot)] = ring.own[i]
        else
            give_spill!(uring, ring.own[i])
        end
        ring.own[i] = EMPTY
    end
    ring.inbuf[i] !== EMPTY && (give_spill!(uring, ring.inbuf[i]); ring.inbuf[i] = EMPTY)
    ring.pend[i] !== EMPTY && (give_spill!(uring, ring.pend[i]); ring.pend[i] = EMPTY)
    ring.inlen[i] = 0; ring.pendlen[i] = 0
    submit_close!(ring, slot)
    nothing
end

# Queues the bytes in uring.out for the slot: sent now from an arena, or appended behind an in-flight send.
function queue_send!(uring::Uring, ring::Ring, slot::Int)
    i = slot + 1
    out = uring.out
    nbytes = out.len
    if ring.sending[i]
        need = ring.pendlen[i] + nbytes
        if ring.pend[i] === EMPTY
            ring.pend[i] = take_spill!(uring, need)
        elseif need > length(ring.pend[i])
            resize!(ring.pend[i], max(need, 2 * length(ring.pend[i])))
        end
        GC.@preserve out copyto!(ring.pend[i], ring.pendlen[i] + 1, out.data, 1, nbytes)
        ring.pendlen[i] = need
        return nothing
    end
    arena_idx = nbytes <= ARENA_SIZE ? arena_for!(uring, nbytes) : 0
    if arena_idx == 0
        ring.own[i] = take_spill!(uring, nbytes)
        copyto!(ring.own[i], 1, out.data, 1, nbytes)
        ring.sptr[i] = pointer(ring.own[i]); ring.sarena[i] = OWN_ARENA
    else
        arena = uring.arenas[arena_idx]
        copyto!(arena.data, arena.len + 1, out.data, 1, nbytes)
        ring.sptr[i] = pointer(arena.data, arena.len + 1); ring.sarena[i] = arena_idx
        arena.len += nbytes
        arena.refs += 1
    end
    ring.slen[i] = nbytes
    ring.sending[i] = true
    submit_send!(ring, slot)
    nothing
end

# New bytes recv_data[from : from+nbytes-1] for the slot: handles every complete request, keeps a partial one.
function on_data!(uring::Uring, ring::Ring, slot::Int, recv_data::Vector{UInt8}, from::Int, nbytes::Int)
    i = slot + 1
    if ring.inlen[i] > 0
        need = ring.inlen[i] + nbytes
        need > length(ring.inbuf[i]) && resize!(ring.inbuf[i], max(need, 2 * length(ring.inbuf[i])))
        copyto!(ring.inbuf[i], ring.inlen[i] + 1, recv_data, from, nbytes)
        ring.inlen[i] = need
        data = ring.inbuf[i]; pos = 1; len = need
    else
        data = recv_data; pos = from; len = from + nbytes - 1
    end
    out = uring.out
    reset!(out)
    while pos <= len && !ring.closing[i] && !ring.waiting[i]
        parsed = parse_req!(REQ, data, pos, len)
        parsed == 0 && break
        if parsed < 0
            err!(BADREQ, 400, "bad request")
            write_response!(out, 400, BADREQ, false)
            ring.closing[i] = true
            pos = len + 1
            break
        end
        if REQ.method == M_POST && !W_ON[] && write_hold()   # stays in the input until the hold ends
            if !ring.held[i]
                ring.held[i] = true
                push!(uring.held, (ring.idx, slot, ring.gen[i]))
            end
            break
        end
        deferred = handle!(out, data, REQ)
        @dbg NREQ[] += 1
        pos = REQ.next
        if deferred                                          # answered by on_wake!; the rest waits till then
            w_conn!(ring.idx, slot, ring.gen[i], REQ.keepalive)
            ring.waiting[i] = true
            break
        end
        REQ.keepalive || (ring.closing[i] = true)
    end
    rest = ring.closing[i] ? 0 : len - pos + 1
    if data === recv_data
        if rest > 0
            ring.inbuf[i] = take_spill!(uring, rest)
            copyto!(ring.inbuf[i], 1, recv_data, pos, rest)
            ring.inlen[i] = rest
        end
    elseif rest > 0
        copyto!(ring.inbuf[i], 1, data, pos, rest)
        ring.inlen[i] = rest
    else
        give_spill!(uring, ring.inbuf[i]); ring.inbuf[i] = EMPTY; ring.inlen[i] = 0
    end
    out.len > 0 && queue_send!(uring, ring, slot)
    ring.closing[i] && !ring.sending[i] && close_slot!(uring, ring, slot)
    nothing
end

# ---- completions

function on_accept!(uring::Uring, ring::Ring, res::Int)
    ring.accepts -= 1
    if res < 0
        if res == -ENFILE
            ring.accepting = false                              # table full: this ring stops accepting
        elseif res != -EAGAIN && res != -EINTR && res != -103 && !ACCEPT_ERR_SHOWN[]   # 103: ECONNABORTED
            ACCEPT_ERR_SHOWN[] = true
            logln("io_uring: accept failed: $(Libc.strerror(-res))")
        end
        return nothing
    end
    slot = res
    i = slot + 1
    ring.gen[i] += UInt32(1)
    ring.live[i] = true; ring.closing[i] = false; ring.sending[i] = false; ring.recving[i] = false; ring.held[i] = false; ring.waiting[i] = false
    ring.inlen[i] = 0; ring.pendlen[i] = 0
    ring.open += 1
    @dbg uring.conns += 1
    submit_recv!(ring, slot)
    nothing
end

function on_recv!(uring::Uring, ring::Ring, userdata::UInt64, res::Int, flags::UInt32)
    slot = ud_slot(userdata); i = slot + 1
    stale = !ring.live[i] || ring.gen[i] != ud_gen(userdata)
    hasbuf = flags & CQE_F_BUFFER != 0
    if res > 0 && hasbuf && !stale
        bid = Int(flags >> 16)
        on_data!(uring, ring, slot, ring.bufs, bid * BUFSZ + 1, res)
    end
    hasbuf && (give_buf!(ring, Int(flags >> 16)); uring.returned += 1)
    stale && return nothing
    more = flags & CQE_F_MORE != 0
    more || (ring.recving[i] = false)
    if res == 0 || (res < 0 && res != -ENOBUFS)
        close_slot!(uring, ring, slot)
    elseif !more && ring.live[i] && !ring.closing[i]
        if res == -ENOBUFS
            @dbg uring.nobufs += 1
            push!(uring.rearm, (ring.idx, slot, ring.gen[i]))            # once buffers came back
        else
            submit_recv!(ring, slot)
        end
    end
    nothing
end

function on_send!(uring::Uring, ring::Ring, userdata::UInt64, res::Int)
    slot = ud_slot(userdata); i = slot + 1
    arena_idx = ud_arena(userdata)
    arena_idx != OWN_ARENA && (uring.arenas[arena_idx].refs -= 1)
    if !ring.live[i] || ring.gen[i] != ud_gen(userdata)
        arena_idx == OWN_ARENA && delete!(uring.limbo, ud(0, ring.idx, 0, ud_gen(userdata), slot))
        return nothing
    end
    if res < 0
        ring.sending[i] = false
        close_slot!(uring, ring, slot)
        return nothing
    end
    if res < ring.slen[i]                                       # short send: the rest from the same buffer
        ring.sptr[i] += res
        ring.slen[i] -= res
        arena_idx != OWN_ARENA && (uring.arenas[arena_idx].refs += 1)
        submit_send!(ring, slot)
        return nothing
    end
    ring.sending[i] = false
    if arena_idx == OWN_ARENA
        give_spill!(uring, ring.own[i]); ring.own[i] = EMPTY
    end
    if ring.pendlen[i] > 0                                      # responses that waited: send them now
        ring.own[i] = ring.pend[i]; ring.pend[i] = EMPTY
        ring.sptr[i] = pointer(ring.own[i]); ring.slen[i] = ring.pendlen[i]; ring.sarena[i] = OWN_ARENA
        ring.pendlen[i] = 0
        ring.sending[i] = true
        submit_send!(ring, slot)
    elseif ring.closing[i]
        close_slot!(uring, ring, slot)
    end
    nothing
end

# The writer thread committed the batch in flight (or failed it): answer its requests, then let each
# connection go on with the requests that arrived behind it.
function on_wake!(uring::Uring, ring::Ring, res::Int)
    res == 8 || res == -EINTR || res == -EAGAIN || error("writer eventfd read: $res")
    submit_wake!(uring, ring)
    res == 8 || return nothing
    W_BUSY[] = false
    batch = WB_FLY[]
    out = uring.out
    for k in 1:batch.count
        conn_ring = uring.rings[batch.ring[k]+1]
        slot = batch.slot[k]; i = slot + 1
        (conn_ring.live[i] && conn_ring.gen[i] == batch.gen[k]) || continue      # closed meanwhile (the write stands)
        conn_ring.waiting[i] = false
        status = w_reply!(RESP, batch, k)
        reset!(out)
        write_response!(out, status, RESP, batch.keepalive[k])
        queue_send!(uring, conn_ring, slot)
        batch.keepalive[k] || (conn_ring.closing[i] = true)
        on_data!(uring, conn_ring, slot, conn_ring.bufs, 1, 0)                   # requests pipelined behind it; closes if done
    end
    batch.count = 0
    reset!(batch.bytes)
    nothing
end

# Handles up to `cap` completions; returns how many. Any left over stay in the CQ for the next pass.
function reap!(uring::Uring, ring::Ring, cap::Int)
    head = unsafe_load(ring.cq_head_p)
    tail = unsafe_load(ring.cq_tail_p, 1, :acquire)
    handled = 0
    while head != tail && handled < cap
        cqe = ring.cqes + 16 * Int(head & ring.cq_mask)
        userdata = unsafe_load(Ptr{UInt64}(cqe))
        res = Int(unsafe_load(Ptr{Int32}(cqe + 8)))
        flags = unsafe_load(Ptr{UInt32}(cqe + 12))
        head += UInt32(1)
        handled += 1
        handled & 63 == 0 && publish_bufs!(ring)                      # buffers go back to the kernel as soon as possible
        op = ud_op(userdata)
        if op == U_RECV
            on_recv!(uring, ring, userdata, res, flags)
        elseif op == U_SEND
            on_send!(uring, ring, userdata, res)
        elseif op == U_ACCEPT
            on_accept!(uring, ring, res)
        elseif op == U_WAKE
            on_wake!(uring, ring, res)
        end                                                 # U_CLOSE: only failures arrive; nothing to do
        if head == tail                                      # more may have arrived meanwhile
            unsafe_store!(ring.cq_head_p, head, 1, :release)
            tail = unsafe_load(ring.cq_tail_p, 1, :acquire)
        end
    end
    unsafe_store!(ring.cq_head_p, head, 1, :release)
    handled
end

@inline cq_pending(ring::Ring) = unsafe_load(ring.cq_head_p) != unsafe_load(ring.cq_tail_p, 1, :acquire)

# Keeps ACCEPTS accepts in flight on the accepting ring, leaving room in its table; opens another ring
# when every ring is (nearly) full.
function top_up_accepts!(uring::Uring)
    ring = uring.rings[uring.acc]
    reserve = ACCEPTS + 16
    if !ring.accepting || ring.open + ring.accepts + reserve > ring.slots
        ring.accepting = false
        next = 0
        for k in eachindex(uring.rings)
            candidate = uring.rings[k]
            if candidate.open + candidate.accepts + 2 * reserve <= candidate.slots
                next = k
                break
            end
        end
        if next == 0 && length(uring.rings) < MAX_RINGS && !RING_FAILED[]
            # Under memory pressure (the box: 2 GB, no swap) a ring's contiguous CQ allocation can fail mid-run
            # (ENOMEM). That must not end the process, which then refused every connection while it restarted:
            # log it once and serve the connections we have; new ones wait in the listen backlog.
            new_ring = try
                Ring(length(uring.rings), uring.nslots, uring.flags)[1]
            catch
                # no exception text: string(::Any) of the caught value fails juliac --trim verification
                RING_FAILED[] = true
                logln("io_uring: could not open ring $(length(uring.rings)) ($(sum(rg -> rg.open, uring.rings)) connections): " *
                      Libc.strerror(Libc.errno()))
                nothing
            end
            if new_ring !== nothing
                push!(uring.rings, new_ring)
                next = length(uring.rings)
                logln("io_uring: ring $(next - 1) opened ($(sum(rg -> rg.open, uring.rings)) connections)")
            end
        end
        next == 0 && return nothing
        uring.acc = next
        ring = uring.rings[next]
        ring.accepting = true
    end
    while ring.accepts < ACCEPTS && ring.open + ring.accepts + 16 <= ring.slots
        submit_accept!(uring, ring)
    end
    nothing
end

function uring_init(lfd::Cint)
    nslots = nofile_limit()
    want = SETUP_CQSIZE | SETUP_SUBMIT_ALL | SETUP_COOP_TASKRUN | SETUP_SINGLE_ISSUER | SETUP_DEFER_TASKRUN |
        (TASKRUN_SKIP ? SETUP_TASKRUN_FLAG : UInt32(0))
    ring, flags = Ring(0, nslots, want)
    uring = Uring(lfd, [ring], 1, flags, [Arena(Vector{UInt8}(undef, ARENA_SIZE), 0, 0)], 1, Buf(1 << 16),
        Vector{UInt8}[], Dict{UInt64,Vector{UInt8}}(), Tuple{Int,Int,UInt32}[], 1, 0, Tuple{Int,Int,UInt32}[], Tuple{Int,Int,UInt32}[],
        Int64[0, WAIT_NS], zeros(UInt64, 3), nslots, 0, 0, 0, 0, UInt64(0), zeros(Int, MAX_RINGS), 0, 0, UInt64(0), zeros(UInt64, 1))
    uring.evarg[3] = UInt(pointer(uring.timeout))                    # getevents_arg.ts
    for k in 2:PRE_RINGS
        extra_ring = try
            Ring(k - 1, nslots, flags)[1]
        catch
            logln("io_uring: ring $(k - 1) not opened at startup: " * Libc.strerror(Libc.errno()))
            nothing
        end
        extra_ring === nothing && break
        extra_ring.accepting = false
        push!(uring.rings, extra_ring)
    end
    SKIP_ON[] = TASKRUN_SKIP && flags & SETUP_TASKRUN_FLAG != 0
    TASKRUN_SKIP && logln("io_uring: secondary rings entered only with work: $(SKIP_ON[])")
    PRE_RINGS > 1 && logln("io_uring: $(length(uring.rings)) rings opened at startup")
    logln("io_uring: flags=0x$(string(flags, base = 16)) slots/ring=$nslots buffers=$NBUF x $BUFSZ B")
    uring
end

function serve_uring(uring::Uring)
    GROUP_ON[] = GROUP
    @prof prof_init!()
    @dbg (gcnum = Base.gc_num(); stats = Stats(time(), NREQ[], Base.gc_bytes(), gcnum.total_time, gcnum.pause))
    W_ON[] && submit_wake!(uring, uring.rings[1])
    top_up_accepts!(uring)
    while true
        # 1. Submit, then wait: on ring 0 for one completion (with several rings, at most 1 ms, then the
        #    others are polled), so one pass handles everything that arrived meanwhile.
        rings = uring.rings
        r0 = rings[1]
        backlog = false                                      # completions left over from a capped pass
        for ring in rings
            backlog |= cq_pending(ring)
        end
        if backlog
            @dbg uring.backlogs += 1
            ret = 0
            for ring in rings
                enter(ring, 0, ENTER_GETEVENTS)                 # submit and run deferred work, no waiting
            end
        elseif length(rings) == 1 && isempty(uring.held) && WAITN == 1
            @dbg wait_start = time_ns()
            ret = enter(r0, 1, ENTER_GETEVENTS)
            @dbg uring.wait_ns += time_ns() - wait_start
        else
            @dbg wait_start = time_ns()
            ret = GC.@preserve uring enter(r0, WAITN, ENTER_GETEVENTS | ENTER_EXT_ARG, Ptr{Cvoid}(pointer(uring.evarg)), 24)
            @dbg uring.wait_ns += time_ns() - wait_start
            for k in 2:length(rings)
                secondary = rings[k]
                needs_enter(secondary) && (secondary.skipped = 0; enter(secondary, 0, ENTER_GETEVENTS))
            end
        end
        if ret < 0
            err = Libc.errno()
            (err == EINTR || err == ETIME || err == EAGAIN) || error("io_uring_enter: $(Libc.strerror(err))")
        end
        # 2. Handle the completions of every ring.
        @dbg t0 = time_ns()
        # Each ring gets its own cap, starting from a different ring every pass: with one shared cap ring 0
        # (always first) starved the others, whose unhandled completions held all their buffers (ENOBUFS).
        nrings = length(rings)
        start = nrings == 1 ? 0 : (uring.passes_total % nrings)
        uring.passes_total += 1
        for k in 0:nrings-1
            ring = rings[(start + k) % nrings + 1]
            handled = reap!(uring, ring, PASS_CAP)
            @dbg (uring.ncqes += handled; uring.ring_cqes[ring.idx+1] += handled)
        end
        @dbg uring.passes += 1
        # 3. Return the receive buffers, re-arm receives that found none, keep accepts in flight.
        for ring in rings
            publish_bufs!(ring)
        end
        # Re-arm receives that found no buffer, but only about as many as buffers came back: re-arming them all
        # at once made them fail again at once (an ENOBUFS storm that stalled every pass).
        if uring.rearm_head <= length(uring.rearm)
            budget = min(length(uring.rearm) - uring.rearm_head + 1, min(max(uring.returned, 32), NBUF ÷ 2))
            while budget > 0
                ring_idx, slot, gen = uring.rearm[uring.rearm_head]
                uring.rearm_head += 1
                budget -= 1
                conn_ring = rings[ring_idx+1]
                (conn_ring.live[slot+1] && conn_ring.gen[slot+1] == gen && !conn_ring.recving[slot+1] && !conn_ring.closing[slot+1]) &&
                    submit_recv!(conn_ring, slot)
            end
            if uring.rearm_head > length(uring.rearm)
                empty!(uring.rearm); uring.rearm_head = 1
            elseif uring.rearm_head > 4096
                deleteat!(uring.rearm, 1:uring.rearm_head-1); uring.rearm_head = 1
            end
        end
        uring.returned = 0
        # The write hold ended: run the POSTs that waited (they may start waiting again if a new hold began).
        if !isempty(uring.held) && !write_hold()
            uring.held, uring.held2 = uring.held2, uring.held
            for (ring_idx, slot, gen) in uring.held2
                conn_ring = rings[ring_idx+1]
                if conn_ring.live[slot+1] && conn_ring.gen[slot+1] == gen
                    conn_ring.held[slot+1] = false
                    on_data!(uring, conn_ring, slot, conn_ring.bufs, 1, 0)
                end
            end
            empty!(uring.held2)
        end
        W_ON[] && w_kick!()                                  # the POSTs of this pass, if the writer is idle
        top_up_accepts!(uring)
        @prof prof_tick!()
        arena = uring.arenas[uring.cur]
        arena.refs == 0 && (arena.len = 0)                           # nothing points into it: reuse from the start
        @dbg begin
            uring.max_pass_ns = max(uring.max_pass_ns, time_ns() - t0)
            now = time()
            if now - stats.at >= STATS_EVERY
                log_stats!(stats, uring.conns, length(uring.spill), now,
                    " passes=$(uring.passes) cqes_per_pass=$(uring.passes > 0 ? uring.ncqes ÷ uring.passes : 0) rings=$(length(uring.rings))" *
                    " max_pass_ms=$(uring.max_pass_ns ÷ 1_000_000) backlog_passes=$(uring.backlogs) nobufs=$(uring.nobufs)" *
                    " ring_cqes=$(join(uring.ring_cqes[1:length(uring.rings)], '/')) arenas=$(length(uring.arenas))" *
                    " loop_wait_pct=$(round(Int, uring.wait_ns / 1e7 / (now - stats.at)))" *
                    " ckpts=$(ccall((:jr_ckpt_count, LIBJR), Clong, ())) holds=$(ccall((:jr_ckpt_holds, LIBJR), Clong, ())) tail_holds=$(ccall((:jr_ckpt_tail_holds, LIBJR), Clong, ())) kicks=$(ccall((:jr_ckpt_kicks, LIBJR), Clong, ())) majflt=$(ccall((:jr_majflt, LIBJR), Clong, ()))" *
                    " hold_timeouts=$(ccall((:jr_ckpt_hold_timeouts, LIBJR), Clong, ()))" *
                    " hold_ms=$(ccall((:jr_ckpt_hold_ms, LIBJR), Clong, ())) walbuf_writes=$(ccall((:jr_walbuf_writes, LIBJR), Clong, ())) walbuf_pwrites=$(ccall((:jr_walbuf_flushes, LIBJR), Clong, ())) waldrop_mb=$(ccall((:jr_ckpt_dropped_mb, LIBJR), Clong, ())) pcache_slots=$(ccall((:jr_pcache_slots, LIBJR), Clong, ()))" *
                    " wal_max_pages=$(ccall((:jr_ckpt_max_pages, LIBJR), Clong, ()))" *
                    " restarts=$(ccall((:jr_ckpt_restarts, LIBJR), Clong, ())) max_write_ms=$(MAX_WRITE_NS[] ÷ 1_000_000)" *
                    " wbatches=$(ccall((:jr_w_batches, LIBJR), Clong, ())) wjobs=$(ccall((:jr_w_jobs, LIBJR), Clong, ()))" *
                    " w_hold_waits=$(ccall((:jr_w_hold_waits, LIBJR), Clong, ()))" *
                    " w_max_batch_ms=$(ccall((:jr_w_take_max_us, LIBJR), Clong, ()) ÷ 1000)")
                MAX_WRITE_NS[] = 0
                uring.wait_ns = 0
                uring.passes = 0; uring.ncqes = 0; uring.max_pass_ns = 0; uring.backlogs = 0; uring.nobufs = 0; fill!(uring.ring_cqes, 0)
            end
        end
    end
end
