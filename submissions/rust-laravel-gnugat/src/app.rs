use laravel::Application;
use laravel::foundation::ApplicationBuilder;
use laravel::http::middleware::TrustHosts;

use crate::{errors, routes};

pub fn configure() -> ApplicationBuilder {
    Application::configure()
        .with_routing(|routing, _| {
            routing.api(routes::api::routes).api_prefix("");
        })
        .with_middleware(|middleware, _| {
            // A JSON API that never builds absolute URLs, reached by the box's IP address: no Host check
            middleware.remove::<TrustHosts>();
        })
        .with_errors(|errors, _| {
            errors.respond(errors::respond);
        })
}
