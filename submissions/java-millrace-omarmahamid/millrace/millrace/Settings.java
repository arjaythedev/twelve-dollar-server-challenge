package millrace;

import java.util.function.Consumer;

record Settings(Route[] routes, Handler notFound, PassListener listener, int passCompletions, long passNanoseconds,
		int maxRequestBytes, Consumer<Throwable> onError) {
}
