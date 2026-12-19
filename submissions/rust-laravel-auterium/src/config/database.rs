use laravel::config::database::{ConnectionConfig, Database};
use laravel::config::{self, Env};

#[config::section]
fn database(env: &Env) -> Database {
    let mut database = Database::from_env(env);

    // SQLITE_PATH (SPEC.md): the seeded database, already in WAL mode. Several connections write concurrently, so
    // they wait for the write lock instead of failing with "database is locked".
    let path: String = env.require("SQLITE_PATH");
    database.default = "sqlite".to_owned();
    // Map the file once. Each connection keeps a 512 KB private cache instead of SQLite's 2 MB default.
    let connection = ConnectionConfig::new(format!(
        "sqlite://{path}?journal_mode=wal&synchronous=normal&busy_timeout=5000"
    ))
    .initialize("PRAGMA mmap_size = 268435456")
    .initialize("PRAGMA cache_size = -512");
    database.add_connection("sqlite", connection).apply_env(env);

    database
}
