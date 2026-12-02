#ifndef AEREBORN_APP_NET_SERVICE_H
#define AEREBORN_APP_NET_SERVICE_H

#include "net/net_protocol.h"
#include <asio/executor_work_guard.hpp>
#include <asio/io_context.hpp>
#include <asio/ip/udp.hpp>
#include <asio/steady_timer.hpp>
#include <array>
#include <chrono>
#include <limits>
#include <string>
#include <thread>

namespace aereborn
{

class GraphService;
struct NetDestination;
struct NetSourceId;

class NetService
{
  public:
    NetService(std::uint16_t port, const std::string &session_ip);
    ~NetService() noexcept;
    void require_configuration(std::uint16_t port, const std::string &session_ip) const;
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
    template <class Binding, class Endpoint> class EndpointBinding;

    using TimePoint = std::chrono::steady_clock::time_point;
    static constexpr std::size_t token_count = std::numeric_limits<std::uint8_t>::max() + 1;

    template <class Fn> void sync(Fn &&fn, bool reschedule = false);
    void start_receive();
    bool route_datagram(std::size_t size);
    void schedule();
    void poll_endpoints(TimePoint now) noexcept;

    const std::uint16_t listen_port_;
    const std::uint32_t session_ip_;
    asio::io_context io_{1};
    asio::executor_work_guard<asio::io_context::executor_type> work_{io_.get_executor()};
    asio::ip::udp::socket socket_{io_};
    asio::steady_timer timer_{io_};
    std::thread worker_;
    std::array<TxBinding *, token_count> senders_{};
    std::array<RxBinding *, token_count> receivers_{};
    std::array<std::uint8_t, net::receive_datagram_size + 1> rx_buffer_;
    asio::ip::udp::endpoint peer_;
    TimePoint timer_at_ = TimePoint::max();
    std::uint64_t receive_errors_ = 0;
    std::uint64_t timer_generation_ = 0;
    bool receive_pending_ = false;
};

} // namespace aereborn

#endif
