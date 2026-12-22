#!/usr/bin/env bash
set -euo pipefail
umask 077

root_dir=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
install_dir=/opt/vless
config_dir=/etc/vless
mode=
dry_run=false

usage() {
    cat <<'HELP'
VLESS + gRPC + TLS 一键部署
用法: bash deploy.sh [--mode server|client] [--dry-run]
  --mode       跳过服务端/客户端模式选择，其他参数仍交互输入
  --dry-run    仅生成临时配置并检查参数，不安装或启动 systemd 服务
  --help       显示帮助
支持 Linux ARM64 / x64，自动选择当前架构的发布程序；如果缺少二进制且有源码，将在本机编译。
HELP
}
while (($#)); do
    case "$1" in
        --mode) [[ $# -ge 2 ]] || { usage; exit 1; }; mode=$2; shift 2 ;;
        --dry-run) dry_run=true; shift ;;
        --help|-h) usage; exit 0 ;;
        *) usage; exit 1 ;;
    esac
done

error() { echo "错误: $*" >&2; exit 1; }
[[ $(uname -s) == Linux ]] || error '仅支持 Linux'
case $(uname -m) in
    aarch64|arm64) arch=arm64; elf_machine=183 ;;
    x86_64|amd64) arch=x64; elf_machine=62 ;;
    *) error "不支持的架构: $(uname -m)" ;;
esac
if ! $dry_run; then
    [[ $EUID == 0 ]] || error '请使用 sudo bash deploy.sh 执行安装'
    command -v systemctl >/dev/null || error '当前系统没有 systemd，请使用程序的 --config 参数独立运行'
    [[ -d /run/systemd/system ]] || error '当前系统没有运行 systemd'
fi

prompt() {
    local label=$1 default=${2:-} value
    while true; do
        printf '%s' "$label" >&2
        [[ -z $default ]] || printf ' [%s]' "$default" >&2
        printf ': ' >&2
        IFS= read -r value || error '配置输入已结束'
        value=${value:-$default}
        if [[ -n $value && $value != *$'\r'* && $value != *$'\n'* ]]; then printf '%s' "$value"; return; fi
        echo '此项不能为空，请重新输入。' >&2
    done
}
ask_port() {
    local value
    while true; do
        value=$(prompt "$1" "$2")
        if [[ $value =~ ^[0-9]{1,5}$ ]] && ((10#$value >= 1 && 10#$value <= 65535)); then
            printf '%d' "$((10#$value))"; return
        fi
        echo '端口必须是 1-65535 之间的整数。' >&2
    done
}
ask_uuid() {
    local value
    while true; do
        value=$(prompt "$1" "${2:-}")
        if [[ $value =~ ^[0-9a-fA-F]{8}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{12}$ ]]; then
            printf '%s' "${value,,}"; return
        fi
        echo 'UUID 格式错误，请重新输入。' >&2
    done
}
ask_service() {
    local value
    while true; do
        value=$(prompt 'gRPC serviceName（两端一致）' "$1")
        if [[ $value =~ ^[a-zA-Z0-9_.~-]+$ ]]; then printf '%s' "$value"; return; fi
        echo '仅允许字母、数字、点、下划线、短横线和 ~。' >&2
    done
}
ask_host() {
    local value
    while true; do
        value=$(prompt "$1" "${2:-}")
        # Accept DNS names and unbracketed IPv4/IPv6 addresses.
        if [[ $value =~ ^[a-zA-Z0-9_.:-]+$ ]]; then printf '%s' "$value"; return; fi
        echo '请输入域名或 IP 地址（IPv6 不加方括号）。' >&2
    done
}
ask_file() {
    local value
    while true; do
        value=$(prompt "$1" "${2:-}")
        if [[ -f $value && -r $value ]]; then realpath -s "$value"; return; fi
        echo '文件不存在或不可读，请重新输入。' >&2
    done
}
apt_install() {
    command -v apt-get >/dev/null || error "请先手动安装依赖: $*"
    apt-get update
    DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends "$@"
}
ensure_binary() {
    local candidate
    for candidate in "$root_dir/dist/vless-linux-$arch/vless" "$root_dir/vless"; do
        if [[ -x $candidate ]] && [[ $(od -An -tu2 -j18 -N2 "$candidate" | tr -d '[:space:]') == "$elf_machine" ]] &&
            "$candidate" --help >/dev/null 2>&1; then
            binary=$candidate
            return
        fi
    done
    [[ -f $root_dir/scripts/build-release.sh ]] || error "发布包没有适用于 $arch 的可执行文件。请使用对应架构的发布包或源码。"
    if ! command -v g++ >/dev/null || ! command -v readelf >/dev/null ||
        ! [[ -f $(g++ -print-file-name=libzstd.a) || -n ${CONDA_PREFIX:-} && -f $CONDA_PREFIX/lib/libzstd.a ]] ||
        ! [[ -f $(g++ -print-file-name=libssl.a) && -f $(g++ -print-file-name=libcrypto.a) && -f $(g++ -print-file-name=libz.a) ]] ||
        ! { [[ -f /usr/include/nghttp2/nghttp2.h && -f /usr/include/openssl/ssl.h ]] ||
            [[ -n ${CONDA_PREFIX:-} && -f $CONDA_PREFIX/include/nghttp2/nghttp2.h && -f /usr/include/openssl/ssl.h ]]; }; then
        $dry_run && error '缺少编译依赖，请先构建程序再执行 dry-run'
        apt_install g++ binutils pkg-config libssl-dev libnghttp2-dev zlib1g-dev libzstd-dev ca-certificates
    fi
    bash "$root_dir/scripts/build-release.sh" "$arch"
    binary="$root_dir/dist/vless-linux-$arch/vless"
    "$binary" --help >/dev/null || error '编译结果无法运行'
}

if [[ -z $mode ]]; then
    echo '1. 部署 VLESS 服务端'
    echo '2. 部署 SOCKS5 客户端'
    choice=$(prompt '请选择运行模式' 1)
    case $choice in 1|server) mode=server ;; 2|client) mode=client ;; *) error '请选择 1 或 2' ;; esac
