#ifndef AEREBORN_APP_C_API_H
#define AEREBORN_APP_C_API_H

#include "net/net_protocol.h"

namespace aereborn
{

inline const char *optional(const char *value) noexcept
{
    return value ? value : "";
}

inline const char *required(const char *value)
{
    if (!value)
        throw Error(RetCode::EPARAM);
    return value;
}

inline NetDestination destination(const char *ip, std::uint16_t port, std::uint8_t recv_token)
{
    return {required(ip), port, recv_token};
}

inline NetSourceId source_id(const char *session_ip, const char *gateway_ip, std::uint8_t send_token)
{
    return {optional(session_ip), optional(gateway_ip), send_token};
}

} // namespace aereborn

#endif // AEREBORN_APP_C_API_H
