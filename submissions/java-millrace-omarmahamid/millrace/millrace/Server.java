package millrace;

import java.net.InetAddress;
import java.net.UnknownHostException;
import java.time.Duration;
import java.util.ArrayList;
import java.util.List;
import java.util.Objects;
import java.util.concurrent.CountDownLatch;
import java.util.function.Consumer;

public final class Server implements AutoCloseable {

	private final List<Shard> shards;

	private final List<Thread> threads;

	private final List<Integer> listeners;

	private final int port;

	private Server(List<Shard> shards, List<Thread> threads, List<Integer> listeners, int port) {
		this.shards = shards;
		this.threads = threads;
		this.listeners = listeners;
		this.port = port;
	}

	public static Builder builder() {
		return new Builder();
	}

	public int port() {
		return this.port;
	}

	public void join() throws InterruptedException {
		for (var thread : this.threads) {
			thread.join();
		}
	}

	public void stop() {
		this.shards.forEach(Shard::stop);
		try {
			join();
		}
		catch (InterruptedException interrupted) {
			Thread.currentThread().interrupt();
			return;
		}
		this.listeners.forEach(Native::close);
		this.listeners.clear();
	}

	@Override
	public void close() {
		stop();
	}

	public static final class Builder {

		private final List<Route> routes = new ArrayList<>();

		private byte[] address = { 0, 0, 0, 0 };

		private int port = 8080;

		private int shards = Runtime.getRuntime().availableProcessors();

		private int listenersPerShard = 1;

		private int maxRequestBytes = 65536;

		private int passCompletions = 1;

		private Duration passTime = Duration.ofMillis(100);

		private PassListener listener = PassListener.NONE;

		private Handler notFound = (request, response) -> response.status(404).send();

		private Consumer<Throwable> onError = Throwable::printStackTrace;

		private Builder() {
		}

		public Builder host(String host) {
			Objects.requireNonNull(host, "The host can not be null");
			try {
				var resolved = InetAddress.getByName(host).getAddress();
				if (resolved.length != 4) {
					throw new IllegalArgumentException("The host must be an IPv4 address, not " + host);
				}
				this.address = resolved;
				return this;
			}
			catch (UnknownHostException unknown) {
				throw new IllegalArgumentException("The host must be an IPv4 address, not " + host, unknown);
			}
		}

		public Builder port(int port) {
			if (port < 0 || port > 65535) {
				throw new IllegalArgumentException("The port must be between 0 and 65535, not " + port);
			}
			this.port = port;
			return this;
		}

		public Builder shards(int shards) {
			if (shards < 1) {
				throw new IllegalArgumentException("There must be at least one shard, not " + shards);
			}
			this.shards = shards;
			return this;
		}

		public Builder listenersPerShard(int listenersPerShard) {
			if (listenersPerShard < 1) {
				throw new IllegalArgumentException("A shard needs at least one listener, not " + listenersPerShard);
			}
			this.listenersPerShard = listenersPerShard;
			return this;
		}

		public Builder maxRequestBytes(int maxRequestBytes) {
			if (maxRequestBytes < 1024) {
				throw new IllegalArgumentException("The largest request must be at least 1024 bytes, not " + maxRequestBytes);
			}
			this.maxRequestBytes = maxRequestBytes;
			return this;
		}

		public Builder passesOf(int completions, Duration atMost) {
			Objects.requireNonNull(atMost, "The longest wait can not be null");
			if (completions < 1 || !atMost.isPositive()) {
				throw new IllegalArgumentException("A pass waits for at least one completion and a positive time");
			}
			this.passCompletions = completions;
			this.passTime = atMost;
			return this;
		}

		public Builder beforeEachSend(PassListener listener) {
			this.listener = Objects.requireNonNull(listener, "The pass listener can not be null");
			return this;
		}

		public Builder notFound(Handler notFound) {
			this.notFound = Objects.requireNonNull(notFound, "The handler can not be null");
			return this;
		}

		public Builder onError(Consumer<Throwable> onError) {
			this.onError = Objects.requireNonNull(onError, "The error consumer can not be null");
			return this;
		}

		public Builder get(String path, Handler handler) {
			return route("GET", path, handler);
		}

		public Builder post(String path, Handler handler) {
			return route("POST", path, handler);
		}

		public Builder route(String method, String path, Handler handler) {
			Objects.requireNonNull(method, "The method can not be null");
			Objects.requireNonNull(path, "The path can not be null");
			Objects.requireNonNull(handler, "The handler can not be null");
			if (method.isEmpty() || !path.startsWith("/") || path.contains("?")) {
				throw new IllegalArgumentException("A route needs a method and a path that starts with / and has no query");
			}
			this.routes.add(Route.of(method, path, handler));
			return this;
		}

		public Server start() {
			Native.requireLinux();
			var settings = new Settings(this.routes.toArray(Route[]::new), this.notFound, this.listener,
					this.passCompletions, this.passTime.toNanos(), this.maxRequestBytes, this.onError);
			var slots = Native.raisedDescriptorLimit();
			var ready = new CountDownLatch(this.shards);
			var started = new ArrayList<Shard>();
			var threads = new ArrayList<Thread>();
			var listeners = new ArrayList<Integer>();
			var boundPort = this.port;
			for (var index = 0; index < this.shards; index++) {
				var own = new int[this.listenersPerShard];
				for (var listener = 0; listener < own.length; listener++) {
					own[listener] = Native.listenerOn(this.address, boundPort);
					boundPort = Native.portOf(own[listener]);
					listeners.add(own[listener]);
				}
				started.add(new Shard(own, slots, settings, ready));
				threads.add(new Thread(started.getLast(), "millrace-shard-" + index));
				threads.getLast().start();
			}
			var server = new Server(started, threads, listeners, boundPort);
			try {
				ready.await();
			}
			catch (InterruptedException interrupted) {
				Thread.currentThread().interrupt();
				server.stop();
				throw new IllegalStateException("Interrupted while the shards were starting");
			}
			for (var shard : started) {
				if (shard.failure() != null) {
					server.stop();
					throw new IllegalStateException("A shard could not start", shard.failure());
				}
			}
			return server;
		}

	}

}
