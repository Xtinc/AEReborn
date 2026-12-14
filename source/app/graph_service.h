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
    virtual ~NodeBinding() = default;
    /// @brief Bind to the prepared graph endpoint on the control thread.
    /// @note The endpoint stays alive until unbind() finishes.
    /// @pre The binding and endpoint types agree.
    virtual void bind(NodeId id, Node &endpoint) = 0;
    /// @brief Borrow the current backend for immediate diagnostics on the control thread.
    /// @return The current backend, or nullptr when no backend is open.
    virtual const Backend *backend() const noexcept { return nullptr; }
    /// @brief Emit binding-specific control-plane diagnostics on the control thread.
    /// @note Balance all nested objects and arrays before returning.
    ///       Place binding fields under a dedicated sub-object to avoid colliding with Node::inspect().
    virtual void inspect(DiagWriter & /*out*/) const {}
    virtual void start() = 0;
    /// @brief Publish a start once the entire graph operation has succeeded.
    virtual void on_started() noexcept {}
    virtual void stop() noexcept = 0;
    /// @brief Release any endpoint borrowed by this binding, including after a failed bind.
    /// @note Safe to call on the control thread when already unbound.
    virtual void unbind() noexcept = 0;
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
    NodeId add_endpoint(std::unique_ptr<Node> endpoint, std::unique_ptr<NodeBinding> binding,
                        NodeName name = {});

    /// @brief Publish a transfer binding whose lifecycle calls are serialized with caller-thread I/O.
    NodeId add_transfer_endpoint(std::unique_ptr<Node> endpoint, std::unique_ptr<NodeBinding> binding,
                                 const std::string &name = {});

    /// @brief Add a node to the draft graph.
    /// @pre Call on the control thread.
    NodeId add_node(std::unique_ptr<Node> node, const std::string &name = {});

    NodeId lookup(const std::string &name) const;

    /// @brief Borrow a draft node as a concrete type on the control thread.
    /// @throws Error RetCode::EPORT for a nonzero port, RetCode::ENODE for an absent node,
    ///               or RetCode::ETYPE for a different node type.
    /// @note Follow the node's contract for concurrent access during rendering.
    template <class T> T &node(NodeId id)
    {
        assert_on_thread();
        return *engine_.node<T>(id);
    }

    template <class T> const T *find_node(NodeId id) const noexcept
    {
        assert_on_thread();
        return dynamic_cast<const T *>(engine_.find_node(id));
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
    const NodeEntry &draft_entry(NodeId id) const
    {
        assert_on_thread();
        return engine_.draft_entry(id);
    }

    void set_imute(NodeId input, bool muted);
    void set_omute(NodeId output, bool muted);

    /// @brief Retain a typed binding across a caller-thread transfer or concurrent removal.
    /// @pre T serializes transfers with its lifecycle operations.
    template <class T> std::shared_ptr<T> find_transfer_binding(NodeId node) noexcept
    {
        const std::lock_guard<std::mutex> lock(bindings_mutex_);
        const auto it = bindings_.find(node);
        return it == bindings_.end() ? nullptr : std::dynamic_pointer_cast<T>(it->second.transfer);
    }

    /// @brief Atomically edit unbound diagnostic nodes and publish the resulting plan.
    template <class Fn> void edit_nodes(Fn edit)
    {
        assert_on_thread();
        engine_.edit_nodes([&] {
            edit();
            commit();
        });
    }

    using PrepareInspectFn = void (*)(void *);
    void set_prepare_inspect(PrepareInspectFn fn, void *context) noexcept
    {
        assert_on_thread();
        prepare_inspect_ = fn;
        inspect_context_ = context;
    }

    std::string dump_json();

  private:
    struct BindingEntry
    {
        std::unique_ptr<NodeBinding> owned;
        std::shared_ptr<NodeBinding> transfer;
        NodeBinding *get() const noexcept { return owned ? owned.get() : transfer.get(); }
    };

    NodeId bind_endpoint(std::unique_ptr<Node> endpoint, std::unique_ptr<NodeBinding> binding,
                         bool transfer, NodeName name);
    void assert_on_thread() const noexcept;
    NodeBinding *find_binding(NodeId node) const noexcept;
    void apply_plan(bool start_clock);

    CommandQueue &commands_;
    Engine engine_;
    // Only the control worker mutates the map. Lock writes and caller-thread lookups,
    // never driver operations, which may block on application I/O.
    std::mutex bindings_mutex_;
    std::map<NodeId, BindingEntry> bindings_;
    PrepareInspectFn prepare_inspect_ = nullptr;
    void *inspect_context_ = nullptr;
};

} // namespace aereborn

#endif // AEREBORN_APP_GRAPH_SERVICE_H
