#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace dwe::core {

// Loads a hex-encoded secret (the first line of the file, surrounding whitespace ignored).
//
// On POSIX the file must be a regular file that is not accessible by group or others (mode 0600 or 0400),
// the same rule ssh applies to private keys; a secret in a world-readable file is refused. On Windows the
// access control lists are not inspected: protect the file with NTFS permissions.
// Returns std::nullopt and fills `error` when the file is missing, too open, not hexadecimal or too short.
std::optional<std::vector<std::uint8_t>> load_secret_file(const std::string& path, std::size_t min_bytes, std::string* error);

// Reads a hex-encoded secret from an environment variable. An unset variable is not an error (returns
// nullopt with an empty `error`); null, empty, or `=`-containing variable names are rejected.
std::optional<std::vector<std::uint8_t>> secret_from_environment(const char* variable, std::size_t min_bytes, std::string* error);

} // namespace dwe::core
