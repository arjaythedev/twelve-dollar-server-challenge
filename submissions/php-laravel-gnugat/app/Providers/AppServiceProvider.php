<?php

namespace App\Providers;

use App\Auth\Hs256Jwt;
use App\Models\User;
use Illuminate\Auth\AuthenticationException;
use Illuminate\Http\Request;
use Illuminate\Support\Facades\Auth;
use Illuminate\Support\ServiceProvider;

class AppServiceProvider extends ServiceProvider
{
    /**
     * Register any application services.
     */
    public function register(): void
    {
        $this->app->singleton(Hs256Jwt::class, fn () => new Hs256Jwt(config('services.jwt.secret')));
    }

    /**
     * Bootstrap any application services.
     */
    public function boot(): void
    {
        // The `jwt` guard (config/auth.php): HS256 tokens signed with JWT_SECRET, the user taken from their payload
        Auth::viaRequest('jwt', function (Request $request): User {
            $token = $request->bearerToken();
            if ($token === null) {
                throw new AuthenticationException('missing bearer token');
            }

            $claims = $this->app->make(Hs256Jwt::class)->verify($token)
                ?? throw new AuthenticationException('invalid or expired token');

            $sub = $claims['sub'] ?? null;
            $username = $claims['username'] ?? null;
            if (! is_string($sub) || preg_match('/^[1-9][0-9]*$/D', $sub) !== 1 || ! is_string($username)) {
                throw new AuthenticationException('invalid token payload');
            }

            return (new User)->forceFill([
                'id' => (int) $sub,
                'username' => $username,
            ]);
        });
    }
}
