#ifndef AEREBORN_APP_NET_SERVICE_H
#define AEREBORN_APP_NET_SERVICE_H

#include "net/net_protocol.h"
#include <asio/executor_work_guard.hpp>
#include <asio/io_context.hpp>
#include <asio/ip/udp.hpp>
#include <asio/steady_timer.hpp>
#include <array>
#include <bitset>
#include <chrono>
#include <cstddef>
#include <limits>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace aereborn
{

class GraphService;
struct NetDestination;
struct NetSourceId;
struct RxScratch;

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
    class NetBinding;
    class TxBinding;
    class RxBinding;
    template <class Endpoint> class EndpointBinding;
    template <class T> class HandlerAllocator;

    struct HandlerStorage
    {
        alignas(std::max_align_t) unsigned char bytes[1024];
    };

    static constexpr std::size_t token_count = std::numeric_limits<std::uint8_t>::max() + 1;
    static constexpr std::size_t tx_max_frames =
        (net_max_tx_bytes - net_header_size) / sample_bytes(SampleFormat::S16LE);

    OFBlock tx_sample_block(std::size_t channels, std::size_t frames) noexcept
    {
        return {tx_samples_.data(), channels, frames, tx_max_frames};
    }

    template <class Fn> void sync(Fn &&fn);
    void start_receive();
    void route_datagram(std::size_t size);
    void sync_timer();

    std::uint16_t listen_port_;
    const std::uint32_t session_ip_;
    const BlockPeriod period_;
    const std::chrono::milliseconds poll_interval_;
    // Asio can release a pending wait while destroying the context.
    HandlerStorage timer_storage_;
    asio::io_context io_{1};
    asio::executor_work_guard<asio::io_context::executor_type> work_{io_.get_executor()};
    asio::ip::udp::socket socket_{io_};
    asio::steady_timer timer_{io_};
    std::thread worker_;
    std::vector<NetBinding *> bindings_;
    std::bitset<token_count> send_tokens_;
    std::array<RxBinding *, token_count> receivers_by_token_{};
    const std::unique_ptr<RxScratch> rx_scratch_;
    std::array<float, net_max_channels * tx_max_frames> tx_samples_;
    std::array<std::uint8_t, net_max_tx_bytes> tx_buffer_;
    std::array<std::uint8_t, net_max_rx_bytes + 1> rx_buffer_;
    asio::ip::udp::endpoint peer_;
    NetTimePoint timer_at_ = NetTimePoint::max();
    NetTimePoint poll_at_ = NetTimePoint::max();
    std::uint64_t receive_errors_ = 0;
    bool timer_pending_ = false;
    bool receive_pending_ = false;
};

} // namespace aereborn

#endif