fi
[[ $mode == server || $mode == client ]] || error 'mode 必须为 server 或 client'
config_path="$config_dir/$mode.conf"
existing() {
    local value=
    if [[ -r $config_path ]]; then
        value=$(awk -F= -v key="$1" '$1 == key { print substr($0, length(key)+2); exit }' "$config_path")
    fi
    printf '%s' "${value:-${2:-}}"
}

echo "检测架构: $arch，运行模式: $mode"
ensure_binary
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
config="$work/$mode.conf"
cert_mode=
cert=
key=
ca=
if [[ $mode == server ]]; then
    listen_host=$(ask_host '监听 IP' "$(existing listen_host 0.0.0.0)")
    listen_port=$(ask_port '监听端口' "$(existing listen_port 8443)")
    public_host=$(ask_host '客户端连接的公共域名或 IP')
    tls_name=$(ask_host 'TLS 证书域名/SNI' "$public_host")
    uuid=$(ask_uuid 'VLESS UUID（回车使用默认值）' "$(existing uuid "$(cat /proc/sys/kernel/random/uuid)")")
    service=$(ask_service "$(existing service tunnel)")
    echo 'TLS 证书方式: 1. 使用已有 PEM 证书  2. Certbot 申请域名证书  3. 生成自签名测试证书'
    cert_mode=$(prompt '请选择证书方式' 1)
    case $cert_mode in
        1)
            cert=$(ask_file '证书链 fullchain.pem 路径' "$(existing certificate)")
            key=$(ask_file '私钥 privkey.pem 路径' "$(existing key)")
            ;;
        2)
            [[ $tls_name =~ ^[a-zA-Z0-9][a-zA-Z0-9.-]*\.[a-zA-Z]{2,}$ ]] || error 'Certbot 模式需要有效域名'
            email=$(prompt 'Let’s Encrypt 账户邮箱')
            cert="/etc/letsencrypt/live/$tls_name/fullchain.pem"
            key="/etc/letsencrypt/live/$tls_name/privkey.pem"
            if ! $dry_run; then
                command -v certbot >/dev/null || apt_install certbot
                echo '请确认域名 DNS 已指向本机，TCP 80 端口可供 Certbot 使用。'
                certbot certonly --standalone --non-interactive --agree-tos --email "$email" \
                    --keep-until-expiring --cert-name "$tls_name" -d "$tls_name"
            fi
            ;;
        3)
            command -v openssl >/dev/null || { $dry_run && error '缺少 openssl 命令'; apt_install openssl; }
            cert="$config_dir/tls/cert.pem"
            key="$config_dir/tls/key.pem"
            san_type=DNS
            if [[ $tls_name == *:* || $tls_name =~ ^[0-9]+\.[0-9]+\.[0-9]+\.[0-9]+$ ]]; then san_type=IP; fi
            openssl req -x509 -newkey rsa:2048 -nodes -days 365 \
                -subj "/CN=$tls_name" -addext "subjectAltName=$san_type:$tls_name" \
                -keyout "$work/key.pem" -out "$work/cert.pem" >/dev/null 2>&1
            ;;
        *) error '请选择证书方式 1、2 或 3' ;;
    esac
    cat > "$config" <<CONFIG
