#pragma once
#include "net.hpp"
#include <functional>

namespace vless {
using Connector = std::function<Socket(const Destination&)>;
void run_server_tunnel(SSL* tls, int fd, const Uuid& uuid, const std::string& path,
                       Connector connector = connect_tcp);
void run_client_tunnel(SSL* tls, int fd, const Uuid& uuid, const std::string& path,
                       const std::string& authority, Socket local, const Destination& target);
} // namespace vless
