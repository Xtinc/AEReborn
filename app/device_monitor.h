#ifndef AEREBORN_APP_DEVICE_MONITOR_H
#define AEREBORN_APP_DEVICE_MONITOR_H

#include "audio_types.h"
#include <functional>
#include <memory>
#include <string>
#if LINUX_OS_ENVIRONMENT || WINDOWS_OS_ENVIRONMENT
#include <thread>
#endif

namespace aereborn
{

class CommandQueue;

enum class RawDeviceAction { Added, Changed, Removed, DefaultChanged };
enum class RawDeviceDirection { Any, Capture, Playback };

struct RawDeviceEvent
{
    RawDeviceAction action;
    RawDeviceDirection direction = RawDeviceDirection::Any;
    std::string device_id;
    bool is_usb = false; // Set for USB arrivals only.
};

/// @brief Normalize system audio device events and deliver them on the control thread.
/// @note Start and destroy on that same control thread.
class DeviceMonitor
{
  public:
    ~DeviceMonitor();

    using EventSink = std::function<void(RawDeviceEvent)>;

    /// @brief Start listening. Return false if the OS monitor is unavailable.
    /// @pre Call at most once on the owning thread.
    bool start(CommandQueue &commands, EventSink sink);

  private:
    struct Events;
    bool subscribe(EventSink sink);
    void stop_subscription() noexcept;

    std::shared_ptr<Events> events_;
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
