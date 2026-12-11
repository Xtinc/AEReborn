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

/// @brief Shared queue and immutable port layout for device and PCM endpoints.
/// @note Serialize prepare() with binding.
class Endpoint : public Node
{
  public:
    View<const PortSpec> inputs() const noexcept final
    {
        return capture_ ? View<const PortSpec>{} : View<const PortSpec>{&spec_, 1};
    }
    View<const PortSpec> outputs() const noexcept final
    {
        return capture_ ? View<const PortSpec>{&spec_, 1} : View<const PortSpec>{};
    }
    void prepare(BlockPeriod period) final;
    void inspect(DiagWriter &out) const final;
    void reset() noexcept final { lost_frames_.store(0, std::memory_order_relaxed); }

    bool is_capture() const noexcept { return capture_; }
    PortSpec spec() const noexcept { return spec_; }
    bool bound() const noexcept { return backend_bound_.load(std::memory_order_acquire); }
    bool online() const noexcept { return gate_.status().open; }
    bool steady() const noexcept { return primed_.load(std::memory_order_acquire); }
    std::chrono::microseconds io_period() const noexcept { return io_period_; }
    std::size_t io_frames() const noexcept { return io_frames_; }
    std::size_t capacity() const noexcept { return ring_.capacity(); }
    bool estimate_queued_frames(std::size_t &frames) const noexcept { return ring_.estimate(frames); }

  protected:
    Endpoint(bool capture, BandWidth rate, std::size_t channels, std::chrono::microseconds io_period,
             std::size_t io_frames, EndpointClock clock);

    bool prefill_ready() noexcept;
    std::size_t lost_frames() const noexcept { return lost_frames_.load(std::memory_order_relaxed); }
    void count_lost_frames(std::size_t frames) noexcept { lost_frames_.fetch_add(frames, std::memory_order_relaxed); }

    FrameRing ring_;
    GraphGate gate_;

  private:
    friend class Backend;

    void open(bool prefill) noexcept;
    void close() noexcept;
    std::size_t available() const noexcept { return ring_.available(); }
    std::size_t target_frames() const noexcept { return capacity() / 2; }

    const PortSpec spec_;
    const std::chrono::microseconds io_period_;
    const std::size_t io_frames_;
    const EndpointClock clock_;
    const bool capture_;
    BlockPeriod period_{};
    std::size_t prefill_frames_ = 0;
    std::atomic<bool> backend_bound_{false};
    std::atomic<bool> primed_{false};
    std::atomic<std::size_t> lost_frames_{0};
};

/// @brief Graph-side capture node. The graph is the sole consumer of the queue.
class Capture final : public Endpoint
{
  public:
    Capture(BandWidth rate, std::size_t channels, std::chrono::microseconds io_period,
            std::size_t io_frames = 0, EndpointClock clock = EndpointClock::Independent)
        : Endpoint(true, rate, channels, io_period, io_frames, clock) {}

    const char *type_name() const noexcept override { return "Capture"; }
    void process(const ProcessContext &context) noexcept override;
    std::size_t underrun_frames() const noexcept { return lost_frames(); }
};

/// @brief Graph-side playback node. The graph is the sole producer of the queue.
class Playback final : public Endpoint
{
  public:
    Playback(BandWidth rate, std::size_t channels, std::chrono::microseconds io_period,
             std::size_t io_frames = 0, EndpointClock clock = EndpointClock::Independent)
        : Endpoint(false, rate, channels, io_period, io_frames, clock) {}

    const char *type_name() const noexcept override { return "Playback"; }
    void process(const ProcessContext &context) noexcept override;
    std::size_t overflow_frames() const noexcept { return lost_frames(); }
};

} // namespace aereborn

#endif
