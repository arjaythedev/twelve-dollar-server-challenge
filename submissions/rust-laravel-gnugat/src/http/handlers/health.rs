use std::sync::LazyLock;
use std::time::Instant;

use laravel::db;
use laravel::http::StatusCode;
use laravel::prelude::*;
use serde_json::json;

static STARTED: LazyLock<Instant> = LazyLock::new(Instant::now);

pub fn started() {
    LazyLock::force(&STARTED);
}

pub async fn show() -> (StatusCode, Json<serde_json::Value>) {
    match db::query!("SELECT 1").statement().await {
        Ok(_) => (
            StatusCode::OK,
            Json(json!({
                "status": "ok",
                "db": "ok",
                "uptime_s": STARTED.elapsed().as_secs(),
            })),
        ),
        Err(error) => (
            StatusCode::SERVICE_UNAVAILABLE,
            Json(json!({
                "status": "degraded",
                "db": "unreachable",
                "error": error.to_string(),
            })),
        ),
    }
}
