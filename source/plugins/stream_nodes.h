#ifndef AEREBORN_PLUGINS_STREAM_NODES_H
#define AEREBORN_PLUGINS_STREAM_NODES_H

#include "core/frame_ring.h"
#include "core/graph_gate.h"
#include "core/graph_node.h"
#include "net/net_protocol.h"
#include <array>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>

namespace aereborn
{

/// @brief One producer's playback queue with normal or high-priority routing.
/// @note Serialize preparation and lifecycle calls with producer writes. Close before clearing.
class PlaybackSlot
{
  public:
    struct Status
    {
        bool online;
        bool high_priority;
    };

    struct Read
    {
        std::size_t frames;
        std::size_t port;
        bool keep_active;
    };

    void prepare(std::size_t channels, std::size_t capacity) { ring_.prepare(channels, capacity); }
    std::size_t capacity() const noexcept { return ring_.capacity(); }
    bool busy() const noexcept { return gate_.busy(); }

    void open(bool high_priority, bool keep_active = false) noexcept
    {
        assert(ring_.capacity());
        keep_active_.store(keep_active, std::memory_order_relaxed);
        gate_.open(high_priority ? high_flag : 0);
    }

    void begin_drain(bool high_priority) noexcept
    {
        if (gate_.status().open)
            keep_active_.store(false, std::memory_order_release);
        else if (available())
            open(high_priority);
    }

    void close() noexcept
    {
        gate_.close();
        ring_.clear();
    }

    std::size_t write(IFBlock input) noexcept { return ring_.write(input); }
    std::size_t available() const noexcept { return ring_.available(); }
    bool estimate(std::size_t &frames) const noexcept { return ring_.estimate(frames); }
    std::size_t underrun_frames() const noexcept { return underrun_frames_.load(std::memory_order_relaxed); }
    void reset_underrun() noexcept { underrun_frames_.store(0, std::memory_order_relaxed); }

    Status status() const noexcept
    {
        const auto state = gate_.status();
        return {state.open, (state.flags & high_flag) != 0};
    }

    Read read(OFBlock output) noexcept
    {
        GraphGate::Guard guard(gate_);
        if (!guard)
            return {};
        const std::size_t port = (guard.flags() & high_flag) ? 1 : 0;
        const auto frames = ring_.read(output);
        const bool keep_active = keep_active_.load(std::memory_order_acquire);
        if (keep_active && frames < output.frames())
            underrun_frames_.fetch_add(output.frames() - frames, std::memory_order_relaxed);
        return {frames, port, keep_active};
    }

  private:
    static constexpr unsigned high_flag = 4u;
    FrameRing ring_;
    GraphGate gate_;
    std::atomic<std::size_t> underrun_frames_{0};
    std::atomic<bool> keep_active_{false};
};

/// @brief Sum planar playback slots into normal (port 0) and high-priority (port 1) outputs.
/// @note Each slot has one producer. Serialize slot lifecycle and diagnostics with prepare().
class Player final : public NodeT<0, 2>
{
  public:
    static constexpr std::size_t default_voices = 8;
    static constexpr std::size_t max_voices = 64;

    /// @brief Create a player with at least one voice and an I/O budget of at least one frame.
    Player(BandWidth bandwidth, std::size_t channels, std::size_t voices = default_voices,
           std::chrono::microseconds io_period = std::chrono::milliseconds(10));

    /// @copydoc Node::type_name
    const char *type_name() const noexcept override { return "Player"; }
    /// @copydoc Node::inspect
    void inspect(DiagWriter &out) const override;
    /// @copydoc Node::prepare
    /// @note Changing the period requires a stopped render thread, closed slots, and no attached producer.
    void prepare(BlockPeriod period) override;
    /// @copydoc Node::process
    void process(const ProcessContext &context) noexcept override;

    using Slot = PlaybackSlot;

    PortSpec spec() const noexcept { return outputs()[0]; }
    std::size_t voice_count() const noexcept { return voice_count_; }
    std::size_t capacity() const noexcept { return slots_.empty() ? 0 : slots_.front().capacity(); }
    /// @brief Borrow a prepared slot by index until the next successful period change or destruction.
    Slot &slot(std::size_t index) noexcept { return slots_[index]; }
    /// @copydoc slot(std::size_t)
    const Slot &slot(std::size_t index) const noexcept { return slots_[index]; }

    /// @brief Pin prepared slots for one producer binding on the control thread.
    void attach_producer() noexcept;
    /// @brief Release pinned slots on the control thread after stopping all producer writes.
    void detach_producer() noexcept;
  private:
    const std::chrono::microseconds io_period_;
    const std::size_t voice_count_;
    BlockPeriod period_{};
    bool producer_attached_ = false;
    std::deque<Slot> slots_;
    Buffer scratch_;
};

class NetTx final : public NodeT<1, 0>
{
  public:
    NetTx(PortSpec spec, BlockPeriod packet_period) : NodeT({spec}, {}), packet_period_(packet_period) {}
    const char *type_name() const noexcept override { return "NetTx"; }
    void prepare(BlockPeriod period) override;
    void process(const ProcessContext &context) noexcept override;

    PortSpec spec() const noexcept { return inputs()[0]; }
    BlockPeriod packet_period() const noexcept { return packet_period_; }
    void open() noexcept { gate_.open(); }
    void close() noexcept;
    std::size_t available() const noexcept { return ring_.available(); }
    std::size_t capacity() const noexcept { return ring_.capacity(); }
    std::size_t read(OFBlock output) noexcept { return ring_.read(output); }
    bool input_active() const noexcept { return input_active_.load(std::memory_order_acquire); }
    NetTimePoint last_tick() const noexcept
    {
        return NetTimePoint(NetClock::duration(last_tick_.load(std::memory_order_acquire)));
    }
    NetClock::duration take_max_lateness() noexcept
    {
        return NetClock::duration(max_lateness_.exchange(0, std::memory_order_relaxed));
    }
    std::uint64_t overflow() const noexcept { return overflow_.load(std::memory_order_relaxed); }

  private:
    const BlockPeriod packet_period_;
    FrameRing ring_;
    GraphGate gate_;
    std::atomic<bool> input_active_{false};
    std::atomic<NetClock::rep> last_tick_{0};
    std::atomic<NetClock::rep> max_lateness_{0};
    std::atomic<std::uint64_t> overflow_{0};
};

class NetRx final : public NodeT<0, 2>
{
  public:
    static constexpr std::size_t slot_count = 8;

    explicit NetRx(PortSpec spec) : NodeT({}, {spec, spec}) {}
    const char *type_name() const noexcept override { return "NetRx"; }
    void prepare(BlockPeriod period) override;
    void process(const ProcessContext &context) noexcept override;
    PortSpec spec() const noexcept { return outputs()[0]; }

    PlaybackSlot &slot(std::size_t index) noexcept { return slots_[index]; }
    std::size_t refill_frames() const noexcept { return refill_frames_; }
    std::size_t packet_capacity() const noexcept { return slots_.front().capacity() - refill_frames_; }
    NetTimePoint last_tick() const noexcept
    {
        return NetTimePoint(NetClock::duration(last_tick_.load(std::memory_order_acquire)));
    }

  private:
    std::array<PlaybackSlot, slot_count> slots_;
    Buffer scratch_;
    std::size_t refill_frames_ = 0;
    std::atomic<NetClock::rep> last_tick_{0};
};

} // namespace aereborn

#endif // AEREBORN_PLUGINS_STREAM_NODES_H
