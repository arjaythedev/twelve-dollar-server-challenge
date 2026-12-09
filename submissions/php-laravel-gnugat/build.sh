#!/usr/bin/env bash
# Builds the app as a normal user: production dependencies, .env with a fresh APP_KEY, cached routes and events.
set -euo pipefail
cd "$(dirname "$0")"

# FrankenPHP's PHP (see install.sh), not whatever php is on the PATH (GitHub's runner image ships PHP 8.3)
frankenphp-php /usr/local/bin/composer install --no-dev --prefer-dist --optimize-autoloader --no-interaction --no-progress
[ -f .env ] || cp .env.example .env
grep -q '^APP_KEY=base64:' .env || frankenphp-php artisan key:generate --force
frankenphp-php artisan route:cache
frankenphp-php artisan event:cache
