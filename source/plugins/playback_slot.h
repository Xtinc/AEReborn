#ifndef AEREBORN_PLUGINS_PLAYBACK_SLOT_H
#define AEREBORN_PLUGINS_PLAYBACK_SLOT_H

#include "core/frame_ring.h"
#include "core/graph_gate.h"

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

    void open(bool high_priority, bool draining = false) noexcept
    {
        assert(ring_.capacity());
        draining_.store(draining, std::memory_order_relaxed);
        gate_.open(high_priority ? high_flag : 0);
    }

    void begin_drain(bool high_priority) noexcept
    {
        if (gate_.status().open)
            draining_.store(true, std::memory_order_release);
        else if (available())
            open(high_priority, true);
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

    Read read(OFBlock output, bool network_playback) noexcept
    {
        GraphGate::Guard guard(gate_);
        if (!guard)
            return {};
        const std::size_t port = (guard.flags() & high_flag) ? 1 : 0;
        const auto frames = ring_.read(output);
        const bool keep_active = network_playback && !draining_.load(std::memory_order_acquire);
        if (keep_active && frames < output.frames())
            underrun_frames_.fetch_add(output.frames() - frames, std::memory_order_relaxed);
        return {frames, port, keep_active};
    }

  private:
    static constexpr unsigned high_flag = 4u;
    FrameRing ring_;
    GraphGate gate_;
    std::atomic<std::size_t> underrun_frames_{0};
    std::atomic<bool> draining_{false};
};

template <class Slots>
void mix_playback_slots(const ProcessContext &context, Buffer &workspace, Slots &slots,
                        bool network_playback = false) noexcept
{
    const OFBlock outputs[]{context.outputs[0].f32p_view(), context.outputs[1].f32p_view()};
    bool emitted[2]{};
    outputs[0].clear();
    outputs[1].clear();
    const auto scratch = workspace.block(outputs[0].frames());
    for (auto &slot : slots)
    {
        const auto read = slot.read(scratch, network_playback);
        if (read.frames || read.keep_active)
            emitted[read.port] = true;
        if (!read.frames)
            continue;
        const auto output = outputs[read.port];
        for (std::size_t ch = 0; ch < output.channels(); ++ch)
        {
            auto *dst = output.channel(ch);
            const auto *src = scratch.channel(ch);
            for (std::size_t frame = 0; frame < read.frames; ++frame)
                dst[frame] += src[frame];
        }
    }
    context.set_output_active(0, emitted[0]);
    context.set_output_active(1, emitted[1]);
}

} // namespace aereborn

#endif
