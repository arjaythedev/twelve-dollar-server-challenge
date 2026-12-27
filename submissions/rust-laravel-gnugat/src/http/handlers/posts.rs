use laravel::db;
use laravel::http::StatusCode;
use laravel::model::create;
use laravel::prelude::*;
use serde::{Deserialize, Serialize};

use super::post_id;
use crate::errors::ApiError;
use crate::http::guards::TokenUser;
use crate::http::resources::PostResource;
use crate::models::Post;

/// The create-post body. Always a JSON object, so decoding asks for a map and skips
/// `deserialize_any`. `#[laravel::input]` would derive `Deserialize`, which cannot sit next to
/// this impl.
#[derive(laravel::validation::Validate, laravel::model::Fill)]
#[fills(Post)]
#[validate(authenticated)]
pub struct NewPost {
    #[validate(
        required.message("body is required"),
        max_length(500).message("body must be at most 500 characters"),
        invalid = "body is required",
    )]
    pub body: String,
}

impl<'de> Deserialize<'de> for NewPost {
    fn deserialize<D: serde::Deserializer<'de>>(deserializer: D) -> Result<Self, D::Error> {
        use serde::de::{IgnoredAny, MapAccess, Visitor};

        struct NewPostVisitor;

        impl<'de> Visitor<'de> for NewPostVisitor {
            type Value = NewPost;

            fn expecting(&self, formatter: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
                formatter.write_str("a new post object")
            }

            fn visit_map<A: MapAccess<'de>>(self, mut map: A) -> Result<Self::Value, A::Error> {
                let mut body = None;

                while let Some(key) = map.next_key::<&str>()? {
                    match key {
                        "body" => {
                            if body.is_some() {
                                return Err(serde::de::Error::duplicate_field("body"));
                            }
                            body = Some(map.next_value()?);
                        }
                        _ => {
                            map.next_value::<IgnoredAny>()?;
                        }
                    }
                }

                let body = body.ok_or_else(|| serde::de::Error::missing_field("body"))?;

                Ok(NewPost { body })
            }
        }

        deserializer.deserialize_map(NewPostVisitor)
    }
}

#[derive(Serialize)]
pub struct PostsResponse {
    posts: Vec<PostResource>,
}

#[derive(Serialize)]
pub struct PostResponse {
    post: PostResource,
}

pub async fn index() -> laravel::Result<Json<PostsResponse>> {
    // The post, its author, and its like count, in one statement.
    let posts = db::query!(
        "SELECT p.id, p.body, p.created_at, u.username AS author,
                (SELECT count(*) FROM likes AS l WHERE l.post_id = p.id) AS like_count
           FROM posts AS p
           JOIN users AS u ON u.id = p.user_id
          ORDER BY p.created_at DESC, p.id DESC
          LIMIT 20"
    )
    .select_as()
    .await?;

    Ok(Json(PostsResponse { posts }))
}

pub async fn show(Params(id): Params<String>) -> laravel::Result<Json<PostResponse>> {
    let id = post_id(&id)?;
    let post = db::query!(
        "SELECT p.id, p.body, p.created_at, u.username AS author,
                (SELECT count(*) FROM likes AS l WHERE l.post_id = p.id) AS like_count
           FROM posts AS p
           JOIN users AS u ON u.id = p.user_id
          WHERE p.id = {id}"
    )
    .select_one_as()
    .await?
    .ok_or(ApiError::PostNotFound)?;

    Ok(Json(PostResponse { post }))
}

pub async fn store(
    Authenticated(user): Authenticated<TokenUser>,
    Valid(input): Valid<NewPost>,
) -> laravel::Result<(StatusCode, Json<PostResponse>)> {
    let post = create!(Post {
        user_id: user.id,
        ..input
    })
    .await?;

    // The author is the token's username, as given (it isn't looked up), and a new post has no likes
    let post = PostResource {
        id: post.id,
        body: post.body,
        created_at: post.published_at,
        author: user.username,
        like_count: 0,
    };

    Ok((StatusCode::CREATED, Json(PostResponse { post })))
}
