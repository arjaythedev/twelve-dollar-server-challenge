use jsonwebtoken::{Algorithm, DecodingKey, Validation};
use laravel::auth::{Authenticatable, RequestGuard};
use laravel::config::Section;
use laravel::container::singleton;
use laravel::hash::PasswordHash;
use laravel::prelude::*;
use serde::Deserialize;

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

    let key = DecodingKey::from_secret(config.secret.as_bytes())?;

    Ok(JwtTokens {
        key,
        validation,
    })
}

/// The two claims this API reads. `iat` and `exp` stay out of the struct: `exp` is checked by
/// `Validation`, and anything else in the payload is ignored.
///
/// A claim of the wrong JSON type decodes as `None` instead of failing the token. `jsonwebtoken`
/// reports a claims-struct error as an invalid token, and the spec wants a payload error.
struct TokenClaims {
    sub: Option<i64>,
    username: Option<String>,
}

impl<'de> Deserialize<'de> for TokenClaims {
    fn deserialize<D: serde::de::Deserializer<'de>>(deserializer: D) -> Result<Self, D::Error> {
        use serde::de::{Error, IgnoredAny, MapAccess, Visitor};

        struct ClaimVisitor;

        impl<'de> Visitor<'de> for ClaimVisitor {
            type Value = TokenClaims;

            fn expecting(&self, formatter: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
                formatter.write_str("a token claims object")
            }

            fn visit_map<A: MapAccess<'de>>(self, mut map: A) -> Result<Self::Value, A::Error> {
                let mut value = TokenClaims {
                    sub: None,
                    username: None,
                };

                while let Some(key) = map.next_key::<&str>()? {
                    match key {
                        "sub" => {
                            if value.sub.is_some() {
                                return Err(Error::duplicate_field("sub"));
                            }

                            value.sub = map.next_value::<StringClaim>()?.0.as_deref().and_then(user_id);
                        }
                        "username" => {
                            if value.username.is_some() {
                                return Err(Error::duplicate_field("username"));
                            }

                            value.username = map.next_value::<StringClaim>()?.0;
                        }
                        _ => {
                            map.next_value::<IgnoredAny>()?;
                        }
                    }
                }

                Ok(value)
            }
        }

        deserializer.deserialize_map(ClaimVisitor)
    }
}

/// A claim's value: the string, or `None` for any other JSON value. The value is read to its end
/// either way (an object or an array included), so the claims after it still decode.
struct StringClaim(Option<String>);

impl<'de> Deserialize<'de> for StringClaim {
    fn deserialize<D: serde::de::Deserializer<'de>>(deserializer: D) -> Result<Self, D::Error> {
        use serde::de::{IgnoredAny, MapAccess, SeqAccess, Visitor};

        struct StringClaimVisitor;

        impl<'de> Visitor<'de> for StringClaimVisitor {
            type Value = StringClaim;

            fn expecting(&self, formatter: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
                formatter.write_str("a JSON value")
            }

            fn visit_str<E>(self, value: &str) -> Result<Self::Value, E> {
                Ok(StringClaim(Some(value.to_owned())))
            }

            fn visit_bool<E>(self, _: bool) -> Result<Self::Value, E> {
                Ok(StringClaim(None))
            }

            fn visit_i64<E>(self, _: i64) -> Result<Self::Value, E> {
                Ok(StringClaim(None))
            }

            fn visit_u64<E>(self, _: u64) -> Result<Self::Value, E> {
                Ok(StringClaim(None))
            }

            fn visit_f64<E>(self, _: f64) -> Result<Self::Value, E> {
                Ok(StringClaim(None))
            }

            fn visit_unit<E>(self) -> Result<Self::Value, E> {
                Ok(StringClaim(None))
            }

            fn visit_seq<A: SeqAccess<'de>>(self, mut seq: A) -> Result<Self::Value, A::Error> {
                while seq.next_element::<IgnoredAny>()?.is_some() {}

                Ok(StringClaim(None))
            }

            fn visit_map<A: MapAccess<'de>>(self, mut map: A) -> Result<Self::Value, A::Error> {
                while map.next_entry::<IgnoredAny, IgnoredAny>()?.is_some() {}

