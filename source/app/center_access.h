#ifndef AEREBORN_APP_CENTER_ACCESS_H
#define AEREBORN_APP_CENTER_ACCESS_H

#include "audio_center.h"
#include "core/command_queue.h"
#include "graph_service.h"
#include "player_service.h"
#include <cassert>
#include <memory>
#include <utility>

namespace aereborn
{

class DeviceService;
class DiagService;
class NetService;

struct AudioCenter::State
{
    explicit State(BlockPeriod period);
    ~State() noexcept;

    CommandQueue commands_;
    PlayerService player_; // The graph releases the player bindings before the reader is joined.
    std::unique_ptr<DeviceService> devices_;
    std::unique_ptr<GraphService> graph_;
    std::unique_ptr<DiagService> diag_;
    std::unique_ptr<NetService> net_;
};

/// @brief Give library plugins access to AudioCenter's internal services.
struct CenterAccess
{
    /// @brief Execute fn synchronously on the control thread.
    template <class Fn>
    static auto sync(const AudioCenter &center, Fn &&fn) -> decltype(fn())
    {
        return center.state_->commands_.sync(std::forward<Fn>(fn));
    }

    /// @brief Borrow the graph service on the control thread.
    static GraphService &graph(AudioCenter &center) noexcept
    {
        assert(center.state_->commands_.on_thread());
        return *center.state_->graph_;
    }

    /// @brief Borrow the device service on the control thread.
    static DeviceService &devices(AudioCenter &center) noexcept
    {
        assert(center.state_->commands_.on_thread());
        return *center.state_->devices_;
    }

    /// @brief Borrow the player service on the control thread.
    static PlayerService &player(AudioCenter &center) noexcept
    {
        assert(center.state_->commands_.on_thread());
        return center.state_->player_;
    }

    /// @brief Borrow the configured network service on the control thread, or throw ESTATE.
    static NetService &net(AudioCenter &center);

    /// @brief Configure the network service on the control thread and return the bound port.
    static std::uint16_t configure_net(AudioCenter &center, std::uint16_t port, const std::string &session_ip);

    /// @brief Retain a caller-driven transfer binding from any application thread.
    template <class T> static std::shared_ptr<T> find_transfer_binding(AudioCenter &center, NodeId node) noexcept
    {
        return center.state_->graph_->find_transfer_binding<T>(node);
    }
};

} // namespace aereborn

#endif // AEREBORN_APP_CENTER_ACCESS_H
