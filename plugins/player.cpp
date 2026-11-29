#include "player.h"
#include <limits>
#include <utility>

namespace aereborn
{
namespace
{
constexpr unsigned graph_open = 1u;
constexpr unsigned graph_active = 2u;
constexpr unsigned graph_high = 4u;
constexpr auto micros_per_second = 1000000u;

std::size_t checked_voices(PortSpec spec, std::size_t voices, std::chrono::microseconds io_period)
{
    if (!spec.valid() || !voices)
        throw Error(RetCode::EPARAM);
    const auto rate = static_cast<std::uint32_t>(spec.bandwidth);
    if (io_period.count() < (micros_per_second + rate - 1) / rate)
        throw Error(RetCode::EPARAM);
    if (voices > Player::max_voices)
        throw Error(RetCode::TOOLARGE);
    return voices;
}
} // namespace

Player::Player(BandWidth bandwidth, std::size_t channels, std::size_t voices, std::chrono::microseconds io_period)
    : NodeT({}, {PortSpec(bandwidth, channels, SampleFormat::F32P), PortSpec(bandwidth, channels, SampleFormat::F32P)}),
      io_period_(io_period), slots_(checked_voices(spec(), voices, io_period))
{
}

void Player::prepare(BlockPeriod period)
{
    if (!is_block_period(period))
        throw Error(RetCode::EPARAM);
    if (period == period_)
        return;
    for (const auto &slot : slots_)
        if (slot.gate.load(std::memory_order_acquire) != 0)
            throw Error(RetCode::BUSY);

    const auto graph_frames = spec().max_frames(period);
    const auto rate = static_cast<std::uint32_t>(spec().bandwidth);
    const auto us = static_cast<std::uint64_t>(io_period_.count());
    if (us > std::numeric_limits<std::uint64_t>::max() / rate)
        throw Error(RetCode::TOOLARGE);
    const auto units = us * rate;
    const auto io_frames = units / micros_per_second + (units % micros_per_second != 0);
    const auto capacity = std::max<std::uint64_t>(8 * graph_frames, 2 * io_frames + 4 * graph_frames);
    if (capacity > std::numeric_limits<std::size_t>::max())
        throw Error(RetCode::TOOLARGE);

    std::deque<Slot> slots(slots_.size());
    for (auto &slot : slots)
        slot.ring.prepare(spec().channels, static_cast<std::size_t>(capacity));
    Buffer scratch;
    scratch.resize(spec().channels, graph_frames);
    slots_.swap(slots);
    scratch_ = std::move(scratch);
    period_ = period;
}

void Player::process(const ProcessContext &context) noexcept
{
    const OFBlock outputs[]{context.outputs[0].f32p_view(), context.outputs[1].f32p_view()};
    bool emitted[2]{};
    outputs[0].clear();
    outputs[1].clear();
    if (outputs[0].frames())
    {
        const auto scratch = scratch_.block(outputs[0].frames());
        for (auto &slot : slots_)
        {
            auto gate = slot.gate.load(std::memory_order_relaxed);
            if (!(gate & graph_open) ||
                !slot.gate.compare_exchange_strong(gate, gate | graph_active, std::memory_order_acquire,
                                                   std::memory_order_relaxed))
                continue;
            const auto frames = slot.ring.read(scratch);
            slot.gate.fetch_and(~graph_active, std::memory_order_release);
            if (!frames)
                continue;

            const auto port = (gate & graph_high) ? 1 : 0;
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
    }
    context.set_output_active(0, emitted[0]);
    context.set_output_active(1, emitted[1]);
}

void Player::open_slot(std::size_t index, bool high_priority) noexcept
{
    auto &slot = slots_[index];
    assert(capacity() && slot.gate.load(std::memory_order_relaxed) == 0);
    slot.gate.store(graph_open | (high_priority ? graph_high : 0u), std::memory_order_release);
}

void Player::close_slot(std::size_t index) noexcept
{
    auto &slot = slots_[index];
    slot.gate.fetch_and(graph_active, std::memory_order_acq_rel);
    // Only the control thread waits, until the render thread has copied the samples.
    while (slot.gate.load(std::memory_order_acquire) & graph_active)
    {
    }
    slot.ring.clear();
}

std::size_t Player::write_slot(std::size_t index, IFBlock input) noexcept
{
    return slots_[index].ring.write(input);
}

Player::SlotStatus Player::slot_status(std::size_t index) const noexcept
{
    const auto gate = slots_[index].gate.load(std::memory_order_acquire);
    return {(gate & graph_open) != 0, (gate & graph_high) != 0};
}

std::size_t Player::slot_available(std::size_t index) const noexcept
{
    return slots_[index].ring.available();
}

bool Player::estimate_slot_frames(std::size_t index, std::size_t &frames) const noexcept
{
    return slots_[index].ring.estimate(frames);
}

} // namespace aereborn
