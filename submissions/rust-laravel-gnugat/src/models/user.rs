use laravel::model::model;

#[model]
pub struct User {
    pub id: i64,
    pub username: String,
    #[default]
    #[column("created_at")]
    pub registered_at: String,
}
