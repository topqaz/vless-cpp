#include "tunnel.hpp"
#include "config.hpp"
#include <unistd.h>
#include <atomic>
#include <csignal>
#include <iostream>
#include <stdexcept>
#include <thread>

int main(int argc, char** argv) {
    using namespace vless;
    std::signal(SIGPIPE, SIG_IGN);
    if (argc == 2 && std::string(argv[1]) == "--help") { print_usage(argv[0]); return 0; }
    try {
        const std::string command = argc > 1 ? argv[1] : "";
        const bool check_only = command == "--check-config";
        Settings config;
        if ((command == "--config" || check_only) && argc == 3) {
            config = read_settings(argv[2]);
        } else if ((command == "--interactive" || command == "server" || command == "client") && argc == 2) {
            config = prompt_settings(command == "--interactive" ? "" : command);
        } else if (argc == 1) {
            if (!isatty(STDIN_FILENO)) { print_usage(argv[0]); return 1; }
            config = prompt_settings();
        } else {
            config = positional_settings(argc, argv);
        }
        const bool server = config.server;
        const std::string mode = server ? "server" : "client";
        const auto& listen = config.listen;
        const auto& uuid = config.uuid;
        const auto& path = config.path;
        const auto& upstream = config.upstream;
        const auto& hostname = config.hostname;
        auto context = server ? server_context(config.certificate, config.key) : client_context(config.ca);
        if (check_only) { std::cout << "配置校验通过 (" << mode << ")\n"; return 0; }
        auto ctx = std::shared_ptr<SSL_CTX>(std::move(context));
        auto listener = listen_tcp(listen);
        std::cout << mode << " listening on " << listen.host << ':' << listen.port << " (" << path << ")" << std::endl;
        auto active = std::make_shared<std::atomic<unsigned>>(0);
        for (;;) {
            auto peer = accept_tcp(listener.get());
            if (active->load() >= 128) continue;
            ++*active;
            try {
                std::thread([server, ctx, uuid, path, upstream, hostname, active, socket = std::move(peer)]() mutable {
                    try {
                        if (server) {
                            auto tls = tls_handshake(ctx.get(), socket.get(), true);
                            run_server_tunnel(tls.get(), socket.get(), uuid, path);
                            SSL_shutdown(tls.get());
                        } else {
                            auto destination = socks_request(socket.get());
                            Socket transport;
                            Tls tls(nullptr, SSL_free);
                            try {
                                transport = connect_tcp(upstream);
                                tls = tls_handshake(ctx.get(), transport.get(), false, hostname);
                            } catch (...) {
                                socks_reply(socket.get(), 5);
                                throw;
                            }
                            run_client_tunnel(tls.get(), transport.get(), uuid, path, make_authority(upstream, hostname), std::move(socket), destination);
                            SSL_shutdown(tls.get());
                        }
                    } catch (const std::exception& error) {
                        std::cerr << "connection: " << error.what() << '\n';
                    }
                    --*active;
                }).detach();
            } catch (...) {
                --*active;
                throw;
            }
        }
    } catch (const std::exception& error) {
        std::cerr << "error: " << error.what() << '\n';
        return 1;
    }
}
