use laravel::errors::Status;
use laravel::http::{Request, Response, StatusCode};
use laravel::prelude::*;
use laravel::validation::InvalidInput;
use serde_json::json;

/// The API's own errors, with the status and message SPEC.md gives each.
#[derive(Debug, thiserror::Error, Status)]
pub enum ApiError {
    #[error("missing bearer token")]
    #[status(401)]
    MissingBearerToken,

    #[error("invalid or expired token")]
    #[status(401)]
    InvalidToken,

    #[error("invalid token payload")]
    #[status(401)]
    InvalidTokenPayload,

    #[error("invalid post id")]
    #[status(400)]
    InvalidPostId,

    #[error("post not found")]
    #[status(404)]
    PostNotFound,
}

/// Every error body is {"error":"<message>"}, including the framework's own errors.
pub fn respond(response: Response, error: &laravel::Error, _request: &Request) -> Response {
    let (status, message) = if let Some(error) = error.downcast_ref::<ApiError>() {
        (response.status(), error.to_string())
    } else if let Some(invalid) = error.downcast_ref::<InvalidInput>() {
        // A body that fails its rules: the first message, as a 400 rather than Laravel's 422
        let message = invalid
            .errors()
            .values()
            .flatten()
            .next()
            .cloned()
            .unwrap_or_else(|| "body is required".to_owned());
        (StatusCode::BAD_REQUEST, message)
    } else {
        match response.status() {
            StatusCode::NOT_FOUND => (StatusCode::NOT_FOUND, "not found".to_owned()),
            // The body isn't JSON
            StatusCode::BAD_REQUEST => (StatusCode::BAD_REQUEST, "malformed JSON body".to_owned()),
            StatusCode::UNPROCESSABLE_ENTITY => (StatusCode::BAD_REQUEST, "body is required".to_owned()),
            status if status.is_server_error() => {
                (StatusCode::INTERNAL_SERVER_ERROR, "internal server error".to_owned())
            }
            status => (
                status,
                status.canonical_reason().unwrap_or("error").to_lowercase(),
            ),
        }
    };

    (status, Json(json!({ "error": message }))).into_response()
}
