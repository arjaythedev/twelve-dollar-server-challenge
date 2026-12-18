use laravel::model::{BelongsTo, HasMany, model};

use super::{Like, User};

#[model]
pub struct Post {
    pub id: i64,
    pub body: String,
    pub user_id: i64,
    // UTC text with milliseconds, e.g. 2025-12-31T23:59:19.409Z, the column's default for new rows
    #[default]
    #[column("created_at")]
    pub published_at: String,

    #[belongs_to]
    pub user: BelongsTo<User>,
    #[has_many]
    pub likes: HasMany<Like>,
}
