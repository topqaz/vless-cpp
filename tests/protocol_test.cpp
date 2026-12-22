#include "protocol.hpp"
#include <iostream>
#include <stdexcept>

using namespace vless;
void require(bool condition) { if (!condition) throw std::runtime_error("protocol assertion failed"); }
template<typename F> void rejects(F f) {
    try { f(); } catch (const std::exception&) { return; }
    throw std::runtime_error("invalid input accepted");
}
int main() {
    const auto uuid = parse_uuid("12345678-1234-4234-8234-123456789abc");
    require(uuid[0] == 0x12 && uuid[15] == 0xbc);
    rejects([] { parse_uuid("12345678-1234-4234-8234-123456789abz"); });
    for (const std::string host : {"example.com", "127.0.0.1", "2001:db8::1"}) {
        const auto request = request_header(uuid, {host, 443});
        Buffer input;
        for (size_t i = 0; i < request.size(); ++i) {
            input.append(&request[i], 1);
            const auto target = parse_request(input, uuid);
            if (i + 1 != request.size()) require(!target);
            else require(target && target->host == host && target->port == 443 && input.empty());
        }
    }
    const auto request = request_header(uuid, {"127.0.0.1", 443});
    require(request.size() == 26 && request[0] == 0 && request[17] == 0 && request[18] == 1 &&
            request[19] == 1 && request[20] == 187 && request[21] == 1);
    Buffer input;
    input.append(request);
    auto wrong = uuid; wrong[0] ^= 1;
    rejects([&] { parse_request(input, wrong); });
    auto invalid = request; invalid[18] = 2;
    input.clear(); input.append(invalid);
    rejects([&] { parse_request(input, uuid); });
    input.clear(); input.append(Bytes{0}); require(!parse_response(input));
    input.append(Bytes{0, 55}); require(parse_response(input)); require(input.size() == 1 && input.data()[0] == 55);
    const Bytes payload{1, 2, 3, 0, 255};
    const Bytes frame = grpc_frame(payload.data(), payload.size());
    require(frame == Bytes({0, 0, 0, 0, 7, 10, 5, 1, 2, 3, 0, 255}));
    input.clear();
    for (size_t i = 0; i < frame.size(); ++i) {
        input.append(&frame[i], 1);
        const auto decoded = read_grpc_frame(input);
        if (i + 1 != frame.size()) require(!decoded);
        else require(decoded && *decoded == payload && input.empty());
    }
    input.append(frame); input.append(frame);
    require(read_grpc_frame(input) == payload && read_grpc_frame(input) == payload && input.empty());
    input.append(Bytes{0, 0, 0, 0, 3, 10, 2, 1});
    rejects([&] { read_grpc_frame(input); });
    input.clear(); input.append(Bytes{1, 0, 0, 0, 0});
    rejects([&] { read_grpc_frame(input); });
    input.clear(); input.append(Bytes{0, 0, 64, 0, 1});
    rejects([&] { read_grpc_frame(input); });
    std::cout << "protocol tests passed\n";
}
