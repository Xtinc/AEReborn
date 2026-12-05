#ifndef AEREBORN_PLUGINS_ENDPOINT_H
#define AEREBORN_PLUGINS_ENDPOINT_H

#include "core/frame_ring.h"
#include "core/graph_node.h"
#include "core/graph_gate.h"
#include <atomic>
#include <chrono>
#include <cstddef>

namespace aereborn
{

class Backend;

enum class EndpointClock { Independent, Graph };

/// @brief Graph-side capture node receiving planar F32P frames from its bound backend.
/// @note The graph is the sole consumer. Serialize prepare() with binding.
class Capture final : public NodeT<0, 1>
{
  public:
    /// @brief Construct a capture node with one fixed F32P output.
    /// @param rate Graph-side sample rate.
    /// @param channels Number of output channels.
    /// @param io_period Maximum duration of one external batch, used to size the queue.
    /// @param io_frames Exact I/O frame budget for synchronous callbacks. Zero uses the period.
    /// @param clock Selects independent-device or graph-clocked queue sizing.
    /// @throws Error RetCode::EPARAM If the port specification is invalid or the I/O period is nonpositive.
    Capture(BandWidth rate, std::size_t channels, std::chrono::microseconds io_period,
            std::size_t io_frames = 0, EndpointClock clock = EndpointClock::Independent);

    /// @brief Prepare the queue for the graph period on the control side.
    /// @param period Graph block period.
    /// @throws Error RetCode::EPARAM for an unsupported period, RetCode::BUSY if changing it while bound,
    ///               or RetCode::TOOLARGE if the queue exceeds its capacity limit.
    void prepare(BlockPeriod period) override;

    /// @copydoc Node::process
    /// @note Fills missing output frames with silence, including while offline or waiting for prefill.
    void process(const ProcessContext &context) noexcept override;

    /// @brief Return the fixed F32P output specification.
    PortSpec spec() const noexcept { return outputs()[0]; }

    /// @copydoc Node::type_name
    const char *type_name() const noexcept override { return "Capture"; }
    /// @copydoc Node::inspect
    void inspect(DiagWriter &out) const override;

    /// @brief Report whether a backend has claimed this endpoint.
    bool bound() const noexcept { return backend_bound_.load(std::memory_order_acquire); }

    /// @brief Report whether the graph gate is open.
    bool online() const noexcept;

    /// @brief Report whether the queue has released or bypassed its startup prefill gate.
    bool steady() const noexcept { return primed_.load(std::memory_order_acquire); }

    /// @brief Return the external batch duration budget used to size the queue.
    std::chrono::microseconds io_period() const noexcept { return io_period_; }

    std::size_t io_frames() const noexcept { return io_frames_; }

    /// @brief Return the queue capacity in frames, or zero before preparation.
    /// @pre Serialize with prepare().
    std::size_t capacity() const noexcept { return ring_.capacity(); }

    /// @brief Sample queue occupancy without blocking the graph or I/O.
    /// @return False if a usable estimate is unavailable.
    /// @pre Serialize with prepare().
    bool estimate_queued_frames(std::size_t &frames) const noexcept { return ring_.estimate(frames); }

    /// @brief Count missing output frames on the graph side since open or reset.
    std::size_t underrun_frames() const noexcept { return underrun_frames_.load(std::memory_order_relaxed); }

    /// @copydoc Node::reset
    void reset() noexcept override { underrun_frames_.store(0, std::memory_order_relaxed); }

  private:
    friend class Backend;

    /// @brief Allow graph reads. With prefill enabled, reads wait for half the queue capacity.
    /// @pre The backend is bound and the graph gate is closed.
    /// @note Called by the I/O worker before its first write.
    void open(bool prefill) noexcept;

    /// @brief Close graph reads, wait for queue access to finish, and discard remaining frames.
    /// @note Called by the I/O worker after its last write.
    void close() noexcept;

    /// @brief Queue as many input frames as space allows, from the I/O worker.
    void write(IFBlock input) noexcept { ring_.write(input); }

    /// @brief Return the half-capacity prefill and drift target in frames.
    /// @pre Serialize with prepare().
    std::size_t target_frames() const noexcept { return ring_.capacity() / 2; }

    /// @brief Return the current number of queued frames.
    /// @pre Call from the external producer or while both sides are idle.
    std::size_t available() const noexcept { return ring_.available(); }

