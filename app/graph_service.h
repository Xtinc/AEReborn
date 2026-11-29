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

/// @brief Own the engine and manage endpoint bindings on the control thread.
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

    /// @brief Add a node to the draft graph.
    /// @pre Call on the control thread.
    NodeId add_node(std::unique_ptr<Node> node);

    /// @brief Borrow a draft node as a concrete type on the control thread.
    /// @throws Error RetCode::EPORT for a nonzero port, RetCode::ENODE for an absent node,
    ///               or RetCode::ETYPE for a different node type.
    /// @note Follow the node's contract for concurrent access during rendering.
    template <class T> T &node(NodeId id)
    {
        assert_on_thread();
        return *engine_.node<T>(id);
    }

    PortSpec output_spec(NodeId port);

    void connect(NodeId from, NodeId to);
    void disconnect(NodeId from, NodeId to);
    void disconnect(NodeId to);
    void remove(NodeId node);

    void commit();
    void start();
    void stop() noexcept;

    void set_paused(NodeId node, bool paused);

    /// @brief Retain a registered caller-thread binding across a transfer or concurrent removal.
    std::shared_ptr<NodeBinding> find_transfer_binding(NodeId node) noexcept;

    /// @brief Borrow a node's binding on the control thread, or return nullptr for an unbound node.
    /// @throws Error RetCode::EPORT or RetCode::ENODE for an invalid handle.
    NodeBinding *binding(NodeId node);

    std::string dump_json();

  private:
    void assert_on_thread() const noexcept;
    NodeBinding *find_binding(NodeId node) const noexcept;
    void notify_started(View<const NodeId> current, View<const NodeId> previous) noexcept;

    CommandQueue &commands_;
    Engine engine_;
    std::map<NodeId, std::shared_ptr<NodeBinding>> bindings_;
    std::mutex transfers_mutex_;
    std::map<NodeId, std::shared_ptr<NodeBinding>> transfers_;
};

} // namespace aereborn

#endif // AEREBORN_APP_GRAPH_SERVICE_H
