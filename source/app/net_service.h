#ifndef AEREBORN_APP_NET_SERVICE_H
#define AEREBORN_APP_NET_SERVICE_H

#include "net/net_protocol.h"
#include <asio/executor_work_guard.hpp>
#include <asio/io_context.hpp>
#include <asio/ip/udp.hpp>
#include <asio/steady_timer.hpp>
#include <algorithm>
#include <array>
#include <chrono>
#include <limits>
#include <string>
#include <thread>
#include <vector>

namespace aereborn
{

class GraphService;
struct NetDestination;
struct NetSourceId;

constexpr std::chrono::milliseconds net_poll_interval(BlockPeriod period) noexcept
{
    const auto half_ms = static_cast<unsigned>(period) / 2;
    return std::chrono::milliseconds(std::max(1u, std::min(5u, half_ms)));
}

class NetService
{
  public:
    NetService(std::uint16_t port, const std::string &session_ip, BlockPeriod period);
    ~NetService() noexcept;
    void require_configuration(std::uint16_t port, const std::string &session_ip) const;
    std::uint16_t listen_port() const noexcept { return listen_port_; }
    void shutdown() noexcept;

    NodeId create_tx(GraphService &graph, std::uint8_t token, PortSpec spec);
    NodeId create_rx(GraphService &graph, std::uint8_t token, PortSpec spec);
    static void add_destination(GraphService &graph, NodeId sender, const NetDestination &destination);
    static void remove_destination(GraphService &graph, NodeId sender, const NetDestination &destination);
    static void set_high_priority(GraphService &graph, NodeId sender, bool high);
    static void set_muted(GraphService &graph, NodeId receiver, const NetSourceId &source, bool muted);

  private:
    class TxBinding;
    class RxBinding;
    template <class Endpoint> class EndpointBinding;

    static constexpr std::size_t token_count = std::numeric_limits<std::uint8_t>::max() + 1;

    template <class Fn> void sync(Fn &&fn);
    void start_receive();
    bool route_datagram(std::size_t size);
    void schedule();
    void poll_endpoints(NetTimePoint now) noexcept;

    std::uint16_t listen_port_;
    const std::uint32_t session_ip_;
    const std::chrono::milliseconds poll_interval_;
    asio::io_context io_{1};
    asio::executor_work_guard<asio::io_context::executor_type> work_{io_.get_executor()};
    asio::ip::udp::socket socket_{io_};
    asio::steady_timer timer_{io_};
    std::thread worker_;
    std::vector<TxBinding *> senders_;
    std::vector<RxBinding *> receivers_;
    std::array<RxBinding *, token_count> receivers_by_token_{};
    std::array<std::uint8_t, net_max_rx_bytes + 1> rx_buffer_;
    asio::ip::udp::endpoint peer_;
    NetTimePoint timer_at_ = NetTimePoint::max();
    std::uint64_t receive_errors_ = 0;
    std::uint64_t timer_generation_ = 0;
    bool receive_pending_ = false;
};

} // namespace aereborn

#endif