                Ok(StringClaim(None))
            }
        }

        deserializer.deserialize_any(StringClaimVisitor)
    }
}

fn user_id(sub: &str) -> Option<i64> {
    if sub.starts_with('0') || !sub.bytes().all(|byte| byte.is_ascii_digit()) {
        return None;
    }

    sub.parse().ok()
}

fn token_user(
    key: &DecodingKey,
    validation: &Validation,
    token: &str,
) -> Result<TokenUser, ApiError> {
    let TokenClaims { sub, username } = jsonwebtoken::decode::<TokenClaims>(token, key, validation)
        .map_err(|_| ApiError::InvalidToken)?
        .claims;

    let id = sub.ok_or(ApiError::InvalidTokenPayload)?;
    let username = username.ok_or(ApiError::InvalidTokenPayload)?;

    Ok(TokenUser { id, username })
}

impl RequestGuard for JwtTokens {
    type User = TokenUser;

    async fn user(&self, request: &Request) -> laravel::Result<Option<TokenUser>> {
        let token = request.bearer_token().ok_or(ApiError::MissingBearerToken)?;

        Ok(Some(token_user(&self.key, &self.validation, token)?))
    }
}

#[cfg(test)]
mod tests {
    use jsonwebtoken::{EncodingKey, Header, encode};

    use super::*;

    fn sign(payload: serde_json::Value) -> String {
        encode(
            &Header::new(Algorithm::HS256),
            &payload,
            &EncodingKey::from_secret(b"twelve-dollar-challenge").unwrap(),
        )
        .unwrap()
    }

    fn guard() -> JwtTokens {
        let mut validation = Validation::new(Algorithm::HS256);
        validation.leeway = 0;
        JwtTokens {
            key: DecodingKey::from_secret(b"twelve-dollar-challenge").unwrap(),
            validation,
        }
    }

    fn read(token: &str) -> Result<TokenUser, ApiError> {
        let JwtTokens { key, validation } = guard();
        token_user(&key, &validation, token)
    }

    #[test]
    fn a_signed_token_yields_the_user_it_names() {
        let now = jsonwebtoken::get_current_timestamp();
        let token = sign(serde_json::json!({
            "sub": "42",
            "username": "ada",
            "iat": now,
            "exp": now + 3600,
        }));

        let user = read(&token).unwrap();

        assert_eq!(user.id, 42);
        assert_eq!(user.username, "ada");
    }

    #[test]
    fn a_bad_signature_or_an_expired_token_is_rejected() {
        let now = jsonwebtoken::get_current_timestamp();
        let token = sign(serde_json::json!({
            "sub": "42",
            "username": "ada",
            "iat": now - 7200,
            "exp": now - 3600,
        }));
        assert!(matches!(read(&token), Err(ApiError::InvalidToken)));

        let token = sign(serde_json::json!({
            "sub": "42",
            "username": "ada",
            "iat": now,
            "exp": now + 3600,
        }));
        let mut parts = token.split('.');
        let forged = format!(
            "{}.{}.c2lnbmF0dXJl",
            parts.next().unwrap(),
            parts.next().unwrap()
        );
        assert!(matches!(read(&forged), Err(ApiError::InvalidToken)));
    }

    #[test]
    fn a_signed_token_with_a_bad_claim_is_a_payload_error() {
        let now = jsonwebtoken::get_current_timestamp();
        let exp = now + 3600;
        let cases = [
            serde_json::json!({"sub": "abc", "username": "ada", "iat": now, "exp": exp}),
            serde_json::json!({"sub": "01", "username": "ada", "iat": now, "exp": exp}),
            serde_json::json!({"sub": "42", "iat": now, "exp": exp}),
            serde_json::json!({"sub": 42, "username": "ada", "iat": now, "exp": exp}),
            serde_json::json!({"sub": "42", "username": 7, "iat": now, "exp": exp}),
            serde_json::json!({"sub": "42", "username": ["ada"], "iat": now, "exp": exp}),
        ];

        for payload in cases {
            assert!(
                matches!(read(&sign(payload)), Err(ApiError::InvalidTokenPayload)),
                "expected a payload error"
            );
        }
    }
}
