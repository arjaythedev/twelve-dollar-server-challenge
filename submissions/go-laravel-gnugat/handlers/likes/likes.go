package likes

import (
	"net/http"

	"go.laravel.com/db"
	"go.laravel.com/model"
	"go.laravel.com/web"

	"app/handlers/posts"
	"app/models"
	"app/tokens"
)

type liked struct {
	Liked        bool  `json:"liked"`
	AlreadyLiked bool  `json:"already_liked"`
	PostID       int64 `json:"post_id"`
}

// Store answers POST /posts/{post}/like for the token's user: 201 for a new
// like, 200 when the user already liked the post.
func Store(r *web.Request) *web.Response {
	user := r.User[tokens.User]()
	if err := posts.CheckID(r); err != nil {
		return web.Fail(err)
	}
	post, err := model.FromRoute[models.Post](r, "post")
	if err != nil {
		return web.Fail(err)
	}
	inserted, err := db.Table("likes").InsertOrIgnore(r, db.Values{"user_id": user.ID, "post_id": post.ID})
	if err != nil {
		return web.Fail(err)
	}
	status := http.StatusOK
	if inserted == 1 {
		status = http.StatusCreated
	}

	return web.JSON(liked{Liked: true, AlreadyLiked: inserted == 0, PostID: post.ID}).WithStatus(status)
}
