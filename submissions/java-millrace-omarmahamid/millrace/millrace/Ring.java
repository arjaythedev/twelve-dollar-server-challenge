package millrace;

import static java.lang.foreign.ValueLayout.JAVA_BYTE;
import static java.lang.foreign.ValueLayout.JAVA_INT;
import static java.lang.foreign.ValueLayout.JAVA_LONG;
import static java.lang.foreign.ValueLayout.JAVA_SHORT;
import static millrace.Native.INT;
import static millrace.Native.MEMORY;
import static millrace.Native.SHORT;

import java.lang.foreign.Arena;
import java.lang.foreign.FunctionDescriptor;
import java.lang.foreign.Linker;
import java.lang.invoke.MethodHandle;

final class Ring {

	private static final FunctionDescriptor SYSCALL_SHAPE = FunctionDescriptor.of(JAVA_LONG, JAVA_LONG, JAVA_LONG,
			JAVA_LONG, JAVA_LONG, JAVA_LONG, JAVA_LONG, JAVA_LONG);

	private static final MethodHandle SYSCALL = Native.libc("syscall", SYSCALL_SHAPE, Linker.Option.firstVariadicArg(1));

	private static final MethodHandle SYSCALL_THAT_NEVER_WAITS = Native.libc("syscall", SYSCALL_SHAPE,
			Linker.Option.firstVariadicArg(1), Linker.Option.critical(false));

	private static final long SYS_IO_URING_SETUP = 425;

	private static final long SYS_IO_URING_ENTER = 426;

	private static final long SYS_IO_URING_REGISTER = 427;

	private static final int SETUP_CQSIZE = 1 << 3;

	private static final int SETUP_SUBMIT_ALL = 1 << 7;

	private static final int SETUP_TASKRUN_FLAG = 1 << 9;

	private static final int SETUP_SINGLE_ISSUER = 1 << 12;

	private static final int SETUP_DEFER_TASKRUN = 1 << 13;

	private static final int SETUP_NO_SQARRAY = 1 << 16;

	private static final long SQES_OFFSET = 0x10000000L;

	private static final long REGISTER_FILES = 13;

	private static final long REGISTER_BUFFER_RING = 22;

	private static final int SPARSE = 1;

	private static final long ENTER_GETEVENTS = 1;

	private static final long ENTER_TIMED = 1 | 8;

	private static final int NEEDS_ENTER = 1 << 1 | 1 << 2;

	private static final int TASKS_PENDING = 1 << 2;

	private static final byte OP_ACCEPT = 13;

	private static final byte OP_CLOSE = 19;

	private static final byte OP_SEND = 26;

	private static final byte OP_RECEIVE = 27;

	private static final byte OP_SHUTDOWN = 34;

	private static final byte FIXED_FILE = 1;

	private static final byte HARD_LINK = 1 << 3;

	private static final byte SELECT_BUFFER = 1 << 5;

	private static final short RECEIVE_MULTISHOT = 2;

	private static final int ANY_FREE_SLOT = -1;

	private static final int MSG_NOSIGNAL = 0x4000;

	private static final int SHUT_BOTH = 2;

	private static final int SQ_ENTRIES = 4096;

	private static final int CQ_ENTRIES = 65536;

	private static final int SWEEP_COMPLETIONS = 4096;

	private static final int RECEIVE_BUFFERS = 16384;

	private static final int RECEIVE_BYTES = 1024;

	private final int fd;

	private final long sqes;

	private final int sqMask;

	private final long sqHeadAddress;

	private final long sqTailAddress;

	private final long sqFlagsAddress;

	private final long cqHeadAddress;

	private final long cqTailAddress;

	private final int cqMask;

	private final long cqes;

	private final long bufferRing;

	private final long receiveMemory;

	private final long timeout;

	private final long timedArgument;

	private int sqTail;

	private short bufferRingTail;

