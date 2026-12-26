package millrace;

import static java.lang.foreign.ValueLayout.JAVA_BYTE;
import static java.lang.foreign.ValueLayout.JAVA_INT;
import static java.lang.foreign.ValueLayout.JAVA_LONG;
import static millrace.Native.MEMORY;
import static millrace.SendBuffers.NONE;

import java.lang.foreign.Arena;
import java.lang.foreign.MemorySegment;
import java.time.Instant;
import java.time.ZoneOffset;
import java.time.format.DateTimeFormatter;
import java.util.Arrays;
import java.util.Locale;
import java.util.concurrent.CountDownLatch;
import java.util.function.Consumer;

final class Shard implements Runnable, Pass {

	static final int DATE_LINE_BYTES = 37;

	private static final DateTimeFormatter HTTP_DATE = DateTimeFormatter
		.ofPattern("'date: 'EEE, dd MMM yyyy HH:mm:ss 'GMT\r\n'", Locale.US)
		.withZone(ZoneOffset.UTC);

	private static final int MAX_RINGS = 16;

	private static final int MAX_QUEUED_PER_CONNECTION = 512;

	private static final int MAX_ACCEPTS_IN_FLIGHT = 512;

	private static final long RING_RETRY_NANOSECONDS = 1_000_000_000;

	private static final int SINK = -2;

	private static final int CQE_HAS_BUFFER = 1;

	private static final int CQE_MORE = 2;

	private static final int NO_BUFFERS = -105;

	private static final int NO_FREE_SLOT = -23;

	private static final long ACCEPT = 1L << 56;

	private static final long RECEIVE = 2L << 56;

	private static final long SEND = 3L << 56;

	private static final long SHUTDOWN = 4L << 56;

	private static final long CLOSE = 5L << 56;

	private static final long KIND = 0xFFL << 56;

	private static final Prepared FAILED = Prepared.withoutBody(500);

	private static final Prepared BAD_REQUEST = Prepared.closing(400);

	private static final Prepared TOO_LARGE = Prepared.closing(413);

	private static final Prepared NOT_IMPLEMENTED = Prepared.closing(501);

	private final int[] listeners;

	private final Settings settings;

	private final CountDownLatch ready;

	private final Request request = new Request();

	private final Response response = new Response(this);

	private final Ring[] rings = new Ring[MAX_RINGS];

	private final int[] openInRing = new int[MAX_RINGS];

	private final boolean[] ringIsFull = new boolean[MAX_RINGS];

	private final int[] acceptsInFlight;

	private final int slots;

	private final int acceptsPerListener;

	private final int spareSlots;

	private final IntList readyToSend = new IntList();

	private final IntList answeredInThisPass = new IntList();

	private final IntList receivesToRestart = new IntList();

	private SendBuffers sends;

	private Stashes stashes;

	private int ringCount;

	private int acceptingRing;

	private long nextRingAttempt;

	private boolean[] open = new boolean[0];

	private int[] generation = new int[0];

	private long[] stashAddress = new long[0];

	private int[] stashLength = new int[0];

	private int[] sendHead = new int[0];

	private int[] sendTail = new int[0];

	private int[] queued = new int[0];

	private boolean[] ignoringInput = new boolean[0];

	private boolean[] closeWhenDrained = new boolean[0];

	private boolean[] deferred = new boolean[0];

	private volatile Throwable failure;

	private volatile boolean running = true;

	private long sink;

	private long dateLine;

	private long dateSecond = -1;

	private int current;

	private int outputBuffer = NONE;

	private long outputStart;

	private long output;

	private long outputLimit;

	private boolean outputFailed;

	Shard(int[] listeners, int slots, Settings settings, CountDownLatch ready) {
		this.listeners = listeners;
		this.slots = slots;
		this.settings = settings;
		this.ready = ready;
		this.acceptsInFlight = new int[MAX_RINGS * listeners.length];
		this.acceptsPerListener = Math.max(1, Math.min(MAX_ACCEPTS_IN_FLIGHT, slots / 32) / listeners.length);
		this.spareSlots = this.acceptsPerListener * listeners.length + slots / 1024;
	}

