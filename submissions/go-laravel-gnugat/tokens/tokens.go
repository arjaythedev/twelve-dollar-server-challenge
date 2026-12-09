// Package tokens authenticates API requests with the bearer token's JWT.
package tokens

import (
	"regexp"
	"strconv"
	"strings"

	"github.com/golang-jwt/jwt/v5"
	"go.laravel.com/web"

	"app/problems"
)

// User is the user a token names. It isn't looked up: the API trusts the
// token's sub and username.
type User struct {
	ID       int64
	Username string
}

func (u User) AuthIdentifier() string    { return strconv.FormatInt(u.ID, 10) }
func (u User) AuthPassword() string      { return "" }
func (u User) AuthRememberToken() string { return "" }

var positiveInteger = regexp.MustCompile(`^[1-9][0-9]*$`)

// Verifier checks bearer tokens: HS256 JWTs signed with the secret, not
// expired. It's safe to use from several requests at once.
type Verifier struct {
	key    []byte
	parser *jwt.Parser
}

// NewVerifier returns a Verifier for tokens signed with secret. It accepts
// HS256 only, and requires an exp claim, with no leeway.
func NewVerifier(secret string) *Verifier {
	return &Verifier{
		key:    []byte(secret),
		parser: jwt.NewParser(jwt.WithValidMethods([]string{"HS256"}), jwt.WithExpirationRequired()),
	}
}

// User is a request guard for auth.Via: the user the request's bearer token
// names, or an error that answers 401.
func (v *Verifier) User(r *web.Request) (*User, error) {
	token, ok := strings.CutPrefix(r.Header.Get("Authorization"), "Bearer ")
	if !ok {
		return nil, problems.MissingBearerToken
	}
	claims := jwt.MapClaims{}
	if _, err := v.parser.ParseWithClaims(token, claims, func(*jwt.Token) (any, error) { return v.key, nil }); err != nil {
		return nil, problems.InvalidToken
	}
	sub, _ := claims["sub"].(string)
	username, isString := claims["username"].(string)
	if !positiveInteger.MatchString(sub) || !isString {
		return nil, problems.InvalidTokenPayload
	}
	id, err := strconv.ParseInt(sub, 10, 64)
	if err != nil {
		return nil, problems.InvalidTokenPayload
	}

	return &User{ID: id, Username: username}, nil
}
