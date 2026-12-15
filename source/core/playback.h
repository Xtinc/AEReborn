#ifndef AEREBORN_CORE_PLAYBACK_H
#define AEREBORN_CORE_PLAYBACK_H

#include <cmath>
#include <string>

namespace aereborn
{

inline bool valid_play_args(const std::string &path, float gain) noexcept
{
    return !path.empty() && path.find('\0') == std::string::npos && std::isfinite(gain) && gain >= 0.0f;
}

} // namespace aereborn

#endif // AEREBORN_CORE_PLAYBACK_H
