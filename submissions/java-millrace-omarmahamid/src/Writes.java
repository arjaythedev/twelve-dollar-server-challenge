import java.util.Arrays;

import millrace.Pass;
import millrace.Responder;
import millrace.Response;

final class Writes {

	private static final long GROUPING_NANOSECONDS = 5_000_000;

	private static final Responder ANSWER_THE_CURRENT_WRITE = Writes::runCurrent;

	private static final Buf BYTES = new Buf(1 << 20);

	private static long[] ticket = new long[4096];

	private static long[] userId = new long[4096];

	private static long[] likedPost = new long[4096];

	private static long[] textStart = new long[4096];

	private static int[] authorLength = new int[4096];

	private static int[] textLength = new int[4096];

	private static int count;

	private static int current;

	private static long dueAt;

	private Writes() {
	}

	static void queueLike(long reply, long user, long post) {
		likedPost[add(reply, user)] = post;
	}

	static void queuePost(long reply, long user, long text, int length) {
		var index = add(reply, user);
		likedPost[index] = 0;
		textStart[index] = BYTES.len;
		textLength[index] = length;
		authorLength[index] = (int) Jwt.who.len;
		BYTES.put(text, length);
		BYTES.put(Jwt.who.base, Jwt.who.len);
	}

	static boolean areDue() {
		return count > 0 && System.nanoTime() - dueAt >= 0;
	}

	static void runAll(Pass pass) {
		for (current = 0; current < count; current++) {
			pass.answer(ticket[current], ANSWER_THE_CURRENT_WRITE);
		}
		count = 0;
		BYTES.clear();
	}

	private static void runCurrent(Response to) {
		if (likedPost[current] != 0) {
			Api.doLike(to, userId[current], likedPost[current]);
			return;
		}
		var text = BYTES.base + textStart[current];
		Api.doPost(to, userId[current], text + textLength[current], authorLength[current], text, textLength[current]);
	}

	private static int add(long reply, long user) {
		if (count == 0) {
			dueAt = System.nanoTime() + GROUPING_NANOSECONDS;
		}
		if (count == ticket.length) {
			ticket = Arrays.copyOf(ticket, count * 2);
			userId = Arrays.copyOf(userId, count * 2);
			likedPost = Arrays.copyOf(likedPost, count * 2);
			textStart = Arrays.copyOf(textStart, count * 2);
			authorLength = Arrays.copyOf(authorLength, count * 2);
			textLength = Arrays.copyOf(textLength, count * 2);
		}
		ticket[count] = reply;
		userId[count] = user;
		return count++;
	}

}
