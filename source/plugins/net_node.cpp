#include "net_node.h"
#include "core/sinc_resampler.h"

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
    const auto largest_packet = SincResampler::max_output_frames(BandWidth::Narrow, spec().bandwidth,
        max_block_frames(BandWidth::Narrow, BlockPeriod::INR_40MS), max_asrc_correction);
    refill_frames_ = block + max_block_frames(spec().bandwidth, BlockPeriod::INR_02MS);
    scratch_.resize(spec().channels, block);
    for (auto &slot : slots_)
        slot.prepare(spec().channels, refill_frames_ + largest_packet);
}

void NetRx::process(const ProcessContext &context) noexcept
{
    mix_playback_slots(context, scratch_, slots_);
}
