package services

import (
	"context"

	laravel "go.laravel.com"
	"go.laravel.com/config"

	"app/tokens"
)

// Services holds what every request shares.
type Services struct {
	// Tokens checks the bearer tokens of authenticated routes.
	Tokens *tokens.Verifier
}

func New(env *config.Env, app *laravel.App) Services {
	return Services{
		Tokens: tokens.NewVerifier(env.String("JWT_SECRET", "")),
	}
}

func From(ctx context.Context) *Services {
	return laravel.ServicesOf[*Services](ctx)
}
