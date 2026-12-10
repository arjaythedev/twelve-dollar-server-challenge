<?php

namespace App\Http\Controllers;

use App\Http\Requests\StorePostRequest;
use App\Http\Resources\PostCollection;
use App\Http\Resources\PostResource;
use App\Models\Post;
use Illuminate\Http\JsonResponse;

class PostController extends Controller
{
    public function index(): PostCollection
    {
        return new PostCollection(
            Post::with('user:id,username')
                ->withCount('likes')
                ->latest()
                ->orderByDesc('id')
                ->limit(20)
                ->get(),
        );
    }

    public function show(Post $post): PostResource
    {
        return new PostResource($post->load('user:id,username')->loadCount('likes'));
    }

    public function store(StorePostRequest $request): JsonResponse
    {
        $user = $request->user();
        $post = $user->posts()->create($request->validated());
        // The author is the token's username, as given (it isn't looked up), and a new post has no likes
        $post->setRelation('user', $user);
        $post->likes_count = 0;

        return (new PostResource($post))->response()->setStatusCode(201);
    }
}
