package millrace;

record Route(byte[] method, byte[] prefix, byte[] suffix, boolean hasParameter, Handler handler) {

	static Route of(String method, String path, Handler handler) {
		var open = path.indexOf('{');
		if (open < 0) {
			return new Route(Native.ascii(method), Native.ascii(path), new byte[0], false, handler);
		}
		var close = path.indexOf('}', open);
		if (close < 0 || path.indexOf('{', close) >= 0) {
			throw new IllegalArgumentException("A path can have one {parameter}, not " + path);
		}
		return new Route(Native.ascii(method), Native.ascii(path.substring(0, open)),
				Native.ascii(path.substring(close + 1)), true, handler);
	}

}