    const std::chrono::microseconds io_period_;
    const std::size_t io_frames_;
    const EndpointClock clock_;
    BlockPeriod period_{};
    FrameRing ring_;
    std::atomic<bool> backend_bound_{false};
    GraphGate gate_;
    std::atomic<bool> primed_{false};
    std::atomic<std::size_t> underrun_frames_{0};
};

/// @brief Graph-side playback node delivering planar F32P frames to its bound backend.
/// @note The graph is the sole producer. Serialize prepare() with binding.
class Playback final : public NodeT<1, 0>
{
  public:
    /// @brief Construct a playback node with one fixed F32P input.
    /// @param rate Graph-side sample rate.
    /// @param channels Number of input channels.
    /// @param io_period Maximum duration of one external batch, used to size the queue.
    /// @param io_frames Exact I/O frame budget for synchronous callbacks. Zero uses the period.
    /// @param clock Selects independent-device or graph-clocked queue sizing.
    /// @throws Error RetCode::EPARAM If the port specification is invalid or the I/O period is nonpositive.
    Playback(BandWidth rate, std::size_t channels, std::chrono::microseconds io_period,
             std::size_t io_frames = 0, EndpointClock clock = EndpointClock::Independent);

    /// @brief Prepare the queue for the graph period on the control side.
    /// @param period Graph block period.
    /// @throws Error RetCode::EPARAM for an unsupported period, RetCode::BUSY if changing it while bound,
    ///               or RetCode::TOOLARGE if the queue exceeds its capacity limit.
    void prepare(BlockPeriod period) override;

    /// @copydoc Node::process
    /// @note Copies graph input while graph writes are enabled and space is available.
    void process(const ProcessContext &context) noexcept override;

    /// @brief Return the fixed F32P input specification.
    PortSpec spec() const noexcept { return inputs()[0]; }

    /// @copydoc Node::type_name
    const char *type_name() const noexcept override { return "Playback"; }
    /// @copydoc Node::inspect
    void inspect(DiagWriter &out) const override;

    /// @brief Report whether a backend has claimed this endpoint.
    bool bound() const noexcept { return backend_bound_.load(std::memory_order_acquire); }

    /// @brief Report whether the graph gate is open.
    bool online() const noexcept;

    /// @brief Report whether the queue has released or bypassed its startup prefill gate.
    bool steady() const noexcept { return primed_.load(std::memory_order_acquire); }

    /// @brief Return the external batch duration budget used to size the queue.
    std::chrono::microseconds io_period() const noexcept { return io_period_; }

    std::size_t io_frames() const noexcept { return io_frames_; }

    /// @brief Return the queue capacity in frames, or zero before preparation.
    /// @pre Serialize with prepare().
    std::size_t capacity() const noexcept { return ring_.capacity(); }

    /// @brief Sample queue occupancy without blocking the graph or I/O.
    /// @return False if a usable estimate is unavailable.
    /// @pre Serialize with prepare().
    bool estimate_queued_frames(std::size_t &frames) const noexcept { return ring_.estimate(frames); }

    /// @brief Count discarded input frames on the graph side since open or reset.
    std::size_t overflow_frames() const noexcept { return overflow_frames_.load(std::memory_order_relaxed); }

    /// @copydoc Node::reset
    void reset() noexcept override { overflow_frames_.store(0, std::memory_order_relaxed); }

  private:
    friend class Backend;

    /// @brief Allow graph writes. With prefill enabled, I/O reads wait for the startup watermark.
    /// @pre The backend is bound and the graph gate is closed.
    /// @note Called by the I/O worker before its first read.
    void open(bool prefill) noexcept;

    /// @brief Close graph writes and wait for queue access to finish, leaving frames for the I/O worker.
    void close_graph() noexcept;

    /// @brief Close graph writes, wait for queue access to finish, and discard remaining frames.
    /// @note Called by the I/O worker after its last read.
    void close() noexcept;

    /// @brief Copy available planar F32P frames from the queue into the output view.
    /// @param output Writable sample view borrowed for the duration of the call.
    /// @return Frames copied, or zero while waiting for prefill or when the queue is empty.
    /// @pre A nonempty view matches the node's channel count. Call from the I/O worker.
    std::size_t read(OFBlock output) noexcept;

    /// @brief Return the half-capacity drift target in frames.
    /// @pre Serialize with prepare().
    std::size_t target_frames() const noexcept { return ring_.capacity() / 2; }

    /// @brief Return the current number of queued frames.
    /// @pre Call from the external consumer or while both sides are idle.
    std::size_t available() const noexcept { return ring_.available(); }

    const std::chrono::microseconds io_period_;
    const std::size_t io_frames_;
    const EndpointClock clock_;
    BlockPeriod period_{};
    FrameRing ring_;
    std::size_t prefill_frames_ = 0;
    std::atomic<bool> backend_bound_{false};
    GraphGate gate_;
    std::atomic<bool> primed_{false};
    std::atomic<std::size_t> overflow_frames_{0};
};

} // namespace aereborn

#endif
