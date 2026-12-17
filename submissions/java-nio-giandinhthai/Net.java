import java.lang.foreign.Arena;
import java.lang.foreign.FunctionDescriptor;
import java.lang.foreign.Linker;
import java.lang.foreign.MemorySegment;
import java.lang.invoke.MethodHandle;

import static java.lang.foreign.ValueLayout.ADDRESS;
import static java.lang.foreign.ValueLayout.JAVA_BYTE;
import static java.lang.foreign.ValueLayout.JAVA_INT;
import static java.lang.foreign.ValueLayout.JAVA_INT_UNALIGNED;
import static java.lang.foreign.ValueLayout.JAVA_LONG;
import static java.lang.foreign.ValueLayout.JAVA_LONG_UNALIGNED;
import static java.lang.foreign.ValueLayout.JAVA_SHORT;

/**
 * Direct Linux sockets and epoll through Java's foreign-function API (preview in Java 21), instead of NIO's Selector and
 * SocketChannel. Every call here is short and never blocks (sockets are non-blocking) except epoll_wait, which is a normal
 * downcall so the JVM can still reach a safepoint while the loop sleeps. Errors are not read from errno: a failed read or
 * write is treated as "nothing moved", and a real error shows up as EPOLLERR/EPOLLHUP on the next epoll_wait.
 */
final class Net {
    static final int EPOLLIN = 0x1, EPOLLOUT = 0x4, EPOLLERR = 0x8, EPOLLHUP = 0x10;
    static final int CTL_ADD = 1, CTL_DEL = 2, CTL_MOD = 3;
    private static final int AF_INET = 2, SOCK_STREAM = 1, SOCK_NONBLOCK = 0x800, SOL_SOCKET = 1, SO_REUSEADDR = 2,
            IPPROTO_TCP = 6, TCP_NODELAY = 1, EFD_NONBLOCK = 0x800, MSG_NOSIGNAL = 0x4000;
    private static final int MAX_EVENTS = 4096;
    // struct epoll_event is packed on x86-64 (12 bytes, data at 4) and padded elsewhere (16 bytes, data at 8)
    private static final boolean PACKED = System.getProperty("os.arch").equals("amd64") || System.getProperty("os.arch").equals("x86_64");
    private static final int STRIDE = PACKED ? 12 : 16, DATA = PACKED ? 4 : 8;

    private static final Linker L = Linker.nativeLinker();
    private static MethodHandle fn(String name, FunctionDescriptor d, boolean trivial) {
        MemorySegment sym = L.defaultLookup().find(name).orElseThrow(() -> new IllegalStateException("missing " + name));
        return trivial ? L.downcallHandle(sym, d, Linker.Option.isTrivial()) : L.downcallHandle(sym, d);
    }
    private static final MethodHandle SOCKET = fn("socket", FunctionDescriptor.of(JAVA_INT, JAVA_INT, JAVA_INT, JAVA_INT), true);
    private static final MethodHandle SETSOCKOPT = fn("setsockopt", FunctionDescriptor.of(JAVA_INT, JAVA_INT, JAVA_INT, JAVA_INT, ADDRESS, JAVA_INT), true);
    private static final MethodHandle BIND = fn("bind", FunctionDescriptor.of(JAVA_INT, JAVA_INT, ADDRESS, JAVA_INT), true);
    private static final MethodHandle LISTEN = fn("listen", FunctionDescriptor.of(JAVA_INT, JAVA_INT, JAVA_INT), true);
    private static final MethodHandle ACCEPT4 = fn("accept4", FunctionDescriptor.of(JAVA_INT, JAVA_INT, ADDRESS, ADDRESS, JAVA_INT), true);
    private static final MethodHandle EPOLL_CREATE1 = fn("epoll_create1", FunctionDescriptor.of(JAVA_INT, JAVA_INT), true);
    private static final MethodHandle EPOLL_CTL = fn("epoll_ctl", FunctionDescriptor.of(JAVA_INT, JAVA_INT, JAVA_INT, JAVA_INT, ADDRESS), true);
    private static final MethodHandle EPOLL_WAIT = fn("epoll_wait", FunctionDescriptor.of(JAVA_INT, JAVA_INT, ADDRESS, JAVA_INT, JAVA_INT), false);
    private static final MethodHandle READ = fn("read", FunctionDescriptor.of(JAVA_LONG, JAVA_INT, ADDRESS, JAVA_LONG), true);
    private static final MethodHandle SEND = fn("send", FunctionDescriptor.of(JAVA_LONG, JAVA_INT, ADDRESS, JAVA_LONG, JAVA_INT), true);
    private static final MethodHandle WRITE = fn("write", FunctionDescriptor.of(JAVA_LONG, JAVA_INT, ADDRESS, JAVA_LONG), true);
    private static final MethodHandle CLOSE = fn("close", FunctionDescriptor.of(JAVA_INT, JAVA_INT), true);
    private static final MethodHandle EVENTFD = fn("eventfd", FunctionDescriptor.of(JAVA_INT, JAVA_INT, JAVA_INT), true);

