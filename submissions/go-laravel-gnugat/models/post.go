package models

// Post is a row of the posts table.
type Post struct {
	ID     int64  `json:"id"`
	UserID int64  `json:"user_id"`
	Body   string `json:"body"`
	// PublishedAt is the posts.created_at column, stored in the API's format
	// and filled in by the column's default when a post is created. A field
	// named CreatedAt would be a Laravel timestamp, written by Go.
	PublishedAt string `json:"created_at" db:"created_at,default"`

	User       *User  `json:"user,omitzero" model:"belongs_to"`
	Likes      []Like `json:"likes,omitzero" model:"has_many"`
	LikesCount *int   `json:"likes_count,omitzero" model:"count"`
}
