#ifndef AEREBORN_APP_DIAG_SERVICE_H
#define AEREBORN_APP_DIAG_SERVICE_H

#include "core/audio_types.h"
#include <asio/io_context.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/steady_timer.hpp>
#include <cstddef>
#include <cstdint>
#include <set>
#include <string>
#include <thread>

namespace aereborn
{

class GraphService;

/// @brief Control-thread owner of diagnostic probes shared across client sessions.
class DiagMeters
{
  public:
    explicit DiagMeters(GraphService &graph) : graph_(graph) {}
    std::string attach(NodeId from);
    std::string detach(NodeId id);
    std::string detach_all();

  private:
    using MeterSet = std::set<NodeId>;
    std::string remove_meters(MeterSet::iterator first, MeterSet::iterator last);
    // Remove stale IDs in the selected range and return its first remaining entry.
    MeterSet::iterator prune_meters(MeterSet::iterator first, MeterSet::iterator last);
    void require_clean_draft() const;

    GraphService &graph_;
    MeterSet diag_meters_;
};

class AudioCenter;

/// @brief Loopback TCP server exposing live diagnostics on its own network thread.
/// @note The borrowed center state must outlive this service.
class DiagService
{
  public:
    /// @brief Bind the diagnostic endpoint with SO_REUSEADDR on Linux and launch the network worker thread.
    /// @note Binding or listening failure throws Error(RetCode::IOFAILED).
    DiagService(AudioCenter &center, const std::string &bind_ip, std::uint16_t port);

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
    AudioCenter &center_;
    DiagMeters meters_;
    // Pending operations release their sessions during io_context destruction.
    bool accept_failed_ = false;
    std::size_t session_count_ = 0;
    asio::io_context io_;
    asio::ip::tcp::acceptor acceptor_;
    asio::steady_timer accept_retry_timer_;
    std::uint16_t port_ = 0;
    std::thread worker_;
};

} // namespace aereborn

#endif // AEREBORN_APP_DIAG_SERVICE_H
