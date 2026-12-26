package millrace;

import static java.lang.foreign.ValueLayout.JAVA_BYTE;
import static java.lang.foreign.ValueLayout.JAVA_LONG_UNALIGNED;
import static millrace.Native.MEMORY;

import java.lang.foreign.MemorySegment;
import java.nio.charset.StandardCharsets;

public final class Request {

	static final int COMPLETE = 0;

	static final int INCOMPLETE = 1;

	static final int MALFORMED = 2;

	static final int UNSUPPORTED = 3;

	private static final int MAX_HEADERS = 64;

	private static final long NEWLINES = 0x0A0A0A0A0A0A0A0AL;

	private static final long COLONS = 0x3A3A3A3A3A3A3A3AL;

	private static final long QUESTION_MARKS = 0x3F3F3F3F3F3F3F3FL;

	private static final long FIRST_VISIBLE = 0x2121212121212121L;

	private static final long ONES = 0x0101010101010101L;

	private static final long HIGH_BITS = 0x8080808080808080L;

	private static final long HTTP_1_1 = wordOf("HTTP/1.1");

	private static final long HTTP_1_0 = wordOf("HTTP/1.0");

	private static final byte[] CONTENT_LENGTH = Native.ascii("content-length");

	private static final byte[] TRANSFER_ENCODING = Native.ascii("transfer-encoding");

	private static final byte[] CONNECTION = Native.ascii("connection");

	private static final byte[] CLOSE = Native.ascii("close");

	private static final byte[] KEEP_ALIVE = Native.ascii("keep-alive");

	private final int[] headerOffsets = new int[4 * MAX_HEADERS];

	private long start;

	private int methodLength;

	private long pathStart;

	private int pathLength;

	private int queryLength;

	private long parameterStart;

	private int parameterLength;

	private int headerCount;

	private long bodyStart;

	private int bodyLength;

	private long end;

	private long bytesNeeded;

	private boolean keepAlive;

	Request() {
	}

	public String method() {
		return text(this.start, this.methodLength);
	}

	public String path() {
		return text(this.pathStart, this.pathLength);
	}

	public String query() {
		return this.queryLength == 0 ? "" : text(this.pathStart + this.pathLength + 1, this.queryLength);
	}

	public String header(String name) {
		for (var index = 0; index < this.headerCount; index++) {
			var nameStart = this.start + this.headerOffsets[index * 4];
			var nameLength = this.headerOffsets[index * 4 + 1] - this.headerOffsets[index * 4];
			if (nameLength == name.length() && sameIgnoringCase(nameStart, name)) {
				var valueStart = this.headerOffsets[index * 4 + 2];
				return text(this.start + valueStart, this.headerOffsets[index * 4 + 3] - valueStart);
			}
		}
		return null;
	}

	public int headerIndex(byte[] lowerCaseName) {
		for (var index = 0; index < this.headerCount; index++) {
			var nameStart = this.headerOffsets[index * 4];
			if (this.headerOffsets[index * 4 + 1] - nameStart == lowerCaseName.length
					&& sameIgnoringCase(this.start + nameStart, lowerCaseName)) {
				return index;
			}
		}
		return -1;
	}

	public long headerAddress(int index) {
		return this.start + this.headerOffsets[index * 4 + 2];
	}

	public int headerLength(int index) {
		return this.headerOffsets[index * 4 + 3] - this.headerOffsets[index * 4 + 2];
	}

	public long parameterAddress() {
		return this.parameterStart;
	}

	public int parameterLength() {
		return this.parameterLength;
	}

	public long bodyAddress() {
		return this.bodyStart;
	}

	public int bodyLength() {
		return this.bodyLength;
	}

	public MemorySegment body() {
		return MEMORY.asSlice(this.bodyStart, this.bodyLength);
	}

	public byte[] bodyBytes() {
		var bytes = new byte[this.bodyLength];
		MemorySegment.copy(MEMORY, JAVA_BYTE, this.bodyStart, bytes, 0, this.bodyLength);
		return bytes;
	}

	public String bodyText() {
		return new String(bodyBytes(), StandardCharsets.UTF_8);
	}

	long end() {
		return this.end;
	}

	long bytesNeeded() {
		return this.bytesNeeded;
	}

	boolean keepAlive() {
		return this.keepAlive;
	}

	boolean isFor(Route route) {
		var prefix = route.prefix();
		if (this.methodLength != route.method().length || !same(this.start, route.method())) {
			return false;
		}
		if (!route.hasParameter()) {
			return this.pathLength == prefix.length && same(this.pathStart, prefix);
		}
		var suffix = route.suffix();
		var length = this.pathLength - prefix.length - suffix.length;
		if (length < 0 || !same(this.pathStart, prefix)
				|| !same(this.pathStart + prefix.length + length, suffix)) {
			return false;
		}
		this.parameterStart = this.pathStart + prefix.length;
		this.parameterLength = length;
		return hasNoSlash(this.parameterStart, length);
	}