mode=server
listen_host=$listen_host
listen_port=$listen_port
uuid=$uuid
service=$service
certificate=$cert
key=$key
CONFIG
    if [[ $cert_mode == 3 ]]; then
        sed "s|^certificate=.*|certificate=$work/cert.pem|;s|^key=.*|key=$work/key.pem|" "$config" > "$work/check.conf"
        "$binary" --check-config "$work/check.conf"
        check_cert=$work/cert.pem
    elif [[ $cert_mode != 2 ]] || ! $dry_run; then
        "$binary" --check-config "$config"
        check_cert=$cert
    else
        echo 'dry-run: Certbot 未申请证书，跳过证书文件校验。'
        check_cert=
    fi
    if [[ -n $check_cert ]]; then
        command -v openssl >/dev/null || { $dry_run && error '缺少 openssl 命令'; apt_install openssl; }
        if [[ $tls_name == *:* || $tls_name =~ ^[0-9]+\.[0-9]+\.[0-9]+\.[0-9]+$ ]]; then
            openssl x509 -in "$check_cert" -noout -checkip "$tls_name" || error 'TLS 证书与配置的 IP 不匹配'
        else
            openssl x509 -in "$check_cert" -noout -checkhost "$tls_name" || error 'TLS 证书与配置的域名不匹配'
        fi
        openssl x509 -in "$check_cert" -noout -checkend 0 || error 'TLS 证书已过期'
    fi
else
    listen_host=$(ask_host '本地 SOCKS5 监听 IP' "$(existing listen_host 127.0.0.1)")
    listen_port=$(ask_port '本地 SOCKS5 端口' "$(existing listen_port 1080)")
    public_host=$(ask_host '远端服务端地址或域名' "$(existing server_host)")
    server_port=$(ask_port '远端服务端端口' "$(existing server_port 8443)")
    uuid=$(ask_uuid '服务端 VLESS UUID' "$(existing uuid)")
    service=$(ask_service "$(existing service tunnel)")
    tls_name=$(ask_host 'TLS 证书域名/SNI' "$(existing tls_name "$public_host")")
    ca_choice=$(prompt 'CA 证书（system 使用系统信任库，或输入 PEM 路径）' "$(existing ca system)")
    if [[ $ca_choice != system ]]; then
        [[ -f $ca_choice && -r $ca_choice ]] || error 'CA 证书文件不存在或不可读'
        ca=$(realpath -s "$ca_choice")
    fi
    cat > "$config" <<CONFIG
