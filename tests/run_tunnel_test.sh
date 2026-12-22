#!/usr/bin/env bash
set -euo pipefail
cert_dir=$(mktemp -d)
trap 'rm -rf "$cert_dir"' EXIT
openssl req -x509 -newkey rsa:2048 -nodes -days 1 \
    -subj /CN=localhost -addext subjectAltName=DNS:localhost \
    -keyout "$cert_dir/key.pem" -out "$cert_dir/cert.pem" >/dev/null 2>&1
timeout 40 "$1" "$cert_dir/cert.pem" "$cert_dir/key.pem"
