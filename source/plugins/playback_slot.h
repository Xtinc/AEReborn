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

    void prepare(std::size_t channels, std::size_t capacity) { ring_.prepare(channels, capacity); }
    std::size_t capacity() const noexcept { return ring_.capacity(); }
    bool busy() const noexcept { return gate_.busy(); }

    void open(bool high_priority) noexcept
    {
        assert(ring_.capacity());
        gate_.open(high_priority ? high_flag : 0);
    }

    void close() noexcept
    {
        gate_.close();
        ring_.clear();
    }

    std::size_t write(IFBlock input) noexcept { return ring_.write(input); }
    std::size_t available() const noexcept { return ring_.available(); }
    bool estimate(std::size_t &frames) const noexcept { return ring_.estimate(frames); }

    Status status() const noexcept
    {
        const auto state = gate_.status();
        return {state.open, (state.flags & high_flag) != 0};
    }

    std::size_t read(OFBlock output, std::size_t &port) noexcept
    {
        GraphGate::Guard guard(gate_);
        if (!guard)
            return 0;
        port = (guard.flags() & high_flag) ? 1 : 0;
        return ring_.read(output);
    }

  private:
    static constexpr unsigned high_flag = 4u;
    FrameRing ring_;
    GraphGate gate_;
};

template <class Slots> void mix_playback_slots(const ProcessContext &context, Buffer &workspace, Slots &slots) noexcept
{
    const OFBlock outputs[]{context.outputs[0].f32p_view(), context.outputs[1].f32p_view()};
    bool emitted[2]{};
    outputs[0].clear();
    outputs[1].clear();
    const auto scratch = workspace.block(outputs[0].frames());
    for (auto &slot : slots)
    {
        std::size_t port = 0;
        const auto frames = slot.read(scratch, port);
        if (!frames)
            continue;
        const auto output = outputs[port];
        for (std::size_t ch = 0; ch < output.channels(); ++ch)
        {
            auto *dst = output.channel(ch);
            const auto *src = scratch.channel(ch);
            for (std::size_t frame = 0; frame < frames; ++frame)
                dst[frame] += src[frame];
        }
        emitted[port] = true;
    }
    context.set_output_active(0, emitted[0]);
    context.set_output_active(1, emitted[1]);
}

} // namespace aereborn

#endif
