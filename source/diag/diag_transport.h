#ifndef AEREBORN_DIAG_DIAG_TRANSPORT_H
#define AEREBORN_DIAG_DIAG_TRANSPORT_H

#include "aereborn_cpp.h"
#include "diag_protocol.h"
#include <asio/io_context.hpp>
#include <asio/ip/tcp.hpp>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <string>

namespace aereborn
{

/// @brief Synchronous loopback TCP transport for the AE v1 frame protocol.
class DiagTransport
{
  public:
    static constexpr auto default_timeout = std::chrono::seconds(5);

    /// @brief Connect to 127.0.0.1:port, replacing any existing connection.
    RetCode connect(std::uint16_t port, std::string &detail,
                    std::chrono::milliseconds timeout = default_timeout);

    /// @brief Close the current connection.
    void disconnect() noexcept;

    /// @brief Return the connected loopback port, or zero when disconnected.
    std::uint16_t port() const noexcept { return port_.load(std::memory_order_relaxed); }

    RetCode dump(std::string &json, std::string &detail)
    {
        return exchange(DiagOpcode::REQ_DUMP, {}, json, detail);
    }

    RetCode exec(const std::string &command, std::string &reply, std::string &detail)
    {
        return exchange(DiagOpcode::REQ_EXEC, command, reply, detail);
    }

  private:
    RetCode exchange(DiagOpcode opcode, const std::string &request, std::string &reply, std::string &detail);
    using Deadline = std::chrono::steady_clock::time_point;
    template <class Start> RetCode transfer(Deadline deadline, Start start, std::string &detail);

    asio::io_context io_;
    asio::ip::tcp::socket socket_{io_};
    std::chrono::milliseconds timeout_ = default_timeout;
    std::atomic<std::uint16_t> port_{0}; // Readable while another thread is blocked in I/O.
};

} // namespace aereborn

#endif // AEREBORN_DIAG_DIAG_TRANSPORT_H
