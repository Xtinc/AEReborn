#ifndef AEREBORN_APP_DIAG_SERVICE_H
#define AEREBORN_APP_DIAG_SERVICE_H

#include "center_access.h"
#include "diag_meters.h"
#include <asio/io_context.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/steady_timer.hpp>
#include <cstddef>
#include <cstdint>
#include <string>
#include <thread>

namespace aereborn
{

/// @brief Loopback TCP server exposing live diagnostics on its own network thread.
/// @note The borrowed graph and command queue must outlive this service.
class DiagService
{
  public:
    /// @brief Bind 127.0.0.1:port with SO_REUSEADDR on Linux and launch the network worker thread.
    /// @note Startup exceptions propagate to the owner, which logs the error and leaves the server unavailable.
    DiagService(CenterAccess::State &center, std::uint16_t port);

    /// @brief Stop the network worker and close the listener and sessions.
    /// @pre Destroy on the owning side, outside both worker threads.
    ~DiagService() noexcept;

    DiagService(const DiagService &) = delete;
    DiagService &operator=(const DiagService &) = delete;

    std::uint16_t port() const noexcept { return port_; }

  private:
    struct Session;

    void run() noexcept;
    void start_accept();
    // Both execution methods run on the control thread.
    std::string execute_control(const std::string &command, NodeId named = {});
    std::string execute_named_control(const std::string &payload);
    CenterAccess::State &center_;
    DiagMeters meters_;
    // Pending operations release their sessions during io_context destruction.
    std::size_t session_count_ = 0;
    asio::io_context io_;
    asio::ip::tcp::acceptor acceptor_;
    asio::steady_timer accept_retry_timer_;
    std::uint16_t port_ = 0;
    std::thread worker_;
};

} // namespace aereborn

#endif // AEREBORN_APP_DIAG_SERVICE_H
