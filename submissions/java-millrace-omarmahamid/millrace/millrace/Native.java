package millrace;

import static java.lang.foreign.ValueLayout.JAVA_BYTE;
import static java.lang.foreign.ValueLayout.JAVA_INT;
import static java.lang.foreign.ValueLayout.JAVA_LONG;
import static java.lang.foreign.ValueLayout.JAVA_SHORT;

import java.lang.foreign.Arena;
import java.lang.foreign.FunctionDescriptor;
import java.lang.foreign.Linker;
import java.lang.foreign.MemorySegment;
import java.lang.invoke.MethodHandle;
import java.lang.invoke.VarHandle;
import java.nio.charset.StandardCharsets;

final class Native {

	static final MemorySegment MEMORY = MemorySegment.NULL.reinterpret(Long.MAX_VALUE);

	static final VarHandle INT = JAVA_INT.varHandle();

	static final VarHandle SHORT = JAVA_SHORT.varHandle();

	private static final int SOL_SOCKET = 1;

	private static final int SO_REUSEADDR = 2;

	private static final int SO_REUSEPORT = 15;

	private static final int IPPROTO_TCP = 6;

	private static final int TCP_NODELAY = 1;

	private static final int BACKLOG = 65535;

	private static final int RLIMIT_NOFILE = 7;

	private static final int PROT_READ_WRITE = 3;

	private static final int MAP_SHARED_POPULATE = 0x8001;

	private static final int MAP_PRIVATE_ANONYMOUS = 0x22;

	private static final Linker LINKER = Linker.nativeLinker();

	private static final MethodHandle SOCKET = libc("socket",
			FunctionDescriptor.of(JAVA_INT, JAVA_INT, JAVA_INT, JAVA_INT));

	private static final MethodHandle SETSOCKOPT = libc("setsockopt",
			FunctionDescriptor.of(JAVA_INT, JAVA_INT, JAVA_INT, JAVA_INT, JAVA_LONG, JAVA_INT));

	private static final MethodHandle BIND = libc("bind",
			FunctionDescriptor.of(JAVA_INT, JAVA_INT, JAVA_LONG, JAVA_INT));

	private static final MethodHandle GETSOCKNAME = libc("getsockname",
			FunctionDescriptor.of(JAVA_INT, JAVA_INT, JAVA_LONG, JAVA_LONG));

	private static final MethodHandle LISTEN = libc("listen", FunctionDescriptor.of(JAVA_INT, JAVA_INT, JAVA_INT));

	private static final MethodHandle CLOSE = libc("close", FunctionDescriptor.of(JAVA_INT, JAVA_INT));

	private static final MethodHandle MMAP = libc("mmap",
			FunctionDescriptor.of(JAVA_LONG, JAVA_LONG, JAVA_LONG, JAVA_INT, JAVA_INT, JAVA_INT, JAVA_LONG));

	private static final MethodHandle GETRLIMIT = libc("getrlimit",
			FunctionDescriptor.of(JAVA_INT, JAVA_INT, JAVA_LONG));

	private static final MethodHandle SETRLIMIT = libc("setrlimit",
			FunctionDescriptor.of(JAVA_INT, JAVA_INT, JAVA_LONG));

	private Native() {
	}

	static void requireLinux() {
		var system = System.getProperty("os.name");
		if (!system.toLowerCase().contains("linux")) {
			throw new UnsupportedOperationException("This build of Millrace runs on Linux, and this is " + system);
		}
	}

