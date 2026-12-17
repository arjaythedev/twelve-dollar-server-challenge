package bootstrap

import (
	"errors"
	"net/http"

	laravel "go.laravel.com"
	"go.laravel.com/config"
	"go.laravel.com/db"
	"go.laravel.com/db/sqlite"
	"go.laravel.com/middleware"
	"go.laravel.com/web"

	"app/problems"
	"app/routes"
	"app/services"
)

func Options() laravel.Options {
	return laravel.Options{
		Configure: func(cfg *config.Config, env *config.Env) {
			// The challenge gives the database's path, Laravel wants a URL.
			cfg.Database.URL = "sqlite:" + env.String("SQLITE_PATH", "") + "?_pragma=synchronous(normal)"
		},
		Routes: laravel.Routes{
			API:       routes.API,
			APIPrefix: "/",
		},
		Middleware: func(m *laravel.Middleware, cfg *config.Config) {
			// In production, TrustHosts answers 400 to any host other than
			// APP_URL's, and the load test reaches the server by its IP.
			m.Remove(middleware.TrustHosts{})
		},
		Drivers: []db.Driver{sqlite.Driver},
		Errors:  web.Errors{Render: render},
		Services: func(env *config.Env, app *laravel.App) any {
			s := services.New(env, app)
			return &s
		},
	}
}

type apiError struct {
	Error string `json:"error"`
}

// render answers every error with {"error": message}, in the spec's words.
func render(r *web.Request, err error) *web.Response {
	status := web.StatusOf(err)
	message := web.PublicMessage(r, err)
	var problem *problems.Problem
	var input *web.InputError
	var notFound *db.NotFoundError
	switch {
	case errors.As(err, &problem):
		message = problem.Message
	case errors.As(err, &input):
		status = http.StatusBadRequest
		message = input.Fields[0].Messages[0]
	case errors.As(err, &notFound):
		message = "post not found"
	case status == http.StatusNotFound:
		message = "not found"
	case status == http.StatusBadRequest:
		// Laravel reads the body before the handler, and answers 400 for
		// malformed JSON.
		message = "malformed JSON body"
	case status >= http.StatusInternalServerError:
		message = "internal server error"
	}

	return web.JSON(apiError{message}).WithStatus(status)
}
