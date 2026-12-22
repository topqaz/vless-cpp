#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace vless {
using Bytes = std::vector<uint8_t>;
using Uuid = std::array<uint8_t, 16>;
constexpr size_t max_message = 4 * 1024 * 1024;

struct Destination {
    std::string host;
    uint16_t port;
};

class Buffer {
public:
    size_t size() const { return bytes_.size() - offset_; }
    bool empty() const { return size() == 0; }
    const uint8_t* data() const { return bytes_.data() + offset_; }
    void append(const uint8_t* data, size_t size);
    void append(const Bytes& bytes) { append(bytes.data(), bytes.size()); }
    void consume(size_t size);
    void clear() { bytes_.clear(); offset_ = 0; }
private:
    Bytes bytes_;
    size_t offset_ = 0;
};

Uuid parse_uuid(const std::string& value);
Bytes request_header(const Uuid& uuid, const Destination& destination);
std::optional<Destination> parse_request(Buffer& buffer, const Uuid& uuid);
bool parse_response(Buffer& buffer);
Bytes grpc_frame(const uint8_t* data, size_t length);
std::optional<Bytes> read_grpc_frame(Buffer& buffer);
} // namespace vless
