use laravel::auth::Authenticate;
use laravel::prelude::*;

use crate::http::guards::JwtTokens;
use crate::http::handlers::{health, likes, posts};

pub fn routes(route: &mut Router) {
    health::started();

    route.get("/health", health::show);
    route.get("/feed", posts::index);
    route.get("/posts/{post}", posts::show);

    route.middleware(Authenticate::via::<JwtTokens>()).group(|route| {
        route.post("/posts", posts::store);
        route.post("/posts/{post}/like", likes::store);
    });
}