	int parse(long from, long limit) {
		this.start = from;
		this.bytesNeeded = 0;
		var lineEnd = newlineAt(from, limit);
		if (lineEnd < 0) {
			return INCOMPLETE;
		}
		if (!readRequestLine(from, lineEnd)) {
			return MALFORMED;
		}
		var position = lineEnd + 1;
		var contentLength = -1L;
		var chunked = false;
		this.headerCount = 0;
		while (true) {
			lineEnd = newlineAt(position, limit);
			if (lineEnd < 0) {
				return INCOMPLETE;
			}
			if (lineEnd == position || MEMORY.get(JAVA_BYTE, lineEnd - 1) != '\r') {
				return MALFORMED;
			}
			if (lineEnd - position == 1) {
				position = lineEnd + 1;
				break;
			}
			if (this.headerCount == MAX_HEADERS || !readHeader(position, lineEnd - 1)) {
				return MALFORMED;
			}
			var slot = (this.headerCount - 1) * 4;
			var nameStart = this.start + this.headerOffsets[slot];
			var nameLength = this.headerOffsets[slot + 1] - this.headerOffsets[slot];
			var valueStart = this.start + this.headerOffsets[slot + 2];
			var valueLength = this.headerOffsets[slot + 3] - this.headerOffsets[slot + 2];
			if (nameLength == CONTENT_LENGTH.length && sameIgnoringCase(nameStart, CONTENT_LENGTH)) {
				var length = numberAt(valueStart, valueLength);
				if (length < 0 || (contentLength >= 0 && contentLength != length)) {
					return MALFORMED;
				}
				contentLength = length;
			}
			else if (nameLength == TRANSFER_ENCODING.length && sameIgnoringCase(nameStart, TRANSFER_ENCODING)) {
				chunked = true;
			}
			else if (nameLength == CONNECTION.length && sameIgnoringCase(nameStart, CONNECTION)) {
				if (valueLength == CLOSE.length && sameIgnoringCase(valueStart, CLOSE)) {
					this.keepAlive = false;
				}
				else if (valueLength == KEEP_ALIVE.length && sameIgnoringCase(valueStart, KEEP_ALIVE)) {
					this.keepAlive = true;
				}
			}
			position = lineEnd + 1;
		}
		if (chunked) {
			return contentLength >= 0 ? MALFORMED : UNSUPPORTED;
		}
		this.bodyStart = position;
		this.bodyLength = (int) Math.max(contentLength, 0);
		this.end = position + this.bodyLength;
		if (contentLength > Integer.MAX_VALUE - 65536) {
			return MALFORMED;
		}
		if (this.end > limit) {
			this.bytesNeeded = this.end - from;
			return INCOMPLETE;
		}
		return COMPLETE;
	}

	private boolean readRequestLine(long from, long lineEnd) {
		if (lineEnd - from < 14 || MEMORY.get(JAVA_BYTE, lineEnd - 1) != '\r') {
			return false;
		}
		var versionStart = lineEnd - 9;
		var version = MEMORY.get(JAVA_LONG_UNALIGNED, versionStart);
		if (MEMORY.get(JAVA_BYTE, versionStart - 1) != ' ' || (version != HTTP_1_1 && version != HTTP_1_0)) {
			return false;
		}
		this.keepAlive = version == HTTP_1_1;
		var targetEnd = versionStart - 1;
		var space = from;
		while (space < targetEnd && MEMORY.get(JAVA_BYTE, space) != ' ') {
			if (MEMORY.get(JAVA_BYTE, space) <= ' ') {
				return false;
			}
			space++;
		}
		if (space == from || space >= targetEnd - 1) {
			return false;
		}
		this.methodLength = (int) (space - from);
		this.pathStart = space + 1;
		var pathEnd = firstBlankOr(QUESTION_MARKS, this.pathStart, targetEnd);
		if (pathEnd < targetEnd && (MEMORY.get(JAVA_BYTE, pathEnd) != '?' || hasBlank(pathEnd, targetEnd))) {
			return false;
		}
		this.pathLength = (int) (pathEnd - this.pathStart);
		this.queryLength = pathEnd == targetEnd ? 0 : (int) (targetEnd - pathEnd - 1);
		return true;
	}

