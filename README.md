# C++ VLESS + gRPC + TLS

一个使用 C++17 实现的 Linux TCP 代理，包含 VLESS 服务端和本地 SOCKS5 客户端。传输层通过 OpenSSL 实现 TLS，通过 nghttp2 实现 HTTP/2，并使用与 Xray 普通 gRPC `Tun` 模式一致的 protobuf `Hunk` 消息和 gRPC 帧格式。

```text
应用程序                C++ 客户端                    C++ 服务端          目标网站
   │                      │                             │                 │
   └── SOCKS5 CONNECT ────►│── VLESS / gRPC / HTTP2 / TLS ─►│── TCP ─────────►│
                          │◄──────── 双向数据传输 ────────►│                 │
```

## 功能

- VLESS v0 请求、响应编解码，标准 UUID 认证。
- 支持 TCP CONNECT 及 IPv4、IPv6、域名地址，域名由服务端解析。
- HTTP/2 双向流、gRPC 消息边界和状态 trailers，服务端支持同一连接中的多个流。
- TLS 1.2 及以上，ALPN `h2`，客户端校验服务端证书链和主机名或 IP。
- SOCKS5 无认证本地入口、双向转发、TCP 半关闭及 HTTP/2 流量控制。

当前版本实现基础 TCP 代理。UDP、TUN 系统级 VPN、VLESS Mux、XTLS Vision、gRPC `TunMulti` 和压缩消息尚未实现。客户端每个 SOCKS5 CONNECT 建立一个 TLS 连接，SOCKS5 成功应答在外层 TLS 建立后发出，目标连接失败则关闭该流。默认支持 128 个并发传入连接、每个 HTTP/2 连接最多 64 个流和 5 分钟连接空闲超时。DNS 解析和远端 TCP 建连在所属连接线程中执行。

## 编译

Debian / Ubuntu：

```bash
sudo apt install g++ make pkg-config libssl-dev libnghttp2-dev openssl
make -j2
make test
```

亦可使用 CMake：

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j2
ctest --test-dir build --output-on-failure
```

Makefile 支持 Conda 环境内的 nghttp2 开发库，也可以通过 `NGHTTP2_CFLAGS` 和 `NGHTTP2_LIBS` 指定安装位置。

## ARM64 / x64 发布与一键部署

支持 64 位 Linux ARM64（`aarch64`）及 x64（`x86_64` / `amd64`）。发布程序静态链接 C++ 运行库、OpenSSL 及其压缩依赖，`lib/libnghttp2.so.14` 随包提供。程序仍依赖系统 glibc。GitHub Release 使用 Debian 12 构建，最低需要 glibc 2.36（例如 Debian 12 或 Ubuntu 24.04）。在其他系统上可用源码重新构建适配本机 glibc 的程序。

### 构建发布包

```bash
sudo apt install g++ binutils pkg-config libssl-dev libnghttp2-dev zlib1g-dev libzstd-dev ca-certificates
bash scripts/build-release.sh arm64
bash scripts/build-release.sh x64
bash scripts/build-release.sh all
```

在匹配架构的机器上直接编译；跨架构时脚本使用 Docker 的 `--platform` 参数在 Debian 12 容器中编译，主机需要可访问 Docker daemon、支持相应架构的容器（如 QEMU/binfmt），并能下载编译依赖。构建成功后生成 `dist/vless-linux-arm64.tar.gz` 或 `dist/vless-linux-x64.tar.gz` 及 SHA256 校验文件。

GitHub Actions 使用 ARM64 和 x64 原生运行器，在 Debian 12 容器中构建并测试两种架构的程序。构建成功后自动将压缩包与 SHA256 校验文件发布到 [GitHub Releases](https://github.com/topqaz/vless-cpp/releases)。首次推送发布 `v0.1.0`，后续可推送新的版本标签（例如 `v0.1.1`）或手动运行工作流发布。也可以将 `vless-source.tar.gz` 放到服务器上，通过部署脚本在本机安装编译依赖并构建。

### 远程服务器一键部署

在其他 Linux 服务器上复制并执行以下完整命令。命令自动识别 ARM64 / x64，下载最新 Release 发布包，校验 SHA256 并运行交互式部署脚本，无需先克隆仓库。

```bash
bash -c '
set -euo pipefail
case "$(uname -m)" in
  aarch64|arm64) arch=arm64 ;;
  x86_64|amd64) arch=x64 ;;
  *) echo "不支持的架构: $(uname -m)" >&2; exit 1 ;;
