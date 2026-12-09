pub mod health;
pub mod likes;
pub mod posts;

use crate::errors::ApiError;

/// A post id from the URL: a positive integer, else 400 (route model binding would answer 404)
pub fn post_id(param: &str) -> Result<i64, ApiError> {
    if param.starts_with('0') || !param.bytes().all(|byte| byte.is_ascii_digit()) {
        return Err(ApiError::InvalidPostId);
    }

    param.parse().map_err(|_| ApiError::PostNotFound)
}
