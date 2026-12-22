#!/usr/bin/env bash
set -euo pipefail
binary=$1
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
openssl req -x509 -newkey rsa:2048 -nodes -days 1 -subj /CN=localhost \
    -addext subjectAltName=DNS:localhost -keyout "$work/key.pem" -out "$work/cert.pem" >/dev/null 2>&1
cat > "$work/server.conf" <<CONFIG
mode=server
uuid=12345678-1234-4234-8234-123456789abc
certificate=$work/cert.pem
key=$work/key.pem
CONFIG
cat > "$work/client.conf" <<CONFIG
mode=client
server_host=localhost
uuid=12345678-1234-4234-8234-123456789abc
ca=$work/cert.pem
CONFIG
"$binary" --check-config "$work/server.conf"
"$binary" --check-config "$work/client.conf"
cp "$work/client.conf" "$work/invalid.conf"
printf 'listen_port=65536\n' >> "$work/invalid.conf"
if "$binary" --check-config "$work/invalid.conf" >/dev/null 2>&1; then echo 'invalid port accepted'; exit 1; fi
cp "$work/client.conf" "$work/invalid.conf"
printf 'uuid=12345678-1234-4234-8234-123456789abc\n' >> "$work/invalid.conf"
if "$binary" --check-config "$work/invalid.conf" >/dev/null 2>&1; then echo 'duplicate parameter accepted'; exit 1; fi
sed 's|^uuid=.*|uuid=invalid|' "$work/server.conf" > "$work/invalid.conf"
if "$binary" --check-config "$work/invalid.conf" >/dev/null 2>&1; then echo 'invalid UUID accepted'; exit 1; fi
echo '配置文件测试通过'
