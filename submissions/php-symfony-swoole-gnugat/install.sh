#!/usr/bin/env bash
# Runs once as root on a clean Ubuntu 24.04: installs PHP 8.5 from the ondrej/php PPA (Ubuntu 24.04 ships 8.3), the
# Swoole extension built from its source, checksum-verified, and Composer, checksum-verified.
set -euo pipefail

PHP_VERSION=8.5
# The PPA's signing key, as Launchpad lists it (api.launchpad.net/1.0/~ondrej/+archive/ubuntu/php)
PPA_KEY_FINGERPRINT=B8DC7E53946656EFBCE4C1DD71DAEAAB4AD4CAB6
SWOOLE_VERSION=6.3.1
SWOOLE_SHA256=2d510e728789fd98d55b38ee71506c9a58c0b17bd125854f04939d1275cfdf81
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
# OPcache is part of PHP 8.5 itself; -dev and build-essential are for building Swoole.
apt-get update
apt-get install -y --no-install-recommends \
  "php${PHP_VERSION}-cli" "php${PHP_VERSION}-sqlite3" "php${PHP_VERSION}-mbstring" "php${PHP_VERSION}-xml" \
  "php${PHP_VERSION}-dev" build-essential

# Swoole, from its release's source tarball (the PPA's php8.5-swoole is an older 6.2)
tmp="$(mktemp -d)"
curl -fsSL -o "${tmp}/swoole.tar.gz" "https://github.com/swoole/swoole-src/archive/refs/tags/v${SWOOLE_VERSION}.tar.gz"
echo "${SWOOLE_SHA256}  ${tmp}/swoole.tar.gz" | sha256sum -c -
tar -xzf "${tmp}/swoole.tar.gz" -C "${tmp}"
(
  cd "${tmp}/swoole-src-${SWOOLE_VERSION}"
  phpize
  # Without the optional HTTP compression libraries (brotli, zstd): the API's responses aren't compressed
  ./configure --disable-brotli --disable-zstd
  make -j"$(nproc)"
  make install
)
rm -rf "${tmp}"
echo "extension=swoole.so" > "/etc/php/${PHP_VERSION}/mods-available/swoole.ini"
phpenmod -v "${PHP_VERSION}" -s cli swoole

php -r 'echo "PHP ", PHP_VERSION, ", Swoole ", phpversion("swoole"), ", SQLite ",
  (new PDO("sqlite::memory:"))->query("select sqlite_version()")->fetchColumn(), "\n";'
[[ "$(php -r 'echo PHP_MAJOR_VERSION, ".", PHP_MINOR_VERSION, " ", phpversion("swoole");')" == "${PHP_VERSION} ${SWOOLE_VERSION}" ]] \
  || { echo "not PHP ${PHP_VERSION} with Swoole ${SWOOLE_VERSION}"; exit 1; }

curl -fsSL -o /usr/local/bin/composer "https://getcomposer.org/download/${COMPOSER_VERSION}/composer.phar"
echo "${COMPOSER_SHA256}  /usr/local/bin/composer" | sha256sum -c -
chmod +x /usr/local/bin/composer
