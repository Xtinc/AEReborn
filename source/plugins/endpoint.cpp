#include "endpoint.h"

#include "core/sinc_resampler.h"

using namespace aereborn;

namespace
{

PortSpec endpoint_spec(BandWidth rate, std::size_t channels, std::chrono::microseconds io_period)
{
    const PortSpec spec(rate, channels, SampleFormat::F32P);
    if (!spec.valid() || io_period.count() <= 0)
        throw Error(RetCode::EPARAM, "Invalid endpoint port or I/O period");
    return spec;
}

template <class Endpoint>
void prepare_ring(const Endpoint &endpoint, FrameRing &ring, EndpointClock clock, BlockPeriod period,
                  BlockPeriod &prepared_period, std::size_t *playback_prefill = nullptr)
{
    if (!is_block_period(period))
        throw Error(RetCode::EPARAM);
    if (period == prepared_period)
        return;
    if (endpoint.bound())
        throw Error(RetCode::BUSY);
    const auto spec = endpoint.spec();
    const auto block_frames = max_block_frames(spec.bandwidth, period);
    const auto io_frames = endpoint.io_frames();
    const auto batch_frames = io_frames ? io_frames
        : io_frame_budget(spec.bandwidth, endpoint.io_period(), max_clock_drift_ppm);
    std::size_t capacity;
    if (clock == EndpointClock::Graph)
        capacity = endpoint_ring_capacity(block_frames, batch_frames);
    else
    {
        constexpr std::chrono::milliseconds margin{AEREBORN_OS_WINDOWS ? 6 : 3};
        const auto high = std::max<std::uint64_t>(block_frames, batch_frames);
        const auto low = std::min<std::uint64_t>(block_frames, batch_frames);
        // Keep a full block in either direction and reserve jitter room beyond a phase crossing.
        const auto phase_target = std::max(high, (high - high / 2) + low);
        const auto margin_frames = io_frame_budget(spec.bandwidth, margin, 0);
        if (phase_target > std::numeric_limits<std::size_t>::max() / 2 - margin_frames)
            throw Error(RetCode::TOOLARGE);
        capacity = 2 * static_cast<std::size_t>(phase_target + margin_frames);
    }
    ring.prepare(spec.channels, capacity);
    if (playback_prefill)
    {
        const auto batch = static_cast<std::size_t>(batch_frames);
        *playback_prefill = std::min(capacity / 2 + batch / 2, capacity - block_frames);
    }
    prepared_period = period;
}

bool prefill_ready(const FrameRing &ring, std::atomic<bool> &primed, std::size_t prefill_frames) noexcept
{
    if (primed.load(std::memory_order_relaxed))
        return true;
    if (ring.available() < prefill_frames)
        return false;
    primed.store(true, std::memory_order_release);
    return true;
}
template <class Endpoint>
void inspect_endpoint_queue(DiagWriter &out, const Endpoint &endpoint, const char *loss_key, std::size_t lost)
{
    const auto online = endpoint.online();
    const auto capacity = endpoint.capacity();
    std::size_t frames = 0;
    out.begin_object("queue");
    out.field_bool("bound", endpoint.bound());
    out.field_bool("online", online);
    out.field_bool("steady", online && endpoint.steady());
    out.field_uint("capacity", capacity);
    if (capacity && endpoint.estimate_queued_frames(frames))
        out.field_uint("frames", frames);
    else
        out.field_null("frames");
    out.field_uint(loss_key, lost);
    out.end_object();
}
} // namespace

Capture::Capture(BandWidth rate, std::size_t channels, std::chrono::microseconds io_period,
                  std::size_t io_frames, EndpointClock clock)
    : NodeT({}, {endpoint_spec(rate, channels, io_period)}), io_period_(io_period), io_frames_(io_frames), clock_(clock)
{
}

void Capture::prepare(BlockPeriod period)
{
    prepare_ring(*this, ring_, clock_, period, period_);
}

void Capture::process(const ProcessContext &context) noexcept
{
    const auto output = context.outputs[0].f32p_view();
    std::size_t frames = 0;
    if (GraphGate::Guard guard{gate_})
    {
        if (prefill_ready(ring_, primed_, target_frames()))
        {
            frames = ring_.read(output);
            if (frames < output.frames())
                underrun_frames_.fetch_add(output.frames() - frames, std::memory_order_relaxed);
        }
    }
    output.subblock(frames, output.frames() - frames).clear();
    context.set_output_active(0, frames != 0);
}

bool Capture::online() const noexcept
{
    return gate_.status().open;
}

void Capture::open(bool prefill) noexcept
{
    underrun_frames_.store(0, std::memory_order_relaxed);
    primed_.store(!prefill, std::memory_order_relaxed);
    gate_.open();
}

void Capture::close() noexcept
{
    gate_.close();
    ring_.clear();
    primed_.store(false, std::memory_order_release);
}

Playback::Playback(BandWidth rate, std::size_t channels, std::chrono::microseconds io_period,
                    std::size_t io_frames, EndpointClock clock)
    : NodeT({endpoint_spec(rate, channels, io_period)}, {}), io_period_(io_period), io_frames_(io_frames), clock_(clock)
{
}

void Playback::prepare(BlockPeriod period)
{
    prepare_ring(*this, ring_, clock_, period, period_, &prefill_frames_);
}

void Playback::process(const ProcessContext &context) noexcept
{
    if (GraphGate::Guard guard{gate_})
    {
        const auto input = context.inputs[0].f32p_view();
        const auto written = ring_.write(input);
        if (written < input.frames())
            overflow_frames_.fetch_add(input.frames() - written, std::memory_order_relaxed);
    }
}

bool Playback::online() const noexcept
{
    return gate_.status().open;
}

void Playback::open(bool prefill) noexcept
{
    overflow_frames_.store(0, std::memory_order_relaxed);
    primed_.store(!prefill, std::memory_order_relaxed);
    gate_.open();
}

void Playback::close_graph() noexcept
{
    gate_.close();
}

void Playback::close() noexcept
{
    close_graph();
    ring_.clear();
    primed_.store(false, std::memory_order_release);
}

std::size_t Playback::read(OFBlock output) noexcept
{
    return prefill_ready(ring_, primed_, prefill_frames_) ? ring_.read(output) : 0;
}

void Capture::inspect(DiagWriter &out) const
{
    inspect_endpoint_queue(out, *this, "underrun", underrun_frames());
}

void Playback::inspect(DiagWriter &out) const
{
    inspect_endpoint_queue(out, *this, "overflow", overflow_frames());
}
