package millrace;

import java.util.Map;

final class StatusLines {

	private static final Map<Integer, String> REASONS = Map.ofEntries(Map.entry(200, "OK"), Map.entry(201, "Created"),
			Map.entry(202, "Accepted"), Map.entry(204, "No Content"), Map.entry(301, "Moved Permanently"),
			Map.entry(302, "Found"), Map.entry(304, "Not Modified"), Map.entry(400, "Bad Request"),
			Map.entry(401, "Unauthorized"), Map.entry(403, "Forbidden"), Map.entry(404, "Not Found"),
			Map.entry(405, "Method Not Allowed"), Map.entry(409, "Conflict"), Map.entry(413, "Content Too Large"),
			Map.entry(429, "Too Many Requests"), Map.entry(431, "Request Header Fields Too Large"),
			Map.entry(500, "Internal Server Error"), Map.entry(501, "Not Implemented"),
			Map.entry(503, "Service Unavailable"));

	private static final byte[][] LINES = new byte[600][];

	static {
		for (var status = 100; status < LINES.length; status++) {
			LINES[status] = Native.ascii(of(status));
		}
	}

	private StatusLines() {
	}

	static String of(int status) {
		requireValid(status);
		return "HTTP/1.1 " + status + " " + REASONS.getOrDefault(status, "Status") + "\r\n";
	}

	static byte[] bytesOf(int status) {
		requireValid(status);
		return LINES[status];
	}

	private static void requireValid(int status) {
		if (status < 100 || status > 599) {
			throw new IllegalArgumentException("The status must be between 100 and 599, not " + status);
		}
	}

}
