use jsonwebtoken::{Algorithm, DecodingKey, Validation};
use laravel::auth::{Authenticatable, RequestGuard};
use laravel::config::Section;
use laravel::hash::PasswordHash;
use laravel::container::singleton;
use laravel::prelude::*;
use serde_json::Value;

use crate::config::jwt::JwtConfig;
use crate::errors::ApiError;

/// The user a token names. Not a model: the API takes the token's word for it (SPEC.md), so it is never looked up.
#[derive(Clone)]
pub struct TokenUser {
    pub id: i64,
    pub username: String,
}

impl Authenticatable for TokenUser {
    type Id = i64;

    fn auth_id(&self) -> i64 {
        self.id
    }

    fn auth_password(&self) -> Option<&PasswordHash> {
        None
    }

    fn remember_token(&self) -> Option<&str> {
        None
    }
}

/// HS256 bearer tokens signed with JWT_SECRET. The user comes from the payload: `sub` (a positive integer, as a
/// string) and `username`, not looked up.
pub struct JwtTokens {
    key: DecodingKey,
    validation: Validation,
}

#[singleton]
async fn jwt_tokens(config: Section<JwtConfig>) -> laravel::Result<JwtTokens> {
    let mut validation = Validation::new(Algorithm::HS256);
    validation.leeway = 0;

    Ok(JwtTokens {
        key: DecodingKey::from_secret(config.secret.as_bytes()),
        validation,
    })
}

impl RequestGuard for JwtTokens {
    type User = TokenUser;

    async fn user(&self, request: &Request) -> laravel::Result<Option<TokenUser>> {
        let token = request.bearer_token().ok_or(ApiError::MissingBearerToken)?;

        let claims = jsonwebtoken::decode::<Value>(token, &self.key, &self.validation)
            .map_err(|_| ApiError::InvalidToken)?
            .claims;

        let id = claims["sub"]
            .as_str()
            .filter(|sub| !sub.starts_with('0') && sub.bytes().all(|byte| byte.is_ascii_digit()))
            .and_then(|sub| sub.parse::<i64>().ok())
            .ok_or(ApiError::InvalidTokenPayload)?;
        let username = claims["username"]
            .as_str()
            .ok_or(ApiError::InvalidTokenPayload)?;

        Ok(Some(TokenUser {
            id,
            username: username.to_owned(),
        }))
    }
}