mode=client
listen_host=$listen_host
listen_port=$listen_port
server_host=$public_host
server_port=$server_port
uuid=$uuid
service=$service
tls_name=$tls_name
ca=$ca
CONFIG
    "$binary" --check-config "$config"
fi

if $dry_run; then
    echo '配置预览（未安装服务）'
    cat "$config"
    [[ $mode != server ]] || printf '客户端连接地址: %s:%s\nTLS SNI: %s\n' "$public_host" "$listen_port" "$tls_name"
    exit 0
fi

install -d -m 0755 "$install_dir" "$install_dir/lib"
install -d -m 0700 "$config_dir"
# Replace executable via a temporary file so an active service may be updated.
install -m 0755 "$binary" "$install_dir/vless.new"
mv -f "$install_dir/vless.new" "$install_dir/vless"
if [[ -f $(dirname "$binary")/lib/libnghttp2.so.14 ]]; then
    install -m 0644 "$(dirname "$binary")/lib/libnghttp2.so.14" "$install_dir/lib/libnghttp2.so.14.new"
    mv -f "$install_dir/lib/libnghttp2.so.14.new" "$install_dir/lib/libnghttp2.so.14"
fi
if [[ $cert_mode == 3 ]]; then
    install -d -m 0700 "$config_dir/tls"
    install -m 0644 "$work/cert.pem" "$cert"
    install -m 0600 "$work/key.pem" "$key"
fi
if [[ -f $config_path ]]; then install -m 0600 "$config_path" "$config_path.bak"; fi
install -m 0600 "$config" "$config_path.new"
mv -f "$config_path.new" "$config_path"
"$install_dir/vless" --check-config "$config_path"

unit="vless-$mode.service"
cat > "/etc/systemd/system/$unit" <<UNIT
[Unit]
Description=VLESS gRPC TLS $mode
After=network-online.target
Wants=network-online.target

[Service]
Type=simple
ExecStart=$install_dir/vless --config $config_path
Restart=on-failure
RestartSec=3
NoNewPrivileges=true
LimitNOFILE=65536

[Install]
WantedBy=multi-user.target
UNIT
if [[ $cert_mode == 2 ]]; then
    hook_dir=/etc/letsencrypt/renewal-hooks/deploy
    install -d "$hook_dir"
    printf '#!/bin/sh\nsystemctl try-restart vless-server.service\n' > "$hook_dir/vless-server.sh"
    chmod 0755 "$hook_dir/vless-server.sh"
fi
systemctl daemon-reload
systemctl enable "$unit"
systemctl restart "$unit"
sleep 1
if ! systemctl is-active --quiet "$unit"; then
    journalctl -u "$unit" -n 25 --no-pager >&2 || true
    error '服务未成功启动，请检查端口和配置'
fi

echo "部署成功，配置文件: $config_path"
echo "查看状态: systemctl status $unit"
echo "查看日志: journalctl -u $unit -f"
if [[ $mode == server ]]; then
    link_host=$public_host
    [[ $link_host != *:* ]] || link_host="[$link_host]"
    printf '\nVLESS 连接参数（请保存）\n服务器: %s\n端口: %s\nUUID: %s\ngRPC serviceName: %s\nTLS SNI: %s\n' "$public_host" "$listen_port" "$uuid" "$service" "$tls_name"
    printf 'vless://%s@%s:%s?encryption=none&security=tls&sni=%s&alpn=h2&type=grpc&serviceName=%s&mode=gun#vless\n' "$uuid" "$link_host" "$listen_port" "$tls_name" "$service"
    echo "请在防火墙或云服务器安全组中开放 TCP $listen_port。"
    if [[ $cert_mode == 3 ]]; then echo "请将自签名证书 $cert 拷贝到客户端，并将其作为 CA 证书使用。"; fi
else
    echo "SOCKS5 代理: $listen_host:$listen_port"
    echo "测试: curl --proxy socks5h://$listen_host:$listen_port https://example.com/"
fi
