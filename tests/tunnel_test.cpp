#include "tunnel.hpp"
#include <sys/socket.h>
#include <poll.h>
#include <unistd.h>
#include <csignal>
#include <future>
#include <iostream>
#include <stdexcept>
#include <array>

using namespace vless;
std::array<Socket, 2> pair() {
    int fds[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, fds))
        throw std::runtime_error("socketpair failed");
    return {Socket(fds[0]), Socket(fds[1])};
}
Bytes read_data(int fd, size_t limit, bool expect_eof) {
    Bytes result;
    uint8_t buffer[8192];
    for (;;) {
        auto n = read(fd, buffer, sizeof(buffer));
        if (n == 0) return result;
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) { wait_socket(fd, POLLIN); continue; }
            if (errno == EINTR) continue;
            throw std::runtime_error("test recv failed");
        }
        result.insert(result.end(), buffer, buffer + n);
        if (result.size() > limit) throw std::runtime_error("unexpected amount of data");
        if (result.size() == limit && !expect_eof) return result;
    }
}
int main(int argc, char** argv) {
    if (argc != 3) return 1;
    std::signal(SIGPIPE, SIG_IGN);
    auto probe = pair();
    const bool half_close = shutdown(probe[0].get(), SHUT_WR) == 0;
    auto server_ctx = server_context(argv[1], argv[2]);
    auto client_ctx = client_context(argv[1]);
    {
        auto mismatch = pair();
        auto handshake_server = std::async(std::launch::async, [&] {
            try { tls_handshake(server_ctx.get(), mismatch[0].get(), true); }
            catch (const std::exception&) { return; }
            throw std::runtime_error("server accepted failed TLS handshake");
        });
        bool rejected = false;
        try { tls_handshake(client_ctx.get(), mismatch[1].get(), false, "invalid.example"); }
        catch (const std::exception&) { rejected = true; }
        handshake_server.get();
        if (!rejected) throw std::runtime_error("TLS hostname mismatch accepted");
        std::cout << "TLS hostname validation passed\n";
    }
    {
        auto socks = pair();
        const Bytes request{5, 1, 0, 5, 1, 0, 3, 3, 'a', '.', 'b', 1, 187};
        send_all(socks[1].get(), request.data(), request.size());
        const auto dest = socks_request(socks[0].get());
        if (dest.host != "a.b" || dest.port != 443 || read_data(socks[1].get(), 2, false) != Bytes({5, 0}))
            throw std::runtime_error("SOCKS handshake mismatch");
        std::cout << "SOCKS5 handshake passed\n";
    }
    const auto uuid = parse_uuid("12345678-1234-4234-8234-123456789abc");
    auto transport = pair();
    auto local = pair();
    auto target = pair();
    auto server = std::async(std::launch::async, [&, fd = std::move(transport[0]), peer = std::move(target[0])]() mutable {
        auto tls = tls_handshake(server_ctx.get(), fd.get(), true);
        run_server_tunnel(tls.get(), fd.get(), uuid, "/test/Tun", [&](const Destination& dest) {
            if (dest.host != "example.com" || dest.port != 443) throw std::runtime_error("unexpected destination");
            return std::move(peer);
        });
        SSL_shutdown(tls.get());
    });
    auto client = std::async(std::launch::async, [&, fd = std::move(transport[1]), peer = std::move(local[0])]() mutable {
        auto tls = tls_handshake(client_ctx.get(), fd.get(), false, "localhost");
        run_client_tunnel(tls.get(), fd.get(), uuid, "/test/Tun", "localhost", std::move(peer), {"example.com", 443});
        SSL_shutdown(tls.get());
    });
    Bytes payload(1024 * 1024);
    for (size_t i = 0; i < payload.size(); ++i) payload[i] = static_cast<uint8_t>(i * 17);
    auto remote = std::async(std::launch::async, [&] {
        const auto received = read_data(target[1].get(), payload.size(), half_close);
        if (received != payload) throw std::runtime_error("upload mismatch");
        send_all(target[1].get(), payload.data(), payload.size());
        if (half_close) shutdown(target[1].get(), SHUT_WR);
        else target[1] = Socket();
    });
    send_all(local[1].get(), payload.data(), payload.size());
    if (half_close) shutdown(local[1].get(), SHUT_WR);
    const auto reply = read_data(local[1].get(), payload.size() + 10, half_close);
    if (!half_close) local[1] = Socket();
    const Bytes socks_reply{5, 0, 0, 1, 0, 0, 0, 0, 0, 0};
    if (reply.size() != payload.size() + 10 || !std::equal(socks_reply.begin(), socks_reply.end(), reply.begin()) ||
        !std::equal(payload.begin(), payload.end(), reply.begin() + 10)) throw std::runtime_error("download mismatch");
    remote.get(); client.get(); server.get();
    std::cout << "TLS/HTTP2/gRPC/VLESS 1 MiB bidirectional test passed\n";
    if (!half_close) std::cout << "Half-close test unavailable in this environment\n";
}
