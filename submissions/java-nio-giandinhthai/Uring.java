import java.lang.foreign.Arena;
import java.lang.foreign.FunctionDescriptor;
import java.lang.foreign.Linker;
import java.lang.foreign.MemorySegment;
import java.lang.invoke.MethodHandle;
import java.lang.invoke.MethodHandles;
import java.lang.invoke.VarHandle;

import static java.lang.foreign.ValueLayout.ADDRESS;
import static java.lang.foreign.ValueLayout.JAVA_BYTE;
import static java.lang.foreign.ValueLayout.JAVA_INT;
import static java.lang.foreign.ValueLayout.JAVA_LONG;
import static java.lang.foreign.ValueLayout.JAVA_SHORT;

/**
 * io_uring through Java's foreign-function API (no liburing, no JNI). One thread owns every ring.
 *
 * Why not epoll: a connection here is a slot in the ring's registered ("fixed") file table, not a file descriptor, so
 * the process's open-file limit (65,535 on the benchmark box) does not apply to connections. One ring's table cannot be
 * bigger than that limit, so more rings are created lazily as the earlier ones fill up (ring 0 holds ~65k connections,
 * ring 1 the next ~65k, ...). Ring 0 also watches the other rings' fds, so one blocking wait covers all of them.
 *
 * Per connection there is one multishot receive (data lands in a shared provided-buffer ring, so an idle connection
 * owns no buffer) and at most one send in flight (its bytes are copied to a stable slab until the completion).
 */
final class Uring {
    // opcodes (linux/io_uring.h)
    private static final int OP_POLL_ADD = 6, OP_ACCEPT = 13, OP_CANCEL = 14, OP_CLOSE = 19, OP_SEND = 26, OP_RECV = 27;
    private static final int SQE_FIXED_FILE = 1, SQE_HARDLINK = 1 << 3, SQE_BUFFER_SELECT = 1 << 5, SQE_SKIP_SUCCESS = 1 << 6;
    private static final int CQE_F_BUFFER = 1, CQE_F_MORE = 2;
    // completion kinds, kept in the top byte of user_data
    private static final int U_ACCEPT = 1, U_RECV = 2, U_SEND = 3, U_CLOSE = 4, U_CANCEL = 5, U_POLLRING = 6, U_WAKE = 7;
    private static final int MSG_NOSIGNAL = 0x4000, SOCK_NONBLOCK = 0x800;

    static final int MAX_RINGS = 8;
    static int TABLE = 65000;                      // fixed-file slots per ring (must stay under RLIMIT_NOFILE)
    private static final int SQ_ENTRIES = 4096, CQ_ENTRIES = 16384;
    private static final int BUFS = 16384, BUFSZ = 1024;      // provided receive buffers per ring
    private static final int SLABS = 8, SLAB_SIZE = 4 << 20; // send staging memory

    private static final Linker L = Linker.nativeLinker();
    private static final MethodHandle SYS = L.downcallHandle(L.defaultLookup().find("syscall").orElseThrow(),
            FunctionDescriptor.of(JAVA_LONG, JAVA_LONG, JAVA_LONG, JAVA_LONG, JAVA_LONG, JAVA_LONG, JAVA_LONG, JAVA_LONG),
            Linker.Option.firstVariadicArg(1), Linker.Option.isTrivial());
    private static final MethodHandle SYS_BLOCKING = L.downcallHandle(L.defaultLookup().find("syscall").orElseThrow(),
            FunctionDescriptor.of(JAVA_LONG, JAVA_LONG, JAVA_LONG, JAVA_LONG, JAVA_LONG, JAVA_LONG, JAVA_LONG, JAVA_LONG),
            Linker.Option.firstVariadicArg(1));
    private static final MethodHandle MMAP = L.downcallHandle(L.defaultLookup().find("mmap").orElseThrow(),
            FunctionDescriptor.of(JAVA_LONG, JAVA_LONG, JAVA_LONG, JAVA_INT, JAVA_INT, JAVA_INT, JAVA_LONG));
    private static final VarHandle VH_INT = MethodHandles.memorySegmentViewVarHandle(JAVA_INT);
    private static final VarHandle VH_SHORT = MethodHandles.memorySegmentViewVarHandle(JAVA_SHORT);

