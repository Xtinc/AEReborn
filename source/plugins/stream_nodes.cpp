#include "stream_nodes.h"
#include "core/sinc_resampler.h"
#include "net/net_policy.h"
#include <utility>

using namespace aereborn;

namespace
{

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

template <class Slots>
void mix_playback_slots(const ProcessContext &context, Buffer &workspace, Slots &slots) noexcept
{
    const OFBlock outputs[]{context.outputs[0].f32p_view(), context.outputs[1].f32p_view()};
    bool emitted[2]{};
    outputs[0].clear();
    outputs[1].clear();
    const auto scratch = workspace.block(outputs[0].frames());
    for (auto &slot : slots)
    {
        const auto read = slot.read(scratch);
        if (read.frames || read.keep_active)
            emitted[read.port] = true;
        if (!read.frames)
            continue;
        accumulate_unity(outputs[read.port].subblock(0, read.frames), scratch.subblock(0, read.frames));
    }
    context.set_output_active(0, emitted[0]);
    context.set_output_active(1, emitted[1]);
}

} // namespace

constexpr std::size_t Player::default_voices;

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
        if (slot.busy())
            throw Error(RetCode::BUSY);

    const auto graph_frames = aereborn::max_block_frames(spec().bandwidth, period);
    const auto capacity = endpoint_ring_capacity(graph_frames, io_frame_budget(spec().bandwidth, io_period_, 0));

    std::deque<Slot> slots;
    for (std::size_t i = 0; i < voice_count_; ++i)
    {
        slots.emplace_back();
        slots.back().prepare(spec().channels, capacity);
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
    mix_playback_slots(context, scratch_, slots_);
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

void NetTx::prepare(BlockPeriod period)
{
    if (!is_block_period(period))
        throw Error(RetCode::EPARAM);
    const auto block = max_block_frames(spec().bandwidth, period);
    const auto packet = max_block_frames(spec().bandwidth, packet_period_);
    ring_.prepare(spec().channels, endpoint_ring_capacity(block, packet));
}

void NetTx::close() noexcept
{
    gate_.close();
    ring_.clear();
    input_active_.store(false, std::memory_order_release);
    last_tick_.store(0, std::memory_order_release);
    max_lateness_.store(0, std::memory_order_relaxed);
}

void NetTx::process(const ProcessContext &context) noexcept
{
    GraphGate::Guard guard(gate_);
    if (!guard)
        return;
    const auto active = context.has_input(0);
    input_active_.store(active, std::memory_order_release);
    if (active)
    {
        const auto input = context.inputs[0].f32p_view();
        const auto written = ring_.write(input);
        if (written < input.frames())
            overflow_.fetch_add(input.frames() - written, std::memory_order_relaxed);
        const auto now = NetClock::now();
        const auto tick = context.tick_time != NetTimePoint{} ? context.tick_time : now;
        const auto lateness = now > tick ? (now - tick).count() : NetClock::rep{0};
        auto peak = max_lateness_.load(std::memory_order_relaxed);
        while (lateness > peak &&
               !max_lateness_.compare_exchange_weak(peak, lateness, std::memory_order_relaxed))
        {
        }
        last_tick_.store(tick.time_since_epoch().count(), std::memory_order_release);
    }
}

void NetRx::prepare(BlockPeriod period)
{
    if (!is_block_period(period))
        throw Error(RetCode::EPARAM);
    const auto block = max_block_frames(spec().bandwidth, period);
    const auto engine_duration = std::chrono::milliseconds(static_cast<unsigned>(period));
    const auto max_input = net_max_frames(BandWidth::Narrow) + SincResampler::max_tail_frames();
    const auto largest_packet_with_tail =
        SincResampler::max_output_frames(BandWidth::Narrow, spec().bandwidth, max_input, max_asrc_correction);
    const auto margin = frames_ceil_from_ms(spec().bandwidth, net_floor_margin_ms);
    // Allow a read at either end of the longest budgeted interval between refills.
    const auto reads = (net_poll_interval(period) + net_refill_slack) / engine_duration + 1;
    refill_frames_ = static_cast<std::size_t>(reads) * block + margin;
    scratch_.resize(spec().channels, block);
    for (auto &slot : slots_)
        slot.prepare(spec().channels, refill_frames_ + largest_packet_with_tail);
}

void NetRx::process(const ProcessContext &context) noexcept
{
    const auto tick = context.tick_time != NetTimePoint{} ? context.tick_time : NetClock::now();
    last_tick_.store(tick.time_since_epoch().count(), std::memory_order_release);
    mix_playback_slots(context, scratch_, slots_);
}
