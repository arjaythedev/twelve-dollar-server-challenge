import java.lang.foreign.Arena;
import java.nio.charset.StandardCharsets;
import java.time.Duration;
import java.util.Objects;

import millrace.Pass;
import millrace.Server;

public final class Main {

	private Main() {
	}

	public static void main(String[] arguments) throws InterruptedException {
		openDatabase(setting("SQLITE_PATH", "feed.db"));
		Jwt.key(setting("JWT_SECRET", "").getBytes(StandardCharsets.UTF_8));
		var server = Server.builder()
			.host(setting("HOST", "127.0.0.1"))
			.port(Integer.parseInt(setting("PORT", "3000")))
			.shards(1)
			.listenersPerShard(8)
			.passesOf(1024, Duration.ofMillis(4))
			.get("/feed", Api::feed)
			.get("/posts/{id}", Api::getPost)
			.post("/posts/{id}/like", Api::likePost)
			.post("/posts", Api::createPost)
			.get("/health", Api::health)
			.notFound((request, response) -> response.send(Api.R_NOT_FOUND))
			.beforeEachSend(Main::commit)
			.start();
		System.err.println("Millrace is listening on port " + server.port());
		server.join();
		System.exit(1);
	}

	private static boolean commit(Pass pass) {
		if (Writes.areDue() && !Checkpoints.holdWrites()) {
			Writes.runAll(pass);
		}
		var committed = N.commit() != 0;
		Checkpoints.advance();
		return committed;
	}

	private static void openDatabase(String path) {
		var bytes = path.getBytes(StandardCharsets.UTF_8);
		var address = Arena.global().allocateFrom(path).address();
		if (N.open(address, bytes.length) != 0) {
			throw new IllegalStateException("The database at " + path + " could not be opened");
		}
	}

	private static String setting(String name, String fallback) {
		return Objects.requireNonNullElse(System.getenv(name), fallback);
	}

}
