#ifndef AEREBORN_APP_GRAPH_SERVICE_H
#define AEREBORN_APP_GRAPH_SERVICE_H

#include "diag/diag_journal.h"
#include "core/audio_engine.h"
#include <chrono>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>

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

/// @brief Binding that also supports caller-thread PCM transfers serialized with lifecycle calls.
struct TransferBinding : NodeBinding
{
    virtual std::size_t push_pcm(const void * /*data*/, std::size_t /*frames*/) noexcept { return 0; }
    virtual std::size_t pull_pcm(void * /*data*/, std::size_t /*frames*/) noexcept { return 0; }
};

/// @brief Own the engine and manage endpoint bindings on the control thread.
/// @note Only find_transfer_binding() may be called from other threads.
class GraphService
{
  public:
    GraphService(CommandQueue &commands, BlockPeriod period, DiagJournal &journal);
    /// @brief Unbind backends and stop the engine on the control thread.
    ~GraphService();
    DiagJournal &journal() noexcept { return journal_; }

    /// @brief Prepare, bind, and publish an endpoint on the control thread.
    /// @note Only TransferBinding instances share ownership with caller-thread PCM transfers.
    /// @throws Error RetCode::EPARAM when an argument is empty.
    NodeId add_endpoint(std::unique_ptr<Node> endpoint, std::unique_ptr<NodeBinding> binding);

    /// @brief Add a node to the draft graph.
    /// @pre Call on the control thread.
    NodeId add_node(std::unique_ptr<Node> node) { return engine().add_node(std::move(node)); }

    void set_name(NodeId id, const std::string &name) { engine().set_name(id, name); }
    NodeId lookup(const std::string &name) const { return engine().lookup(name); }

    /// @brief Borrow a draft node as a concrete type on the control thread.
    /// @throws Error RetCode::EPORT for a nonzero port, RetCode::ENODE for an absent node,
    ///               or RetCode::ETYPE for a different node type.
    /// @note Follow the node's contract for concurrent access during rendering.
    template <class T> T &node(NodeId id)
    {
        return *engine().node<T>(id);
    }

    template <class T> const T *find_node(NodeId id) const noexcept
    {
        return dynamic_cast<const T *>(engine().find_node(id));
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
    PortSpec output_spec(NodeId port) const { return engine().output_spec(port); }
    bool dirty() const { return engine().dirty(); }
    std::uint64_t plan_generation() const { return engine().plan_generation(); }
    bool in_plan(NodeId node) const { return engine().in_plan(node); }

    void connect(NodeId from, NodeId to) { engine().connect(from, to); }
    void disconnect(NodeId to) { engine().disconnect(to); }
    void remove(NodeId node);

    void commit();
    void start();
    void stop() noexcept;

    void set_paused(NodeId node, bool paused) { engine().set_paused(node, paused); }
    const NodeEntry &draft_entry(NodeId id) const { return engine().draft_entry(id); }

    void set_gain(NodeId matrix, float gain);
    void set_high_priority(NodeId input, bool high);
    void set_imute(NodeId input, bool muted) { engine().set_imute(input, muted); }
    void set_omute(NodeId output, bool muted) { engine().set_omute(output, muted); }

    /// @brief Retain a transfer binding across a caller-thread transfer or concurrent removal.
    std::shared_ptr<TransferBinding> find_transfer_binding(NodeId node) noexcept
    {
        const std::lock_guard<std::mutex> lock(transfers_mutex_);
        const auto it = transfers_.find(node.raw);
        return it == transfers_.end() ? nullptr : it->second;
    }

    /// @brief Atomically edit routes, pause flags or unbound nodes and publish once.
    template <class Fn> void edit_nodes(Fn edit)
    {
        engine().edit_nodes([&] {
            edit();
            commit();
        });
    }

    std::string dump_json();

  private:
    void assert_on_thread() const noexcept;
    Engine &engine() noexcept
    {
        assert_on_thread();
        return engine_;
    }
    const Engine &engine() const noexcept
    {
        assert_on_thread();
        return engine_;
    }
    NodeBinding *find_binding(NodeId node) const noexcept;
    void record_plan() const noexcept;
    void apply_plan(bool start_clock);

    DiagJournal &journal_;
    CommandQueue &commands_;
    Engine engine_;
    std::map<NodeId, std::unique_ptr<NodeBinding>> bindings_;
    // Only the control worker mutates transfers_. Lock writes and caller-thread lookups,
    // never driver operations, which may block on application I/O.
    std::mutex transfers_mutex_;
    std::unordered_map<std::uint64_t, std::shared_ptr<TransferBinding>> transfers_;
};

} // namespace aereborn

#endif // AEREBORN_APP_GRAPH_SERVICE_H
