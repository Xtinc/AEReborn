#ifndef AEREBORN_APP_CENTER_ACCESS_H
#define AEREBORN_APP_CENTER_ACCESS_H

#include "aereborn_cpp.h"
#include "core/command_queue.h"
#include "device_service.h"
#include "graph_service.h"
#include "player_service.h"
#include <memory>

namespace aereborn
{

class DiagService;
class NetService;

struct AudioCenter::State
{
    explicit State(std::uint16_t diag_port, BlockPeriod period);
    ~State() noexcept;

    std::string dump_json();
    NetService &net();
    std::uint16_t configure_net(std::uint16_t port, const std::string &session_ip);
    std::uint16_t diag_port() const noexcept;

    CommandQueue commands;
    PlayerService player;
    // Device callbacks and graph bindings must be installed and removed on the command worker.
    std::unique_ptr<DeviceService> devices;
    std::unique_ptr<GraphService> graph;

  private:
    std::unique_ptr<NetService> network_;
    std::unique_ptr<DiagService> diag_;
};

/// @brief Borrow the control services for a single synchronous call.
struct CenterAccess
{
    using State = AudioCenter::State;

    template <class Fn> static decltype(auto) sync(const AudioCenter &center, Fn &&fn)
    {
        auto &state = *center.state_;
        return state.commands.sync([&]() -> decltype(auto) { return fn(state); });
    }

    template <class Fn> static RetCode status(AudioCenter &center, Fn &&fn)
    {
        return sync(center, [&](State &state) -> RetCode {
            try
            {
                fn(state);
                return RetCode::OK;
            }
            catch (const Error &error)
            {
                return error.code();
            }
        });
    }

    /// @brief Retain a caller-driven transfer binding from any application thread.
    template <class T> static std::shared_ptr<T> find_transfer_binding(AudioCenter &center, NodeId node) noexcept
    {
        return center.state_->graph->find_transfer_binding<T>(node);
    }
};

} // namespace aereborn

#endif // AEREBORN_APP_CENTER_ACCESS_H
