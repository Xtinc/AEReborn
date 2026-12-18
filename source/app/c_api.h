#ifndef AEREBORN_APP_C_API_H
#define AEREBORN_APP_C_API_H

#include "core/audio_types.h"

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

} // namespace aereborn

#endif // AEREBORN_APP_C_API_H
