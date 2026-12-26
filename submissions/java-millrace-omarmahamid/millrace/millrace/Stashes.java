package millrace;

import java.util.Arrays;

final class Stashes {

	private final long bytes;

	private long[] free = new long[16];

	private int freeCount;

	Stashes(long bytes) {
		this.bytes = bytes;
	}

	long bytes() {
		return this.bytes;
	}

	long take() {
		return this.freeCount == 0 ? Native.untouchedMemory(this.bytes) : this.free[--this.freeCount];
	}

	void release(long stash) {
		if (this.freeCount == this.free.length) {
			this.free = Arrays.copyOf(this.free, this.freeCount * 2);
		}
		this.free[this.freeCount++] = stash;
	}

}
