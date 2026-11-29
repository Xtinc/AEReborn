#ifndef AEREBORN_APP_GRAPH_SERVICE_H
#define AEREBORN_APP_GRAPH_SERVICE_H

#include "core/audio_engine.h"
#include <map>
#include <memory>
#include <mutex>
#include <string>

namespace aereborn
{

class Backend;
class CommandQueue;
struct DeviceStatus;

struct NodeBinding
{
    /// @brief Enable caller-thread registration for a binding that serializes its own transfers and lifecycle.
    explicit NodeBinding(bool caller_driven = false) noexcept : caller_driven_(caller_driven) {}
    virtual ~NodeBinding() = default;
    /// @brief Bind to the prepared graph endpoint on the control thread.
    /// @note The endpoint stays alive until unbind() finishes.
    /// @throws Error RetCode::ETYPE if the endpoint type is incompatible.
    virtual void bind(Node &endpoint) = 0;
    /// @brief Borrow the current backend for immediate diagnostics on the control thread.
    /// @return The current backend, or nullptr when no backend is open.
    virtual const Backend *backend() const noexcept = 0;
    /// @brief Return hardware status for immediate diagnostics on the control thread.
    /// @note Borrowed strings stay valid until the next lifecycle or device event.
    virtual DeviceStatus device_status() const noexcept;
    /// @brief Report whether to expose this binding through the caller-thread registry.
    bool caller_driven() const noexcept { return caller_driven_; }
    virtual void start() = 0;
    /// @brief Publish a start once the entire graph operation has succeeded.
    virtual void on_started() noexcept {}
    virtual void stop() noexcept = 0;
    /// @brief Release any endpoint borrowed by this binding, including after a failed bind.
    /// @note Safe to call on the control thread when already unbound.
    virtual void unbind() noexcept = 0;

  private:
    const bool caller_driven_;
};

/// @brief Own the graph, its public handles, and its backends on the control thread.
/// @note Only find_transfer_binding() may be called from other threads.
class GraphService
{
  public:
    GraphService(CommandQueue &commands, BlockPeriod period);
    /// @brief Unbind backends and stop the engine on the control thread.
    ~GraphService();

    /// @brief Prepare, bind, and publish an endpoint on the control thread.
    /// @param binding The initially unbound backend binding to publish on success.
    /// @throws Error RetCode::EPARAM when an argument is empty.
    NodeId add_endpoint(std::unique_ptr<Node> endpoint, std::shared_ptr<NodeBinding> binding);
    NodeId create_mixer(BandWidth bandwidth, std::size_t channels, std::size_t inputs);
    NodeId create_matrix(BandWidth bandwidth, std::size_t input_channels, std::size_t output_channels,
                         View<const float> coefficients, float gain);
    NodeId create_convert(PortSpec input, PortSpec output);
    PortSpec output_spec(NodeId port);

    void connect(NodeId from, NodeId to);
    void disconnect(NodeId from, NodeId to);
    void disconnect(NodeId to);
    void remove(NodeId node);

    void commit();
    void start();
    void stop() noexcept;

    void set_paused(NodeId node, bool paused);
    void set_gain(NodeId matrix, float gain);
    void set_muted(NodeId mixer_port, bool muted);
    void set_high_priority(NodeId mixer_port, bool high);

    /// @brief Retain a registered caller-thread binding across a transfer or concurrent removal.
    std::shared_ptr<NodeBinding> find_transfer_binding(NodeId node) noexcept;

    /// @brief Borrow a node's binding on the control thread, or return nullptr for an unbound node.
    /// @throws Error RetCode::EPORT or RetCode::ENODE for an invalid handle.
    NodeBinding *binding(NodeId node);

    std::string dump_json();

  private:
    using NodeMap = std::map<NodeId, std::shared_ptr<NodeBinding>>;

    NodeId add_node(std::unique_ptr<Node> node);
    NodeMap::iterator insert_node(std::unique_ptr<Node> node);
    NodeMap::iterator find_node(NodeId node);
    NodeBinding *find_endpoint(NodeId node) noexcept;
    void notify_started(View<const NodeId> current, View<const NodeId> previous) noexcept;

    CommandQueue &commands_;
    Engine engine_;
    NodeMap nodes_;
    std::mutex transfers_mutex_;
    std::map<NodeId, std::shared_ptr<NodeBinding>> transfers_;
};

} // namespace aereborn

#endif // AEREBORN_APP_GRAPH_SERVICE_H
