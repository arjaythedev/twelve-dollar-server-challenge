<?php

namespace App\Auth;

/**
 * Verifies HS256 JWTs (signature, expiry and not-before).
 *
 * Verified by hand: firebase/php-jwt 7 and lcobucci/jwt both refuse HMAC keys shorter than 256 bits (RFC 7518), and
 * the challenge's JWT_SECRET is 23 bytes.
 */
class Hs256Jwt
{
    public function __construct(
        #[\SensitiveParameter]
        private string $secret,
    ) {}

    /**
     * @return array<mixed>|null the claims, or null if the token is malformed, not HS256, forged, expired or not yet valid
     */
    public function verify(#[\SensitiveParameter] string $jwt): ?array
    {
        $segments = explode('.', $jwt);
        if (count($segments) !== 3) {
            return null;
        }

        [$header, $payload, $signature] = $segments;

        if (($this->decodeJson($header)['alg'] ?? null) !== 'HS256') {
            return null;
        }

        $expected = hash_hmac('sha256', $header.'.'.$payload, $this->secret, true);
        if (! hash_equals($expected, $this->decodeBase64Url($signature) ?? '')) {
            return null;
        }

        $claims = $this->decodeJson($payload);
        $now = time();
        if ($claims === null || ! is_int($claims['exp'] ?? null) || $claims['exp'] <= $now) {
            return null;
        }

        // "nbf" (not before, optional): the token must be rejected until that Unix time
        if (array_key_exists('nbf', $claims) && (! is_int($claims['nbf']) || $claims['nbf'] > $now)) {
            return null;
        }

        return $claims;
    }

    /**
     * @return array<mixed>|null
     */
    private function decodeJson(string $segment): ?array
    {
        $json = $this->decodeBase64Url($segment);
        $data = $json === null ? null : json_decode($json, true);

        return is_array($data) ? $data : null;
    }

    private function decodeBase64Url(string $segment): ?string
    {
        $decoded = base64_decode(strtr($segment, '-_', '+/'), true);

        return $decoded === false ? null : $decoded;
    }
}
