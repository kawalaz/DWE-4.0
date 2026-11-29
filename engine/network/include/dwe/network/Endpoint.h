#pragma once

#include <cstdint>
#include <string>

namespace dwe::network {

struct NetworkEndpoint {
    std::string address;
    std::uint16_t port{0};
    bool operator==(const NetworkEndpoint&) const = default;
};

} // namespace dwe::network