    static final class Ring {
        int idx, fd;
        MemorySegment map, sqes, bufRing, bufs;
        long sqHeadOff, sqTailOff, cqHeadOff, cqTailOff, cqesOff;
        int sqMask, cqMask, sqTail, pending, cqHead, bufTail;
        int open;                                  // connections in this ring
        boolean acceptArmed, bufDirty;
    }

    static final Ring[] rings = new Ring[MAX_RINGS];
    static int ringCount;
    static int listenFd, wakeFd;
    private static boolean wakeArmed;

    // send staging slabs: the memory a send reads from has to stay valid until its completion
    private static final MemorySegment[] slab = new MemorySegment[SLABS];
    private static final int[] slabUsed = new int[SLABS], slabLive = new int[SLABS];
    private static int curSlab;

    // receives that hit ENOBUFS are re-armed after this pass has returned its buffers
    private static long[] rearm = new long[65536];
    private static int rearmN;

    private static long sys(long nr, long a, long b, long c, long d, long e, long f) {
        try { return (long) SYS.invokeExact(nr, a, b, c, d, e, f); } catch (Throwable t) { throw new IllegalStateException(t); }
    }

    // ------------------------------------------------------------------ setup
    static void init(int listen, int wake) {
        listenFd = listen; wakeFd = wake;
        for (int i = 0; i < SLABS; i++) slab[i] = Arena.global().allocate(SLAB_SIZE, 64);
        Ring r0 = newRing();
        armAccept(r0);
        sqe(r0, OP_POLL_ADD, 0, wakeFd, 0, 1 /* IORING_POLL_ADD_MULTI */, 1 /* POLLIN */, ud(U_WAKE, 0, 0, 0), 0, 0, 0, 0);
        wakeArmed = true;
    }

