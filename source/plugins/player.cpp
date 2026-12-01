#include "player.h"
#include <cassert>
#include <utility>

namespace aereborn
{
namespace
{
constexpr unsigned graph_high = 4u;

std::size_t checked_voices(PortSpec spec, std::size_t voices, std::chrono::microseconds io_period)
{
    if (!spec.valid() || !voices)
        throw Error(RetCode::EPARAM);
    const auto rate = static_cast<std::uint32_t>(spec.bandwidth);
    if (io_period.count() < static_cast<std::chrono::microseconds::rep>((micros_per_second + rate - 1) / rate))
        throw Error(RetCode::EPARAM);
    if (voices > Player::max_voices)
        throw Error(RetCode::TOOLARGE);
    return voices;
}

} // namespace

Player::Player(BandWidth bandwidth, std::size_t channels, std::size_t voices, std::chrono::microseconds io_period)
    : NodeT({}, {PortSpec(bandwidth, channels, SampleFormat::F32P), PortSpec(bandwidth, channels, SampleFormat::F32P)}),
      io_period_(io_period), voice_count_(checked_voices(spec(), voices, io_period))
{
}

void Player::prepare(BlockPeriod period)
{
    if (!is_block_period(period))
        throw Error(RetCode::EPARAM);
    if (period == period_)
        return;
    if (producer_attached_)
        throw Error(RetCode::BUSY);
    for (const auto &slot : slots_)
        if (slot.gate.busy())
            throw Error(RetCode::BUSY);

    const auto graph_frames = aereborn::max_block_frames(spec().bandwidth, period);
    const auto capacity = endpoint_ring_capacity(graph_frames, io_frame_budget(spec().bandwidth, io_period_, 0));

    std::deque<Slot> slots;
    for (std::size_t i = 0; i < voice_count_; ++i)
    {
        slots.emplace_back();
        slots.back().ring.prepare(spec().channels, capacity);
    }
    Buffer scratch;
    scratch.resize(spec().channels, graph_frames);
    slots_.swap(slots);
    scratch_ = std::move(scratch);
    period_ = period;
}

void Player::attach_producer() noexcept
{
    assert(capacity() && !producer_attached_);
    producer_attached_ = true;
}

void Player::detach_producer() noexcept
{
    assert(producer_attached_);
    producer_attached_ = false;
}

void Player::process(const ProcessContext &context) noexcept
{
    const OFBlock outputs[]{context.outputs[0].f32p_view(), context.outputs[1].f32p_view()};
    bool emitted[2]{};
    outputs[0].clear();
    outputs[1].clear();
    const auto scratch = scratch_.block(outputs[0].frames());
    for (auto &slot : slots_)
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

std::size_t Player::Slot::read(OFBlock output, std::size_t &port) noexcept
{
    GraphGate::Guard guard(gate);
    if (!guard)
        return 0;
    const auto frames = ring.read(output);
    port = (guard.flags() & graph_high) ? 1 : 0;
    return frames;
}

void Player::Slot::open(bool high_priority) noexcept
{
    assert(ring.capacity());
    gate.open(high_priority ? graph_high : 0u);
}

void Player::Slot::close() noexcept
{
    gate.close();
    ring.clear();
}

Player::SlotStatus Player::Slot::status() const noexcept
{
    const auto state = gate.status();
    return {state.open, (state.flags & graph_high) != 0};
}

void Player::inspect(DiagWriter &out) const
{
    out.begin_object("player");
    out.field_uint("capacity", capacity());
    out.begin_array("slots");
    for (std::size_t i = 0; i < voice_count_; ++i)
    {
        const auto &voice = slot(i);
        const auto status = voice.status();
        std::size_t frames = 0;
        out.begin_object();
        out.field_bool("online", status.online);
        out.field_bool("high", status.high_priority);
        if (status.online && voice.estimate(frames))
            out.field_uint("frames", frames);
        else
            out.field_null("frames");
        out.end_object();
    }
    out.end_array();
    out.end_object();
}

} // namespace aereborn
