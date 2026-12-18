use std::sync::LazyLock;
use std::time::Instant;

use laravel::db;
use laravel::http::StatusCode;
use laravel::prelude::*;
use serde::Serialize;

static STARTED: LazyLock<Instant> = LazyLock::new(Instant::now);

pub fn started() {
    LazyLock::force(&STARTED);
}

pub async fn show() -> (StatusCode, Json<HealthResponse<InnerResponse>>) {
    match db::query!("SELECT 1").statement().await {
        Ok(_) => {
            let response = HealthResponse {
                status: Status::Ok,
                db: Status::Ok,
                inner: InnerResponse::UptimeS(STARTED.elapsed().as_secs()),
            };

            (StatusCode::OK, Json(response))
        },
        Err(error) => {
            let response = HealthResponse {
                status: Status::Degraded,
                db: Status::Unreachable,
                inner: InnerResponse::Error(error.to_string()),
            };

            (StatusCode::SERVICE_UNAVAILABLE, Json(response))
        },
    }
}

#[derive(Serialize)]
pub struct HealthResponse<T> {
    status: Status,
    db: Status,
    #[serde(flatten)]
    inner: T,
}


#[derive(Serialize)]
#[serde(rename_all = "snake_case")]
pub enum Status {
    Ok,
    Degraded,
    Unreachable,
}

#[derive(Serialize)]
#[serde(rename_all = "snake_case")]
pub enum InnerResponse {
    UptimeS(u64),
    Error(String),
}
