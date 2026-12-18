#ifndef AEREBORN_DIAG_DIAG_TRANSPORT_H
#define AEREBORN_DIAG_DIAG_TRANSPORT_H

#include "core/audio_types.h"
#include "core/platform.h"
#include "diag_protocol.h"
#include <asio/io_context.hpp>
#include <asio/ip/tcp.hpp>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <string>

namespace aereborn
{

// Linux permits immediate rebind after an active close. Windows must retain exclusive ownership.
constexpr bool diag_reuse_address = AEREBORN_OS_LINUX;

bool parse_diag_target(const std::string &ip, asio::ip::address_v4 &address) noexcept;

/// @brief Synchronous TCP transport for the AE v1 frame protocol.
class DiagTransport
{
  public:
    /// @brief Connect to a unicast IPv4 address (empty selects loopback), replacing any existing connection.
    RetCode connect(const std::string &ip, std::uint16_t port, std::string &detail);

    /// @brief Connect to a previously validated target, including on automatic reconnect.
    RetCode connect(const asio::ip::tcp::endpoint &target, std::string &detail);

    /// @brief Close the current connection.
    void disconnect() noexcept;

    /// @brief Check an idle connection without sending traffic. Serialize with exchange().
    void check_idle() noexcept;

    /// @brief Return the connected port, or zero when disconnected.
    std::uint16_t port() const noexcept { return port_.load(std::memory_order_relaxed); }

    RetCode dump(std::string &json, std::string &detail)
    {
        return exchange(DiagOpcode::REQ_DUMP, {}, json, detail);
    }

    RetCode exec(const std::string &command, std::string &reply, std::string &detail)
    {
        return exchange(DiagOpcode::REQ_EXEC, command, reply, detail);
    }

    RetCode exec_named(const std::string &name, const std::string &command, std::string &reply, std::string &detail);

  private:
    RetCode exchange(DiagOpcode opcode, const std::string &request, std::string &reply, std::string &detail);
    using Deadline = std::chrono::steady_clock::time_point;
    template <class Start> RetCode transfer(Deadline deadline, Start start, std::string &detail);

    asio::io_context io_;
    asio::ip::tcp::socket socket_{io_};
    std::atomic<std::uint16_t> port_{0}; // Readable while another thread is blocked in I/O.
};

} // namespace aereborn

#endif // AEREBORN_DIAG_DIAG_TRANSPORT_H
