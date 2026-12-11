#include "endpoint.h"

#include "core/sinc_resampler.h"

using namespace aereborn;

Endpoint::Endpoint(bool capture, BandWidth rate, std::size_t channels, std::chrono::microseconds io_period,
                   std::size_t io_frames, EndpointClock clock)
    : spec_(rate, channels, SampleFormat::F32P), io_period_(io_period), io_frames_(io_frames), clock_(clock),
      capture_(capture)
{
    if (!spec_.valid() || io_period_.count() <= 0)
        throw Error(RetCode::EPARAM, "Invalid endpoint port or I/O period");
}

void Endpoint::prepare(BlockPeriod period)
{
    if (!is_block_period(period))
        throw Error(RetCode::EPARAM);
    if (period == period_)
        return;
    if (bound())
        throw Error(RetCode::BUSY);
    const auto block_frames = max_block_frames(spec_.bandwidth, period);
    const auto batch_frames = io_frames_ ? io_frames_
        : io_frame_budget(spec_.bandwidth, io_period_, max_clock_drift_ppm);
    std::size_t capacity;
    if (clock_ == EndpointClock::Graph)
        capacity = endpoint_ring_capacity(block_frames, batch_frames);
    else
    {
        constexpr std::chrono::milliseconds margin{AEREBORN_OS_WINDOWS ? 6 : 3};
        const auto high = std::max<std::uint64_t>(block_frames, batch_frames);
        const auto low = std::min<std::uint64_t>(block_frames, batch_frames);
        // Keep a full block in either direction and reserve jitter room beyond a phase crossing.
        const auto phase_target = std::max(high, (high - high / 2) + low);
        const auto margin_frames = io_frame_budget(spec_.bandwidth, margin, 0);
        if (phase_target > std::numeric_limits<std::size_t>::max() / 2 - margin_frames)
            throw Error(RetCode::TOOLARGE);
        capacity = 2 * static_cast<std::size_t>(phase_target + margin_frames);
    }
    ring_.prepare(spec_.channels, capacity);
    const auto batch = static_cast<std::size_t>(batch_frames);
    prefill_frames_ = capture_ ? capacity / 2 : std::min(capacity / 2 + batch / 2, capacity - block_frames);
    period_ = period;
}

void Endpoint::open(bool prefill) noexcept
{
    reset();
    primed_.store(!prefill, std::memory_order_relaxed);
    gate_.open();
}

void Endpoint::close() noexcept
{
    gate_.close();
    ring_.clear();
    primed_.store(false, std::memory_order_release);
}

bool Endpoint::prefill_ready() noexcept
{
    if (!primed_.load(std::memory_order_relaxed))
    {
        if (ring_.available() < prefill_frames_)
            return false;
        primed_.store(true, std::memory_order_release);
    }
    return true;
}

void Endpoint::inspect(DiagWriter &out) const
{
    const auto is_online = online();
    const auto size = capacity();
    std::size_t frames = 0;
    out.begin_object("queue");
    out.field_bool("bound", bound());
    out.field_bool("online", is_online);
    out.field_bool("steady", is_online && steady());
    out.field_uint("capacity", size);
    if (size && estimate_queued_frames(frames))
        out.field_uint("frames", frames);
    else
        out.field_null("frames");
    out.field_uint(capture_ ? "underrun" : "overflow", lost_frames());
    out.end_object();
}

void Capture::process(const ProcessContext &context) noexcept
{
    const auto output = context.outputs[0].f32p_view();
    std::size_t frames = 0;
    if (GraphGate::Guard guard{gate_})
    {
        if (prefill_ready())
        {
            frames = ring_.read(output);
            if (frames < output.frames())
                count_lost_frames(output.frames() - frames);
        }
    }
    output.subblock(frames, output.frames() - frames).clear();
    context.set_output_active(0, frames != 0);
}

void Playback::process(const ProcessContext &context) noexcept
{
    if (GraphGate::Guard guard{gate_})
    {
        const auto input = context.inputs[0].f32p_view();
        const auto written = ring_.write(input);
        if (written < input.frames())
            count_lost_frames(input.frames() - written);
    }
}
