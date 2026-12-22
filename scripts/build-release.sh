#!/usr/bin/env bash
set -euo pipefail
script=$(realpath "${BASH_SOURCE[0]}")
cd "$(dirname "$script")/.."

architecture() {
    case "$1" in
        aarch64|arm64) echo arm64 ;;
        x86_64|amd64|x64) echo x64 ;;
        *) echo "不支持的架构: $1" >&2; return 1 ;;
    esac
}

native=$(architecture "$(uname -m)")
requested=${1:-$native}
if [[ $requested == --help ]]; then
    echo "用法: $0 [arm64|x64|all|source]"
    echo "本机架构直接编译，其他架构使用 Docker (需可访问 Debian 软件源)。"
    exit 0
fi
if [[ $requested == source ]]; then
    mkdir -p dist
    tar --transform='s|^|vless-source/|' -czf dist/vless-source.tar.gz \
        src tests scripts deploy.sh Makefile CMakeLists.txt README.md
    (cd dist && sha256sum vless-source.tar.gz > vless-source.tar.gz.sha256)
    echo '源码一键部署包: dist/vless-source.tar.gz'
    exit 0
fi
if [[ $requested == all ]]; then
    "$script" "$native"
    [[ $native == arm64 ]] && exec "$script" x64
    exec "$script" arm64
fi
arch=$(architecture "$requested")
if [[ $arch != "$native" ]]; then
    command -v docker >/dev/null || { echo "需要 Docker 或在 $arch Linux 主机上运行此脚本。" >&2; exit 1; }
    if ! docker info >/dev/null 2>&1; then
        echo "无法访问 Docker daemon，不能在 $native 主机上编译 $arch。请在 $arch 主机运行本脚本。" >&2
        exit 1
    fi
    platform=$arch
    [[ $arch == x64 ]] && platform=amd64
    docker run --rm --platform "linux/$platform" -v "$PWD:/src" -w /src debian:bookworm-slim \
        bash -ec 'apt-get update && apt-get install -y --no-install-recommends g++ binutils pkg-config libssl-dev libnghttp2-dev zlib1g-dev libzstd-dev ca-certificates && bash scripts/build-release.sh "$1"' _ "$arch"
    exit
fi

cxx=${CXX:-g++}
command -v "$cxx" >/dev/null || { echo "缺少 C++ 编译器，请安装 g++。" >&2; exit 1; }
command -v readelf >/dev/null || { echo "缺少 readelf，请安装 binutils。" >&2; exit 1; }

nghttp2_flags=()
nghttp2_library=${NGHTTP2_LIBRARY:-}
if command -v pkg-config >/dev/null && pkg-config --exists libnghttp2; then
    read -r -a nghttp2_flags <<< "$(pkg-config --cflags libnghttp2)"
    [[ -n $nghttp2_library ]] || nghttp2_library="$(pkg-config --variable=libdir libnghttp2)/libnghttp2.so"
elif [[ -n ${CONDA_PREFIX:-} && -f $CONDA_PREFIX/include/nghttp2/nghttp2.h ]]; then
    # Keep the system OpenSSL headers ahead of the Conda include directory.
    nghttp2_flags=(-idirafter "$CONDA_PREFIX/include")
fi
if [[ -z $nghttp2_library ]]; then
    nghttp2_library=$($cxx -print-file-name=libnghttp2.so.14)
    if [[ ! -f $nghttp2_library && -n ${CONDA_PREFIX:-} ]]; then nghttp2_library=$CONDA_PREFIX/lib/libnghttp2.so.14; fi
fi
[[ -f $nghttp2_library ]] || { echo "缺少 libnghttp2，请安装 libnghttp2-dev。" >&2; exit 1; }
static_library() {
    local path
    path=$($cxx -print-file-name="$1")
    if [[ ! -f $path && -n ${CONDA_PREFIX:-} ]]; then path=$CONDA_PREFIX/lib/$1; fi
    [[ -f $path ]] || { echo "缺少 $1，请安装 libssl-dev zlib1g-dev libzstd-dev。" >&2; return 1; }
    realpath "$path"
}
ssl_library=$(static_library libssl.a)
crypto_library=$(static_library libcrypto.a)
zlib_library=$(static_library libz.a)
zstd_library=$(static_library libzstd.a)

mkdir -p dist
stage=$(mktemp -d "$(pwd)/dist/.release-$arch.XXXXXX")
trap 'rm -rf "$stage"' EXIT
release="vless-linux-$arch"
mkdir -p "$stage/$release/lib"

# Statically link the C++ runtime and OpenSSL. Bundle the HTTP/2 shared library
# with a relative runtime search path to avoid requiring a Conda installation.
"$cxx" -O2 -DNDEBUG -std=c++17 -Wall -Wextra -Wpedantic -pthread \
    "${nghttp2_flags[@]}" src/config.cpp src/main.cpp src/net.cpp src/protocol.cpp src/tunnel.cpp \
    "$nghttp2_library" "$ssl_library" "$crypto_library" "$zlib_library" "$zstd_library" \
    -ldl -static-libstdc++ -static-libgcc -Wl,-rpath,'$ORIGIN/lib' \
    -o "$stage/$release/vless"
install -m 0644 "$nghttp2_library" "$stage/$release/lib/libnghttp2.so.14"
install -m 0755 deploy.sh "$stage/$release/deploy.sh"
install -m 0644 README.md "$stage/$release/README.md"
mkdir -p "$stage/$release/licenses"
for package in libssl-dev libnghttp2-14 zlib1g-dev libzstd-dev libzstd1 libstdc++-12-dev libstdc++-13-dev libstdc++-14-dev libgcc-12-dev libgcc-14-dev; do
    if [[ -r /usr/share/doc/$package/copyright ]]; then
        install -m 0644 "/usr/share/doc/$package/copyright" "$stage/$release/licenses/$package.txt"
    fi
done
if [[ -n ${CONDA_PREFIX:-} && $zstd_library == "$CONDA_PREFIX/"* ]]; then
    for license in "$CONDA_PREFIX"/pkgs/zstd-*/info/licenses/LICENSE; do
        [[ ! -f $license ]] || install -m 0644 "$license" "$stage/$release/licenses/conda-zstd.txt"
    done
fi
strip "$stage/$release/vless"
case "$arch" in
    arm64) machine='AArch64' ;;
    x64) machine='Advanced Micro Devices X86-64' ;;
esac
LC_ALL=C readelf -h "$stage/$release/vless" | grep -F "$machine" >/dev/null
"$stage/$release/vless" --help >/dev/null
install -d "dist/$release/lib" "dist/$release/licenses"
install -m 0755 "$stage/$release/vless" "$stage/$release/deploy.sh" "dist/$release/"
install -m 0644 "$stage/$release/README.md" "dist/$release/"
install -m 0644 "$stage/$release/lib/libnghttp2.so.14" "dist/$release/lib/"
cp -a "$stage/$release/licenses/." "dist/$release/licenses/"
tar -C "$stage" -czf "$stage/$release.tar.gz" "$release"
install -m 0644 "$stage/$release.tar.gz" "dist/$release.tar.gz"
(cd dist && sha256sum "$release.tar.gz" > "$release.tar.gz.sha256")
min_glibc=$(LC_ALL=C readelf --version-info "dist/$release/vless" | grep -oE 'GLIBC_[0-9]+\.[0-9]+' | sort -Vu | tail -1)
echo "编译完成: dist/$release.tar.gz (最低 $min_glibc)"