	static int listenerOn(byte[] ipv4, int port) {
		try (var arena = Arena.ofConfined()) {
			var fd = (int) SOCKET.invokeExact(2, 1, 0);
			if (fd < 0) {
				throw new IllegalStateException("socket failed");
			}
			var one = arena.allocate(4, 4);
			one.set(JAVA_INT, 0, 1);
			var address = arena.allocate(16, 4);
			address.set(JAVA_SHORT, 0, (short) 2);
			address.set(JAVA_BYTE, 2, (byte) (port >>> 8));
			address.set(JAVA_BYTE, 3, (byte) port);
			MemorySegment.copy(ipv4, 0, address, JAVA_BYTE, 4, 4);
			var reuseAddress = (int) SETSOCKOPT.invokeExact(fd, SOL_SOCKET, SO_REUSEADDR, one.address(), 4);
			var reusePort = (int) SETSOCKOPT.invokeExact(fd, SOL_SOCKET, SO_REUSEPORT, one.address(), 4);
			var noDelay = (int) SETSOCKOPT.invokeExact(fd, IPPROTO_TCP, TCP_NODELAY, one.address(), 4);
			if ((reuseAddress | reusePort | noDelay) != 0 || (int) BIND.invokeExact(fd, address.address(), 16) != 0
					|| (int) LISTEN.invokeExact(fd, BACKLOG) != 0) {
				close(fd);
				throw new IllegalStateException("Could not listen on port " + port);
			}
			return fd;
		}
		catch (Throwable failure) {
			throw unchecked(failure);
		}
	}

	static int portOf(int fd) {
		try (var arena = Arena.ofConfined()) {
			var address = arena.allocate(16, 4);
			var length = arena.allocate(4, 4);
			length.set(JAVA_INT, 0, 16);
			if ((int) GETSOCKNAME.invokeExact(fd, address.address(), length.address()) != 0) {
				throw new IllegalStateException("getsockname failed");
			}
			return ((address.get(JAVA_BYTE, 2) & 0xFF) << 8) | (address.get(JAVA_BYTE, 3) & 0xFF);
		}
		catch (Throwable failure) {
			throw unchecked(failure);
		}
	}

	static int raisedDescriptorLimit() {
		try (var arena = Arena.ofConfined()) {
			var limit = arena.allocate(16, 8);
			if ((int) GETRLIMIT.invokeExact(RLIMIT_NOFILE, limit.address()) != 0) {
				return 1024;
			}
			var soft = limit.get(JAVA_LONG, 0);
			var hard = limit.get(JAVA_LONG, 8);
			limit.set(JAVA_LONG, 0, hard);
			var raised = (int) SETRLIMIT.invokeExact(RLIMIT_NOFILE, limit.address()) == 0;
			return (int) Math.clamp(raised ? hard : soft, 64L, 1L << 20);
		}
		catch (Throwable failure) {
			throw unchecked(failure);
		}
	}

	static long sharedMemoryOf(int fd, long offset, long bytes) {
		return map(bytes, MAP_SHARED_POPULATE, fd, offset);
	}

	static long untouchedMemory(long bytes) {
		return map(bytes, MAP_PRIVATE_ANONYMOUS, -1, 0);
	}

	static void close(int fd) {
		try {
			var ignored = (int) CLOSE.invokeExact(fd);
		}
		catch (Throwable failure) {
			throw unchecked(failure);
		}
	}

	static MemorySegment offHeap(byte[] bytes) {
		var segment = Arena.global().allocate(Math.max(bytes.length, 1), 8);
		segment.copyFrom(MemorySegment.ofArray(bytes));
		return segment;
	}

	static byte[] ascii(String text) {
		return text.getBytes(StandardCharsets.ISO_8859_1);
	}

	static MethodHandle libc(String name, FunctionDescriptor descriptor, Linker.Option... options) {
		return LINKER.downcallHandle(LINKER.defaultLookup().find(name).orElseThrow(), descriptor, options);
	}

	static RuntimeException unchecked(Throwable failure) {
		return failure instanceof RuntimeException known ? known : new IllegalStateException(failure);
	}

	private static long map(long bytes, int flags, int fd, long offset) {
		try {
			var address = (long) MMAP.invokeExact(0L, bytes, PROT_READ_WRITE, flags, fd, offset);
			if (address == -1) {
				throw new IllegalStateException("mmap of " + bytes + " bytes failed");
			}
			return address;
		}
		catch (Throwable failure) {
			throw unchecked(failure);
		}
	}

}