	@Override
	public void run() {
		try {
			this.sends = new SendBuffers();
			this.stashes = new Stashes(this.settings.maxRequestBytes() + 65536L);
			this.sink = Native.untouchedMemory(SendBuffers.BYTES);
			this.dateLine = Arena.global().allocate(DATE_LINE_BYTES, 8).address();
			refreshDate();
			addRing();
			keepAccepting();
		}
		catch (Throwable problem) {
			this.failure = problem;
			this.ready.countDown();
			return;
		}
		this.ready.countDown();
		try {
			while (this.running) {
				pass();
			}
		}
		catch (Throwable problem) {
			this.settings.onError().accept(problem);
		}
		finally {
			for (var index = 0; index < this.ringCount; index++) {
				this.rings[index].close();
			}
		}
	}

	Throwable failure() {
		return this.failure;
	}

	void stop() {
		this.running = false;
	}

	long dateLine() {
		return this.dateLine;
	}

	long reserve(int bytes) {
		if (bytes > SendBuffers.BYTES) {
			throw new IllegalStateException("The response head is larger than " + SendBuffers.BYTES + " bytes");
		}
		if (this.outputBuffer == NONE || this.outputLimit - this.output < bytes) {
			nextOutputBuffer();
		}
		return this.output;
	}

	void wrote(long newOutput) {
		this.output = newOutput;
	}

	void copy(long address, int length) {
		var from = address;
		var left = length;
		while (left > 0) {
			if (this.output == this.outputLimit) {
				nextOutputBuffer();
			}
			var now = (int) Math.min(left, this.outputLimit - this.output);
			MemorySegment.copy(MEMORY, from, MEMORY, this.output, now);
			this.output += now;
			from += now;
			left -= now;
		}
	}

	void copy(byte[] bytes, int length) {
		var from = 0;
		while (from < length) {
			if (this.output == this.outputLimit) {
				nextOutputBuffer();
			}
			var now = (int) Math.min(length - from, this.outputLimit - this.output);
			MemorySegment.copy(bytes, from, MEMORY, JAVA_BYTE, this.output, now);
			this.output += now;
			from += now;
		}
	}

	long deferCurrent() {
		this.deferred[this.current] = true;
		return (long) this.generation[this.current] << 32 | this.current;
	}

	@Override
	public void answer(long ticket, Responder responder) {
		var connection = (int) ticket;
		if (!this.open[connection] || this.generation[connection] != (int) (ticket >>> 32)
				|| !this.deferred[connection]) {
			return;
		}
		this.deferred[connection] = false;
		this.current = connection;
		this.response.reset();
		try {
			responder.answer(this.response);
			requireAnswered();
		}
		catch (Throwable problem) {
			answerFailure(problem);
		}
		if (this.stashLength[connection] > 0) {
			answerTheStash(connection, this.stashLength[connection]);
		}
		finishOutput(connection);
	}

	private void pass() {
		for (var index = this.ringCount - 1; index > 0; index--) {
			this.rings[index].submitWithoutWaiting();
		}
		this.rings[0].submitAndWait(this.settings.passCompletions(), this.settings.passNanoseconds());
		refreshDate();
		for (var index = 0; index < this.ringCount; index++) {
			handleCompletionsOf(index);
		}
		if (!this.settings.listener().readyToSend(this)) {
			dropEveryAnswerOfThisPass();
		}
		this.answeredInThisPass.clear();
		sendWhatIsReady();
		restartReceives();
		keepAccepting();
	}

	private void handleCompletionsOf(int index) {
		var ring = this.rings[index];
		var firstConnection = index * this.slots;
		var head = ring.completionHead();
		var tail = ring.completionTail();
		if (head == tail) {
			return;
		}
		while (head != tail) {
			var completion = ring.completionAt(head);
			var tag = MEMORY.get(JAVA_LONG, completion);
			var result = MEMORY.get(JAVA_INT, completion + 8);
			var kind = tag & KIND;
			if (kind == RECEIVE) {
				receiveCompleted(ring, firstConnection + (int) tag, (int) (tag >>> 32) & 0xFFFF, result,
						MEMORY.get(JAVA_INT, completion + 12));
			}
			else if (kind == SEND) {
				sent((int) tag, result);
			}
			else if (kind == ACCEPT) {
				acceptCompleted(index, (int) tag, result);
			}
			else if (kind == CLOSE) {
				closed(index);
			}
			head++;
		}
		ring.completionsHandledUpTo(head);
	}

