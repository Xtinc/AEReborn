#ifndef AEREBORN_AUDIO_CENTER_H
#define AEREBORN_AUDIO_CENTER_H

#include "audio_types.h"
#include <memory>
#include <string>

namespace aereborn
{

/// @brief Own an audio graph, its control thread, and its runtime lifecycle.
/// @note Control calls serialize on a control thread and may block. They report validation
///       and operation failures through Error. Allocation and thread creation exceptions propagate.
/// @note Plugin and endpoint functions are declared in audio_plugins.h.
class AudioCenter
{
  public:
    /// @brief Construct a graph with the given software clock period.
    /// @param period Duration of one engine tick.
    /// @throws Error RetCode::EPARAM if the period is unsupported.
    explicit AudioCenter(BlockPeriod period = BlockPeriod::INR_10MS);

    /// @brief Unbind all endpoints, release their resources, and stop the software clock.
    /// @pre All external calls on this instance have returned.
    ~AudioCenter() noexcept;

    AudioCenter(const AudioCenter &) = delete;
    AudioCenter &operator=(const AudioCenter &) = delete;

    /// @brief Read the graph-side specification of an output port.
    /// @param port Handle selecting the source output port.
    PortSpec output_spec(NodeId port) const;

    /// @brief Stage a connection between ports with identical sample rate, channel count and sample format.
    /// @param from Source output port.
    /// @param to Destination input port.
    /// @throws Error RetCode::INVFMT if the port specifications differ.
    void connect(NodeId from, NodeId to);
    /// @brief Stage removal of the given connection.
    /// @param from Source output port.
    /// @param to Destination input port.
    void disconnect(NodeId from, NodeId to);
    /// @brief Stage removal of the connection at the destination input.
    /// @param to Destination input port.
    /// @note After commit, unpaused outputs without a source receive silence while the graph runs.
    void disconnect(NodeId to);
    /// @brief Remove a node and its connections from the draft.
    /// @param node Handle with port index zero.
    /// @note Endpoint removal unbinds immediately, including when an old plan still contains it.
    void remove(NodeId node);

    /// @brief Publish the draft and reconcile backend starts and stops while running.
    /// @note Graph preparation failure retains the current plan. If a backend fails to start
    ///       after publication, the new plan remains current and the graph stops. A backend
    ///       may handle its own start failure when configured for recovery.
    void commit();
    /// @brief Commit pending edits, start the backends in the plan, and start the clock.
    void start();
    /// @brief Stop the backends and clock.
    /// @note Each endpoint follows its own drain and resource lifetime rules.
    void stop() noexcept;

    /// @brief Stage a node pause or resume for the next commit.
    /// @param node Handle with port index zero.
    /// @param paused True to pause, false to resume.
    void set_paused(NodeId node, bool paused);
    /// @brief Describe the configured graph as JSON with live backend metrics and committed execution order.
    std::string dump_json() const;

  private:
    friend struct CenterAccess;

    struct State;
    std::unique_ptr<State> state_;
};

} // namespace aereborn

#endif // AEREBORN_AUDIO_CENTER_H
