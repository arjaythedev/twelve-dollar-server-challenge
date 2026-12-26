package millrace;

import java.nio.charset.StandardCharsets;
import java.util.Objects;

public final class Prepared {

	private final long head;

	private final int headLength;

	private final long body;

	private final int bodyLength;

	private Prepared(byte[] head, byte[] body) {
		this.head = Native.offHeap(head).address();
		this.headLength = head.length;
		this.body = Native.offHeap(body).address();
		this.bodyLength = body.length;
	}

	public static Prepared of(int status, String contentType, byte[] body) {
		Objects.requireNonNull(contentType, "The content type can not be null");
		Objects.requireNonNull(body, "The body can not be null");
		var head = StatusLines.of(status) + "content-type: " + contentType + "\r\ncontent-length: " + body.length + "\r\n";
		return new Prepared(Native.ascii(head), body.clone());
	}

	public static Prepared of(int status, String contentType, String body) {
		Objects.requireNonNull(body, "The body can not be null");
		return of(status, contentType, body.getBytes(StandardCharsets.UTF_8));
	}

	static Prepared withoutBody(int status) {
		return new Prepared(Native.ascii(StatusLines.of(status) + "content-length: 0\r\n"), new byte[0]);
	}

	static Prepared closing(int status) {
		return new Prepared(Native.ascii(StatusLines.of(status) + "connection: close\r\ncontent-length: 0\r\n"),
				new byte[0]);
	}

	long head() {
		return this.head;
	}

	int headLength() {
		return this.headLength;
	}

	long body() {
		return this.body;
	}

	int bodyLength() {
		return this.bodyLength;
	}

}