	Ring(int slots) {
		var params = Arena.global().allocate(120, 8);
		params.set(JAVA_INT, 4, CQ_ENTRIES);
		params.set(JAVA_INT, 8, SETUP_CQSIZE | SETUP_SUBMIT_ALL | SETUP_TASKRUN_FLAG | SETUP_SINGLE_ISSUER
				| SETUP_DEFER_TASKRUN | SETUP_NO_SQARRAY);
		this.fd = (int) syscall(SYS_IO_URING_SETUP, SQ_ENTRIES, params.address(), 0, 0, 0, 0);
		if (this.fd < 0) {
			throw new IllegalStateException("io_uring is not available. Millrace needs Linux 6.6 or newer, and a "
					+ "container needs io_uring allowed by its seccomp profile");
		}
		var sqEntries = params.get(JAVA_INT, 0);
		var cqEntries = params.get(JAVA_INT, 4);
		var ringBytes = Math.max(params.get(JAVA_INT, 64) + sqEntries * 4L, params.get(JAVA_INT, 100) + cqEntries * 16L);
		var rings = Native.sharedMemoryOf(this.fd, 0, ringBytes);
		this.sqes = Native.sharedMemoryOf(this.fd, SQES_OFFSET, sqEntries * 64L);
		this.sqHeadAddress = rings + params.get(JAVA_INT, 40);
		this.sqTailAddress = rings + params.get(JAVA_INT, 44);
		this.sqMask = MEMORY.get(JAVA_INT, rings + params.get(JAVA_INT, 48));
		this.sqFlagsAddress = rings + params.get(JAVA_INT, 56);
		this.cqHeadAddress = rings + params.get(JAVA_INT, 80);
		this.cqTailAddress = rings + params.get(JAVA_INT, 84);
		this.cqMask = MEMORY.get(JAVA_INT, rings + params.get(JAVA_INT, 88));
		this.cqes = rings + params.get(JAVA_INT, 100);
		this.bufferRing = Native.untouchedMemory(RECEIVE_BUFFERS * 16L);
		this.receiveMemory = Native.untouchedMemory((long) RECEIVE_BUFFERS * RECEIVE_BYTES);
		this.timeout = Arena.global().allocate(16, 8).address();
		this.timedArgument = Arena.global().allocate(24, 8).address();
		MEMORY.set(JAVA_LONG, this.timedArgument + 16, this.timeout);
		registerSlots(slots);
		registerReceiveBuffers();
	}

	void submitAndWait(int completions, long nanoseconds) {
		MEMORY.set(JAVA_LONG, this.timeout, nanoseconds / 1_000_000_000);
		MEMORY.set(JAVA_LONG, this.timeout + 8, nanoseconds % 1_000_000_000);
		syscall(SYS_IO_URING_ENTER, this.fd, publishSubmissions(), completions, ENTER_TIMED, this.timedArgument, 24);
	}

	void submitWithoutWaiting() {
		if (this.sqTail == submissionHead() && (flags() & NEEDS_ENTER) == 0) {
			return;
		}
		flush();
		if ((flags() & TASKS_PENDING) != 0) {
			MEMORY.set(JAVA_LONG, this.timeout, 0L);
			MEMORY.set(JAVA_LONG, this.timeout + 8, 0L);
			syscallThatNeverWaits(this.fd, publishSubmissions(), SWEEP_COMPLETIONS, ENTER_TIMED, this.timedArgument, 24);
		}
	}

	int completionHead() {
		return MEMORY.get(JAVA_INT, this.cqHeadAddress);
	}

	int completionTail() {
		return (int) INT.getAcquire(MEMORY, this.cqTailAddress);
	}

	long completionAt(int index) {
		return this.cqes + ((long) (index & this.cqMask) << 4);
	}

	void completionsHandledUpTo(int head) {
		INT.setRelease(MEMORY, this.cqHeadAddress, head);
	}

	long receivedAt(int buffer) {
		return this.receiveMemory + (long) buffer * RECEIVE_BYTES;
	}

	void giveBack(int buffer) {
		var entry = this.bufferRing + ((long) (this.bufferRingTail & (RECEIVE_BUFFERS - 1)) << 4);
		MEMORY.set(JAVA_LONG, entry, receivedAt(buffer));
		MEMORY.set(JAVA_INT, entry + 8, RECEIVE_BYTES);
		MEMORY.set(JAVA_SHORT, entry + 12, (short) buffer);
		this.bufferRingTail++;
		SHORT.setRelease(MEMORY, this.bufferRing + 14, this.bufferRingTail);
	}

	void accept(int listener, long tag) {
		var sqe = nextSqe(1);
		MEMORY.set(JAVA_BYTE, sqe, OP_ACCEPT);
		MEMORY.set(JAVA_INT, sqe + 4, listener);
		MEMORY.set(JAVA_LONG, sqe + 32, tag);
		MEMORY.set(JAVA_INT, sqe + 44, ANY_FREE_SLOT);
	}

	void receive(int slot, long tag) {
		var sqe = nextSqe(1);
		MEMORY.set(JAVA_BYTE, sqe, OP_RECEIVE);
		MEMORY.set(JAVA_BYTE, sqe + 1, (byte) (FIXED_FILE | SELECT_BUFFER));
		MEMORY.set(JAVA_SHORT, sqe + 2, RECEIVE_MULTISHOT);
		MEMORY.set(JAVA_INT, sqe + 4, slot);
		MEMORY.set(JAVA_LONG, sqe + 32, tag);
	}