    private static Ring newRing() {
        int idx = ringCount;
        if (idx >= MAX_RINGS) throw new IllegalStateException("out of rings");
        Ring r = new Ring();
        r.idx = idx;
        try (Arena a = Arena.ofConfined()) {
            MemorySegment p = a.allocate(120, 8);
            p.set(JAVA_INT, 8, 1 << 3);                  // IORING_SETUP_CQSIZE
            p.set(JAVA_INT, 4, CQ_ENTRIES);
            int fd = (int) sys(425, SQ_ENTRIES, p.address(), 0, 0, 0, 0);
            if (fd < 0) throw new IllegalStateException("io_uring_setup failed");
            r.fd = fd;
            int sqEntries = p.get(JAVA_INT, 0), cqEntries = p.get(JAVA_INT, 4), features = p.get(JAVA_INT, 20);
            long sqSize = p.get(JAVA_INT, 64) + 4L * sqEntries, cqSize = p.get(JAVA_INT, 100) + 16L * cqEntries;
            if ((features & 1) == 0) throw new IllegalStateException("kernel lacks IORING_FEAT_SINGLE_MMAP");
            long size = Math.max(sqSize, cqSize);
            long addr = (long) MMAP.invokeExact(0L, size, 3, 0x8001 /* MAP_SHARED|MAP_POPULATE */, fd, 0L);
            if (addr == -1L) throw new IllegalStateException("mmap rings failed");
            r.map = MemorySegment.ofAddress(addr).reinterpret(size);
            long sqes = (long) MMAP.invokeExact(0L, 64L * sqEntries, 3, 0x8001, fd, 0x10000000L);
            if (sqes == -1L) throw new IllegalStateException("mmap sqes failed");
            r.sqes = MemorySegment.ofAddress(sqes).reinterpret(64L * sqEntries);
            r.sqHeadOff = p.get(JAVA_INT, 40); r.sqTailOff = p.get(JAVA_INT, 44);
            r.sqMask = r.map.get(JAVA_INT, p.get(JAVA_INT, 48));
            int arrayOff = p.get(JAVA_INT, 64);
            for (int i = 0; i < sqEntries; i++) r.map.set(JAVA_INT, arrayOff + 4L * i, i);   // slot i always uses SQE i
            r.cqHeadOff = p.get(JAVA_INT, 80); r.cqTailOff = p.get(JAVA_INT, 84);
            r.cqMask = r.map.get(JAVA_INT, p.get(JAVA_INT, 88));
            r.cqesOff = p.get(JAVA_INT, 100);
            // fixed-file table: connections live here, not in the process's fd table
            MemorySegment reg = a.allocate(32, 8);
            reg.set(JAVA_INT, 0, TABLE);
            reg.set(JAVA_INT, 4, 1);                     // IORING_RSRC_REGISTER_SPARSE
            long rc = sys(427, fd, 13 /* REGISTER_FILES2 */, reg.address(), 32, 0, 0);
            if (rc < 0) throw new IllegalStateException("registering " + TABLE + " fixed files failed");
            // provided receive buffers
            r.bufRing = Arena.global().allocate(16L * BUFS, 4096);
            r.bufs = Arena.global().allocate((long) BUFS * BUFSZ, 4096);
            MemorySegment breg = a.allocate(40, 8);
            breg.set(JAVA_LONG, 0, r.bufRing.address());
            breg.set(JAVA_INT, 8, BUFS);
            breg.set(JAVA_SHORT, 12, (short) idx);       // buffer group = ring index
            rc = sys(427, fd, 22 /* REGISTER_PBUF_RING */, breg.address(), 1, 0, 0);
            if (rc < 0) throw new IllegalStateException("registering the buffer ring failed");
            for (int i = 0; i < BUFS; i++) putBuf(r, i, i);
            r.bufTail = BUFS;
            publishBufs(r);
        } catch (RuntimeException e) {
            throw e;
        } catch (Throwable t) {
            throw new IllegalStateException(t);
        }
        rings[idx] = r;
        ringCount = idx + 1;
        if (idx > 0) {                                   // ring 0 wakes up when this ring has completions
            sqe(rings[0], OP_POLL_ADD, 0, r.fd, 0, 1, 1, ud(U_POLLRING, idx, 0, 0), 0, 0, 0, 0);
        }
        return r;
    }

    private static void putBuf(Ring r, int slot, int bid) {
        long o = 16L * slot;
        r.bufRing.set(JAVA_LONG, o, r.bufs.address() + (long) bid * BUFSZ);
        r.bufRing.set(JAVA_INT, o + 8, BUFSZ);
        r.bufRing.set(JAVA_SHORT, o + 12, (short) bid);
    }
    private static void publishBufs(Ring r) { VH_SHORT.setRelease(r.bufRing, 14L, (short) r.bufTail); r.bufDirty = false; }
    private static void recycle(Ring r, int bid) { putBuf(r, r.bufTail & (BUFS - 1), bid); r.bufTail++; r.bufDirty = true; }

    // ------------------------------------------------------------------ submission queue
    static long ud(int kind, int a, int gen, int id) { return ((long) kind << 56) | ((long) (a & 0xFF) << 48) | ((long) (gen & 0xFFFF) << 32) | (id & 0xFFFFFFFFL); }

    private static void sqe(Ring r, int op, int flags, int fd, long off, int len, int opFlags, long userData, int bufGroup, int fileIndex, long addr, int ioprio) {
        int head = (int) VH_INT.getAcquire(r.map, r.sqHeadOff);
        if (r.sqTail - head >= SQ_ENTRIES - 1) flush(r);
        long o = 64L * (r.sqTail & r.sqMask);
        MemorySegment s = r.sqes;
        s.set(JAVA_BYTE, o, (byte) op);
        s.set(JAVA_BYTE, o + 1, (byte) flags);
        s.set(JAVA_SHORT, o + 2, (short) ioprio);
        s.set(JAVA_INT, o + 4, fd);
        s.set(JAVA_LONG, o + 8, off);
        s.set(JAVA_LONG, o + 16, addr);
        s.set(JAVA_INT, o + 24, len);
        s.set(JAVA_INT, o + 28, opFlags);
        s.set(JAVA_LONG, o + 32, userData);
        s.set(JAVA_SHORT, o + 40, (short) bufGroup);
        s.set(JAVA_SHORT, o + 42, (short) 0);
        s.set(JAVA_INT, o + 44, fileIndex);
        s.set(JAVA_LONG, o + 48, 0L);
        s.set(JAVA_LONG, o + 56, 0L);
        r.sqTail++;
        r.pending++;
    }

