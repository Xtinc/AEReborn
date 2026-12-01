#ifndef AEREBORN_APP_DIAG_SERVICE_H
#define AEREBORN_APP_DIAG_SERVICE_H

#include <asio/io_context.hpp>
#include <asio/ip/tcp.hpp>
#include <memory>
#include <set>
#include <thread>

namespace aereborn
{

class CommandQueue;
class GraphService;

/// @brief Loopback TCP server exposing live diagnostics on its own network thread.
/// @note The borrowed graph and command queue must outlive this service.
class DiagService
{
  public:
    /// @brief Bind 127.0.0.1:0 and launch the network worker thread.
    /// @note Startup exceptions propagate to the owner, which decides whether to continue without diagnostics.
    DiagService(CommandQueue &commands, GraphService &graph);

    /// @brief Stop the network worker and close the listener and sessions.
    /// @pre Destroy on the owning side, outside both worker threads.
    ~DiagService() noexcept;

    DiagService(const DiagService &) = delete;
    DiagService &operator=(const DiagService &) = delete;

  private:
    struct Session;

    void run() noexcept;
    void start_accept();
    void close_connections() noexcept;

    CommandQueue &commands_;
    GraphService &graph_;
    asio::io_context io_;
    asio::ip::tcp::acceptor acceptor_;
    std::set<std::shared_ptr<Session>> sessions_;
    std::thread worker_;
};

} // namespace aereborn

#endif // AEREBORN_APP_DIAG_SERVICE_H
