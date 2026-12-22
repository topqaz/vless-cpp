#pragma once
#include "protocol.hpp"

namespace vless {
struct Settings {
    bool server = true;
    Destination listen{};
    Destination upstream{};
    Uuid uuid{};
    std::string path;
    std::string hostname;
    std::string certificate;
    std::string key;
    std::string ca;
};

Settings positional_settings(int argc, char** argv);
Settings read_settings(const std::string& filename);
Settings prompt_settings(const std::string& mode = {});
void print_usage(const char* executable);
std::string make_authority(const Destination& upstream, const std::string& hostname);
} // namespace vless