    /** Hands the queued entries to the kernel without waiting. */
    private static void flush(Ring r) {
        if (r.pending == 0) return;
        VH_INT.setRelease(r.map, r.sqTailOff, r.sqTail);
        long n = sys(426, r.fd, r.pending, 0, 0, 0, 0);
        if (n > 0) r.pending -= (int) n;
    }

    static void armAccept(Ring r) {
        // multishot accept into a free fixed-file slot (file_index = ALLOC); accepted sockets inherit TCP_NODELAY
        sqe(r, OP_ACCEPT, 0, listenFd, 0, 0, SOCK_NONBLOCK, ud(U_ACCEPT, r.idx, 0, 0), 0, -1 /* IORING_FILE_INDEX_ALLOC */, 0, 1 /* MULTISHOT */);
        r.acceptArmed = true;
    }

    static void recvMulti(int id, int gen) {
        Ring r = rings[id >>> 16];
        sqe(r, OP_RECV, SQE_FIXED_FILE | SQE_BUFFER_SELECT, id & 0xFFFF, 0, 0, 0, ud(U_RECV, 0, gen, id), r.idx, 0, 0, 2 /* IORING_RECV_MULTISHOT */);
    }

    /** Stops the connection's receive and closes its slot. Both are queued now and finish in the next submit. */
    static void closeConn(int id) {
        Ring r = rings[id >>> 16];
        r.open--;
        // cancel everything on this fixed fd (the multishot recv holds a reference), then close the slot whatever the cancel said
        sqe(r, OP_CANCEL, SQE_HARDLINK | SQE_SKIP_SUCCESS, id & 0xFFFF, 0, 0, (1 << 0) | (1 << 1) | (1 << 3), ud(U_CANCEL, 0, 0, id), 0, 0, 0, 0);
        sqe(r, OP_CLOSE, SQE_SKIP_SUCCESS, 0, 0, 0, 0, ud(U_CLOSE, 0, 0, id), 0, (id & 0xFFFF) + 1, 0, 0);
    }

    // ------------------------------------------------------------------ sending
    /** Reserves len bytes of stable memory. Returns slab << 32 | offset, or -1 when every slab is busy. */
    static long alloc(int len) {
        int need = (len + 63) & ~63;
        if (slabUsed[curSlab] + need > SLAB_SIZE) {
            int s = -1;
            for (int i = 1; i <= SLABS; i++) { int c = (curSlab + i) % SLABS; if (slabLive[c] == 0) { s = c; break; } }
            if (s < 0 || need > SLAB_SIZE) return -1;
            curSlab = s; slabUsed[s] = 0;
        }
        int off = slabUsed[curSlab];
        slabUsed[curSlab] += need;
        slabLive[curSlab]++;
        return ((long) curSlab << 32) | off;
    }
    static MemorySegment slab(int s) { return slab[s]; }

    static void send(int id, int gen, int slabIdx, int off, int len) {
        Ring r = rings[id >>> 16];
        sqe(r, OP_SEND, SQE_FIXED_FILE, id & 0xFFFF, 0, len, MSG_NOSIGNAL, ud(U_SEND, slabIdx, gen, id), 0, 0, slab[slabIdx].address() + off, 0);
    }

    private static void sendDone(int slabIdx) {
        if (--slabLive[slabIdx] == 0 && slabIdx == curSlab) slabUsed[slabIdx] = 0;
    }

