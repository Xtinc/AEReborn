#ifndef AEREBORN_APP_DEVICE_SERVICE_H
#define AEREBORN_APP_DEVICE_SERVICE_H

#include "audio_plugins.h"
#include "core/command_queue.h"
#include "device_monitor.h"
#include <map>
#include <memory>
#include <vector>

namespace aereborn
{

class GraphService;
class ActiveBackend;

/// @brief Manage hardware binding recovery and hotplug on the graph's control thread.
/// @note In the command queue's stop hook, shut down the service and destroy the graph before the service.
class DeviceService
{
  public:
    /// @brief Create an unopened driver for the supplied selection or throw an Error.
    using DriverFactory = std::unique_ptr<ActiveBackend> (*)(void *, const std::string &, const DevConfig &, DevFlags);
    /// @brief List nonempty USB endpoint IDs for the requested direction in preference order.
    using UsbEnumerator = std::vector<std::string> (*)(void *, bool capture);
    /// @brief Start event delivery. Report false if the subscription could not be established.
    /// @note Deliver events on the control thread after subscription returns and before shutdown.
    using DeviceSubscriber = bool (*)(void *, DeviceMonitor::EventSink);
    /// @brief Fixed reconnect and periodic reopen delays.
    struct Timing
    {
        CommandQueue::Duration retry;
        CommandQueue::Duration reopen;
    };

    explicit DeviceService(CommandQueue &commands);
    /// @brief Use internal device providers and a timing policy. Borrow their context until teardown.
    /// @pre Construct and destroy on the command queue's control thread.
    DeviceService(CommandQueue &commands, DriverFactory factory, void *context, Timing timing,
                  UsbEnumerator enumerator, DeviceSubscriber subscriber) noexcept;
    ~DeviceService();

    NodeId create_idev(GraphService &graph, const DevConfig &config, DevFlags flags);
    NodeId create_odev(GraphService &graph, const DevConfig &config, DevFlags flags);

    void set_callback(DeviceNotifyCallback callback, void *user_data);

    /// @brief Disable notifications and stop device event delivery.
    /// @pre The command queue is executing its stop hook.
    void shutdown() noexcept;

  private:
    struct DeviceBinding;
    template <class Endpoint> NodeId create_device(GraphService &graph, const DevConfig &config, DevFlags flags);

    void ensure_monitor();
    void route_event(const RawDeviceEvent &event) noexcept;
    std::vector<std::string> enumerate_usb(bool capture) const;
    bool claimed_by_fixed(const std::string &name, bool capture) const;
    void notify(NodeId node, const std::string &name, bool online, RetCode error) const noexcept;

    void schedule() noexcept;
    void service_devices() noexcept;

    CommandQueue &commands_;
    const DriverFactory factory_;
    void *const provider_context_;
    const Timing timing_;
    const UsbEnumerator usb_enumerator_;
    const DeviceSubscriber device_subscriber_;
    std::unique_ptr<DeviceMonitor> monitor_;
    enum class MonitorStatus { NotStarted, Unavailable, Ready };
    MonitorStatus monitor_status_ = MonitorStatus::NotStarted;
    DeviceNotifyCallback notify_cb_ = nullptr;
    void *notify_user_data_ = nullptr;
    CommandQueue::Clock::time_point retry_at_ = CommandQueue::Clock::time_point::max();
    std::map<NodeId, DeviceBinding *> devices_;
};

} // namespace aereborn

#endif // AEREBORN_APP_DEVICE_SERVICE_H
