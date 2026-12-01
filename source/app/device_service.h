#ifndef AEREBORN_APP_DEVICE_SERVICE_H
#define AEREBORN_APP_DEVICE_SERVICE_H

#include "audio_plugins.h"
#include "core/command_queue.h"
#include "device_monitor.h"
#include <memory>

namespace aereborn
{

class GraphService;

/// @brief Manage hardware binding recovery and hotplug on the graph's control thread.
/// @note In the command queue's stop hook, shut down the service and destroy the graph before the service.
class DeviceService
{
  public:
    DeviceService(CommandQueue &commands, GraphService &graph);
    ~DeviceService();

    NodeId create_idev(const DevConfig &config);
    NodeId create_odev(const DevConfig &config);

    void set_callback(DeviceNotifyCallback callback, void *user_data);

    /// @brief Disable notifications and stop device event delivery.
    /// @pre The command queue is executing its stop hook.
    void shutdown() noexcept;

  private:
    struct DeviceBinding;
    template <class Endpoint> NodeId create_device(const DevConfig &config);

    template <class Fn> void for_each_device(Fn &&fn) const;
    void ensure_monitor();
    void route_event(const RawDeviceEvent &event) noexcept;
    bool claimed_by_fixed(const std::string &name, bool capture) const;
    void notify(NodeId node, const std::string &name, bool online, RetCode error) const noexcept;

    void schedule() noexcept;
    void service_devices() noexcept;

    CommandQueue &commands_;
    GraphService &graph_;
    std::unique_ptr<DeviceMonitor> monitor_;
    bool monitor_attempted_ = false;
    DeviceNotifyCallback notify_cb_ = nullptr;
    void *notify_user_data_ = nullptr;
    CommandQueue::Clock::time_point retry_at_ = CommandQueue::Clock::time_point::max();
};

} // namespace aereborn

#endif // AEREBORN_APP_DEVICE_SERVICE_H
