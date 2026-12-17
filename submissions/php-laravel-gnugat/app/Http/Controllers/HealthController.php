<?php

namespace App\Http\Controllers;

use Illuminate\Http\JsonResponse;
use Illuminate\Support\Facades\DB;
use Throwable;

class HealthController extends Controller
{
    public function __invoke(): JsonResponse
    {
        try {
            DB::select('SELECT 1');
        } catch (Throwable $e) {
            return response()->json([
                'status' => 'degraded',
                'db' => 'unreachable',
                'error' => $e->getMessage(),
            ], 503);
        }

        return response()->json([
            'status' => 'ok',
            'db' => 'ok',
            'uptime_s' => time() - (int) config('app.started_at'),
        ]);
    }
}
