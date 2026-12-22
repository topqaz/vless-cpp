#include "config.hpp"
#include <openssl/rand.h>
#include <array>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <map>
#include <sstream>
#include <stdexcept>

namespace vless {
namespace {
using Values = std::map<std::string, std::string>;
uint16_t port(const std::string& value) {
    if (value.empty() || value.find_first_not_of("0123456789") != std::string::npos)
        throw std::runtime_error("端口必须是 1-65535 之间的整数");
    const auto number = std::stoul(value);
    if (number == 0 || number > 65535) throw std::runtime_error("端口必须是 1-65535 之间的整数");
    return static_cast<uint16_t>(number);
}
std::string service_path(const std::string& name) {
    if (name.empty() || name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_.~") != std::string::npos)
        throw std::runtime_error("service 只能包含字母、数字、-、_、.、~");
    return "/" + name + "/Tun";
}
std::string trim(const std::string& value) {
    const auto start = value.find_first_not_of(" \t\r\n");
    if (start == std::string::npos) return {};
    return value.substr(start, value.find_last_not_of(" \t\r\n") - start + 1);
}
std::string take(Values& values, const std::string& key, const std::string& fallback = {}) {
    auto it = values.find(key);
    if (it == values.end()) return fallback;
    auto value = std::move(it->second);
    values.erase(it);
    return value;
}
std::string required(Values& values, const std::string& key) {
    auto value = take(values, key);
    if (value.empty()) throw std::runtime_error("缺少配置参数: " + key);
    return value;
}
Settings settings(Values values) {
    Settings result;
    const auto mode = required(values, "mode");
    if (mode != "server" && mode != "client") throw std::runtime_error("mode 必须是 server 或 client");
    result.server = mode == "server";
    result.listen.host = take(values, "listen_host", result.server ? "0.0.0.0" : "127.0.0.1");
    if (result.listen.host.empty()) throw std::runtime_error("listen_host 不能为空");
    result.listen.port = port(take(values, "listen_port", result.server ? "8443" : "1080"));
    result.uuid = parse_uuid(required(values, "uuid"));
    result.path = service_path(take(values, "service", "tunnel"));
    if (result.server) {
        result.certificate = required(values, "certificate");
        result.key = required(values, "key");
    } else {
        result.upstream.host = required(values, "server_host");
        result.upstream.port = port(take(values, "server_port", "8443"));
        const auto default_hostname = result.upstream.host;
        result.hostname = take(values, "tls_name", default_hostname);
        if (result.hostname.empty()) throw std::runtime_error("tls_name 不能为空");
        result.ca = take(values, "ca");
    }
    if (!values.empty()) throw std::runtime_error("未知或不适用于此模式的配置参数: " + values.begin()->first);
    return result;
}
std::string ask(const std::string& label, const std::string& fallback = {}) {
    for (;;) {
        std::cout << label;
        if (!fallback.empty()) std::cout << " [" << fallback << "]";
        std::cout << ": " << std::flush;
        std::string value;
        if (!std::getline(std::cin, value)) throw std::runtime_error("配置输入已结束");
        value = trim(value);
        if (!value.empty()) return value;
        if (!fallback.empty()) return fallback;
        std::cout << "此项不能为空，请重新输入。\n";
    }
}
std::string random_uuid() {
    Uuid bytes{};
    if (RAND_bytes(bytes.data(), bytes.size()) != 1) throw std::runtime_error("UUID 生成失败");
    bytes[6] = static_cast<uint8_t>((bytes[6] & 0x0f) | 0x40);
    bytes[8] = static_cast<uint8_t>((bytes[8] & 0x3f) | 0x80);
    std::ostringstream out;
    out << std::hex << std::setfill('0');
    for (size_t i = 0; i < bytes.size(); ++i) {
        if (i == 4 || i == 6 || i == 8 || i == 10) out << '-';
        out << std::setw(2) << static_cast<unsigned>(bytes[i]);
    }
    return out.str();
}
} // namespace

Settings positional_settings(int argc, char** argv) {
    const std::string mode = argc > 1 ? argv[1] : "";
    const bool server = mode == "server";
    if ((server && argc != 8) || (mode == "client" && argc != 9 && argc != 10) || (!server && mode != "client"))
        throw std::runtime_error("命令行参数不完整，请运行 --help");
    Values values{{"mode", mode}, {"listen_host", argv[2]}, {"listen_port", argv[3]}};
    if (server) {
        values.insert({{"uuid", argv[4]}, {"service", argv[5]}, {"certificate", argv[6]}, {"key", argv[7]}});
    } else {
        values.insert({{"server_host", argv[4]}, {"server_port", argv[5]}, {"uuid", argv[6]}, {"service", argv[7]}, {"tls_name", argv[8]}});
        if (argc == 10) values.emplace("ca", argv[9]);
    }
    return settings(std::move(values));
}
Settings read_settings(const std::string& filename) {
    std::ifstream input(filename);
    if (!input) throw std::runtime_error("无法读取配置文件: " + filename);
    Values values;
    std::string line;
    unsigned number = 0;
    while (std::getline(input, line)) {
        ++number;
        line = trim(line);
        if (line.empty() || line.front() == '#') continue;
        const auto separator = line.find('=');
        if (separator == std::string::npos) throw std::runtime_error("配置行缺少等号: " + std::to_string(number));
        const auto key = trim(line.substr(0, separator));
        const auto value = trim(line.substr(separator + 1));
        if (key.empty() || !values.emplace(key, value).second)
            throw std::runtime_error("空参数名或重复的配置参数: " + key);
    }
    if (input.bad()) throw std::runtime_error("读取配置文件失败: " + filename);
    return settings(std::move(values));
}
Settings prompt_settings(const std::string& mode) {
    Values values;
    values["mode"] = mode.empty() ? ask("运行模式 server/client", "server") : mode;
    while (values["mode"] != "server" && values["mode"] != "client") values["mode"] = ask("请输入 server 或 client", "server");
    const bool server = values["mode"] == "server";
    values["listen_host"] = ask("监听 IP", server ? "0.0.0.0" : "127.0.0.1");
    values["listen_port"] = ask("监听端口", server ? "8443" : "1080");
    if (!server) {
        values["server_host"] = ask("远端服务器地址或域名");
        values["server_port"] = ask("远端服务器端口", "8443");
    }
    values["uuid"] = server ? ask("VLESS UUID（回车生成）", random_uuid()) : ask("服务端 VLESS UUID");
    values["service"] = ask("gRPC serviceName", "tunnel");
    if (server) {
        values["certificate"] = ask("TLS 证书链路径", "fullchain.pem");
        values["key"] = ask("TLS 私钥路径", "privkey.pem");
        std::cout << "客户端 UUID: " << values["uuid"] << '\n';
    } else {
        values["tls_name"] = ask("TLS 证书域名/SNI", values["server_host"]);
        const auto ca = ask("CA 证书路径（system 使用系统信任库）", "system");
        if (ca != "system") values["ca"] = ca;
    }
    return settings(std::move(values));
}
std::string make_authority(const Destination& upstream, const std::string& hostname) {
    return (hostname.find(':') == std::string::npos ? hostname : "[" + hostname + "]") + ":" + std::to_string(upstream.port);
}
void print_usage(const char* executable) {
    std::cout << "VLESS + gRPC + TLS (Linux)\n"
              << "\n交互式配置:\n  " << executable << " --interactive\n  " << executable << " server\n  " << executable << " client\n"
              << "\n配置文件:\n  " << executable << " --config <config.conf>\n  " << executable << " --check-config <config.conf>\n"
              << "\n命令行参数:\n  " << executable << " server <listen-host> <listen-port> <uuid> <service> <cert.pem> <key.pem>\n"
              << "  " << executable << " client <listen-host> <listen-port> <server-host> <server-port> <uuid> <service> <tls-name> [ca.pem]\n"
              << "\n  listen-host / listen-port  本地监听地址和端口；服务端默认 0.0.0.0:8443，客户端默认 127.0.0.1:1080\n"
              << "  server-host / server-port  远端服务端地址和端口（默认 8443）\n"
              << "  uuid                       VLESS UUID，两端必须一致\n"
              << "  service                    gRPC serviceName，两端必须一致（默认 tunnel）\n"
              << "  cert.pem / key.pem          服务端证书链和私钥的 PEM 文件\n"
              << "  tls-name                   客户端用于 TLS 校验的证书域名或 IP\n"
              << "  ca.pem                     可选 CA 证书，省略时使用系统信任库\n"
              << "\n配置文件格式: key=value，每行一个参数，注释以 # 开头。\n";
}
} // namespace vless