esac
work=$(mktemp -d)
trap "rm -rf -- \"\$work\"" EXIT
cd "$work"
package="vless-linux-$arch"
base="https://github.com/topqaz/vless-cpp/releases/latest/download"
curl -fsSL --retry 3 -O "$base/$package.tar.gz"
curl -fsSL --retry 3 -O "$base/$package.tar.gz.sha256"
sha256sum -c "$package.tar.gz.sha256"
tar -xzf "$package.tar.gz"
cd "$package"
if [[ $EUID -eq 0 ]]; then
  bash deploy.sh
else
  sudo bash deploy.sh
fi
'
```

服务器需要安装 `curl`、`tar` 和 `sha256sum`，并使用 systemd。执行后根据中文提示配置服务端或客户端、端口、UUID、gRPC serviceName 和 TLS 证书。已有证书请填写服务器上的绝对路径。

### 本地发布包部署

在 Debian / Ubuntu 等使用 systemd 的 Linux 服务器上，解压对应架构的发布包或源码包，然后执行：

```bash
# 使用 ARM64 发布包时
tar -xzf vless-linux-arm64.tar.gz
cd vless-linux-arm64
sudo bash deploy.sh
```

```bash
# 使用源码包时（ARM64 或 x64）
tar -xzf vless-source.tar.gz
cd vless-source
sudo bash deploy.sh
```

脚本自动识别架构，交互选择服务端或客户端，并提示填写以下项目。

- 服务端：监听 IP、端口、公共域名或 IP、UUID（默认随机生成）、gRPC serviceName、TLS 证书方式。
- 客户端：SOCKS5 监听 IP、端口、远端地址和端口、UUID、serviceName、TLS SNI、可选 CA 文件。
- TLS 证书：已有证书、通过 Certbot 申请域名证书，或生成自签名测试证书。Certbot 需要域名 DNS 解析到本机及可用 TCP 80 端口。

脚本将程序安装至 `/opt/vless`，配置保存至 `/etc/vless/server.conf` 或 `/etc/vless/client.conf`，旧配置备份为 `.bak`，并注册 `vless-server.service` 或 `vless-client.service`。服务端部署完成会输出 VLESS 连接参数和分享链接。

```bash
# 仅预演配置，不安装 systemd 服务
bash deploy.sh --mode server --dry-run
bash deploy.sh --mode client --dry-run

# 管理已安装服务
systemctl status vless-server
journalctl -u vless-server -f
sudo systemctl restart vless-server
```

### 程序参数提示及配置文件

直接执行 `./vless --interactive`（或 `./vless server`、`./vless client`）可交互输入参数。`./vless --help` 显示完整参数说明。

也可以保存以下配置为独立文件，通过 `--config` 启动。`--check-config` 校验参数及 TLS 证书文件，无需监听网络。

服务端 `server.conf`：

```ini
mode=server
listen_host=0.0.0.0
listen_port=8443
uuid=12345678-1234-4234-8234-123456789abc
service=tunnel
certificate=/path/to/fullchain.pem
key=/path/to/privkey.pem
```

客户端 `client.conf`：

```ini
mode=client
listen_host=127.0.0.1
listen_port=1080
server_host=vpn.example.com
server_port=8443
uuid=12345678-1234-4234-8234-123456789abc
service=tunnel
tls_name=vpn.example.com
# 可选：自签名证书路径（省略时使用系统 CA）
# ca=/path/to/cert.pem
```

```bash
./vless --check-config server.conf
./vless --config server.conf
```

## 本地运行示例

生成测试 UUID 与自签名证书。在两个终端中使用相同 UUID 和 service。以下证书仅用于本地测试。

```bash
cat /proc/sys/kernel/random/uuid
openssl req -x509 -newkey rsa:2048 -nodes -days 7 \
  -keyout key.pem -out cert.pem \
  -subj /CN=localhost -addext 'subjectAltName=DNS:localhost'
