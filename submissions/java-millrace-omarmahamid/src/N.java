import java.lang.foreign.Arena;
import java.lang.foreign.FunctionDescriptor;
import java.lang.foreign.Linker;
import java.lang.foreign.MemorySegment;
import java.lang.foreign.SymbolLookup;
import java.lang.foreign.ValueLayout;
import java.lang.invoke.MethodHandle;
import java.nio.file.Path;

import static java.lang.foreign.ValueLayout.JAVA_INT;
import static java.lang.foreign.ValueLayout.JAVA_LONG;

/** The calls into libfeed.so (db.c), and native memory as Java reads it. From java-iouring-davidhsv
 * (#393, MIT), without its net.c half: Millrace does the networking here. */
final class N {
    private N() {}

    /** All of native memory: bytes are read and written at their absolute address. */
    static final MemorySegment M = MemorySegment.NULL.reinterpret(Long.MAX_VALUE);
    static final ValueLayout.OfLong LONG_U = ValueLayout.JAVA_LONG_UNALIGNED;
    static final ValueLayout.OfInt INT_U = ValueLayout.JAVA_INT_UNALIGNED;
    static final ValueLayout.OfInt INT_BE = ValueLayout.JAVA_INT_UNALIGNED.withOrder(java.nio.ByteOrder.BIG_ENDIAN);

    static byte b(long a) { return M.get(ValueLayout.JAVA_BYTE, a); }
    static int u(long a) { return M.get(ValueLayout.JAVA_BYTE, a) & 0xff; }
    static void put(long a, int v) { M.set(ValueLayout.JAVA_BYTE, a, (byte) v); }
    static long getLong(long a) { return M.get(JAVA_LONG, a); }
    static int getInt(long a) { return M.get(JAVA_INT, a); }
    static void copy(long from, long to, long n) { MemorySegment.copy(M, from, M, to, n); }
    static void copy(byte[] from, int at, long to, int n) {
        MemorySegment.copy(from, at, M, ValueLayout.JAVA_BYTE, to, n);
    }

    private static final Linker LINKER = Linker.nativeLinker();
    private static final Linker.Option[] CRITICAL = { Linker.Option.critical(false) };
    private static final Linker.Option[] PLAIN = {};

    /** A downcall handle that takes the function's address as its first argument. The handles
     * depend on nothing loaded at run time, so a native image can build them in advance. */
    private static MethodHandle fn(boolean critical, FunctionDescriptor d) {
        return LINKER.downcallHandle(d, critical ? CRITICAL : PLAIN);
    }

    private static FunctionDescriptor v(java.lang.foreign.MemoryLayout... args) { return FunctionDescriptor.ofVoid(args); }
    private static FunctionDescriptor i(java.lang.foreign.MemoryLayout... args) { return FunctionDescriptor.of(JAVA_INT, args); }
    private static FunctionDescriptor l(java.lang.foreign.MemoryLayout... args) { return FunctionDescriptor.of(JAVA_LONG, args); }

    private static Error fail(Throwable t) { return new Error(t); }

    // ---- db.c

    private static final MethodHandle IO = fn(false, l());
    private static final MethodHandle ERROR = fn(false, l());
    private static final MethodHandle OPEN = fn(false, i(JAVA_LONG, JAVA_LONG));
    private static final MethodHandle BEGIN = fn(true, i());
    private static final MethodHandle COMMIT = fn(false, i());
    private static final MethodHandle SEEK = fn(true, i(JAVA_INT, JAVA_LONG));
    private static final MethodHandle SEEK_GE = fn(true, i(JAVA_INT, JAVA_LONG));
    private static final MethodHandle FIRST = fn(true, i(JAVA_INT));
    private static final MethodHandle NEXT = fn(true, i(JAVA_INT));
    private static final MethodHandle REC = fn(true, l(JAVA_INT));
    private static final MethodHandle ADD_POST = fn(false, i(JAVA_LONG, JAVA_LONG, JAVA_LONG));
    private static final MethodHandle ADD_LIKE = fn(false, i(JAVA_LONG, JAVA_LONG));
    private static final MethodHandle PING = fn(true, i());
    private static final MethodHandle FEED_STEP = fn(false, i());
    private static final MethodHandle FEED_RESET = fn(false, v());
    private static final MethodHandle CK_ASK = fn(false, v());
    private static final MethodHandle CK_POLL = fn(true, i());
    private static final MethodHandle WAL_FRAMES = fn(true, l());
    private static final MethodHandle WAL_RESTARTS = fn(true, v());
    private static final MethodHandle STATS_TAKE = fn(false, v(JAVA_LONG));

    /** The functions' addresses, found when the library is loaded at run time, and where db.c's
     * feed_io_t is, with its fields at fixed offsets (see feed.h). */
    static final class A {
        private static final SymbolLookup LIB = SymbolLookup.libraryLookup(
                Path.of(System.getProperty("feed.lib", "bin/libfeed.so")), Arena.global());

