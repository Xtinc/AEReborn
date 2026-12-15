#ifndef AEREBORN_BACKEND_DEVICES_H
#define AEREBORN_BACKEND_DEVICES_H

#include "core/audio_types.h"
#include <vector>

namespace aereborn
{

/// @brief A hardware PCM device or an active WASAPI endpoint.
struct DeviceInfo
{
    std::string name;        ///< Device selector accepted by DevConfig::name.
    std::string description; ///< Human-readable device name, when available.
    bool capture = false;    ///< The device exposes a capture endpoint.
    bool playback = false;   ///< The device exposes a playback endpoint.
};

/// @brief List local hardware audio devices and their directions without opening audio streams.
/// @return The current ALSA hardware PCM devices or active WASAPI endpoints. An empty list means none were found.
/// @throws Error RetCode::IOFAILED if hardware enumeration is unavailable or cannot be initialized.
std::vector<DeviceInfo> enumerate_devices();

} // namespace aereborn

#endif // AEREBORN_BACKEND_DEVICES_H
