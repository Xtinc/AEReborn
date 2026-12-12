#ifndef AEREBORN_DIAG_DIAG_COMMANDS_H
#define AEREBORN_DIAG_DIAG_COMMANDS_H

#include "aereborn_cpp.h"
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

// Text payloads of REQ_EXEC. Keep shell aliases and human-readable output in ae-ctl.
namespace meter_command
{
constexpr char attach[] = "meter";
constexpr char detach[] = "unmeter";
constexpr char reset[] = "meter-reset";
constexpr char all[] = "all";
constexpr char id_prefix[] = "id=";
constexpr char count_prefix[] = "removed=";
constexpr char ok[] = "ok";

inline std::string request(const char *verb, NodeId target)
{
    return std::string(verb) + ' ' + std::to_string(target.node());
}

inline std::string attach_request(NodeId from)
{
    return request(attach, from) + ' ' + std::to_string(from.port());
}

inline std::string detach_request(NodeId id)
{
    return id ? request(detach, id) : std::string(detach) + ' ' + all;
}

inline bool reply_number(const std::string &reply, const std::string &prefix, std::uint64_t &value)
{
    return reply.compare(0, prefix.size(), prefix) == 0 && parse_diag_decimal(reply.substr(prefix.size()), value);
}
} // namespace meter_command

} // namespace aereborn

#endif // AEREBORN_DIAG_DIAG_COMMANDS_H
