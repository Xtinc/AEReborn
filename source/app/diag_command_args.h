#ifndef AEREBORN_APP_DIAG_COMMAND_ARGS_H
#define AEREBORN_APP_DIAG_COMMAND_ARGS_H

#include "audio_types.h"
#include <cstdint>
#include <limits>
#include <string>

namespace aereborn
{

// Accept decimal tokens without signs, whitespace, or overflow on either side of the wire.
inline bool parse_diag_decimal(const std::string &text, std::uint64_t &value) noexcept
{
    if (text.empty())
        return false;
    std::uint64_t parsed = 0;
    for (const char ch : text)
    {
        if (ch < '0' || ch > '9')
            return false;
        const auto digit = static_cast<unsigned>(ch - '0');
        if (parsed > (std::numeric_limits<std::uint64_t>::max() - digit) / 10)
            return false;
        parsed = parsed * 10 + digit;
    }
    value = parsed;
    return true;
}

inline NodeId parse_diag_node_id(const std::string &text) noexcept
{
    std::uint64_t number;
    return parse_diag_decimal(text, number) ? NodeId::make(number) : NodeId{};
}

inline RetCode parse_diag_output_port(const std::string &text, std::size_t &port) noexcept
{
    std::uint64_t number;
    if (!parse_diag_decimal(text, number))
        return RetCode::EPARAM;
    if (number >= NodeId::invalid_port)
        return RetCode::EPORT;
    port = static_cast<std::size_t>(number);
    return RetCode::OK;
}

} // namespace aereborn

#endif // AEREBORN_APP_DIAG_COMMAND_ARGS_H
