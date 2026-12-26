package millrace;

import java.util.Objects;

public final class Head {

	private final long address;

	private final int length;

	private Head(byte[] bytes) {
		this.address = Native.offHeap(bytes).address();
		this.length = bytes.length;
	}

	public static Head of(int status, String contentType) {
		Objects.requireNonNull(contentType, "The content type can not be null");
		return new Head(Native.ascii(StatusLines.of(status) + "content-type: " + contentType + "\r\ncontent-length: "));
	}

	long address() {
		return this.address;
	}

	int length() {
		return this.length;
	}

}
