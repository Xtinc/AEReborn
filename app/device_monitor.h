#ifndef AEREBORN_APP_DEVICE_MONITOR_H
#define AEREBORN_APP_DEVICE_MONITOR_H

#include "audio_types.h"
#include <functional>
#include <string>
#if LINUX_OS_ENVIRONMENT || WINDOWS_OS_ENVIRONMENT
#include <thread>
#endif

namespace aereborn
{

enum class RawDeviceAction { Added, Changed, Removed, DefaultChanged };
enum class RawDeviceDirection { Any, Capture, Playback };

struct RawDeviceEvent
{
    RawDeviceAction action;
    RawDeviceDirection direction = RawDeviceDirection::Any;
    std::string device_id;
    bool is_usb = false; // Set for USB arrivals only.
};

/// @brief Forward system audio device changes to a nonblocking sink.
/// @note The sink runs on an OS callback or monitor thread. Destruction stops delivery on the owning thread.
class DeviceMonitor
{
  public:
    ~DeviceMonitor();

#if LINUX_OS_ENVIRONMENT || WINDOWS_OS_ENVIRONMENT
    using EventSink = std::function<void(RawDeviceEvent)>;

    /// @brief Start listening. Return false if the OS monitor is unavailable.
    /// @pre Call at most once on the owning thread.
    bool start(EventSink sink);
#endif

#if WINDOWS_OS_ENVIRONMENT
    /// @brief Finish classifying an arrival on the control thread. Return false for stale arrivals.
    static bool classify_added(RawDeviceEvent &event) noexcept;
#endif

  private:
#if LINUX_OS_ENVIRONMENT
    int wake_fd_ = -1;
#elif WINDOWS_OS_ENVIRONMENT
    void *wake_event_ = nullptr;
#endif
#if LINUX_OS_ENVIRONMENT || WINDOWS_OS_ENVIRONMENT
    std::thread worker_;
#endif
};

} // namespace aereborn

#endif // AEREBORN_APP_DEVICE_MONITOR_H
