#include "net.hpp"
#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/tcp.h>
#include <openssl/err.h>
#include <openssl/x509v3.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#include <cerrno>
#include <cstring>
#include <stdexcept>

namespace vless {
Socket::~Socket() { if (fd_ >= 0) close(fd_); }
Socket::Socket(Socket&& other) noexcept : fd_(other.fd_) { other.fd_ = -1; }
Socket& Socket::operator=(Socket&& other) noexcept {
    if (this != &other) {
        if (fd_ >= 0) close(fd_);
        fd_ = other.fd_;
        other.fd_ = -1;
    }
    return *this;
}

namespace {
std::runtime_error net_error(const char* operation) {
    return std::runtime_error(std::string(operation) + ": " + std::strerror(errno));
}
std::runtime_error tls_error(const char* operation) {
    char message[256]{};
    const auto error = ERR_get_error();
    if (error) ERR_error_string_n(error, message, sizeof(message));
    return std::runtime_error(std::string(operation) + (error ? ": " + std::string(message) : " failed"));
}
using Addresses = std::unique_ptr<addrinfo, decltype(&freeaddrinfo)>;
Addresses resolve(const Destination& address, bool passive) {
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = passive ? AI_PASSIVE : 0;
    addrinfo* list = nullptr;
    int status = getaddrinfo(address.host.empty() ? nullptr : address.host.c_str(),
                             std::to_string(address.port).c_str(), &hints, &list);
    if (status) throw std::runtime_error(std::string("DNS resolution: ") + gai_strerror(status));
    return Addresses(list, freeaddrinfo);
}
void configure_tcp(int fd) {
    int enabled = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &enabled, sizeof(enabled));
    setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &enabled, sizeof(enabled));
}
void receive_all(int fd, uint8_t* bytes, size_t size) {
    while (size) {
        const auto count = read(fd, bytes, size);
        if (count == 0) throw std::runtime_error("socket closed during SOCKS handshake");
        if (count < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) { wait_socket(fd, POLLIN); continue; }
            throw net_error("recv");
        }
        bytes += count;
        size -= count;
    }
}
int select_h2(SSL*, const unsigned char** out, unsigned char* outlen,
              const unsigned char* in, unsigned int inlen, void*) {
    static const unsigned char protocols[] = {2, 'h', '2'};
    unsigned char* selected = nullptr;
    if (SSL_select_next_proto(&selected, outlen, protocols, sizeof(protocols), in, inlen) != OPENSSL_NPN_NEGOTIATED)
        return SSL_TLSEXT_ERR_ALERT_FATAL;
    *out = selected;
    return SSL_TLSEXT_ERR_OK;
}
TlsContext make_context(bool server) {
    TlsContext ctx(SSL_CTX_new(server ? TLS_server_method() : TLS_client_method()), SSL_CTX_free);
    if (!ctx || SSL_CTX_set_min_proto_version(ctx.get(), TLS1_2_VERSION) != 1)
        throw tls_error("create TLS context");
    SSL_CTX_set_mode(ctx.get(), SSL_MODE_ENABLE_PARTIAL_WRITE | SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);
    SSL_CTX_set_options(ctx.get(), SSL_OP_NO_COMPRESSION | SSL_OP_NO_RENEGOTIATION);
    return ctx;
}
} // namespace

