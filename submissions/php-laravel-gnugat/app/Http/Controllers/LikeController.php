<?php

namespace App\Http\Controllers;

use App\Models\Like;
use App\Models\Post;
use Illuminate\Http\JsonResponse;
use Illuminate\Http\Request;

class LikeController extends Controller
{
    public function store(Request $request, Post $post): JsonResponse
    {
        // One like per (user, post): a repeat hits the primary key and is ignored
        $liked = Like::insertOrIgnore([
            'user_id' => $request->user()->id,
            'post_id' => $post->id,
        ]) === 1;

        return response()->json([
            'liked' => true,
            'already_liked' => ! $liked,
            'post_id' => $post->id,
        ], $liked ? 201 : 200);
    }
}
