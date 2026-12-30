#pragma once
#include <cstdint>

namespace dwe::world {

enum class FileRegionHandoffJournalLoadResult : std::uint8_t {
    Loaded, Missing, InvalidData, IoError
};

} // namespace dwe::world
