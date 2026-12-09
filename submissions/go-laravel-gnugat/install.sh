#!/usr/bin/env bash
# Runs once as root on a clean Ubuntu 24.04: installs Go (the version go.mod names, from the official tarball,
# checksum-verified).
set -euo pipefail

GO_VERSION=1.27.5
case "$(uname -m)" in
  x86_64) GO_ARCH=amd64; GO_SHA256=174b28eaedab04ef98bf14ee72d24122d14f66fcde618c76028b61d9f88fff91 ;;
  aarch64) GO_ARCH=arm64; GO_SHA256=6646f0fca41f88090aef3ebbfc2b93a80b33c329f16f8a140302809eea0ebbdb ;;
  *) echo "unsupported architecture: $(uname -m)"; exit 1 ;;
esac

apt-get update
apt-get install -y --no-install-recommends ca-certificates curl

curl -fsSL -o /tmp/go.tar.gz "https://go.dev/dl/go${GO_VERSION}.linux-${GO_ARCH}.tar.gz"
echo "${GO_SHA256}  /tmp/go.tar.gz" | sha256sum -c -
rm -rf /usr/local/go
tar -xzf /tmp/go.tar.gz -C /usr/local
rm /tmp/go.tar.gz
ln -sf /usr/local/go/bin/go /usr/local/bin/go
go version
