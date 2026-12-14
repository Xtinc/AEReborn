#ifndef AEREBORN_CTL_CPP_H
#define AEREBORN_CTL_CPP_H

#include "aereborn_cpp.h"
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>

// AEReborn C++14 remote control SDK. Link against aereborn::ctl.
// Connects exclusively over local loopback (127.0.0.1) to a running AudioCenter.
namespace aereborn
{

/// @brief Thread-safe synchronous loopback client for live runtime control of an AudioCenter service.
/// @note Exposes only gain, mute, and network destination controls without diagnostic inspection or TUI dependencies.
///       All control methods return RetCode without committing draft changes.
class ControlClient
{
  public:
    /// @brief Construct a disconnected control client.
    ControlClient();

    /// @brief Disconnect and release transport resources.
    ~ControlClient() noexcept;

    ControlClient(const ControlClient &) = delete;
    ControlClient &operator=(const ControlClient &) = delete;
    ControlClient(ControlClient &&other) noexcept;
    ControlClient &operator=(ControlClient &&other) noexcept;

    /// @brief Connect to 127.0.0.1:port, replacing any existing connection.
    /// @param port Nonzero loopback TCP port bound by the target AudioCenter.
    /// @param timeout Positive I/O timeout applied to connecting and subsequent requests on this connection.
    /// @return OK on success, EPARAM for invalid arguments, TIMEOUT on timeout, or IOFAILED on transport error.
    RetCode connect(std::uint16_t port, std::chrono::milliseconds timeout = std::chrono::seconds(5));

    /// @brief Close the active connection, if any.
    void disconnect() noexcept;

    /// @brief Report whether the client currently holds an open loopback connection.
    bool connected() const noexcept;

    /// @brief Return the connected loopback TCP port, or zero when disconnected.
    std::uint16_t port() const noexcept;

    /// @brief Resolve an exact node name on the server. Returns DUPLICATE for an ambiguous name.
    ///        Only writes out on success.
    /// @note Resolve again after a server restart or node recreation.
    RetCode find_node(const std::string &name, NodeId &out);

    /// @brief Set a Matrix node's linear gain target.
    /// @param matrix Matrix handle with port index zero.
    /// @param gain Finite linear gain target.
    RetCode set_gain(NodeId matrix, float gain);

    /// @brief Mute or unmute a node's input port.
    /// @param input Handle selecting the node and zero-based input port.
    /// @param muted True to silence the input port on subsequent blocks.
    RetCode set_imute(NodeId input, bool muted);

    /// @brief Mute or unmute a node's output port.
    /// @param output Handle selecting the node and zero-based output port.
    /// @param muted True to silence the output port on subsequent blocks.
    RetCode set_omute(NodeId output, bool muted);

    /// @brief Add or remove a remote source mute rule on a NetRx node.
    /// @param receiver NetRx handle with port index zero.
    /// @param source Remote sender selector. Empty IPv4 strings act as wildcards.
    /// @param muted True to add the mute rule, false to remove it.
    RetCode set_net_muted(NodeId receiver, const NetSourceId &source, bool muted);

    /// @brief Add a UDP destination to a NetTx sender.
    /// @param sender NetTx handle with port index zero.
    /// @param dest Unicast IPv4 destination address, nonzero UDP port, and receive token.
    RetCode add_net_destination(NodeId sender, const NetDestination &dest);

    /// @brief Remove one UDP destination from a NetTx sender.
    /// @param sender NetTx handle with port index zero.
    /// @param dest Exact destination previously added. Missing targets return ECONN.
    RetCode remove_net_destination(NodeId sender, const NetDestination &dest);

    /// @brief End all outgoing streams and remove all destinations from a NetTx sender.
    /// @param sender NetTx handle with port index zero.
    RetCode clear_net_destinations(NodeId sender);

    /// @brief Return the detail message from the most recent failed call, or empty after a successful call.
    std::string last_error() const;

  private:
    template <class Fn> RetCode with_target(NodeId target, Fn fn, bool allow_port = false);
    RetCode set_port_mute(const char *verb, NodeId target, bool muted);
    RetCode update_destination(const char *verb, NodeId sender, const NetDestination &dest);

    struct State;
    std::unique_ptr<State> state_;
};

} // namespace aereborn

#endif // AEREBORN_CTL_CPP_H
