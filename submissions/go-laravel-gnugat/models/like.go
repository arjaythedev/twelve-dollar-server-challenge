package models

// Like is a row of the likes table, whose primary key is (user_id, post_id).
// Laravel's models have a single key, their ID field: Like maps it to post_id,
// so that Post's likes relationship can count the rows. Likes are only ever
// written with the query builder.
type Like struct {
	ID      int64  `json:"post_id" db:"post_id"`
	UserID  int64  `json:"user_id"`
	LikedAt string `json:"created_at" db:"created_at,default"`
}