    static int listenFd, epfd, wakeFd;
    private static final MemorySegment events = Arena.global().allocate((long) MAX_EVENTS * STRIDE, 8);
    private static final MemorySegment ctlEv = Arena.global().allocate(16, 8);
    private static final MemorySegment one = Arena.global().allocate(8, 8);
    private static final MemorySegment sink = Arena.global().allocate(8, 8);

    static void listen(String host, int port) {
        try {
            listenFd = (int) SOCKET.invokeExact(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
            if (listenFd < 0) throw new IllegalStateException("socket() failed");
            try (Arena a = Arena.ofConfined()) {
                MemorySegment on = a.allocate(4, 4);
                on.set(JAVA_INT, 0, 1);
                int r1 = (int) SETSOCKOPT.invokeExact(listenFd, SOL_SOCKET, SO_REUSEADDR, on, 4);
                // accepted sockets inherit TCP_NODELAY from the listener: no extra syscall per connection
                int r2 = (int) SETSOCKOPT.invokeExact(listenFd, IPPROTO_TCP, TCP_NODELAY, on, 4);
                MemorySegment sa = a.allocate(16, 4);
                sa.set(JAVA_SHORT, 0, (short) AF_INET);
                sa.set(JAVA_BYTE, 2, (byte) (port >> 8));
                sa.set(JAVA_BYTE, 3, (byte) port);
                byte[] ip = java.net.InetAddress.getByName(host).getAddress();
                for (int i = 0; i < 4; i++) sa.set(JAVA_BYTE, 4 + i, ip[i]);
                if ((int) BIND.invokeExact(listenFd, sa, 16) != 0) throw new IllegalStateException("bind " + host + ":" + port + " failed");
            }
            if ((int) LISTEN.invokeExact(listenFd, 8192) != 0) throw new IllegalStateException("listen failed");
            epfd = (int) EPOLL_CREATE1.invokeExact(0);
            wakeFd = (int) EVENTFD.invokeExact(0, EFD_NONBLOCK);
            one.set(JAVA_LONG, 0, 1L);
            ctl(CTL_ADD, listenFd, EPOLLIN);
            ctl(CTL_ADD, wakeFd, EPOLLIN);
        } catch (RuntimeException e) {
            throw e;
        } catch (Throwable t) {
            throw new IllegalStateException(t);
        }
    }

    /** Returns the new connection's fd, or -1 when none is waiting. */
    static int accept() {
        try { return (int) ACCEPT4.invokeExact(listenFd, MemorySegment.NULL, MemorySegment.NULL, SOCK_NONBLOCK); }
        catch (Throwable t) { throw new IllegalStateException(t); }
    }

    static void ctl(int op, int fd, int ev) {
        try {
            ctlEv.set(JAVA_INT, 0, ev);
            ctlEv.set(JAVA_LONG_UNALIGNED, DATA, fd);
            int r = (int) EPOLL_CTL.invokeExact(epfd, op, fd, ctlEv);
        } catch (Throwable t) { throw new IllegalStateException(t); }
    }

    /** Sleeps until some fd is ready; returns how many events are in the buffer. */
    static int await() {
        try {
            int n = (int) EPOLL_WAIT.invokeExact(epfd, events, MAX_EVENTS, -1);
            return Math.max(n, 0);                       // -1 = interrupted by a signal: just loop again
        } catch (Throwable t) { throw new IllegalStateException(t); }
    }
    static int eventFd(int i) { return events.get(JAVA_INT_UNALIGNED, (long) i * STRIDE + DATA); }
    static int eventBits(int i) { return events.get(JAVA_INT_UNALIGNED, (long) i * STRIDE); }

    /** Bytes read, 0 when the peer closed, -1 when nothing could be read. */
    static long read(int fd, MemorySegment buf, long n) {
        try { return (long) READ.invokeExact(fd, buf, n); } catch (Throwable t) { throw new IllegalStateException(t); }
    }
    /** Bytes sent, or -1 when nothing could be sent. */
    static long send(int fd, MemorySegment buf, long n) {
        try { return (long) SEND.invokeExact(fd, buf, n, MSG_NOSIGNAL); } catch (Throwable t) { throw new IllegalStateException(t); }
    }
    static void close(int fd) {
        try { int r = (int) CLOSE.invokeExact(fd); } catch (Throwable t) { throw new IllegalStateException(t); }
    }
    /** Wakes the event loop from another thread. */
    static void wake() {
        try { long r = (long) WRITE.invokeExact(wakeFd, one, 8L); } catch (Throwable t) { throw new IllegalStateException(t); }
    }
    static void clearWake() {
        try { long r = (long) READ.invokeExact(wakeFd, sink, 8L); } catch (Throwable t) { throw new IllegalStateException(t); }
    }
}
