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
struct DeviceStatus;
enum class RawDeviceAction;
struct RawDeviceEvent;

/// @brief Manage hardware binding recovery and hotplug on the graph's control thread.
/// @note In the command queue's stop hook, shut down the service and destroy the graph before the service.
class DeviceService
{
  public:
    DeviceService(CommandQueue &commands, GraphService &graph);
    ~DeviceService();

    NodeId create_idev(const DevConfig &config, DevFlags flags);
    NodeId create_odev(const DevConfig &config, DevFlags flags);

    void set_callback(DeviceNotifyCallback callback, void *user_data);
    /// @brief Publish hardware starts after a successful graph start or commit.
    void publish_starts() noexcept;

    /// @brief Query hardware status or return an empty status for other nodes.
    DeviceStatus status_of(NodeId node) const noexcept;
    /// @brief Disable notifications and stop device event delivery.
    /// @pre The command queue is executing its stop hook.
    void shutdown() noexcept;

  private:
    struct DeviceBinding;
    struct PendingArrival
    {
        CommandQueue::TimerId timer;
        RawDeviceAction action;
    };
    template <class Endpoint> NodeId create_device(const DevConfig &config, DevFlags flags);

    void ensure_monitor();
    void receive_event(RawDeviceEvent event) noexcept;
    void route_event(const RawDeviceEvent &event) noexcept;
    bool claimed_by_fixed(const std::string &name, bool capture) const;
    void notify(NodeId node, const std::string &name, bool online, RetCode error) const noexcept;

    void ensure_poll();
    void poll_devices() noexcept;

    CommandQueue &commands_;
    GraphService &graph_;
    std::unique_ptr<DeviceMonitor> monitor_;
    bool monitor_attempted_ = false;
    std::map<std::string, PendingArrival> pending_arrivals_;
    DeviceNotifyCallback notify_cb_ = nullptr;
    void *notify_user_data_ = nullptr;
    CommandQueue::TimerId poll_timer_ = 0;
    std::map<NodeId, DeviceBinding *> devices_;
};

} // namespace aereborn

#endif // AEREBORN_APP_DEVICE_SERVICE_H
