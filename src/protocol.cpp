#include "protocol.hpp"

#include <arpa/inet.h>
#include <openssl/crypto.h>
#include <algorithm>
#include <stdexcept>

namespace vless {
void Buffer::append(const uint8_t* data, size_t length) {
    if (!length) return;
    if (offset_ && (offset_ >= bytes_.size() / 2 || offset_ >= 65536)) {
        bytes_.erase(bytes_.begin(), bytes_.begin() + offset_);
        offset_ = 0;
    }
    bytes_.insert(bytes_.end(), data, data + length);
}

void Buffer::consume(size_t length) {
    if (length > size()) throw std::logic_error("buffer underflow");
    offset_ += length;
    if (empty()) clear();
}

Uuid parse_uuid(const std::string& value) {
    if (value.size() != 36) throw std::runtime_error("UUID must have 36 characters");
    Uuid uuid{};
    size_t index = 0;
    auto hex = [](char c) -> unsigned {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        throw std::runtime_error("invalid UUID");
    };
    for (size_t i = 0; i < value.size();) {
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (value[i++] != '-') throw std::runtime_error("invalid UUID separator");
        } else {
            uuid[index++] = static_cast<uint8_t>((hex(value[i]) << 4) | hex(value[i + 1]));
            i += 2;
        }
    }
    return uuid;
}

Bytes request_header(const Uuid& uuid, const Destination& destination) {
    if (!destination.port || destination.host.empty() || destination.host.find('\0') != std::string::npos)
        throw std::runtime_error("invalid destination");
    Bytes result{0};
    result.insert(result.end(), uuid.begin(), uuid.end());
    result.insert(result.end(), {0, 1, static_cast<uint8_t>(destination.port >> 8),
                                  static_cast<uint8_t>(destination.port)});
    std::array<uint8_t, 16> ip{};
    if (inet_pton(AF_INET, destination.host.c_str(), ip.data()) == 1) {
        result.push_back(1);
        result.insert(result.end(), ip.begin(), ip.begin() + 4);
    } else if (inet_pton(AF_INET6, destination.host.c_str(), ip.data()) == 1) {
        result.push_back(3);
        result.insert(result.end(), ip.begin(), ip.end());
    } else {
        if (destination.host.size() > 255) throw std::runtime_error("domain too long");
        result.insert(result.end(), {2, static_cast<uint8_t>(destination.host.size())});
        result.insert(result.end(), destination.host.begin(), destination.host.end());
    }
    return result;
}

std::optional<Destination> parse_request(Buffer& buffer, const Uuid& uuid) {
    if (buffer.size() < 18) return std::nullopt;
    const auto* p = buffer.data();
    if (p[0] != 0 || CRYPTO_memcmp(p + 1, uuid.data(), uuid.size()) != 0)
        throw std::runtime_error("VLESS authentication failed");
    if (p[17] != 0) throw std::runtime_error("unsupported VLESS addons");
    if (buffer.size() < 22) return std::nullopt;
    if (p[18] != 1) throw std::runtime_error("unsupported VLESS command");
    Destination result{"", static_cast<uint16_t>((p[19] << 8) | p[20])};
    if (!result.port) throw std::runtime_error("invalid destination port");
    size_t offset = 22;
    if (p[21] == 2) {
        if (buffer.size() < 23) return std::nullopt;
        const size_t length = p[offset++];
        if (!length) throw std::runtime_error("empty domain");
        if (buffer.size() < offset + length) return std::nullopt;
        result.host.assign(reinterpret_cast<const char*>(p + offset), length);
        if (result.host.find('\0') != std::string::npos) throw std::runtime_error("invalid domain");
        offset += length;
    } else if (p[21] == 1 || p[21] == 3) {
        const size_t length = p[21] == 1 ? 4 : 16;
        if (buffer.size() < offset + length) return std::nullopt;
        char address[INET6_ADDRSTRLEN];
        if (!inet_ntop(p[21] == 1 ? AF_INET : AF_INET6, p + offset, address, sizeof(address)))
            throw std::runtime_error("invalid IP address");
        result.host = address;
        offset += length;
    } else {
        throw std::runtime_error("unsupported address type");
    }
    buffer.consume(offset);
    return result;
}

bool parse_response(Buffer& buffer) {
    if (buffer.size() < 2) return false;
    if (buffer.data()[0] != 0 || buffer.data()[1] != 0)
        throw std::runtime_error("unsupported VLESS response header");
    buffer.consume(2);
    return true;
}

namespace {
void write_varint(Bytes& bytes, size_t value) {
    while (value >= 128) {
        bytes.push_back(static_cast<uint8_t>((value & 127) | 128));
        value >>= 7;
    }
    bytes.push_back(static_cast<uint8_t>(value));
}

uint64_t read_varint(const uint8_t*& p, const uint8_t* end) {
    uint64_t value = 0;
    for (unsigned shift = 0; shift < 64; shift += 7) {
        if (p == end) throw std::runtime_error("truncated protobuf varint");
        const uint8_t byte = *p++;
        if (shift == 63 && byte > 1) throw std::runtime_error("protobuf varint overflow");
        value |= static_cast<uint64_t>(byte & 127) << shift;
        if (!(byte & 128)) return value;
    }
    throw std::runtime_error("protobuf varint overflow");
}
} // namespace

Bytes grpc_frame(const uint8_t* data, size_t length) {
    if (length > max_message - 8) throw std::runtime_error("gRPC message too large");
    Bytes result(5, 0);
    result.push_back(0x0a);
    write_varint(result, length);
    if (length) result.insert(result.end(), data, data + length);
    const size_t size = result.size() - 5;
    for (size_t i = 0; i < 4; ++i) result[4 - i] = static_cast<uint8_t>(size >> (8 * i));
    return result;
}

std::optional<Bytes> read_grpc_frame(Buffer& buffer) {
    if (buffer.size() < 5) return std::nullopt;
    const auto* p = buffer.data();
    if (p[0]) throw std::runtime_error("compressed gRPC messages are unsupported");
    const size_t length = (static_cast<uint32_t>(p[1]) << 24) |
                          (static_cast<uint32_t>(p[2]) << 16) | (p[3] << 8) | p[4];
    if (length > max_message) throw std::runtime_error("gRPC message too large");
    if (buffer.size() < length + 5) return std::nullopt;
    p += 5;
    const auto* end = p + length;
    Bytes result;
    while (p != end) {
        const uint64_t tag = read_varint(p, end);
        if (!(tag >> 3) || (tag >> 3) > 0x1fffffff) throw std::runtime_error("invalid protobuf tag");
        uint64_t count = 0;
        switch (tag & 7) {
            case 0: read_varint(p, end); continue;
            case 1: count = 8; break;
            case 2: count = read_varint(p, end); break;
            case 5: count = 4; break;
            default: throw std::runtime_error("unsupported protobuf wire type");
        }
        if (count > static_cast<uint64_t>(end - p)) throw std::runtime_error("truncated protobuf field");
        if (tag == 10) result.assign(p, p + count);
        p += count;
    }
    buffer.consume(length + 5);
    return result;
}
} // namespace vless
