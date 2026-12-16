#ifndef AEREBORN_BACKEND_DEVICE_MONITOR_H
#define AEREBORN_BACKEND_DEVICE_MONITOR_H

#include <functional>
#include <memory>
#include <string>
#include <vector>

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
    DeviceMonitor();
    ~DeviceMonitor();

    using EventSink = std::function<void(const RawDeviceEvent &)>;

    /// @brief Start listening. Return false if the OS monitor is unavailable.
    /// @pre Call at most once on the owning thread.
    bool start(CommandQueue &commands, EventSink sink);

    /// @brief List present USB endpoint IDs for the requested direction in preference order.
    /// @note Queries control and endpoint properties without opening a PCM stream.
    static std::vector<std::string> enumerate_usb(bool capture);

  private:
    struct Subscription;
    class NotificationClient;
    bool subscribe();
    void dispatch(RawDeviceEvent event);
    void log_stopped() const noexcept;

    CommandQueue *commands_ = nullptr;
    std::shared_ptr<EventSink> sink_;
    std::unique_ptr<Subscription> subscription_;
};

} // namespace aereborn

#endif // AEREBORN_BACKEND_DEVICE_MONITOR_H
