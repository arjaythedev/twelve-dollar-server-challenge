package routes

import (
	"go.laravel.com/auth"
	"go.laravel.com/config"
	"go.laravel.com/routing"
	"go.laravel.com/web"

	"app/handlers/health"
	"app/handlers/likes"
	"app/handlers/posts"
	"app/services"
	"app/tokens"
)

// API registers the API's routes, at the root rather than under /api.
func API(route *routing.Router, cfg *config.Config) {
	route.Get("/health", health.Show)
	route.Get("/feed", posts.Index)
	route.Get("/posts/{post}", posts.Show)

	authenticated := route.Middleware(auth.Via(func(r *web.Request) (*tokens.User, error) {
		return services.From(r).Tokens.User(r)
	}))
	authenticated.Post("/posts", posts.Store)
	authenticated.Post("/posts/{post}/like", likes.Store)
}
