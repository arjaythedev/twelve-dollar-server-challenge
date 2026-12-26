final class Checkpoints {

	private static final int COPIED_EVERYTHING = 2;

	private static final int COPIED_SOME = 3;

	private static final long START_AT_FRAMES = 4096;

	private static final long HOLD_WRITES_AT_FRAMES = 65536;

	private static final long LONGEST_HOLD_NANOSECONDS = 50_000_000;

	private enum Phase {

		IDLE, COPYING, COPYING_THE_TAIL

	}

	private static Phase phase = Phase.IDLE;

	private static boolean holdingWrites;

	private static long heldSince;

	private Checkpoints() {
	}

	static boolean holdWrites() {
		return holdingWrites;
	}

	static void advance() {
		var copy = N.ckPoll();
		switch (phase) {
			case IDLE -> {
				if (N.walFrames() >= START_AT_FRAMES) {
					N.ckAsk();
					phase = Phase.COPYING;
				}
			}
			case COPYING -> {
				if (copy >= COPIED_EVERYTHING) {
					hold();
					N.ckAsk();
					phase = Phase.COPYING_THE_TAIL;
				}
				else if (!holdingWrites && N.walFrames() >= HOLD_WRITES_AT_FRAMES) {
					hold();
				}
				else {
					releaseAfterTheLongestHold();
				}
			}
			case COPYING_THE_TAIL -> {
				if (copy == COPIED_EVERYTHING) {
					N.walRestarts();
				}
				if (copy == COPIED_EVERYTHING || copy == COPIED_SOME) {
					holdingWrites = false;
					phase = Phase.IDLE;
				}
				else {
					releaseAfterTheLongestHold();
				}
			}
		}
	}

	private static void hold() {
		if (!holdingWrites) {
			holdingWrites = true;
			heldSince = System.nanoTime();
		}
	}

	private static void releaseAfterTheLongestHold() {
		if (holdingWrites && System.nanoTime() - heldSince > LONGEST_HOLD_NANOSECONDS) {
			holdingWrites = false;
		}
	}

}
