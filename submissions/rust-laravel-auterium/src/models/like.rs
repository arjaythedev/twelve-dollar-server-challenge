use laravel::model::model;

#[model]
pub struct Like {
    #[key]
    pub post_id: i64,
    pub user_id: i64,
    #[default]
    #[column("created_at")]
    pub liked_at: String,
}
