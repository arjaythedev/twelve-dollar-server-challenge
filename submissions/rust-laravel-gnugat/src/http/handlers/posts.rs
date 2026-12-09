use laravel::http::StatusCode;
use laravel::model::create;
use laravel::prelude::*;
use serde_json::json;

use super::post_id;
use crate::errors::ApiError;
use crate::http::resources::PostResource;
use crate::http::guards::TokenUser;
use crate::models::Post;

#[laravel::input(fills = Post)]
#[validate(authenticated)]
pub struct NewPost {
    #[validate(
        required.message("body is required"),
        max_length(500).message("body must be at most 500 characters"),
        invalid = "body is required",
    )]
    pub body: String,
}

pub async fn index() -> laravel::Result<Json<serde_json::Value>> {
    let posts = Post::query()
        .with(Post::user)
        .with_count(Post::likes)
        .order_by(Post::published_at.desc())
        .order_by(Post::id.desc())
        .limit(20)
        .get()
        .await?;

    let posts: Vec<PostResource> = posts.into_iter().map(PostResource::new).collect();

    Ok(Json(json!({ "posts": posts })))
}

pub async fn show(Params(id): Params<String>) -> laravel::Result<Json<serde_json::Value>> {
    let id = post_id(&id)?;
    let mut post = Post::find(id).await?.ok_or(ApiError::PostNotFound)?;
    post.load(Post::user).await?;
    post.load_count(Post::likes).await?;

    Ok(Json(json!({ "post": PostResource::new(post) })))
}

pub async fn store(
    Authenticated(user): Authenticated<TokenUser>,
    Valid(input): Valid<NewPost>,
) -> laravel::Result<(StatusCode, Json<serde_json::Value>)> {
    let post = create!(Post { user_id: user.id, ..input }).await?;

    // The author is the token's username, as given (it isn't looked up), and a new post has no likes
    let post = PostResource {
        id: post.id,
        body: post.body,
        created_at: post.published_at,
        author: user.username,
        like_count: 0,
    };

    Ok((StatusCode::CREATED, Json(json!({ "post": post }))))
}
