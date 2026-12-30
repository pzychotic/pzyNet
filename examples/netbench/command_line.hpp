// Command-line number parsing shared by netbench_server and netbench_client.
#pragma once

#include <charconv>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>

namespace netbench
{

/// Parses a decimal number between `min` and `max`; throws std::invalid_argument naming `what` otherwise.
inline std::uint32_t parse_number(std::string_view what, std::string_view text, std::uint32_t min,
                                  std::uint32_t max)
{
    std::uint32_t value = 0;
    const char* const end = text.data() + text.size();
    const std::from_chars_result result = std::from_chars(text.data(), end, value);
    if (result.ec != std::errc() || result.ptr != end || value < min || value > max)
        throw std::invalid_argument(std::string(what) + " must be a number from " + std::to_string(min) +
                                    " to " + std::to_string(max) + ", not '" + std::string(text) + "'");
    return value;
}

inline std::uint16_t parse_port(std::string_view text)
{
    return static_cast<std::uint16_t>(parse_number("port", text, 1, 65535));
}

} // namespace netbench
