import java.lang.foreign.Arena;
import java.lang.foreign.FunctionDescriptor;
import java.lang.foreign.Linker;
import java.lang.foreign.MemorySegment;
import java.lang.foreign.SymbolLookup;
import java.lang.invoke.MethodHandle;
import java.nio.charset.StandardCharsets;
import java.nio.file.Path;

import static java.lang.foreign.ValueLayout.ADDRESS;
import static java.lang.foreign.ValueLayout.JAVA_INT;
import static java.lang.foreign.ValueLayout.JAVA_LONG;

/**
 * Minimal SQLite binding over Java's foreign-function API (preview in Java 21), calling libsqlite3.so that
 * build.sh compiles from the pinned official source. No JDBC: no ResultSet objects, no per-column copies.
 * A Db and its Stmts must only be used by one thread at a time.
 */
final class Sqlite {
    static final int ROW = 100, DONE = 101;

    static final class SqlException extends RuntimeException {
        SqlException(String m) { super(m); }
    }

    private static final Linker LINKER = Linker.nativeLinker();
    private static final SymbolLookup LIB = SymbolLookup.libraryLookup(Path.of(System.getProperty("sqlite.lib", "lib/libsqlite3.so")), Arena.global());
    private static final MethodHandle OPEN = fn("sqlite3_open_v2", FunctionDescriptor.of(JAVA_INT, ADDRESS, ADDRESS, JAVA_INT, ADDRESS));
    private static final MethodHandle EXEC = fn("sqlite3_exec", FunctionDescriptor.of(JAVA_INT, ADDRESS, ADDRESS, ADDRESS, ADDRESS, ADDRESS));
    private static final MethodHandle PREPARE = fn("sqlite3_prepare_v3", FunctionDescriptor.of(JAVA_INT, ADDRESS, ADDRESS, JAVA_INT, JAVA_INT, ADDRESS, ADDRESS));
    private static final MethodHandle BIND_INT64 = fn("sqlite3_bind_int64", FunctionDescriptor.of(JAVA_INT, ADDRESS, JAVA_INT, JAVA_LONG));
    private static final MethodHandle BIND_TEXT = fn("sqlite3_bind_text", FunctionDescriptor.of(JAVA_INT, ADDRESS, JAVA_INT, ADDRESS, JAVA_INT, ADDRESS));
    private static final MethodHandle STEP = fn("sqlite3_step", FunctionDescriptor.of(JAVA_INT, ADDRESS));
    private static final MethodHandle RESET = fn("sqlite3_reset", FunctionDescriptor.of(JAVA_INT, ADDRESS));
    private static final MethodHandle COL_INT64 = fn("sqlite3_column_int64", FunctionDescriptor.of(JAVA_LONG, ADDRESS, JAVA_INT));
    private static final MethodHandle COL_TEXT = fn("sqlite3_column_text", FunctionDescriptor.of(ADDRESS, ADDRESS, JAVA_INT));
    private static final MethodHandle COL_BYTES = fn("sqlite3_column_bytes", FunctionDescriptor.of(JAVA_INT, ADDRESS, JAVA_INT));
    private static final MethodHandle CHANGES = fn("sqlite3_changes", FunctionDescriptor.of(JAVA_INT, ADDRESS));
    private static final MethodHandle ERRMSG = fn("sqlite3_errmsg", FunctionDescriptor.of(ADDRESS, ADDRESS));
    private static final MethodHandle BUSY_TIMEOUT = fn("sqlite3_busy_timeout", FunctionDescriptor.of(JAVA_INT, ADDRESS, JAVA_INT));
    private static final MethodHandle BT_INIT = fn("bt_init", FunctionDescriptor.of(JAVA_INT, ADDRESS));
    private static final MethodHandle BT_FEED = fn("bt_feed", FunctionDescriptor.of(JAVA_INT, ADDRESS, JAVA_INT));
    private static final MethodHandle BT_POST = fn("bt_post", FunctionDescriptor.of(JAVA_INT, JAVA_LONG, ADDRESS, JAVA_INT));
    private static final MethodHandle BT_END = fn("bt_end", FunctionDescriptor.ofVoid());
    private static final MemorySegment TRANSIENT = MemorySegment.ofAddress(-1);   // SQLITE_TRANSIENT: SQLite copies bound text

    private static MethodHandle fn(String name, FunctionDescriptor d) {
        // isTrivial: no thread-state transition (our calls are short, never call back into Java)
        return LINKER.downcallHandle(LIB.find(name).orElseThrow(() -> new IllegalStateException("missing " + name)), d, Linker.Option.isTrivial());
    }

    /** GET /feed body into buf: its length, or -1 when the caller must run the SQL instead. */
    static int btFeed(MemorySegment buf, int cap) {
        try { return (int) BT_FEED.invokeExact(buf, cap); } catch (Throwable t) { return -1; }
    }
    /** GET /posts/:id body into buf: its length, 0 when there is no such post, -1 to run the SQL instead. */
    static int btPost(long id, MemorySegment buf, int cap) {
        try { return (int) BT_POST.invokeExact(id, buf, cap); } catch (Throwable t) { return -1; }
    }
    /** Ends the read transaction the B-tree path started. */
    static void btEnd() {
        try { BT_END.invokeExact(); } catch (Throwable t) { throw new SqlException(String.valueOf(t)); }
    }

