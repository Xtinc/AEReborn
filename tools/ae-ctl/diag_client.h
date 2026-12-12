#ifndef AEREBORN_AE_CTL_DIAG_CLIENT_H
#define AEREBORN_AE_CTL_DIAG_CLIENT_H

#include "aereborn_cpp.h"
#include <asio/io_context.hpp>
#include <asio/ip/tcp.hpp>
#include <chrono>
#include <cstdint>
#include <string>

namespace aereborn
{

enum class DiagOpcode : std::uint8_t;

/// @brief Synchronous loopback client for the diagnostic frame protocol.
class DiagClient
{
  public:
    /// @brief Connect to 127.0.0.1:port, replacing any existing connection.
    RetCode connect(std::uint16_t port, std::string &detail);
    /// @brief Close the current connection.
    void disconnect() noexcept;
    /// @brief Return the connected port, or zero when disconnected.
    std::uint16_t port() const noexcept { return port_; }
    /// @brief Request a live snapshot and return its original JSON bytes.
    RetCode dump(std::string &json, std::string &detail);
    /// @brief Execute a supported diagnostics control command and return its reply.
    RetCode exec(const std::string &command, std::string &reply, std::string &detail);

  private:
    using Deadline = std::chrono::steady_clock::time_point;
    template <class Start> RetCode transfer(Deadline deadline, Start start, std::string &detail);
    RetCode exchange(DiagOpcode opcode, const std::string &request, std::string &reply, std::string &detail);

    asio::io_context io_;
    asio::ip::tcp::socket socket_{io_};
    std::uint16_t port_ = 0;
};

} // namespace aereborn

#endif // AEREBORN_AE_CTL_DIAG_CLIENT_H
