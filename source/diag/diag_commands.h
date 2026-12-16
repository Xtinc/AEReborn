#ifndef AEREBORN_DIAG_DIAG_COMMANDS_H
#define AEREBORN_DIAG_DIAG_COMMANDS_H

#include "core/audio_types.h"
#include <cmath>
#include <cstdint>
#include <iomanip>
#include <limits>
#include <locale>
#include <sstream>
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

inline bool parse_diag_int(const std::string &text, int &value)
{
    if (text.empty() || text.front() == '+')
        return false;
    std::istringstream stream(text);
    stream.imbue(std::locale::classic());
    return (stream >> std::noskipws >> value) && stream.eof();
}

inline NodeId parse_diag_node_id(const std::string &text) noexcept
{
    std::uint64_t number;
    return parse_diag_decimal(text, number) ? NodeId::make(number) : NodeId{};
}

inline RetCode parse_diag_port(const std::string &text, std::size_t &port) noexcept
{
    std::uint64_t number;
    if (!parse_diag_decimal(text, number))
        return RetCode::EPARAM;
    if (number >= NodeId::auto_port)
        return RetCode::EPORT;
    port = static_cast<std::size_t>(number);
    return RetCode::OK;
}

inline bool parse_diag_token(const std::string &text, std::uint8_t &token) noexcept
{
    std::uint64_t number = 0;
    if (!parse_diag_decimal(text, number) || number > std::numeric_limits<std::uint8_t>::max())
        return false;
    token = static_cast<std::uint8_t>(number);
    return true;
}

inline bool parse_diag_u16_port(const std::string &text, std::uint16_t &port) noexcept
{
    std::uint64_t number = 0;
    if (!parse_diag_decimal(text, number) || number == 0 || number > std::numeric_limits<std::uint16_t>::max())
        return false;
    port = static_cast<std::uint16_t>(number);
    return true;
}

// Accept finite decimal floating-point tokens in the classic locale without hex, NaN, Inf, or whitespace.
inline bool parse_diag_double(const std::string &text, double &value)
{
    // Limit the alphabet here and let the classic-locale parser check the decimal grammar.
    if (text.empty() || text.find_first_not_of("0123456789+-.eE") != std::string::npos)
        return false;
    std::istringstream stream(text);
    stream.imbue(std::locale::classic());
    double parsed = 0.0;
    if (!(stream >> parsed) || !stream.eof() || !std::isfinite(parsed))
        return false;
    value = parsed == 0.0 ? 0.0 : parsed;
    return true;
}

inline bool parse_diag_float(const std::string &text, float &value)
{
    double parsed = 0.0;
    if (!parse_diag_double(text, parsed) || std::abs(parsed) > static_cast<double>(std::numeric_limits<float>::max()))
        return false;
    const auto result = static_cast<float>(parsed);
    value = result == 0.0f ? 0.0f : result;
    return true;
}

inline std::string format_diag_float(float value)
{
    std::ostringstream out;
    out.imbue(std::locale::classic());
    // The 9-digit spelling of FLT_MAX rounds above FLT_MAX when read as a double.
    const int digits = std::abs(value) == std::numeric_limits<float>::max()
                         ? std::numeric_limits<double>::max_digits10 : std::numeric_limits<float>::max_digits10;
    out << std::setprecision(digits) << (value == 0.0f ? 0.0f : value);
    return out.str();
}

inline std::string id_reply(NodeId id)
{
    return "id=" + std::to_string(id.node());
}

inline NodeId parse_id_reply(const std::string &reply)
{
    return reply.compare(0, 3, "id=") == 0 ? parse_diag_node_id(reply.substr(3)) : NodeId{};
}

// Named frames carry the target separately. Legacy commands put the numeric ID after the verb.
inline std::string diag_verb(const char *verb, NodeId id)
{
    return id ? std::string(verb) + ' ' + std::to_string(id.node()) : std::string(verb);
}

namespace meter_command
{
constexpr char attach[] = "meter";
constexpr char detach[] = "unmeter";
constexpr char reset[] = "meter-reset";
constexpr char all[] = "all";
constexpr char count_prefix[] = "removed=";
constexpr char ok[] = "ok";

inline std::string detach_request(NodeId id)
{
    return id ? diag_verb(detach, id) : std::string(detach) + ' ' + all;
}

inline bool reply_number(const std::string &reply, const std::string &prefix, std::uint64_t &value)
{
    return reply.compare(0, prefix.size(), prefix) == 0 && parse_diag_decimal(reply.substr(prefix.size()), value);
}
} // namespace meter_command

namespace control_command
{
constexpr char log[] = "log";
constexpr char log_clear[] = "log-clear";
constexpr char find_prefix[] = "find ";

inline std::string find_request(const std::string &name)
{
    return find_prefix + name;
}

constexpr char gain[] = "gain";
constexpr char imute[] = "imute";
constexpr char omute[] = "omute";
constexpr char net_mute[] = "net-mute";
constexpr char net_add[] = "net-add";
constexpr char net_remove[] = "net-remove";
constexpr char net_clear[] = "net-clear";
constexpr char play[] = "play";
constexpr char stop_play[] = "stop-play";
constexpr char on[] = "on";
constexpr char off[] = "off";
constexpr char wildcard[] = "*";
constexpr char ok[] = "ok";

inline bool parse_switch(const std::string &text, bool &enabled) noexcept
{
    if (text != on && text != off)
        return false;
    enabled = text == on;
    return true;
}

inline std::string gain_request(float value, NodeId id = {})
{
    return diag_verb(gain, id) + ' ' + format_diag_float(value);
}

inline std::string port_mute_request(const char *verb, std::size_t port, bool muted, NodeId id = {})
{
    return diag_verb(verb, id) + ' ' + std::to_string(port) + ' ' + (muted ? on : off);
}

inline std::string net_mute_request(const std::string &session_ip, const std::string &gateway_ip,
                                    std::uint8_t send_token, bool muted, NodeId id = {})
{
    return diag_verb(net_mute, id) + ' ' +
           (session_ip.empty() ? std::string(wildcard) : session_ip) + ' ' +
           (gateway_ip.empty() ? std::string(wildcard) : gateway_ip) + ' ' + std::to_string(send_token) + ' ' +
           (muted ? on : off);
}

inline std::string net_dest_request(const char *verb, const std::string &ip,
                                    std::uint16_t port, std::uint8_t recv_token)
{
    return std::string(verb) + ' ' + ip + ' ' +
           std::to_string(port) + ' ' + std::to_string(recv_token);
}

inline std::string play_request(int repeat, bool high_priority, float gain, const std::string &path, NodeId id = {})
{
    return diag_verb(play, id) + ' ' + std::to_string(repeat) + ' ' + (high_priority ? on : off) + ' ' +
           format_diag_float(gain) + ' ' + path;
}

inline std::string stop_play_request(const std::string &path = {}, NodeId id = {})
{
    const auto verb = diag_verb(stop_play, id);
    return path.empty() ? verb : verb + ' ' + path;
}
} // namespace control_command

} // namespace aereborn

#endif // AEREBORN_DIAG_DIAG_COMMANDS_H
