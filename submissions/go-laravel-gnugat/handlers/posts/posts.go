package posts

import (
	"net/http"
	"regexp"

	"go.laravel.com/model"
	"go.laravel.com/validation"
	"go.laravel.com/validation/rule"
	"go.laravel.com/web"

	"app/models"
	"app/problems"
	"app/tokens"
)

// Resource is a post as the API shows it, keys in the spec's order.
type Resource struct {
	ID        int64  `json:"id"`
	Body      string `json:"body"`
	CreatedAt string `json:"created_at"`
	Author    string `json:"author"`
	LikeCount int    `json:"like_count"`
}

func resource(post models.Post) Resource {
	count := 0
	if post.LikesCount != nil {
		count = *post.LikesCount
	}

	return Resource{
		ID:        post.ID,
		Body:      post.Body,
		CreatedAt: post.PublishedAt,
		Author:    post.User.Username,
		LikeCount: count,
	}
}

var positiveInteger = regexp.MustCompile(`^[1-9][0-9]*$`)

// CheckID fails with problems.InvalidPostID when the {post} route parameter isn't a
// positive integer. Laravel would read it as a post that doesn't exist, a 404.
func CheckID(r *web.Request) error {
	if !positiveInteger.MatchString(r.PathValue("post")) {
		return problems.InvalidPostID
	}

	return nil
}

// FromRoute finds the post the {post} route parameter names, with its author
// and like count.
func FromRoute(r *web.Request) (models.Post, error) {
	if err := CheckID(r); err != nil {
		return models.Post{}, err
	}

	return model.Query[models.Post]().With("user").WithCount("likes").FromRoute(r, "post")
}

// Index answers GET /feed: the 20 newest posts.
func Index(r *web.Request) *web.Response {
	posts, err := model.Query[models.Post]().
		With("user").
		WithCount("likes").
		OrderByDesc("created_at").
		OrderByDesc("id").
		Limit(20).
		Get(r)
	if err != nil {
		return web.Fail(err)
	}
	resources := make([]Resource, len(posts))
	for i, post := range posts {
		resources[i] = resource(post)
	}

	return web.JSON(struct {
		Posts []Resource `json:"posts"`
	}{resources})
}

// Show answers GET /posts/{post}.
func Show(r *web.Request) *web.Response {
	post, err := FromRoute(r)
	if err != nil {
		return web.Fail(err)
	}

	return web.JSON(struct {
		Post Resource `json:"post"`
	}{resource(post)})
}

// NewPost is the input of POST /posts.
type NewPost struct {
	Body string `json:"body"`
}

func (f *NewPost) Rules() validation.Rules {
	return validation.For(f,
		rule.Field(&f.Body,
			rule.Required.Message("body is required"),
			rule.Max(500).Message("body must be at most 500 characters"),
		).Invalid("body is required"),
	)
}

// Store answers POST /posts for the token's user.
func Store(r *web.Request) *web.Response {
	user := r.User[tokens.User]()
	form, err := r.Validate[NewPost]()
	if err != nil {
		return web.Fail(err)
	}
	post := models.Post{UserID: user.ID, Body: form.Body}
	if err := model.Create(r, &post); err != nil {
		return web.Fail(err)
	}
	post.User = &models.User{ID: user.ID, Username: user.Username}
	zero := 0
	post.LikesCount = &zero

	return web.JSON(struct {
		Post Resource `json:"post"`
	}{resource(post)}).WithStatus(http.StatusCreated)
}
