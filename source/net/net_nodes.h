#ifndef AEREBORN_NET_NODES_H
#define AEREBORN_NET_NODES_H

#include "net_protocol.h"
#include "plugins/playback_slot.h"
#include <array>
#include <atomic>

namespace aereborn
{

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

#endif // AEREBORN_NET_NODES_H