	private boolean readHeader(long from, long lineEnd) {
		var colon = firstBlankOr(COLONS, from, lineEnd);
		if (colon == from || colon == lineEnd || MEMORY.get(JAVA_BYTE, colon) != ':') {
			return false;
		}
		var valueStart = colon + 1;
		while (valueStart < lineEnd && isBlank(MEMORY.get(JAVA_BYTE, valueStart))) {
			valueStart++;
		}
		var valueEnd = lineEnd;
		while (valueEnd > valueStart && isBlank(MEMORY.get(JAVA_BYTE, valueEnd - 1))) {
			valueEnd--;
		}
		var slot = this.headerCount * 4;
		this.headerOffsets[slot] = (int) (from - this.start);
		this.headerOffsets[slot + 1] = (int) (colon - this.start);
		this.headerOffsets[slot + 2] = (int) (valueStart - this.start);
		this.headerOffsets[slot + 3] = (int) (valueEnd - this.start);
		this.headerCount++;
		return true;
	}

	private static boolean hasBlank(long from, long limit) {
		for (var position = from; position < limit; position++) {
			if (isBlankOrControl(MEMORY.get(JAVA_BYTE, position))) {
				return true;
			}
		}
		return false;
	}

	private static long firstBlankOr(long wanted, long from, long limit) {
		var position = from;
		while (position + 8 <= limit) {
			var word = MEMORY.get(JAVA_LONG_UNALIGNED, position);
			var difference = word ^ wanted;
			var found = ((word - FIRST_VISIBLE) & ~word | (difference - ONES) & ~difference) & HIGH_BITS;
			if (found != 0) {
				return position + (Long.numberOfTrailingZeros(found) >>> 3);
			}
			position += 8;
		}
		while (position < limit) {
			var value = MEMORY.get(JAVA_BYTE, position);
			if (isBlankOrControl(value) || value == (byte) wanted) {
				return position;
			}
			position++;
		}
		return limit;
	}

	private static boolean isBlankOrControl(byte value) {
		return value >= 0 && value <= ' ';
	}

	private static boolean isBlank(byte value) {
		return value == ' ' || value == '\t';
	}

	private static long numberAt(long from, int length) {
		if (length == 0 || length > 18) {
			return -1;
		}
		var number = 0L;
		for (var index = 0; index < length; index++) {
			var digit = MEMORY.get(JAVA_BYTE, from + index) - '0';
			if (digit < 0 || digit > 9) {
				return -1;
			}
			number = number * 10 + digit;
		}
		return number;
	}

	private static long newlineAt(long from, long limit) {
		var position = from;
		while (position + 8 <= limit) {
			var word = MEMORY.get(JAVA_LONG_UNALIGNED, position) ^ NEWLINES;
			var found = (word - ONES) & ~word & HIGH_BITS;
			if (found != 0) {
				return position + (Long.numberOfTrailingZeros(found) >>> 3);
			}
			position += 8;
		}
		while (position < limit) {
			if (MEMORY.get(JAVA_BYTE, position) == '\n') {
				return position;
			}
			position++;
		}
		return -1;
	}

	private static boolean same(long address, byte[] expected) {
		for (var index = 0; index < expected.length; index++) {
			if (MEMORY.get(JAVA_BYTE, address + index) != expected[index]) {
				return false;
			}
		}
		return true;
	}

	private static boolean hasNoSlash(long address, int length) {
		for (var index = 0; index < length; index++) {
			if (MEMORY.get(JAVA_BYTE, address + index) == '/') {
				return false;
			}
		}
		return true;
	}

	private static boolean sameIgnoringCase(long address, byte[] lowerCase) {
		for (var index = 0; index < lowerCase.length; index++) {
			if (lower(MEMORY.get(JAVA_BYTE, address + index)) != lowerCase[index]) {
				return false;
			}
		}
		return true;
	}

	private static boolean sameIgnoringCase(long address, String name) {
		for (var index = 0; index < name.length(); index++) {
			if (lower(MEMORY.get(JAVA_BYTE, address + index)) != lower((byte) name.charAt(index))) {
				return false;
			}
		}
		return true;
	}

	private static byte lower(byte value) {
		return value >= 'A' && value <= 'Z' ? (byte) (value + 32) : value;
	}

	private static String text(long address, int length) {
		var bytes = new byte[length];
		MemorySegment.copy(MEMORY, JAVA_BYTE, address, bytes, 0, length);
		return new String(bytes, StandardCharsets.ISO_8859_1);
	}

	private static long wordOf(String eightCharacters) {
		var word = 0L;
		for (var index = 7; index >= 0; index--) {
			word = (word << 8) | eightCharacters.charAt(index);
		}
		return word;
	}

}
