<?php

use Illuminate\Auth\AuthenticationException;
use Illuminate\Database\Eloquent\ModelNotFoundException;
use Illuminate\Foundation\Application;
use Illuminate\Foundation\Configuration\Exceptions;
use Illuminate\Foundation\Configuration\Middleware;
use Illuminate\Http\Exceptions\HttpResponseException;
use Illuminate\Validation\ValidationException;
use Symfony\Component\HttpKernel\Exception\HttpExceptionInterface;
use Symfony\Component\HttpKernel\Exception\NotFoundHttpException;

return Application::configure(basePath: dirname(__DIR__))
    ->withRouting(
        api: __DIR__.'/../routes/api.php',
        commands: __DIR__.'/../routes/console.php',
        apiPrefix: '',
    )
    ->withMiddleware(function (Middleware $middleware): void {
        //
    })
    ->withExceptions(function (Exceptions $exceptions): void {
        // Every error body is {"error":"<message>"}
        $exceptions->shouldRenderJsonWhen(fn () => true);
        $exceptions->render(fn (AuthenticationException $e) => response()->json(['error' => $e->getMessage()], 401));
        $exceptions->render(fn (ValidationException $e) => response()->json(['error' => $e->validator->errors()->first()], 400));
        $exceptions->render(fn (NotFoundHttpException $e) => response()->json([
            'error' => $e->getPrevious() instanceof ModelNotFoundException ? 'post not found' : 'not found',
        ], 404));
        $exceptions->render(fn (HttpExceptionInterface $e) => response()->json(['error' => $e->getMessage()], $e->getStatusCode()));
        $exceptions->render(fn (Throwable $e) => $e instanceof HttpResponseException
            ? null
            : response()->json(['error' => 'internal server error'], 500));
    })->create();