	private void acceptCompleted(int ring, int listener, int result) {
		this.acceptsInFlight[ring * this.listeners.length + listener]--;
		if (result >= 0) {
			var connection = ring * this.slots + result;
			this.open[connection] = true;
			startReceiving(connection);
			this.openInRing[ring]++;
			if (this.openInRing[ring] + this.spareSlots >= this.slots) {
				this.ringIsFull[ring] = true;
			}
		}
		else if (result == NO_FREE_SLOT) {
			this.ringIsFull[ring] = true;
		}
	}

	private void receiveCompleted(Ring ring, int connection, int tagGeneration, int result, int flags) {
		var hasBuffer = (flags & CQE_HAS_BUFFER) != 0;
		var buffer = flags >>> 16;
		if (!this.open[connection] || (this.generation[connection] & 0xFFFF) != tagGeneration) {
			if (hasBuffer) {
				ring.giveBack(buffer);
			}
			return;
		}
		if (result > 0) {
			if (!this.ignoringInput[connection]) {
				received(connection, ring.receivedAt(buffer), result);
			}
			ring.giveBack(buffer);
			if ((flags & CQE_MORE) == 0) {
				this.receivesToRestart.add(connection);
			}
			return;
		}
		if (hasBuffer) {
			ring.giveBack(buffer);
		}
		if (result == NO_BUFFERS) {
			this.receivesToRestart.add(connection);
		}
		else if (result == 0 && (isSending(connection) || this.deferred[connection])) {
			this.closeWhenDrained[connection] = true;
		}
		else {
			beginClose(connection);
		}
	}

	private void received(int connection, long data, int length) {
		this.current = connection;
		if (this.deferred[connection]) {
			addToStash(connection, data, length);
			return;
		}
		if (this.stashLength[connection] == 0) {
			keepTheRest(connection, answerEveryCompleteRequest(connection, data, data + length), data + length);
		}
		else if (addToStash(connection, data, length)) {
			answerTheStash(connection, this.stashLength[connection]);
		}
		finishOutput(connection);
	}

	private void answerTheStash(int connection, int length) {
		var stash = this.stashAddress[connection];
		this.stashLength[connection] = 0;
		keepTheRest(connection, answerEveryCompleteRequest(connection, stash, stash + length), stash + length);
		if (this.stashLength[connection] == 0) {
			releaseStash(connection);
		}
	}

	private long answerEveryCompleteRequest(int connection, long from, long limit) {
		var position = from;
		while (position < limit) {
			var outcome = this.request.parse(position, limit);
			if (outcome == Request.COMPLETE) {
				dispatch();
				position = this.request.end();
				if (!this.request.keepAlive()) {
					closeAfterTheLastResponse(connection);
					return limit;
				}
				if (this.outputFailed) {
					return limit;
				}
				if (this.deferred[connection]) {
					return position;
				}
			}
			else if (outcome == Request.INCOMPLETE) {
				if (Math.max(this.request.bytesNeeded(), limit - position) > this.settings.maxRequestBytes()) {
					refuse(connection, TOO_LARGE);
					return limit;
				}
				return position;
			}
			else {
				refuse(connection, outcome == Request.UNSUPPORTED ? NOT_IMPLEMENTED : BAD_REQUEST);
				return limit;
			}
		}
		return limit;
	}

	private void dispatch() {
		this.response.reset();
		try {
			handlerFor(this.request).handle(this.request, this.response);
			if (!this.deferred[this.current]) {
				requireAnswered();
			}
		}
		catch (Throwable problem) {
			this.deferred[this.current] = false;
			answerFailure(problem);
		}
	}

	private void requireAnswered() {
		if (!this.response.sent()) {
			throw new IllegalStateException("The handler returned without sending a response");
		}
	}

	private void answerFailure(Throwable problem) {
		this.settings.onError().accept(problem);
		if (!this.response.sent()) {
			this.response.reset();
			this.response.send(FAILED);
		}
	}

	private Handler handlerFor(Request incoming) {
		for (var route : this.settings.routes()) {
			if (incoming.isFor(route)) {
				return route.handler();
			}
		}
		return this.settings.notFound();
	}

	private void refuse(int connection, Prepared answer) {
		this.response.reset();
		this.response.send(answer);
		closeAfterTheLastResponse(connection);
	}

