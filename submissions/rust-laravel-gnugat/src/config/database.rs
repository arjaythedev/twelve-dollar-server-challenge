use laravel::config::database::{ConnectionConfig, Database};
use laravel::config::{self, Env};

#[config::section]
fn database(env: &Env) -> Database {
    let mut database = Database::from_env(env);

    // SQLITE_PATH (SPEC.md): the seeded database, already in WAL mode. Several connections write concurrently, so
    // they wait for the write lock instead of failing with "database is locked".
    let path: String = env.require("SQLITE_PATH");
    database.default = "sqlite".to_owned();
    database
        .add_connection(
            "sqlite",
            ConnectionConfig::new(format!(
                "sqlite://{path}?journal_mode=wal&synchronous=normal&busy_timeout=5000"
            )),
        )
        .apply_env(env);

    database
}
