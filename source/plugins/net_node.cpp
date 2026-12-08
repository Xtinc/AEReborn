#include "net_node.h"
#include "core/sinc_resampler.h"
#include "net/jitter_buffer.h"

using namespace aereborn;

void NetTx::prepare(BlockPeriod period)
{
    if (!is_block_period(period))
        throw Error(RetCode::EPARAM);
    const auto block = max_block_frames(spec().bandwidth, period);
    ring_.prepare(spec().channels, endpoint_ring_capacity(block, block));
}

void NetTx::close() noexcept
{
    gate_.close();
    ring_.clear();
    input_active_.store(false, std::memory_order_release);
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
    const auto tick = NetClock::now();
    mix_playback_slots(context, scratch_, slots_, true);
    last_tick_.store(tick.time_since_epoch().count(), std::memory_order_release);
}
