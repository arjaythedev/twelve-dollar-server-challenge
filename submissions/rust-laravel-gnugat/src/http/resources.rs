use serde::Serialize;

use crate::models::Post;

/// A post as the API shows it, in SPEC.md's key order.
#[derive(Serialize)]
pub struct PostResource {
    pub id: i64,
    pub body: String,
    pub created_at: String,
    pub author: String,
    pub like_count: i64,
}

impl PostResource {
    /// From a post with its user and its likes count loaded
    pub fn new(post: Post) -> Self {
        Self {
            id: post.id,
            like_count: post.likes.count() as i64,
            author: post.user.username.clone(),
            body: post.body,
            created_at: post.published_at,
        }
    }
}
