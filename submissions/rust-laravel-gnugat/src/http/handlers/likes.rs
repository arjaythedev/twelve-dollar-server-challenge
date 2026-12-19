use laravel::db::{self, DatabaseError};
use laravel::http::StatusCode;
use laravel::model::Model;
use laravel::prelude::*;
use serde::Serialize;

use super::post_id;
use crate::errors::ApiError;
use crate::http::guards::TokenUser;
use crate::models::Like;

pub async fn store(
    Authenticated(user): Authenticated<TokenUser>,
    Params(id): Params<String>,
) -> laravel::Result<(StatusCode, Json<StoreResponse>)> {
    let post_id = post_id(&id)?;
    // One statement. A missing post fails the foreign key, which is the same 404 as a lookup.
    // SQLite cannot run this insert inside a WITH clause, so the conflict and the missing row
    // share this statement instead of a second round trip.
    let inserted = db::table(Like::META.table)
        .insert_or_ignore([db::values! { user_id: user.id, post_id: post_id }])
        .await
        .map_err(|err| {
            if missing_post(&err) {
                ApiError::PostNotFound.into()
            } else {
                err
            }
        })?;
    let liked = inserted == 1;

    let body = StoreResponse {
        liked: true,
        already_liked: !liked,
        post_id,
    };

    let status = if liked { StatusCode::CREATED } else { StatusCode::OK };

    Ok((status, Json(body)))
}

fn missing_post(error: &laravel::Error) -> bool {
    error
        .downcast_ref::<DatabaseError>()
        .is_some_and(DatabaseError::is_foreign_key_violation)
}

#[derive(Serialize)]
pub struct StoreResponse {
    pub liked: bool,
    pub already_liked: bool,
    pub post_id: i64,
}
