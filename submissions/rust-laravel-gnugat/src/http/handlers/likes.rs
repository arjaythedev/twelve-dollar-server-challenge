use laravel::db;
use laravel::http::StatusCode;
use laravel::prelude::*;
use serde_json::json;

use super::post_id;
use crate::errors::ApiError;
use crate::http::guards::TokenUser;
use crate::models::Post;

pub async fn store(
    Authenticated(user): Authenticated<TokenUser>,
    Params(id): Params<String>,
) -> laravel::Result<(StatusCode, Json<serde_json::Value>)> {
    let id = post_id(&id)?;
    let post = Post::find(id).await?.ok_or(ApiError::PostNotFound)?;

    // One like per (user, post): a repeat hits the primary key and is ignored
    let inserted = db::table("likes")
        .insert_or_ignore([db::values! { user_id: user.id, post_id: post.id }])
        .await?;
    let liked = inserted == 1;

    Ok((
        if liked { StatusCode::CREATED } else { StatusCode::OK },
        Json(json!({
            "liked": true,
            "already_liked": !liked,
            "post_id": post.id,
        })),
    ))
}