        private static MemorySegment sym(String name) {
            return LIB.find(name).orElseThrow(() -> new IllegalStateException("libfeed.so has no " + name));
        }

        static final MemorySegment IO = sym("db_io");
        static final MemorySegment ERROR = sym("db_error");
        static final MemorySegment OPEN = sym("db_open");
        static final MemorySegment BEGIN = sym("db_begin");
        static final MemorySegment COMMIT = sym("db_commit");
        static final MemorySegment SEEK = sym("db_seek");
        static final MemorySegment SEEK_GE = sym("db_seek_ge");
        static final MemorySegment FIRST = sym("db_first");
        static final MemorySegment NEXT = sym("db_next");
        static final MemorySegment REC = sym("db_rec");
        static final MemorySegment ADD_POST = sym("db_add_post");
        static final MemorySegment ADD_LIKE = sym("db_add_like");
        static final MemorySegment PING = sym("db_ping");
        static final MemorySegment FEED_STEP = sym("db_feed_step");
        static final MemorySegment FEED_RESET = sym("db_feed_reset");
        static final MemorySegment CK_ASK = sym("db_ck_ask");
        static final MemorySegment CK_POLL = sym("db_ck_poll");
        static final MemorySegment WAL_FRAMES = sym("db_wal_frames");
        static final MemorySegment WAL_RESTARTS = sym("db_wal_restarts");
        static final MemorySegment STATS_TAKE = sym("db_stats_take");

        static final long IO_LEN = dbIo(), IO_ID = IO_LEN + 8, IO_LIKES = IO_LEN + 16, IO_TEXT = IO_LEN + 24,
                IO_TEXT_LEN = IO_LEN + 48;
    }

    private static long dbIo() { try { return (long) IO.invokeExact(A.IO); } catch (Throwable t) { throw fail(t); } }
    static long dbError() { try { return (long) ERROR.invokeExact(A.ERROR); } catch (Throwable t) { throw fail(t); } }
    static int open(long path, long len) { try { return (int) OPEN.invokeExact(A.OPEN, path, len); } catch (Throwable t) { throw fail(t); } }
    static int begin() { try { return (int) BEGIN.invokeExact(A.BEGIN); } catch (Throwable t) { throw fail(t); } }
    static int commit() { try { return (int) COMMIT.invokeExact(A.COMMIT); } catch (Throwable t) { throw fail(t); } }
    static int seek(int tree, long key) { try { return (int) SEEK.invokeExact(A.SEEK, tree, key); } catch (Throwable t) { throw fail(t); } }
    static int seekGe(int tree, long key) { try { return (int) SEEK_GE.invokeExact(A.SEEK_GE, tree, key); } catch (Throwable t) { throw fail(t); } }
    static int first(int tree) { try { return (int) FIRST.invokeExact(A.FIRST, tree); } catch (Throwable t) { throw fail(t); } }
    static int next(int tree) { try { return (int) NEXT.invokeExact(A.NEXT, tree); } catch (Throwable t) { throw fail(t); } }
    static long rec(int tree) { try { return (long) REC.invokeExact(A.REC, tree); } catch (Throwable t) { throw fail(t); } }
    static int addPost(long uid, long body, long len) { try { return (int) ADD_POST.invokeExact(A.ADD_POST, uid, body, len); } catch (Throwable t) { throw fail(t); } }
    static int addLike(long uid, long postId) { try { return (int) ADD_LIKE.invokeExact(A.ADD_LIKE, uid, postId); } catch (Throwable t) { throw fail(t); } }
    static int ping() { try { return (int) PING.invokeExact(A.PING); } catch (Throwable t) { throw fail(t); } }
    static int feedStep() { try { return (int) FEED_STEP.invokeExact(A.FEED_STEP); } catch (Throwable t) { throw fail(t); } }
    static void feedReset() { try { FEED_RESET.invokeExact(A.FEED_RESET); } catch (Throwable t) { throw fail(t); } }
    static void ckAsk() { try { CK_ASK.invokeExact(A.CK_ASK); } catch (Throwable t) { throw fail(t); } }
    static int ckPoll() { try { return (int) CK_POLL.invokeExact(A.CK_POLL); } catch (Throwable t) { throw fail(t); } }
    static long walFrames() { try { return (long) WAL_FRAMES.invokeExact(A.WAL_FRAMES); } catch (Throwable t) { throw fail(t); } }
    static void statsTake(long out) { try { STATS_TAKE.invokeExact(A.STATS_TAKE, out); } catch (Throwable t) { throw fail(t); } }
    static void walRestarts() { try { WAL_RESTARTS.invokeExact(A.WAL_RESTARTS); } catch (Throwable t) { throw fail(t); } }

    static long timeNs() { return System.currentTimeMillis() * 1000000L; }

    /** The length of a NUL-terminated C string. */
    static int cstrlen(long p) {
        int n = 0;
        while (b(p + n) != 0) n++;
        return n;
    }
}
