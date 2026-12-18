#ifndef AEREBORN_CORE_AUDIO_ENGINE_H
#define AEREBORN_CORE_AUDIO_ENGINE_H

#include "draft_graph.h"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace aereborn
{

[[noreturn]] void throw_unexpected_node_type(NodeId id, const Node &node);

/// @brief Owns an audio graph and advances it on an internal software clock.
/// @note Serialize control calls, including node lookup, and destruction on the control side.
///       Control calls from the clock thread throw Error with code RetCode::BUSY.
/// @note Node callbacks must defer control requests without waiting for them.
/// @note block_period() and tick_position() may run concurrently while the Engine is alive.
class Engine
{
    struct RenderPlan;
  public:
    /// @brief Lifecycle state, as observed on the control side.
    enum class State
    {
        Unprepared,
        Ready,
        Running
    };

    /// @brief Construct an engine with an empty draft graph.
    /// @param block_period Fixed duration of each tick.
    /// @throws Error RetCode::EPARAM if the period is unsupported.
    explicit Engine(BlockPeriod block_period);

    /// @brief Stop the clock and release all plans and nodes.
    ~Engine();

    Engine(const Engine &) = delete;
    Engine &operator=(const Engine &) = delete;

    /// @brief Add a node to the draft graph.
    /// @param instance Node to transfer to the engine. The call consumes it on success or failure.
    /// @return The new node ID.
    /// @throws Error RetCode::EPARAM for a null node or invalid port layout, or RetCode::TOOLARGE
    ///               if the port count or identifier space exceeds capacity.
    NodeId add_node(std::unique_ptr<Node> instance);

    void set_name(NodeId id, const std::string &name);
    NodeId lookup(const std::string &name) const;

    /// @brief Prepare a node for this engine's block period before adding it to the draft.
    /// @throws Error As documented for add_node(), or if preparation fails.
    NodeId add_prepared_node(std::unique_ptr<Node> instance);

    /// @brief Construct a node and add it to the draft graph.
    /// @tparam T Concrete node type derived from Node.
    /// @tparam Args Constructor argument types.
    /// @param args Arguments forwarded to the node constructor.
    /// @return The new node ID.
    /// @throws Error As documented for add_node().
    template <class T, class... Args> NodeId emplace_node(Args &&...args)
    {
        require_control_thread();
        return graph_.add_node(std::make_unique<T>(std::forward<Args>(args)...));
    }

    /// @brief Remove a node and its connections from the draft graph.
    /// @param node_id ID of the node to remove.
    /// @throws Error RetCode::EPORT for a nonzero port, or RetCode::ENODE for an absent node.
    void remove_node(NodeId node_id);

    /// @brief Replace a draft node while preserving its ID and connections.
    /// @param node_id ID of the node to replace.
    /// @param replacement New instance with identical port specifications in the same order.
    ///                    The call consumes it on success or failure.
    /// @throws Error RetCode::EPORT for a nonzero port, RetCode::ENODE for an absent node,
    ///               RetCode::EPARAM for a null replacement, or RetCode::INVFMT for a different port layout.
    void replace_node(NodeId node_id, std::unique_ptr<Node> replacement);

    /// @brief Stage a local pause or resume for the next submitted plan.
    /// @param node_id ID of the node to pause or resume.
    /// @param paused True to exclude the node from the next plan, false to make it eligible again.
    /// @throws Error RetCode::EPORT for a nonzero port, or RetCode::ENODE for an absent node.
    void set_paused(NodeId node_id, bool paused);

    /// @brief Mute or unmute a draft node's input port without modifying draft state.
    /// @param input Handle selecting the node and zero-based input port.
    /// @param muted True to silence the input port on subsequent blocks, false to unmute it.
    /// @throws Error RetCode::ENODE for an absent node, or RetCode::EPORT for an out-of-range input port.
    void set_imute(NodeId input, bool muted);

    /// @brief Mute or unmute a draft node's output port without modifying draft state.
    /// @param output Handle selecting the node and zero-based output port.
    /// @param muted True to silence the output port on subsequent blocks, false to unmute it.
    /// @throws Error RetCode::ENODE for an absent node, or RetCode::EPORT for an out-of-range output port.
    void set_omute(NodeId output, bool muted);

    /// @brief Borrow the draft node and its runtime port state for inspection.
    const NodeEntry &draft_entry(NodeId id) const;

    /// @brief Look up a node in the draft graph.
    /// @param node_id ID of the node to look up.
    /// @return A borrowed node pointer.
    /// @throws Error RetCode::EPORT for a nonzero port, or RetCode::ENODE for an absent node.
    /// @note The pointer is valid until removal, replacement, or Engine destruction.
    ///       Follow the node's contract for concurrent access during rendering.
    Node *node(NodeId node_id);

    /// @copydoc node(NodeId)
    const Node *node(NodeId node_id) const;

    /// @brief Borrow a draft node, returning nullptr for a port or absent node.
    const Node *find_node(NodeId node_id) const noexcept;

    /// @brief Read a draft output port's specification, validating the port in the output direction.
    PortSpec output_spec(NodeId port) const;

    /// @brief Report whether a draft node is staged as paused.
    /// @param node_id ID of the node to query.
    /// @throws Error RetCode::EPORT for a nonzero port, or RetCode::ENODE for an absent node.
    bool paused(NodeId node_id) const;

    /// @brief Look up a draft node as a requested type.
    /// @tparam T Node type to cast the result to.
    /// @param node_id ID of the node to look up.
    /// @return A borrowed pointer.
    /// @throws Error As documented for node(NodeId), or RetCode::ETYPE if the cast fails.
    /// @note The pointer follows the same lifetime and access rules as node(NodeId).
    template <class T> T *node(NodeId node_id)
    {
        auto *instance = node(node_id);
        auto *typed_node = dynamic_cast<T *>(instance);
        if (!typed_node)
            throw_unexpected_node_type(node_id, *instance);
        return typed_node;
    }

    /// @brief Connect an output to an input in the draft graph.
    /// @param from Source output port.
    /// @param to Destination input port, which can have only one source.
    /// @return The new connection ID.
    /// @throws Error RetCode::EPORT if either port is unavailable in the requested direction,
    ///               or another status if graph validation fails.
    /// @note Port specifications must match, and the connection must leave the graph acyclic.
    ConnId connect(NodeId from, NodeId to);

    /// @brief Remove a connection from the draft graph.
    /// @param conn_id ID returned by connect().
    /// @throws Error RetCode::ECONN if the connection is absent.
    void disconnect(ConnId conn_id);

    /// @brief Remove the connection feeding the given input in the draft graph.
    /// @throws Error RetCode::ENODE or RetCode::EPORT for an invalid input, or RetCode::ECONN when unconnected.
    void disconnect(NodeId to);

    /// @brief List draft node IDs in ID order, including those outside the current plan.
    std::vector<NodeId> draft_nodes() const;

    /// @brief Copy the configured connections in ID order, including those outside the current plan.
    std::vector<Connection> draft_connections() const;

    /// @brief Discarding a candidate leaves the current plan running.
    class PreparedPlan
    {
      public:
        PreparedPlan(PreparedPlan &&) noexcept;
        ~PreparedPlan();
        explicit operator bool() const noexcept { return static_cast<bool>(plan_); }
        View<const NodeId> nodes() const noexcept;
        bool contains(NodeId id) const noexcept;

      private:
        friend class Engine;
        PreparedPlan() noexcept;
        PreparedPlan(Topology topology, BlockPeriod period);
        std::unique_ptr<RenderPlan> plan_;
    };

    /// @brief Return an empty candidate if the draft has not changed.
    /// @pre Serialize preparation through publication without editing the draft.
    PreparedPlan prepare();
    /// @brief Take over at the next block boundary and retire the old plan on this thread.
    /// @pre Pass this engine's most recent nonempty candidate on the control thread.
    void publish(PreparedPlan plan) noexcept;
    /// @brief Prepare and publish a changed draft, retaining the current plan on failure.
    /// @return True if a new plan was published.
    bool commit();
    bool in_plan(NodeId node) const;

    /// @brief Undo insertion of a new, still disconnected endpoint.
    void discard_new_node(NodeId id, bool previously_dirty) noexcept;

    /// @brief Restore topology if a control-only edit fails before publication.
    /// @pre Only change connections, pause flags or unbound node membership.
    /// NodeEntry objects are shared with the saved draft and must not be edited in place.
    template <class Fn> void edit_nodes(Fn edit)
    {
        require_control_thread();
        auto saved = graph_;
        const auto generation = plan_generation_;
        try
        {
            edit();
        }
        catch (...)
        {
            if (generation == plan_generation_)
                graph_ = std::move(saved);
            throw;
        }
    }

    /// @brief Start the software clock with the current plan and tick position.
    /// @throws Error RetCode::ESTATE before the first successful commit, or RetCode::BUSY if already running.
    /// @note Thread creation exceptions propagate and leave the engine ready to retry.
    void start();

    /// @brief Stop the clock and wait for any in-flight block.
    /// @throws Error RetCode::BUSY if called from this engine's clock thread.
    void stop();

    /// @brief Reset nodes and the tick position while stopped.
    /// @throws Error RetCode::BUSY while running.
    /// @note Resets each node instance held by the draft or current plan once and sets the next tick to zero.
    void reset();

    /// @brief Query the fixed block period.
    /// @return The duration supplied to the constructor.
    BlockPeriod block_period() const noexcept
    {
        return period_;
    }

    /// @brief Query the current tick position.
    /// @return The zero-based position of the next tick, advanced after each completed block.
    std::uint64_t tick_position() const noexcept;

    /// @brief Return the current lifecycle state on the serialized control side.
    State state() const;

    /// @brief Report whether the draft needs a commit, including its initial preparation.
    bool dirty() const;

    /// @brief Count published render plans. Failed and unchanged commits leave this unchanged.
    std::uint64_t plan_generation() const;

    /// @brief Count software-clock periods skipped since construction or reset.
    /// @note May be read concurrently with rendering.
    std::uint64_t missed_periods() const noexcept { return missed_periods_.load(std::memory_order_relaxed); }

    /// @brief Estimate the most recent tick time in microseconds, including clock bookkeeping.
    /// @note May be read concurrently with rendering. Zero until sampled after construction or reset.
    std::uint64_t last_tick_us() const noexcept { return last_tick_us_.load(std::memory_order_relaxed); }

    /// @brief Borrow committed node IDs in execution order, or an empty view before commit.
    /// @note Use on the serialized control side until the next plan publication or destruction.
    View<const NodeId> plan_nodes() const;

    /// @brief Borrow the committed node at the given position in plan_nodes().
    /// @pre The index is less than plan_nodes().size().
    const Node &plan_node_at(std::size_t index) const;

    /// @brief Borrow the committed node and its runtime port state at plan_nodes()[index].
    const NodeEntry &plan_entry_at(std::size_t index) const;

    /// @brief Borrow committed connections, with the same lifetime as plan_nodes().
    View<const Connection> plan_connections() const;

  private:
    class Clock
    {
      public:
        ~Clock() { stop(); }
        void start(Engine &engine);
        void stop() noexcept;

        /// @brief Publish a plan under the clock mutex and wait for takeover.
        /// @tparam Plan Type of the render plan exchanged with the clock.
        /// @param submitted Slot that the clock clears after taking the plan.
        /// @param plan New plan. The caller keeps ownership throughout the wait.
        /// @pre The clock is running and the control side is the sole submitter.
        template <class Plan> void submit_and_wait(std::atomic<Plan *> &submitted, Plan *plan)
        {
            std::unique_lock<std::mutex> lock(mutex_);
            submitted.store(plan, std::memory_order_release);
            applied_.wait(lock, [&submitted]() noexcept { return submitted.load(std::memory_order_acquire) == nullptr; });
        }

      private:
        std::mutex mutex_;
        std::condition_variable changed_;
        std::condition_variable applied_;
        bool stopping_ = false;
        std::thread thread_;
    };

    class Runner
    {
      public:
        Runner() noexcept;
        ~Runner();
        void publish(std::unique_ptr<RenderPlan> &&plan, Clock *live_clock) noexcept;
        View<const NodeId> nodes() const noexcept;
        View<const Connection> connections() const noexcept;
        const NodeEntry &entry_at(std::size_t index) const noexcept;
        bool contains(NodeId id) const noexcept;
        void reset(const DraftGraph &draft) noexcept;
        bool render(BlockPeriod period, std::uint64_t tick, std::chrono::steady_clock::time_point time) noexcept;

      private:
        std::unique_ptr<RenderPlan> current_;
        std::atomic<RenderPlan *> submitted_{nullptr};
        RenderPlan *rendering_ = nullptr; // Clock thread only while running.
    };

    void require_control_thread() const;
    bool tick(std::chrono::steady_clock::time_point tick_time) noexcept;

    const BlockPeriod period_;
    State state_ = State::Unprepared;
    std::atomic<std::uint64_t> position_{0};
    std::uint64_t plan_generation_ = 0;
    std::atomic<std::uint64_t> missed_periods_{0};
    std::atomic<std::uint64_t> last_tick_us_{0};
    DraftGraph graph_;
    Runner runner_;
    Clock clock_; // Joins before the runner and draft are destroyed.
};

} // namespace aereborn

#endif // AEREBORN_CORE_AUDIO_ENGINE_H
