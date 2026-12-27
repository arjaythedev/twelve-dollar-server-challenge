use laravel::db;
use serde::Serialize;

/// A post as the API shows it, in SPEC.md's key order. Column names match the read query.
#[derive(db::FromRow, Serialize)]
pub struct PostResource {
    pub id: i64,
    pub body: String,
    pub created_at: String,
    pub author: String,
    pub like_count: i64,
}
