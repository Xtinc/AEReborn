#ifndef AEREBORN_APP_NET_SERVICE_H
#define AEREBORN_APP_NET_SERVICE_H

#include "diag/diag_journal.h"
#include "net/rx_session.h"
#include "net/tx_session.h"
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

class NetService
{
  public:
    NetService(std::uint16_t port, const std::string &session_ip, BlockPeriod period, DiagJournal &journal);
    ~NetService() noexcept;
    void require_configuration(std::uint16_t port, const std::string &session_ip) const;
    std::uint16_t listen_port() const noexcept { return listen_port_; }
    void shutdown() noexcept;
    void capture_snapshot();

    NodeId create_tx(GraphService &graph, std::uint8_t token, PortSpec spec, NetCodec codec);
    NodeId create_rx(GraphService &graph, std::uint8_t token, PortSpec spec);
    static void add_destination(GraphService &graph, NodeId sender, const NetDestination &destination);
    static void remove_destination(GraphService &graph, NodeId sender, const NetDestination &destination);
    static void clear_destinations(GraphService &graph, NodeId sender);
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
        alignas(std::max_align_t) unsigned char bytes[256];
        bool in_use = false;
    };

    static constexpr std::size_t token_count = std::numeric_limits<std::uint8_t>::max() + 1;

    template <class Fn> void sync(Fn &&fn);
    template <class T> void record_receive_error(const char *format, T detail) noexcept;
    void start_receive();
    void route_datagram(std::size_t size);
    void sync_timer();

    DiagJournal &journal_;
    std::uint16_t listen_port_;
    const std::uint32_t session_ip_;
    const BlockPeriod period_;
    const std::chrono::milliseconds poll_interval_;
    // Asio can release pending waits or receives while destroying the context.
    HandlerStorage timer_storage_;
    HandlerStorage receive_storage_;
    asio::io_context io_{1};
    asio::executor_work_guard<asio::io_context::executor_type> work_{io_.get_executor()};
    asio::ip::udp::socket socket_{io_};
    asio::steady_timer timer_{io_};
    std::thread worker_;
    std::vector<NetBinding *> bindings_;
    std::bitset<token_count> send_tokens_;
    std::array<RxBinding *, token_count> receivers_by_token_{};
    RxScratch rx_scratch_;
    TxScratch tx_scratch_;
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
