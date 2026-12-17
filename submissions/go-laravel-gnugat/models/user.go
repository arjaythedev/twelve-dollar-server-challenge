package models

// User is a row of the users table. Posts name their author through it.
type User struct {
	ID       int64  `json:"id"`
	Username string `json:"username"`
	// RegisteredAt is the users.created_at column. A field named CreatedAt
	// would be a Laravel timestamp, which the schema's TEXT column isn't.
	RegisteredAt string `json:"-" db:"created_at,default"`
}