	void send(int slot, long address, int length, long tag) {
		var sqe = nextSqe(1);
		MEMORY.set(JAVA_BYTE, sqe, OP_SEND);
		MEMORY.set(JAVA_BYTE, sqe + 1, FIXED_FILE);
		MEMORY.set(JAVA_INT, sqe + 4, slot);
		MEMORY.set(JAVA_LONG, sqe + 16, address);
		MEMORY.set(JAVA_INT, sqe + 24, length);
		MEMORY.set(JAVA_INT, sqe + 28, MSG_NOSIGNAL);
		MEMORY.set(JAVA_LONG, sqe + 32, tag);
	}

	void shutdownThenClose(int slot, long shutdownTag, long closeTag) {
		var shutdown = nextSqe(2);
		MEMORY.set(JAVA_BYTE, shutdown, OP_SHUTDOWN);
		MEMORY.set(JAVA_BYTE, shutdown + 1, (byte) (FIXED_FILE | HARD_LINK));
		MEMORY.set(JAVA_INT, shutdown + 4, slot);
		MEMORY.set(JAVA_INT, shutdown + 24, SHUT_BOTH);
		MEMORY.set(JAVA_LONG, shutdown + 32, shutdownTag);
		var close = nextSqe(1);
		MEMORY.set(JAVA_BYTE, close, OP_CLOSE);
		MEMORY.set(JAVA_LONG, close + 32, closeTag);
		MEMORY.set(JAVA_INT, close + 44, slot + 1);
	}

	void close() {
		Native.close(this.fd);
	}

	private void registerSlots(int slots) {
		var registration = Arena.global().allocate(32, 8);
		registration.set(JAVA_INT, 0, slots);
		registration.set(JAVA_INT, 4, SPARSE);
		if (syscall(SYS_IO_URING_REGISTER, this.fd, REGISTER_FILES, registration.address(), 32, 0, 0) < 0) {
			throw new IllegalStateException("The kernel refused a table of " + slots + " connections");
		}
	}

	private void registerReceiveBuffers() {
		var registration = Arena.global().allocate(40, 8);
		registration.set(JAVA_LONG, 0, this.bufferRing);
		registration.set(JAVA_INT, 8, RECEIVE_BUFFERS);
		if (!registerBufferRing(registration.address())) {
			registration.set(JAVA_SHORT, 16, (short) 1);
			if (!registerBufferRing(registration.address())) {
				throw new IllegalStateException("The kernel refused the receive buffer ring");
			}
		}
		for (var buffer = 0; buffer < RECEIVE_BUFFERS; buffer++) {
			giveBack(buffer);
		}
	}

	private boolean registerBufferRing(long registration) {
		return syscall(SYS_IO_URING_REGISTER, this.fd, REGISTER_BUFFER_RING, registration, 1, 0, 0) >= 0;
	}

	private long nextSqe(int inARow) {
		while (this.sqTail - submissionHead() + inARow > SQ_ENTRIES) {
			flush();
		}
		var sqe = this.sqes + ((long) (this.sqTail & this.sqMask) << 6);
		for (var offset = 0; offset < 64; offset += 8) {
			MEMORY.set(JAVA_LONG, sqe + offset, 0L);
		}
		this.sqTail++;
		return sqe;
	}

	private void flush() {
		syscallThatNeverWaits(this.fd, publishSubmissions(), 0, ENTER_GETEVENTS, 0, 0);
	}

	private int publishSubmissions() {
		INT.setRelease(MEMORY, this.sqTailAddress, this.sqTail);
		return this.sqTail - submissionHead();
	}

	private int submissionHead() {
		return (int) INT.getAcquire(MEMORY, this.sqHeadAddress);
	}

	private int flags() {
		return (int) INT.getOpaque(MEMORY, this.sqFlagsAddress);
	}

	private static long syscall(long number, long a, long b, long c, long d, long e, long f) {
		try {
			return (long) SYSCALL.invokeExact(number, a, b, c, d, e, f);
		}
		catch (Throwable failure) {
			throw Native.unchecked(failure);
		}
	}

	private static void syscallThatNeverWaits(long a, long b, long c, long d, long e, long f) {
		try {
			var ignored = (long) SYSCALL_THAT_NEVER_WAITS.invokeExact(SYS_IO_URING_ENTER, a, b, c, d, e, f);
		}
		catch (Throwable failure) {
			throw Native.unchecked(failure);
		}
	}

}
