use laravel::config::Section;

#[derive(Clone, Section)]
pub struct JwtConfig {
    #[env("JWT_SECRET", required)]
    pub secret: String,
}