    // ------------------------------------------------------------------ the loop's two halves
    /** Submits everything queued and sleeps until some ring has a completion. */
    static void submitAndWait() {
        for (int i = 0; i < rearmN; i++) { long u = rearm[i]; recvMulti((int) u, (int) (u >>> 32)); }
        rearmN = 0;
        for (int i = ringCount - 1; i >= 1; i--) flush(rings[i]);
        Ring r0 = rings[0];
        boolean ready = false;
        for (int i = 0; i < ringCount && !ready; i++) ready = (int) VH_INT.getAcquire(rings[i].map, rings[i].cqTailOff) != rings[i].cqHead;
        VH_INT.setRelease(r0.map, r0.sqTailOff, r0.sqTail);
        if (ready) {
            long n = sys(426, r0.fd, r0.pending, 0, 0, 0, 0);
            if (n > 0) r0.pending -= (int) n;
        } else {
            long n;
            try { n = (long) SYS_BLOCKING.invokeExact(426L, (long) r0.fd, (long) r0.pending, 1L, 1L /* GETEVENTS */, 0L, 0L); }
            catch (Throwable t) { throw new IllegalStateException(t); }
            if (n > 0) r0.pending -= (int) n;
        }
    }

    /** Handles every completion that is ready, in every ring. */
    static void reap() {
        for (int ri = 0; ri < ringCount; ri++) {
            Ring r = rings[ri];
            int head = r.cqHead;
            int tail = (int) VH_INT.getAcquire(r.map, r.cqTailOff);
            while (head != tail) {
                long o = r.cqesOff + 16L * (head & r.cqMask);
                long u = r.map.get(JAVA_LONG, o);
                int res = r.map.get(JAVA_INT, o + 8), fl = r.map.get(JAVA_INT, o + 12);
                head++;
                int kind = (int) (u >>> 56), a = (int) ((u >>> 48) & 0xFF), gen = (int) ((u >>> 32) & 0xFFFF), id = (int) u;
                switch (kind) {
                    case U_RECV -> {
                        if ((fl & CQE_F_BUFFER) != 0) {
                            int bid = fl >>> 16;
                            NioServer.onRecv(id, gen, res, r.bufs, (long) bid * BUFSZ, (fl & CQE_F_MORE) != 0);
                            recycle(r, bid);
                        } else NioServer.onRecv(id, gen, res, null, 0, (fl & CQE_F_MORE) != 0);
                    }
                    case U_SEND -> { NioServer.onSend(id, gen, res, slab[a], a); sendDone(a); }
                    case U_ACCEPT -> {
                        if (res >= 0) {
                            int cid = (r.idx << 16) | res;
                            r.open++;
                            NioServer.onAccept(cid);
                            if (r.open > TABLE - 512 && r.idx + 1 == ringCount && ringCount < MAX_RINGS) armAccept(newRing());
                        }
                        if ((fl & CQE_F_MORE) == 0) {
                            r.acceptArmed = false;
                            if (res != -23 && res != -24) armAccept(r);      // not "table full": re-arm at once
                        }
                    }
                    case U_WAKE -> {
                        Net.clearWake();
                        if ((fl & CQE_F_MORE) == 0) sqe(rings[0], OP_POLL_ADD, 0, wakeFd, 0, 1, 1, ud(U_WAKE, 0, 0, 0), 0, 0, 0, 0);
                    }
                    case U_POLLRING -> {
                        if ((fl & CQE_F_MORE) == 0) sqe(rings[0], OP_POLL_ADD, 0, rings[a].fd, 0, 1, 1, ud(U_POLLRING, a, 0, 0), 0, 0, 0, 0);
                    }
                    default -> { }                                   // cancel / close results need no action
                }
            }
            r.cqHead = head;
            VH_INT.setRelease(r.map, r.cqHeadOff, head);
            if (r.bufDirty) publishBufs(r);
            if (!r.acceptArmed && r.open < TABLE - 1024) armAccept(r);   // slots were freed
        }
    }

    static void rearmRecvLater(int id, int gen) {
        if (rearmN == rearm.length) rearm = java.util.Arrays.copyOf(rearm, rearm.length * 2);
        rearm[rearmN++] = ((long) gen << 32) | (id & 0xFFFFFFFFL);
    }
}
