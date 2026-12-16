#ifndef AEREBORN_APP_DEVICE_SERVICE_H
#define AEREBORN_APP_DEVICE_SERVICE_H

#include "diag/diag_journal.h"
#include "backend/backend.h"
#include "core/command_queue.h"
#include "backend/device_monitor.h"
#include <memory>
#include <vector>

namespace aereborn
{

class GraphService;

/// @brief Manage hardware binding recovery and hotplug on the graph's control thread.
/// @note In the command queue's stop hook, shut down the service and destroy the graph before the service.
class DeviceService
{
  public:
    explicit DeviceService(CommandQueue &commands, DiagJournal &journal);
    ~DeviceService();

    NodeId create_idev(GraphService &graph, DevConfig &&config);
    NodeId create_odev(GraphService &graph, DevConfig &&config);

    void set_callback(ae_device_callback callback, void *user_data);

    /// @brief Disable notifications and stop device event delivery.
    /// @pre The command queue is executing its stop hook.
    void shutdown() noexcept;

  private:
    struct DeviceBinding;
    template <class Endpoint> NodeId create_device(GraphService &graph, DevConfig &&config);

    void ensure_monitor();
    void route_event(const RawDeviceEvent &event) noexcept;
    bool claimed_by_fixed(const std::string &name, bool capture) const;
    void schedule() noexcept;
    void service_devices() noexcept;

    DiagJournal &journal_;
    CommandQueue &commands_;
    std::vector<DeviceBinding *> bindings_;
    struct HotplugSlot
    {
        DeviceBinding *binding = nullptr;
        std::string target;
    };
    HotplugSlot hotplug_[2]; // playback, capture
    std::unique_ptr<DeviceMonitor> monitor_;
    bool monitor_attempted_ = false;
    ae_device_callback notify_cb_ = nullptr;
    void *notify_user_data_ = nullptr;
    CommandQueue::Clock::time_point retry_at_ = CommandQueue::Clock::time_point::max();
};

} // namespace aereborn

#endif // AEREBORN_APP_DEVICE_SERVICE_H
