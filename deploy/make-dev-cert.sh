#!/bin/sh
# Create a self-signed certificate for TESTING Astrala's built-in TLS (server.tls_cert/tls_key).
#
#   deploy/make-dev-cert.sh DIR [HOSTNAME ...]
#
#   DIR       where cert.pem and key.pem are written (created if missing). Required: this
#             script never writes into the repository on its own. Example: ~/astrala-tls
#   HOSTNAME  names / IP addresses the certificate is valid for, in addition to localhost,
#             127.0.0.1 and ::1. Example: astrala.lan 192.168.1.20
#
# Browsers will warn ("Your connection is not private") because nobody vouches for this
# certificate. For real use get one from a CA (Caddy does it automatically, or certbot).
set -eu

if [ $# -lt 1 ] || [ -z "$1" ]; then
    echo "usage: $0 DIR [HOSTNAME ...]" >&2
    exit 2
fi
command -v openssl >/dev/null 2>&1 || { echo "openssl is not installed" >&2; exit 1; }

dir=$1
shift
cn=${1:-localhost}

san="DNS:localhost,IP:127.0.0.1,IP:::1"
for name in "$@"; do
    case $name in
        *[!0-9.]*)
            case $name in
                *:*) san="$san,IP:$name" ;;        # IPv6 literal
                *) san="$san,DNS:$name" ;;
            esac ;;
        *) san="$san,IP:$name" ;;                  # IPv4 literal
    esac
done

mkdir -p "$dir"
dir=$(cd "$dir" && pwd)
umask 077
openssl req -x509 -newkey rsa:2048 -sha256 -days 30 -nodes \
    -keyout "$dir/key.pem" -out "$dir/cert.pem" \
    -subj "/CN=$cn" \
    -addext "subjectAltName=$san" \
    -addext "basicConstraints=critical,CA:FALSE" \
    -addext "keyUsage=critical,digitalSignature,keyEncipherment" \
    -addext "extendedKeyUsage=serverAuth"
chmod 600 "$dir/key.pem"
chmod 644 "$dir/cert.pem"

echo "Wrote $dir/cert.pem and $dir/key.pem (valid 30 days for: $san)"
echo "astrala.toml:"
echo "  [server]"
echo "  tls_cert = \"$dir/cert.pem\""
echo "  tls_key = \"$dir/key.pem\""
