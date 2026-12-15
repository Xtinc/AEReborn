#ifndef AEREBORN_CORE_NODE_NAME_H
#define AEREBORN_CORE_NODE_NAME_H

#include "core/audio_types.h"
#include "utf8.h"

namespace aereborn
{

constexpr std::size_t max_node_name_bytes = 4091; // Leave room for "find " in a legacy request.

inline RetCode validate_node_name(const std::string &name) noexcept
{
    if (name.empty())
        return RetCode::EPARAM;
    if (name.size() > max_node_name_bytes)
        return RetCode::TOOLARGE;
    for (std::size_t pos = 0; pos < name.size();)
    {
        std::uint32_t cp;
        std::size_t length;
        if (!decode_utf8(name, pos, cp, length) || is_unsafe_codepoint(cp))
            return RetCode::EPARAM;
        pos += length;
    }
    return RetCode::OK;
}

} // namespace aereborn

#endif // AEREBORN_CORE_NODE_NAME_H
