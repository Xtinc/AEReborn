#ifndef AEREBORN_APP_GRAPH_SERVICE_H
#define AEREBORN_APP_GRAPH_SERVICE_H

#include "core/audio_engine.h"
#include <chrono>
#include <map>
#include <memory>
#include <mutex>
#include <string>

namespace aereborn
{

class Backend;
class CommandQueue;

struct NodeBinding
{
    /// @brief Enable caller-thread transfers when the binding serializes them with its lifecycle operations.
    explicit NodeBinding(bool caller_driven = false) noexcept : caller_driven_(caller_driven) {}
    virtual ~NodeBinding() = default;
    /// @brief Bind to the prepared graph endpoint on the control thread.
    /// @note The endpoint stays alive until unbind() finishes.
    /// @pre The binding and endpoint types agree.
    virtual void bind(Node &endpoint) = 0;
    /// @brief Borrow the current backend for immediate diagnostics on the control thread.
    /// @return The current backend, or nullptr when no backend is open.
    virtual const Backend *backend() const noexcept { return nullptr; }
    /// @brief Emit binding-specific control-plane diagnostics on the control thread.
    /// @note Balance all nested objects and arrays before returning.
    ///       Place binding fields under a dedicated sub-object to avoid colliding with Node::inspect().
    virtual void inspect(DiagWriter & /*out*/) const {}
    /// @brief Report whether the binding belongs in the caller-thread transfer table.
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

    /// @brief Borrow a draft endpoint's binding on the control thread.
    /// @throws Error RetCode::EPORT for a port handle, RetCode::ENODE for an absent node,
    ///               or RetCode::ETYPE for an incompatible or absent binding.
    template <class T> T &binding(NodeId id)
    {
        assert_on_thread();
        if (auto *typed = dynamic_cast<T *>(find_binding(id)))
            return *typed;
        throw_unexpected_node_type(id, *engine_.node(id));
    }

    /// @brief Visit published bindings on the control thread.
    template <class Fn> void for_each_binding(Fn &&fn) const
    {
        assert_on_thread();
        for (const auto &entry : bindings_)
            if (entry.second)
                fn(entry.first, *entry.second);
    }

    BlockPeriod block_period() const noexcept { return engine_.block_period(); }
    std::chrono::milliseconds block_duration() const noexcept
    {
        return std::chrono::milliseconds(static_cast<std::uint32_t>(block_period()));
    }
    PortSpec output_spec(NodeId port);
    bool dirty() const;
    bool in_plan(NodeId node) const;

    void connect(NodeId from, NodeId to);
    void disconnect(NodeId to);
    void remove(NodeId node);

    void commit();
    void start();
    void stop() noexcept;

    void set_paused(NodeId node, bool paused);

    /// @brief Retain a typed binding across a caller-thread transfer or concurrent removal.
    /// @pre T serializes transfers with its lifecycle operations.
    template <class T> std::shared_ptr<T> find_transfer_binding(NodeId node) noexcept
    {
        const std::lock_guard<std::mutex> lock(transfers_mutex_);
        const auto entry = transfers_.find(node);
        if (entry == transfers_.end())
            return {};
        return std::dynamic_pointer_cast<T>(entry->second);
    }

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
