#pragma once
#include "protocol.hpp"
#include <openssl/ssl.h>
#include <memory>
#include <string>

namespace vless {
class Socket {
public:
    explicit Socket(int fd = -1) : fd_(fd) {}
    ~Socket();
    Socket(Socket&& other) noexcept;
    Socket& operator=(Socket&& other) noexcept;
    Socket(const Socket&) = delete;
    Socket& operator=(const Socket&) = delete;
    int get() const { return fd_; }
    explicit operator bool() const { return fd_ >= 0; }
private:
    int fd_;
};
using TlsContext = std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)>;
using Tls = std::unique_ptr<SSL, decltype(&SSL_free)>;

Socket listen_tcp(const Destination& address);
Socket connect_tcp(const Destination& address);
Socket accept_tcp(int listener);
void wait_socket(int fd, short events);
void send_all(int fd, const uint8_t* bytes, size_t size);
Destination socks_request(int fd);
void socks_reply(int fd, uint8_t code);
TlsContext server_context(const std::string& cert, const std::string& key);
TlsContext client_context(const std::string& ca);
Tls tls_handshake(SSL_CTX* context, int fd, bool server, const std::string& hostname = {});
} // namespace vless