	private void closeAfterTheLastResponse(int connection) {
		this.ignoringInput[connection] = true;
		this.closeWhenDrained[connection] = true;
	}

	private boolean addToStash(int connection, long data, int length) {
		var kept = this.stashLength[connection];
		if (kept + (long) length > this.stashes.bytes()) {
			beginClose(connection);
			return false;
		}
		if (this.stashAddress[connection] == 0) {
			this.stashAddress[connection] = this.stashes.take();
		}
		MemorySegment.copy(MEMORY, data, MEMORY, this.stashAddress[connection] + kept, length);
		this.stashLength[connection] = kept + length;
		return true;
	}

	private void keepTheRest(int connection, long from, long limit) {
		if (from < limit) {
			addToStash(connection, from, (int) (limit - from));
		}
	}

	private void releaseStash(int connection) {
		if (this.stashAddress[connection] != 0) {
			this.stashes.release(this.stashAddress[connection]);
			this.stashAddress[connection] = 0;
		}
		this.stashLength[connection] = 0;
	}

	private void nextOutputBuffer() {
		if (this.outputBuffer >= 0) {
			enqueue(this.current, this.outputBuffer, (int) (this.output - this.outputStart));
		}
		this.outputBuffer = this.outputBuffer == SINK || this.queued[this.current] >= MAX_QUEUED_PER_CONNECTION ? NONE
				: this.sends.take();
		if (this.outputBuffer == NONE) {
			this.outputFailed = true;
			this.outputBuffer = SINK;
			this.outputStart = this.sink;
		}
		else {
			this.outputStart = this.sends.addressOf(this.outputBuffer);
		}
		this.output = this.outputStart;
		this.outputLimit = this.outputStart + SendBuffers.BYTES;
	}

	private void finishOutput(int connection) {
		if (this.outputBuffer >= 0) {
			var length = (int) (this.output - this.outputStart);
			if (length > 0) {
				enqueue(connection, this.outputBuffer, length);
			}
			else {
				this.sends.release(this.outputBuffer);
			}
		}
		this.outputBuffer = NONE;
		if (this.outputFailed) {
			this.outputFailed = false;
			beginClose(connection);
		}
		else {
			closeIfDrained(connection);
		}
	}

	private void closeIfDrained(int connection) {
		if (this.closeWhenDrained[connection] && !isSending(connection) && !this.deferred[connection]) {
			beginClose(connection);
		}
	}

	private boolean isSending(int connection) {
		return this.sendHead[connection] != NONE;
	}

	private void enqueue(int connection, int buffer, int length) {
		this.sends.connection[buffer] = connection;
		this.sends.generation[buffer] = this.generation[connection];
		this.sends.length[buffer] = length;
		this.sends.offset[buffer] = 0;
		this.sends.next[buffer] = NONE;
		this.queued[connection]++;
		this.answeredInThisPass.add(connection);
		if (isSending(connection)) {
			this.sends.next[this.sendTail[connection]] = buffer;
		}
		else {
			this.sendHead[connection] = buffer;
			this.readyToSend.add(buffer);
		}
		this.sendTail[connection] = buffer;
	}

	private void sendWhatIsReady() {
		for (var index = 0; index < this.readyToSend.size(); index++) {
			var buffer = this.readyToSend.get(index);
			var connection = this.sends.connection[buffer];
			if (this.sends.generation[buffer] != this.generation[connection]) {
				this.sends.release(buffer);
				continue;
			}
			var offset = this.sends.offset[buffer];
			this.rings[connection / this.slots].send(connection % this.slots, this.sends.addressOf(buffer) + offset,
					this.sends.length[buffer] - offset, SEND | buffer);
		}
		this.readyToSend.clear();
	}

	private void sent(int buffer, int result) {
		var connection = this.sends.connection[buffer];
		if (this.sends.generation[buffer] != this.generation[connection]) {
			this.sends.release(buffer);
			return;
		}
		if (result <= 0) {
			beginClose(connection);
			this.sends.release(buffer);
			return;
		}
		this.sends.offset[buffer] += result;
		if (this.sends.offset[buffer] < this.sends.length[buffer]) {
			this.readyToSend.add(buffer);
			return;
		}
		var next = this.sends.next[buffer];
		this.sends.release(buffer);
		this.queued[connection]--;
		this.sendHead[connection] = next;
		if (next != NONE) {
			this.readyToSend.add(next);
			return;
		}
		this.sendTail[connection] = NONE;
		closeIfDrained(connection);
	}

