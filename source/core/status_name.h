#ifndef AEREBORN_CORE_STATUS_NAME_H
#define AEREBORN_CORE_STATUS_NAME_H

#include "core/audio_types.h"

namespace aereborn
{

/// @brief Return the short symbolic name of a status code for diagnostics.
constexpr const char *ret_code_name(RetCode::Code code) noexcept
{
    switch (code)
    {
    case RetCode::OK:
        return "OK";
    case RetCode::FAILED:
        return "FAILED";
    case RetCode::EPARAM:
        return "EPARAM";
    case RetCode::EPORT:
        return "EPORT";
    case RetCode::ETYPE:
        return "ETYPE";
    case RetCode::ESTATE:
        return "ESTATE";
    case RetCode::BUSY:
        return "BUSY";
    case RetCode::INPUTBUSY:
        return "INPUTBUSY";
    case RetCode::ENODE:
        return "ENODE";
    case RetCode::ECONN:
        return "ECONN";
    case RetCode::IOFAILED:
        return "IOFAILED";
    case RetCode::INVFMT:
        return "INVFMT";
    case RetCode::TOOLARGE:
        return "TOOLARGE";
    case RetCode::DUPLICATE:
        return "DUPLICATE";
    case RetCode::CYCLE:
        return "CYCLE";
    case RetCode::DEVLOST:
        return "DEVLOST";
    case RetCode::EOS:
        return "EOS";
    case RetCode::CANCELLED:
        return "CANCELLED";
    case RetCode::TIMEOUT:
        return "TIMEOUT";
    }
    return "Unknown";
}

inline RetCode parse_error_code(const std::string &name) noexcept
{
    // RESP_ERR can never mean success, even if the peer sends "OK".
    for (int i = RetCode::FAILED; i < RetCode::OK; ++i)
    {
        const auto code = static_cast<RetCode::Code>(i);
        if (name == ret_code_name(code))
            return code;
    }
    return RetCode::FAILED;
}

} // namespace aereborn

#endif
