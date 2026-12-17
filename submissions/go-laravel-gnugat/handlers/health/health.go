package health

import (
	"net/http"
	"time"

	"go.laravel.com/db"
	"go.laravel.com/web"
)

var started = time.Now()

type status struct {
	Status  string `json:"status"`
	DB      string `json:"db"`
	UptimeS int64  `json:"uptime_s"`
}

type degraded struct {
	Status string `json:"status"`
	DB     string `json:"db"`
	Error  string `json:"error"`
}

// Show answers GET /health once a SELECT 1 succeeds.
func Show(r *web.Request) *web.Response {
	if _, err := db.Exec(r, "SELECT 1"); err != nil {
		return web.JSON(degraded{Status: "degraded", DB: "unreachable", Error: err.Error()}).
			WithStatus(http.StatusServiceUnavailable)
	}

	return web.JSON(status{Status: "ok", DB: "ok", UptimeS: int64(time.Since(started).Seconds())})
}
