#ifndef AEREBORN_DIAG_CONTROL_CLIENT_H
#define AEREBORN_DIAG_CONTROL_CLIENT_H

#include "diag/diag_transport.h"
#include "net/net_protocol.h"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>

namespace aereborn
{

/// @brief Thread-safe TCP client for live runtime control of an AudioCenter service.
/// @note Exposes only gain, mute, WAV playback, and network destination controls without diagnostic
///       inspection or TUI dependencies. All control methods return RetCode without committing draft changes.
class ControlClient
{
  public:
    /// @brief Construct a disconnected control client.
    ControlClient() = default;

    /// @brief Stop background reconnection, close the socket, and release resources.
    /// @pre All external calls on this instance have returned.
    ~ControlClient() noexcept;

    ControlClient(const ControlClient &) = delete;
    ControlClient &operator=(const ControlClient &) = delete;

    /// @brief Connect and enable background auto-reconnect.
    /// @param ip Unicast IPv4 address, or empty for loopback.
    /// @param port Nonzero TCP port bound by the target AudioCenter.
    /// @return OK if the initial connection succeeded, EPARAM for invalid endpoints, or IOFAILED/TIMEOUT if the
    ///         server is not yet available (background auto-reconnect remains active until disconnect()).
    RetCode connect(const std::string &ip, std::uint16_t port);

    /// @brief Stop background auto-reconnect and close the active connection, if any.
    void disconnect() noexcept;

    /// @brief Report whether the client currently holds an open TCP connection.
    bool connected() const noexcept;

    /// Each call resolves the exact UTF-8 name and applies the change in one server operation.
    /// Calls during reconnection return IOFAILED. Commands are never replayed.
    RetCode set_gain(const std::string &matrix, float gain);
    RetCode set_imute(const std::string &name, std::size_t port, bool muted);
    RetCode set_omute(const std::string &name, std::size_t port, bool muted);

    /// Empty IPv4 addresses match any address. The sender token is always exact.
    RetCode set_net_muted(const std::string &receiver, const NetSourceId &source, bool muted);

    /// Destinations require a unicast IPv4 address and a nonzero UDP port.
    RetCode add_net_destination(const std::string &sender, const NetDestination &dest);
    RetCode remove_net_destination(const std::string &sender, const NetDestination &dest);
    RetCode clear_net_destinations(const std::string &sender);

    /// Play a server-local WAV file on a named Player node.
    /// Repeat counts extra passes (0 plays once, negative loops). Gain must be finite and nonnegative.
    RetCode play(const std::string &player, const std::string &path,
                 int repeat = 0, bool high_priority = false, float gain = 1.0f);
    /// Stop one playing path on a named Player node, or pass an empty path to stop all voices.
    RetCode stop_play(const std::string &player, const std::string &path = {});

  private:
    RetCode try_connect() noexcept;
    void monitor();
    RetCode execute(const std::string &name, const std::string &command);
    RetCode set_port_mute(const char *verb, const std::string &name, std::size_t port, bool muted);
    RetCode update_destination(const char *verb, const std::string &sender, const NetDestination &dest);

    std::mutex mutex_;
    std::condition_variable wake_;
    DiagTransport transport_;
    asio::ip::tcp::endpoint target_;
    std::atomic<bool> reconnect_{false};
    std::chrono::milliseconds delay_{0}; // Set by connect() before releasing the worker.
    bool stopping_ = false;
    std::thread worker_;
};

} // namespace aereborn

#endif // AEREBORN_DIAG_CONTROL_CLIENT_H
