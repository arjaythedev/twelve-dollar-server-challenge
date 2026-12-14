#!/usr/bin/env bash
# Runs once as root on a clean Ubuntu 24.04: installs PHP 8.5 from the ondrej/php PPA (Ubuntu 24.04 ships 8.3), the
# ev extension (for ReactPHP's event loop) built from its source with PIE, and Composer: both checksum-verified.
set -euo pipefail

PHP_VERSION=8.5
# The PPA's signing key, as Launchpad lists it (api.launchpad.net/1.0/~ondrej/+archive/ubuntu/php)
PPA_KEY_FINGERPRINT=B8DC7E53946656EFBCE4C1DD71DAEAAB4AD4CAB6
EV_VERSION=1.3.1
PIE_VERSION=1.6.4
PIE_SHA256=16e87b4e3870dc3045690afaf0b6833dab4af23b418cebd121aedb96ffe1946d
COMPOSER_VERSION=2.11.3
COMPOSER_SHA256=04f8b003da4e3a2459056591fbfebd02b4dc3e5adeb158616b90cf55a65113ec

apt-get update
apt-get install -y --no-install-recommends ca-certificates curl gnupg unzip

# The PPA, signed by its Launchpad key: fetched from Ubuntu's key server, then checked against the fingerprint
curl -fsSL "https://keyserver.ubuntu.com/pks/lookup?op=get&options=mr&search=0x${PPA_KEY_FINGERPRINT}" \
  | gpg --dearmor > /usr/share/keyrings/ondrej-php.gpg
gpg --show-keys --with-colons /usr/share/keyrings/ondrej-php.gpg | grep -q "^fpr:::::::::${PPA_KEY_FINGERPRINT}:" \
  || { echo "unexpected key for the ondrej/php PPA"; exit 1; }
echo "deb [signed-by=/usr/share/keyrings/ondrej-php.gpg] https://ppa.launchpadcontent.net/ondrej/php/ubuntu noble main" \
  > /etc/apt/sources.list.d/ondrej-php.list

# The PPA only keeps each PHP version's latest release, so only the minor version can be pinned.
# OPcache is part of PHP 8.5 itself; -dev and build-essential are for building ev.
apt-get update
apt-get install -y --no-install-recommends \
  "php${PHP_VERSION}-cli" "php${PHP_VERSION}-sqlite3" "php${PHP_VERSION}-mbstring" "php${PHP_VERSION}-xml" \
  "php${PHP_VERSION}-dev" build-essential

# PIE, the PHP Foundation's installer for extensions published on Packagist
curl -fsSL -o /usr/local/bin/pie "https://github.com/php/pie/releases/download/${PIE_VERSION}/pie.phar"
echo "${PIE_SHA256}  /usr/local/bin/pie" | sha256sum -c -
chmod +x /usr/local/bin/pie

# ev (libev, bundled in its source), built and enabled by PIE: ReactPHP's event loop uses it when it's loaded. Without
# an event extension, ReactPHP falls back to stream_select(), which can't watch more than 1,024 connections. The PPA
# has no ev, event or uv package for PHP 8.5.
pie install --no-interaction "osmanov/pecl-ev:${EV_VERSION}"

php -r 'echo "PHP ", PHP_VERSION, ", ev ", phpversion("ev"), ", SQLite ",
  (new PDO("sqlite::memory:"))->query("select sqlite_version()")->fetchColumn(), "\n";'
[[ "$(php -r 'echo PHP_MAJOR_VERSION, ".", PHP_MINOR_VERSION, " ", phpversion("ev");')" == "${PHP_VERSION} ${EV_VERSION}" ]] \
  || { echo "not PHP ${PHP_VERSION} with ev ${EV_VERSION}"; exit 1; }

curl -fsSL -o /usr/local/bin/composer "https://getcomposer.org/download/${COMPOSER_VERSION}/composer.phar"
echo "${COMPOSER_SHA256}  /usr/local/bin/composer" | sha256sum -c -
chmod +x /usr/local/bin/composer
