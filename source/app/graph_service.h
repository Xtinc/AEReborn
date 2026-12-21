#ifndef AEREBORN_APP_GRAPH_SERVICE_H
#define AEREBORN_APP_GRAPH_SERVICE_H

#include "diag/diag_journal.h"
#include "core/audio_engine.h"
#include "core/graph.h"
#include <chrono>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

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
    NodeId add_endpoint(std::unique_ptr<Node> endpoint, std::unique_ptr<NodeBinding> binding,
                        const std::string &name = {});

    /// @brief Add a node to the draft graph.
    /// @pre Call on the control thread.
    NodeId add_node(std::unique_ptr<Node> node) { return draft().add_node(std::move(node)); }

    void set_name(NodeId id, const std::string &name);
    NodeId lookup(const std::string &name) const { return draft().lookup(name); }

    /// @brief Borrow a draft node as a concrete type on the control thread.
    /// @throws Error RetCode::EPORT for a nonzero port, RetCode::ENODE for an absent node,
    ///               or RetCode::ETYPE for a different node type.
    /// @note Follow the node's contract for concurrent access during rendering.
    template <class T> T &node(NodeId id)
    {
        return *draft().node<T>(id);
    }

    template <class T> const T *find_node(NodeId id) const noexcept
    {
        return dynamic_cast<const T *>(draft().node_if_present(id));
    }

    /// @brief Borrow a draft endpoint's binding on the control thread.
    /// @throws Error RetCode::EPORT for a port handle, RetCode::ENODE for an absent node,
    ///               or RetCode::ETYPE for an incompatible or absent binding.
    template <class T> T &binding(NodeId id)
    {
        const auto &node = *draft().node(id);
        if (auto *typed = dynamic_cast<T *>(find_binding(id)))
            return *typed;
        throw_unexpected_node_type(id, node);
    }

    BlockPeriod block_period() const noexcept { return engine_.block_period(); }
    std::chrono::milliseconds block_duration() const noexcept
    {
        return std::chrono::milliseconds(static_cast<std::uint32_t>(block_period()));
    }
    PortSpec output_spec(NodeId port) const { return draft().output_spec(port); }
    bool dirty() const { return draft().dirty(); }
    std::uint64_t plan_generation() const { assert_on_thread(); return engine_.plan_generation(); }
    bool in_plan(NodeId node) const
    {
        assert_on_thread();
        const auto *plan = engine_.current_plan();
        return plan && plan->contains(node);
    }

    void connect(NodeId from, NodeId to) { draft().connect(from, to); }
    void disconnect(NodeId to) { draft().disconnect(to); }
    void remove(NodeId node);

    void commit() { apply_plan(false); }
    void start() { apply_plan(true); }
    void stop() noexcept;

    void set_paused(NodeId node, bool paused) { draft().set_paused(node, paused); }
    const NodeEntry &draft_entry(NodeId id) const { return draft().entry(id); }

    void set_gain(NodeId matrix, float gain);
    void set_high_priority(NodeId input, bool high);
    void set_imute(NodeId input, bool muted) { draft().set_imute(input, muted); }
    void set_omute(NodeId output, bool muted) { draft().set_omute(output, muted); }

    /// @brief Retain a transfer binding across a caller-thread transfer or concurrent removal.
    std::shared_ptr<TransferBinding> find_transfer_binding(NodeId node) noexcept
    {
        const std::lock_guard<std::mutex> lock(transfers_mutex_);
        const auto it = transfers_.find(node.raw);
        return it == transfers_.end() ? nullptr : it->second;
    }

    /// @brief Atomically edit routes, pause flags, unbound nodes or staged removals and publish once.
    template <class Fn> void edit_nodes(Fn edit)
    {
        // Only the topology is copied. Runtime parameters in shared entries are outside this transaction.
        auto saved = draft();
        const auto pending = pending_removals_.size();
        try
        {
            edit();
            commit();
        }
        catch (...)
        {
            graph_ = std::move(saved);
            pending_removals_.resize(pending);
            throw;
        }
    }

    std::string dump_json();

  private:
    void assert_on_thread() const noexcept;
    Graph &draft() noexcept
    {
        assert_on_thread();
        return graph_;
    }
    const Graph &draft() const noexcept
    {
        assert_on_thread();
        return graph_;
    }
    NodeBinding *find_binding(NodeId node) const noexcept;
    void unbind(NodeId node) noexcept;
    void finish_removals() noexcept;
    void apply_plan(bool start_clock);
    void stop_departed(const RenderPlan &previous, const RenderPlan *next) noexcept;

    DiagJournal &journal_;
    CommandQueue &commands_;
    Graph graph_;
    Engine engine_;
    // Bindings borrow endpoints even if they never entered a plan. Keep those nodes through unbind().
    std::vector<std::shared_ptr<const NodeEntry>> pending_removals_;
    std::map<NodeId, std::unique_ptr<NodeBinding>> bindings_;
    // Only the control worker mutates transfers_. Lock writes and caller-thread lookups,
    // never driver operations, which may block on application I/O.
    std::mutex transfers_mutex_;
    std::unordered_map<std::uint64_t, std::shared_ptr<TransferBinding>> transfers_;
};

} // namespace aereborn

#endif // AEREBORN_APP_GRAPH_SERVICE_H