```

服务端（将示例 UUID 换成刚生成的值）：

```bash
./vless server 127.0.0.1 8443 12345678-1234-4234-8234-123456789abc tunnel cert.pem key.pem
```

客户端：

```bash
./vless client 127.0.0.1 1080 127.0.0.1 8443 12345678-1234-4234-8234-123456789abc tunnel localhost cert.pem
```

通过代理访问网站：

```bash
curl --proxy socks5h://127.0.0.1:1080 https://example.com/
```

## 远程运行

在服务器上使用有效的域名证书和私钥，证书文件应包含完整的证书链。开放对应 TCP 端口。

```bash
./vless server 0.0.0.0 8443 <UUID> tunnel /path/to/fullchain.pem /path/to/privkey.pem
```

客户端使用域名作为 TLS 主机名；省略最后的 CA 文件参数时使用系统信任库。SOCKS5 入口建议绑定回环地址。

```bash
./vless client 127.0.0.1 1080 vpn.example.com 8443 <UUID> tunnel vpn.example.com
```

## Xray 连接参数

可按以下参数配置 Xray 或支持 VLESS + gRPC + TLS 的客户端。项目实现了对应的协议格式，尚未在本环境中完成与 Xray 二进制的实际互通验证。

| 参数 | 值 |
| --- | --- |
| 服务器 | `vpn.example.com` |
| 端口 | `8443` |
| UUID | 与服务端相同 |
| 协议 | VLESS |
| encryption | `none` |
| flow | 留空 |
| network | `grpc` |
| serviceName | `tunnel` |
| multiMode | `false` |
| security | `tls` |
| SNI | `vpn.example.com` |
| ALPN | `h2` |
| gRPC 路径 | `/tunnel/Tun` |

Xray 客户端 outbound 示例：

```json
{
  "protocol": "vless",
  "settings": {
    "vnext": [{
      "address": "vpn.example.com",
      "port": 8443,
      "users": [{"id": "12345678-1234-4234-8234-123456789abc", "encryption": "none"}]
    }]
  },
  "streamSettings": {
    "network": "grpc",
    "security": "tls",
    "tlsSettings": {"serverName": "vpn.example.com", "alpn": ["h2"]},
    "grpcSettings": {"serviceName": "tunnel", "multiMode": false}
  }
}
```

## 测试

`make test` 验证 VLESS 编解码、错误 UUID、gRPC 分片和无效消息。集成测试通过 Unix socketpair 建立真实 TLS/HTTP2 隧道，验证 SOCKS5 握手、TLS 主机名校验以及双向各 1 MiB 数据传输。如果运行环境允许 `shutdown(SHUT_WR)`，还会验证半关闭。

## 源码结构

| 文件 | 内容 |
| --- | --- |
| `src/main.cpp` | 命令行、服务端和客户端入口 |
| `src/config.cpp` | 参数提示、交互式配置、配置文件解析 |
| `deploy.sh` | 自动识别架构、TLS 证书配置和 systemd 部署 |
| `scripts/build-release.sh` | 多架构发布构建和源码打包 |
| `src/protocol.cpp` | VLESS 与 protobuf/gRPC 编解码 |
| `src/net.cpp` | TCP、SOCKS5、TLS 连接管理 |
| `src/tunnel.cpp` | HTTP/2 连接、gRPC 流、双向转发 |

协议参考：[Xray VLESS 编码](https://github.com/XTLS/Xray-core/blob/main/proxy/vless/encoding/encoding.go)、[Xray gRPC 消息](https://github.com/XTLS/Xray-core/blob/main/transport/internet/grpc/encoding/stream.proto)、[gRPC over HTTP/2](https://github.com/grpc/grpc/blob/master/doc/PROTOCOL-HTTP2.md)。
