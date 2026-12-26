package millrace;

import java.util.Arrays;

final class SendBuffers {

	static final int BYTES = 8192;

	static final int NONE = -1;

	private static final int BLOCK = 4096;

	private static final int BLOCK_SHIFT = 12;

	private static final int MAX_BLOCKS = 16;

	private final long[] blocks = new long[MAX_BLOCKS];

	private int blockCount;

	private int[] free = new int[0];

	private int freeCount;

	int[] connection = new int[0];

	int[] generation = new int[0];

	int[] length = new int[0];

	int[] offset = new int[0];

	int[] next = new int[0];

	SendBuffers() {
		addBlock();
	}

	int take() {
		if (this.freeCount == 0) {
			if (this.blockCount == MAX_BLOCKS) {
				return NONE;
			}
			addBlock();
		}
		return this.free[--this.freeCount];
	}

	void release(int buffer) {
		this.free[this.freeCount++] = buffer;
	}

	void releaseChain(int first) {
		var buffer = first;
		while (buffer != NONE) {
			var following = this.next[buffer];
			release(buffer);
			buffer = following;
		}
	}

	long addressOf(int buffer) {
		return this.blocks[buffer >>> BLOCK_SHIFT] + (long) (buffer & (BLOCK - 1)) * BYTES;
	}

	private void addBlock() {
		var first = this.blockCount * BLOCK;
		var total = first + BLOCK;
		this.blocks[this.blockCount++] = Native.untouchedMemory((long) BLOCK * BYTES);
		this.free = Arrays.copyOf(this.free, total);
		this.connection = Arrays.copyOf(this.connection, total);
		this.generation = Arrays.copyOf(this.generation, total);
		this.length = Arrays.copyOf(this.length, total);
		this.offset = Arrays.copyOf(this.offset, total);
		this.next = Arrays.copyOf(this.next, total);
		for (var buffer = total - 1; buffer >= first; buffer--) {
			this.free[this.freeCount++] = buffer;
		}
	}

}
