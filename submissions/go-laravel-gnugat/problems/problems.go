// Package problems holds the API's own errors, whose messages the spec sets.
package problems

import "net/http"

// Problem is an error the API answers with its status and message.
type Problem struct {
	Status  int
	Message string
}

func (p *Problem) Error() string   { return p.Message }
func (p *Problem) StatusCode() int { return p.Status }

var (
	MissingBearerToken  = &Problem{http.StatusUnauthorized, "missing bearer token"}
	InvalidToken        = &Problem{http.StatusUnauthorized, "invalid or expired token"}
	InvalidTokenPayload = &Problem{http.StatusUnauthorized, "invalid token payload"}
	InvalidPostID       = &Problem{http.StatusBadRequest, "invalid post id"}
)
