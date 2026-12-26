package millrace;

import static java.lang.foreign.ValueLayout.JAVA_BYTE;
import static java.lang.foreign.ValueLayout.JAVA_SHORT_UNALIGNED;
import static millrace.Native.MEMORY;

import java.lang.foreign.MemorySegment;
import java.nio.charset.StandardCharsets;
import java.util.Objects;

public final class Response {

	private static final int MAX_HEADER_BYTES = 8192;

	private static final byte[] CONTENT_LENGTH = Native.ascii("content-length: ");

	private static final byte[] CONTENT_TYPE = Native.ascii("content-type");

	private static final byte[] NO_BODY = new byte[0];

	private static final short CRLF = (short) ('\r' | ('\n' << 8));

	private final Shard shard;

	private final byte[] headers = new byte[MAX_HEADER_BYTES];

	private int headersLength;

	private int status;

	private boolean sent;

	Response(Shard shard) {
		this.shard = shard;
	}

	public Response status(int status) {
		StatusLines.bytesOf(status);
		this.status = status;
		return this;
	}

	public Response contentType(String value) {
		return header(CONTENT_TYPE, value);
	}

	public Response header(String name, String value) {
		Objects.requireNonNull(name, "The header name can not be null");
		if (name.isEmpty() || name.equalsIgnoreCase("content-length") || name.equalsIgnoreCase("date")) {
			throw new IllegalArgumentException("Millrace writes content-length and date itself, and a name can not be empty");
		}
		requireRoomFor(name.length() + 4);
		for (var index = 0; index < name.length(); index++) {
			this.headers[this.headersLength++] = visible(name.charAt(index), "name");
		}
		return valueOf(value);
	}

	public void send(Prepared prepared) {
		Objects.requireNonNull(prepared, "The prepared response can not be null");
		requireNotSent();
		var out = this.shard.reserve(prepared.headLength() + Shard.DATE_LINE_BYTES + 2);
		MemorySegment.copy(MEMORY, prepared.head(), MEMORY, out, prepared.headLength());
		out += prepared.headLength();
		MemorySegment.copy(MEMORY, this.shard.dateLine(), MEMORY, out, Shard.DATE_LINE_BYTES);
		out += Shard.DATE_LINE_BYTES;
		MEMORY.set(JAVA_SHORT_UNALIGNED, out, CRLF);
		this.shard.wrote(out + 2);
		this.shard.copy(prepared.body(), prepared.bodyLength());
		this.sent = true;
	}

	public void send(Head head, long body, int bodyLength) {
		Objects.requireNonNull(head, "The head can not be null");
		requireNotSent();
		var out = this.shard.reserve(head.length() + Shard.DATE_LINE_BYTES + 16);
		MemorySegment.copy(MEMORY, head.address(), MEMORY, out, head.length());
		out = putNumber(out + head.length(), bodyLength);
		MEMORY.set(JAVA_SHORT_UNALIGNED, out, CRLF);
		out += 2;
		MemorySegment.copy(MEMORY, this.shard.dateLine(), MEMORY, out, Shard.DATE_LINE_BYTES);
		out += Shard.DATE_LINE_BYTES;
		MEMORY.set(JAVA_SHORT_UNALIGNED, out, CRLF);
		this.shard.wrote(out + 2);
		this.shard.copy(body, bodyLength);
		this.sent = true;
	}

	public long defer() {
		requireNotSent();
		return this.shard.deferCurrent();
	}

	public void send(byte[] body) {
		Objects.requireNonNull(body, "The body can not be null");
		requireNotSent();
		var statusLine = StatusLines.bytesOf(this.status);
		var out = this.shard.reserve(
				statusLine.length + Shard.DATE_LINE_BYTES + CONTENT_LENGTH.length + 12 + this.headersLength + 2);
		out = put(out, statusLine, statusLine.length);
		MemorySegment.copy(MEMORY, this.shard.dateLine(), MEMORY, out, Shard.DATE_LINE_BYTES);
		out += Shard.DATE_LINE_BYTES;
		out = put(out, CONTENT_LENGTH, CONTENT_LENGTH.length);
		out = putNumber(out, body.length);
		MEMORY.set(JAVA_SHORT_UNALIGNED, out, CRLF);
		out = put(out + 2, this.headers, this.headersLength);
		MEMORY.set(JAVA_SHORT_UNALIGNED, out, CRLF);
		this.shard.wrote(out + 2);
		this.shard.copy(body, body.length);
		this.sent = true;
	}

	public void send(String body) {
		Objects.requireNonNull(body, "The body can not be null");
		send(body.getBytes(StandardCharsets.UTF_8));
	}

	public void send() {
		send(NO_BODY);
	}

	void reset() {
		this.status = 200;
		this.headersLength = 0;
		this.sent = false;
	}

	boolean sent() {
		return this.sent;
	}

	private Response header(byte[] name, String value) {
		requireRoomFor(name.length + 4);
		System.arraycopy(name, 0, this.headers, this.headersLength, name.length);
		this.headersLength += name.length;
		return valueOf(value);
	}

	private Response valueOf(String value) {
		Objects.requireNonNull(value, "The header value can not be null");
		requireRoomFor(value.length() + 4);
		this.headers[this.headersLength++] = ':';
		this.headers[this.headersLength++] = ' ';
		for (var index = 0; index < value.length(); index++) {
			this.headers[this.headersLength++] = visible(value.charAt(index), "value");
		}
		this.headers[this.headersLength++] = '\r';
		this.headers[this.headersLength++] = '\n';
		return this;
	}

	private void requireRoomFor(int bytes) {
		if (this.headersLength + bytes > MAX_HEADER_BYTES) {
			throw new IllegalStateException("The response headers are larger than " + MAX_HEADER_BYTES + " bytes");
		}
	}

	private void requireNotSent() {
		if (this.sent) {
			throw new IllegalStateException("This request already has a response");
		}
	}

	private static byte visible(char character, String part) {
		if (character < ' ' && character != '\t' || character > 255 || character == 127) {
			throw new IllegalArgumentException("A header " + part + " can not hold the character " + (int) character);
		}
		return (byte) character;
	}

	private static long put(long out, byte[] bytes, int length) {
		MemorySegment.copy(bytes, 0, MEMORY, JAVA_BYTE, out, length);
		return out + length;
	}

	private static long putNumber(long out, int value) {
		var digits = 1;
		for (var rest = value; rest >= 10; rest /= 10) {
			digits++;
		}
		var rest = value;
		for (var index = digits - 1; index >= 0; index--) {
			MEMORY.set(JAVA_BYTE, out + index, (byte) ('0' + rest % 10));
			rest /= 10;
		}
		return out + digits;
	}

}