    static final class Db {
        final MemorySegment db;
        private final MemorySegment scratch = Arena.global().allocate(16384);   // UTF-8 text being bound

        private Db(MemorySegment db) { this.db = db; }

        static Db open(String path) {
            try (Arena a = Arena.ofConfined()) {
                MemorySegment pp = a.allocate(8);
                // READWRITE | NOMUTEX: this connection is only used by one thread
                int rc = (int) OPEN.invokeExact(a.allocateUtf8String(path), pp, 0x2 | 0x8000, MemorySegment.NULL);
                MemorySegment h = pp.get(ADDRESS, 0);
                Db d = new Db(h);
                if (rc != 0) throw new SqlException("open failed (" + rc + "): " + d.errmsg());
                int rc2 = (int) BUSY_TIMEOUT.invokeExact(h, 5000);
                return d;
            } catch (SqlException e) {
                throw e;
            } catch (Throwable t) {
                throw new SqlException(String.valueOf(t));
            }
        }

        /** Prepares the B-tree read path (csrc/btread.c) on this connection. Returns 0 when it is usable. */
        int btInit() {
            try { return (int) BT_INIT.invokeExact(db); } catch (Throwable t) { return -1; }
        }

        void exec(String sql) {
            try (Arena a = Arena.ofConfined()) {
                int rc = (int) EXEC.invokeExact(db, a.allocateUtf8String(sql), MemorySegment.NULL, MemorySegment.NULL, MemorySegment.NULL);
                if (rc != 0) throw new SqlException(sql + " -> " + rc + ": " + errmsg());
            } catch (SqlException e) {
                throw e;
            } catch (Throwable t) {
                throw new SqlException(String.valueOf(t));
            }
        }

        Stmt prepare(String sql) {
            try (Arena a = Arena.ofConfined()) {
                MemorySegment pp = a.allocate(8);
                byte[] b = sql.getBytes(StandardCharsets.UTF_8);
                MemorySegment s = a.allocate(b.length + 1);
                MemorySegment.copy(b, 0, s, java.lang.foreign.ValueLayout.JAVA_BYTE, 0, b.length);
                int rc = (int) PREPARE.invokeExact(db, s, b.length, 1 /* PERSISTENT */, pp, MemorySegment.NULL);
                if (rc != 0) throw new SqlException("prepare failed (" + rc + "): " + errmsg() + " :: " + sql);
                return new Stmt(this, pp.get(ADDRESS, 0));
            } catch (SqlException e) {
                throw e;
            } catch (Throwable t) {
                throw new SqlException(String.valueOf(t));
            }
        }

        int changes() {
            try { return (int) CHANGES.invokeExact(db); } catch (Throwable t) { throw new SqlException(String.valueOf(t)); }
        }

        String errmsg() {
            try { return ((MemorySegment) ERRMSG.invokeExact(db)).reinterpret(512).getUtf8String(0); }
            catch (Throwable t) { return String.valueOf(t); }
        }
    }

    static final class Stmt {
        private final Db owner;
        private final MemorySegment p;

        private Stmt(Db owner, MemorySegment p) { this.owner = owner; this.p = p; }

        void bindLong(int idx, long v) {
            try { int rc = (int) BIND_INT64.invokeExact(p, idx, v); }
            catch (Throwable t) { throw new SqlException(String.valueOf(t)); }
        }

        void bindText(int idx, String s) {
            try {
                byte[] b = s.getBytes(StandardCharsets.UTF_8);
                if (b.length > 16384) throw new SqlException("text too long");
                MemorySegment.copy(b, 0, owner.scratch, java.lang.foreign.ValueLayout.JAVA_BYTE, 0, b.length);
                int rc = (int) BIND_TEXT.invokeExact(p, idx, owner.scratch, b.length, TRANSIENT);
            } catch (SqlException e) {
                throw e;
            } catch (Throwable t) {
                throw new SqlException(String.valueOf(t));
            }
        }

        /** @return ROW (100), DONE (101); anything else is an error and throws. */
        int step() {
            int rc;
            try { rc = (int) STEP.invokeExact(p); } catch (Throwable t) { throw new SqlException(String.valueOf(t)); }
            if (rc != ROW && rc != DONE) throw new SqlException("step failed (" + rc + "): " + owner.errmsg());
            return rc;
        }

        void reset() {
            try { int rc = (int) RESET.invokeExact(p); } catch (Throwable t) { throw new SqlException(String.valueOf(t)); }
        }

        long colLong(int i) {
            try { return (long) COL_INT64.invokeExact(p, i); } catch (Throwable t) { throw new SqlException(String.valueOf(t)); }
        }

        /** Text of column i as native memory, valid until the next step()/reset(). */
        MemorySegment colText(int i) {
            try {
                MemorySegment ptr = (MemorySegment) COL_TEXT.invokeExact(p, i);   // text first, then bytes (SQLite's rule)
                int n = (int) COL_BYTES.invokeExact(p, i);
                return ptr.reinterpret(n);
            } catch (Throwable t) {
                throw new SqlException(String.valueOf(t));
            }
        }

        String colString(int i) {
            MemorySegment s = colText(i);
            byte[] b = new byte[(int) s.byteSize()];
            MemorySegment.copy(s, java.lang.foreign.ValueLayout.JAVA_BYTE, 0, b, 0, b.length);
            return new String(b, StandardCharsets.UTF_8);
        }
    }
}
