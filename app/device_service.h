#ifndef AEREBORN_APP_DEVICE_SERVICE_H
#define AEREBORN_APP_DEVICE_SERVICE_H

#include "audio_interface.h"
#include "core/command_queue.h"
#include <map>
#include <memory>

namespace aereborn
{

class DeviceMonitor;
class GraphService;
class ActiveBackend;
struct RawDeviceEvent;

/// @brief Manage hardware binding recovery and hotplug on the graph's control thread.
/// @note In the command queue's stop hook, shut down the service and destroy the graph before the service.
class DeviceService
{
  public:
    /// @brief Create an unopened driver for the supplied selection or throw an Error.
    using DriverFactory = std::unique_ptr<ActiveBackend> (*)(void *, const std::string &, const DevConfig &, DevFlags);
    /// @brief Fixed reconnect and periodic reopen delays.
    struct Timing
    {
        CommandQueue::Duration retry;
        CommandQueue::Duration reopen;
    };

    explicit DeviceService(CommandQueue &commands);
    /// @brief Use an internal driver provider and timing policy. Borrow its context until teardown.
    /// @pre Construct and destroy on the command queue's control thread.
    DeviceService(CommandQueue &commands, DriverFactory factory, void *context, Timing timing) noexcept;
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
    bool claimed_by_fixed(const std::string &name, bool capture) const;
    void notify(NodeId node, const std::string &name, bool online, RetCode error) const noexcept;

    void schedule() noexcept;
    void service_devices() noexcept;

    CommandQueue &commands_;
    const DriverFactory factory_;
    void *const factory_context_;
    const Timing timing_;
    std::unique_ptr<DeviceMonitor> monitor_;
    bool monitor_attempted_ = false;
    DeviceNotifyCallback notify_cb_ = nullptr;
    void *notify_user_data_ = nullptr;
    CommandQueue::Clock::time_point retry_at_ = CommandQueue::Clock::time_point::max();
    std::map<NodeId, DeviceBinding *> devices_;
};

} // namespace aereborn

#endif // AEREBORN_APP_DEVICE_SERVICE_H