	private void dropEveryAnswerOfThisPass() {
		for (var index = 0; index < this.answeredInThisPass.size(); index++) {
			var connection = this.answeredInThisPass.get(index);
			if (this.open[connection]) {
				beginClose(connection);
			}
		}
	}

	private void beginClose(int connection) {
		if (isSending(connection)) {
			this.sends.releaseChain(this.sends.next[this.sendHead[connection]]);
		}
		var tag = (long) (connection % this.slots);
		this.rings[connection / this.slots].shutdownThenClose((int) tag, SHUTDOWN | tag, CLOSE | tag);
		releaseStash(connection);
		this.sendHead[connection] = NONE;
		this.sendTail[connection] = NONE;
		this.queued[connection] = 0;
		this.generation[connection]++;
		this.ignoringInput[connection] = false;
		this.closeWhenDrained[connection] = false;
		this.deferred[connection] = false;
		this.open[connection] = false;
	}

	private void closed(int ring) {
		this.openInRing[ring]--;
		if (this.openInRing[ring] + 2 * this.spareSlots < this.slots) {
			this.ringIsFull[ring] = false;
		}
	}

	private void startReceiving(int connection) {
		var slot = connection % this.slots;
		this.rings[connection / this.slots].receive(slot,
				RECEIVE | (long) (this.generation[connection] & 0xFFFF) << 32 | slot);
	}

	private void restartReceives() {
		for (var index = 0; index < this.receivesToRestart.size(); index++) {
			var connection = this.receivesToRestart.get(index);
			if (this.open[connection]) {
				startReceiving(connection);
			}
		}
		this.receivesToRestart.clear();
	}

	private void keepAccepting() {
		if (this.ringIsFull[this.acceptingRing] && !moveToARingWithRoom()) {
			return;
		}
		var ring = this.acceptingRing;
		for (var listener = 0; listener < this.listeners.length; listener++) {
			var slot = ring * this.listeners.length + listener;
			while (this.acceptsInFlight[slot] < this.acceptsPerListener) {
				this.rings[ring].accept(this.listeners[listener], ACCEPT | listener);
				this.acceptsInFlight[slot]++;
			}
		}
	}

	private boolean moveToARingWithRoom() {
		for (var index = 0; index < this.ringCount; index++) {
			if (!this.ringIsFull[index]) {
				this.acceptingRing = index;
				return true;
			}
		}
		if (this.ringCount == MAX_RINGS || System.nanoTime() < this.nextRingAttempt) {
			return false;
		}
		try {
			addRing();
		}
		catch (IllegalStateException refused) {
			this.nextRingAttempt = System.nanoTime() + RING_RETRY_NANOSECONDS;
			this.settings.onError().accept(refused);
			return false;
		}
		this.acceptingRing = this.ringCount - 1;
		return true;
	}

	private void addRing() {
		this.rings[this.ringCount] = new Ring(this.slots);
		this.ringCount++;
		var from = this.open.length;
		var total = this.ringCount * this.slots;
		this.open = Arrays.copyOf(this.open, total);
		this.generation = Arrays.copyOf(this.generation, total);
		this.stashAddress = Arrays.copyOf(this.stashAddress, total);
		this.stashLength = Arrays.copyOf(this.stashLength, total);
		this.sendHead = Arrays.copyOf(this.sendHead, total);
		this.sendTail = Arrays.copyOf(this.sendTail, total);
		this.queued = Arrays.copyOf(this.queued, total);
		this.ignoringInput = Arrays.copyOf(this.ignoringInput, total);
		this.closeWhenDrained = Arrays.copyOf(this.closeWhenDrained, total);
		this.deferred = Arrays.copyOf(this.deferred, total);
		Arrays.fill(this.sendHead, from, total, NONE);
		Arrays.fill(this.sendTail, from, total, NONE);
	}

	private void refreshDate() {
		var second = System.currentTimeMillis() / 1000;
		if (second != this.dateSecond) {
			this.dateSecond = second;
			var line = Native.ascii(HTTP_DATE.format(Instant.ofEpochSecond(second)));
			MemorySegment.copy(line, 0, MEMORY, JAVA_BYTE, this.dateLine, DATE_LINE_BYTES);
		}
	}

}