void wait_socket(int fd, short events) {
    pollfd p{fd, events, 0};
    int result;
    do { result = poll(&p, 1, 10000); } while (result < 0 && errno == EINTR);
    if (result == 0) throw std::runtime_error("socket operation timed out");
    if (result < 0) throw net_error("poll");
    if (p.revents & POLLNVAL) throw std::runtime_error("invalid socket");
}
Socket listen_tcp(const Destination& address) {
    auto list = resolve(address, true);
    for (auto* p = list.get(); p; p = p->ai_next) {
        Socket socket_fd(socket(p->ai_family, SOCK_STREAM | SOCK_CLOEXEC, p->ai_protocol));
        if (!socket_fd) continue;
        int enabled = 1;
        setsockopt(socket_fd.get(), SOL_SOCKET, SO_REUSEADDR, &enabled, sizeof(enabled));
        if (bind(socket_fd.get(), p->ai_addr, p->ai_addrlen) == 0 && listen(socket_fd.get(), 128) == 0)
            return socket_fd;
    }
    throw net_error("listen");
}
Socket connect_tcp(const Destination& address) {
    auto list = resolve(address, false);
    for (auto* p = list.get(); p; p = p->ai_next) {
        Socket socket_fd(socket(p->ai_family, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, p->ai_protocol));
        if (!socket_fd) continue;
        configure_tcp(socket_fd.get());
        if (connect(socket_fd.get(), p->ai_addr, p->ai_addrlen) == 0) return socket_fd;
        if (errno != EINPROGRESS) continue;
        try { wait_socket(socket_fd.get(), POLLOUT); } catch (const std::exception&) { continue; }
        int error = 0;
        socklen_t length = sizeof(error);
        if (getsockopt(socket_fd.get(), SOL_SOCKET, SO_ERROR, &error, &length) == 0 && error == 0)
            return socket_fd;
    }
    throw std::runtime_error("unable to connect to destination");
}
Socket accept_tcp(int listener) {
    int fd;
    do { fd = accept4(listener, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC); } while (fd < 0 && errno == EINTR);
    if (fd < 0) throw net_error("accept");
    configure_tcp(fd);
    return Socket(fd);
}
void send_all(int fd, const uint8_t* bytes, size_t size) {
    while (size) {
        auto count = write(fd, bytes, size);
        if (count < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) { wait_socket(fd, POLLOUT); continue; }
            throw net_error("send");
        }
        if (count == 0) throw std::runtime_error("socket send returned zero");
        bytes += count;
        size -= count;
    }
}
Destination socks_request(int fd) {
    uint8_t greeting[2];
    receive_all(fd, greeting, sizeof(greeting));
    if (greeting[0] != 5) throw std::runtime_error("unsupported SOCKS version");
    Bytes methods(greeting[1]);
    receive_all(fd, methods.data(), methods.size());
    bool no_auth = false;
    for (auto method : methods) no_auth |= method == 0;
    const uint8_t selected[] = {5, static_cast<uint8_t>(no_auth ? 0 : 255)};
    send_all(fd, selected, sizeof(selected));
    if (!no_auth) throw std::runtime_error("no supported SOCKS authentication method");
    uint8_t header[4];
    receive_all(fd, header, sizeof(header));
    if (header[0] != 5 || header[2] != 0) { socks_reply(fd, 1); throw std::runtime_error("invalid SOCKS request"); }
    if (header[1] != 1) { socks_reply(fd, 7); throw std::runtime_error("only SOCKS CONNECT is supported"); }
    Destination destination{};
    if (header[3] == 3) {
        uint8_t size;
        receive_all(fd, &size, 1);
        destination.host.resize(size);
        receive_all(fd, reinterpret_cast<uint8_t*>(destination.host.data()), size);
    } else if (header[3] == 1 || header[3] == 4) {
        uint8_t bytes[16];
        receive_all(fd, bytes, header[3] == 1 ? 4 : 16);
        char address[INET6_ADDRSTRLEN];
        if (!inet_ntop(header[3] == 1 ? AF_INET : AF_INET6, bytes, address, sizeof(address)))
            throw net_error("inet_ntop");
        destination.host = address;
    } else {
        socks_reply(fd, 8);
        throw std::runtime_error("unsupported SOCKS address type");
    }
    uint8_t port[2];
    receive_all(fd, port, sizeof(port));
    destination.port = static_cast<uint16_t>((port[0] << 8) | port[1]);
    if (destination.host.empty() || destination.host.find('\0') != std::string::npos || !destination.port) {
        socks_reply(fd, 8);
        throw std::runtime_error("invalid SOCKS destination");
    }
    return destination;
}
void socks_reply(int fd, uint8_t code) {
    const uint8_t reply[] = {5, code, 0, 1, 0, 0, 0, 0, 0, 0};
    send_all(fd, reply, sizeof(reply));
}
TlsContext server_context(const std::string& cert, const std::string& key) {
    auto ctx = make_context(true);
    if (SSL_CTX_use_certificate_chain_file(ctx.get(), cert.c_str()) != 1 ||
        SSL_CTX_use_PrivateKey_file(ctx.get(), key.c_str(), SSL_FILETYPE_PEM) != 1 ||
        SSL_CTX_check_private_key(ctx.get()) != 1) throw tls_error("load server credentials");
    SSL_CTX_set_alpn_select_cb(ctx.get(), select_h2, nullptr);
    return ctx;
}
TlsContext client_context(const std::string& ca) {
    auto ctx = make_context(false);
    SSL_CTX_set_verify(ctx.get(), SSL_VERIFY_PEER, nullptr);
    const int ok = ca.empty() ? SSL_CTX_set_default_verify_paths(ctx.get()) :
                               SSL_CTX_load_verify_locations(ctx.get(), ca.c_str(), nullptr);
    if (ok != 1) throw tls_error("load CA certificates");
    return ctx;
}
Tls tls_handshake(SSL_CTX* context, int fd, bool server, const std::string& hostname) {
    Tls tls(SSL_new(context), SSL_free);
    if (!tls || SSL_set_fd(tls.get(), fd) != 1) throw tls_error("create TLS connection");
    if (!server) {
        const unsigned char protocols[] = {2, 'h', '2'};
        if (SSL_set_alpn_protos(tls.get(), protocols, sizeof(protocols)) != 0) throw tls_error("set ALPN");
        uint8_t ip[16];
        if (inet_pton(AF_INET, hostname.c_str(), ip) == 1 || inet_pton(AF_INET6, hostname.c_str(), ip) == 1) {
            if (X509_VERIFY_PARAM_set1_ip_asc(SSL_get0_param(tls.get()), hostname.c_str()) != 1)
                throw tls_error("set TLS IP verification");
        } else {
            if (hostname.empty() || SSL_set_tlsext_host_name(tls.get(), hostname.c_str()) != 1 ||
                SSL_set1_host(tls.get(), hostname.c_str()) != 1) throw tls_error("set TLS hostname");
        }
    }
    for (;;) {
        ERR_clear_error();
        int status = server ? SSL_accept(tls.get()) : SSL_connect(tls.get());
        if (status == 1) break;
        int error = SSL_get_error(tls.get(), status);
        if (error == SSL_ERROR_WANT_READ || error == SSL_ERROR_WANT_WRITE)
            wait_socket(fd, error == SSL_ERROR_WANT_READ ? POLLIN : POLLOUT);
        else throw tls_error("TLS handshake");
    }
    const unsigned char* selected = nullptr;
    unsigned int size = 0;
    SSL_get0_alpn_selected(tls.get(), &selected, &size);
    if (size != 2 || std::memcmp(selected, "h2", 2)) throw std::runtime_error("TLS peer did not negotiate HTTP/2");
    return tls;
}
} // namespace vless
