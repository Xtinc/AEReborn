#ifndef AEREBORN_APP_DEVICE_MONITOR_H
#define AEREBORN_APP_DEVICE_MONITOR_H

#include "core/platform.h"
#include <functional>
#include <memory>
#include <string>
#include <vector>
#if AEREBORN_OS_LINUX || AEREBORN_OS_WINDOWS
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

/// @brief Normalize system audio device events on the listener thread and deliver them on the control thread.
/// @note Start and destroy on that same control thread.
class DeviceMonitor
{
  public:
    ~DeviceMonitor();

    using EventSink = std::function<void(RawDeviceEvent)>;

    /// @brief Start listening. Return false if the OS monitor is unavailable.
    /// @pre Call at most once on the owning thread.
    bool start(CommandQueue &commands, EventSink sink);

    /// @brief List present USB endpoint IDs for the requested direction in preference order.
    /// @note Queries control and endpoint properties without opening a PCM stream.
    static std::vector<std::string> enumerate_usb(bool capture);

  private:
    bool subscribe(EventSink sink);
    void stop_subscription() noexcept;

    std::shared_ptr<EventSink> sink_;
#if AEREBORN_OS_LINUX
    int wake_fd_ = -1;
#elif AEREBORN_OS_WINDOWS
    class NotificationClient;
    struct ReleaseNotificationClient
    {
        void operator()(NotificationClient *client) const noexcept;
    };
    std::unique_ptr<NotificationClient, ReleaseNotificationClient> notification_client_;
#endif
#if AEREBORN_OS_LINUX || AEREBORN_OS_WINDOWS
    std::thread worker_;
#endif
};

} // namespace aereborn

#endif // AEREBORN_APP_DEVICE_MONITOR_H
