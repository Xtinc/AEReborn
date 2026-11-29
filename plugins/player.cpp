#include "player.h"
#include <algorithm>
#include <cassert>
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
constexpr std::chrono::microseconds max_chunk_period = std::chrono::milliseconds(10);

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

void apply_gain(OFBlock block, float start, float target) noexcept
{
    if (start == target)
    {
        if (target == 1.0f)
            return;
        if (target == 0.0f)
        {
            block.clear();
            return;
        }
        for (std::size_t ch = 0; ch < block.channels(); ++ch)
        {
            auto *samples = block.channel(ch);
            for (std::size_t frame = 0; frame < block.frames(); ++frame)
                samples[frame] *= target;
        }
        return;
    }

    const auto last = block.frames() - 1;
    const auto scale = 1.0 / block.frames();
    for (std::size_t ch = 0; ch < block.channels(); ++ch)
    {
        auto *samples = block.channel(ch);
        for (std::size_t frame = 0; frame < last; ++frame)
        {
            const auto gain = static_cast<float>((static_cast<double>(start) * (last - frame) +
                                                  static_cast<double>(target) * (frame + 1)) * scale);
            samples[frame] *= gain;
        }
        samples[last] = target == 0.0f ? 0.0f : samples[last] * target;
    }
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
    for (const auto &slot : slots_)
        if (slot.gate.load(std::memory_order_acquire) != 0 || slot.phase != Slot::Phase::Idle)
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

    std::deque<Slot> slots;
    for (std::size_t i = 0; i < voice_count_; ++i)
    {
        slots.emplace_back(*this);
        slots.back().ring.prepare(spec().channels, static_cast<std::size_t>(capacity));
    }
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
    auto state = gate.load(std::memory_order_relaxed);
    if (!(state & graph_open) ||
        !gate.compare_exchange_strong(state, state | graph_active, std::memory_order_acquire,
                                       std::memory_order_relaxed))
        return 0;
    const auto frames = ring.read(output);
    gate.fetch_and(~graph_active, std::memory_order_release);
    port = (state & graph_high) ? 1 : 0;
    return frames;
}

void Player::Slot::open(bool high_priority) noexcept
{
    assert(ring.capacity() && gate.load(std::memory_order_relaxed) == 0);
    gate.store(graph_open | (high_priority ? graph_high : 0u), std::memory_order_release);
}

void Player::Slot::close() noexcept
{
    gate.fetch_and(graph_active, std::memory_order_acq_rel);
    // Only the control thread waits, until the render thread has copied the samples.
    while (gate.load(std::memory_order_acquire) & graph_active)
    {
    }
    ring.clear();
}

Player::SlotStatus Player::Slot::status() const noexcept
{
    const auto state = gate.load(std::memory_order_acquire);
    return {(state & graph_open) != 0, (state & graph_high) != 0};
}

void Player::Slot::prepare_stream(PortSpec source)
{
    if (source.bandwidth == cached_rate)
        resampler.reset();
    else
    {
        cached_rate = BandWidth::Unknown;
        const auto dest = player.spec();
        const auto period = std::min(player.io_period_, max_chunk_period);
        const auto rate = static_cast<std::uint32_t>(source.bandwidth);
        chunk_input = std::max<std::size_t>(1, period.count() * rate / micros_per_second);
        chunk_output = SincResampler::max_output_frames(source.bandwidth, dest.bandwidth, chunk_input);
        resampler.prepare(dest.channels, source.bandwidth, dest.bandwidth);
        if (resampler.needs_fir())
            input.resize(source.channels, chunk_input);
        output.resize(dest.channels, chunk_output);
        fill_cap = std::min(ring.capacity(), std::max(3 * chunk_output, 2 * player.max_block_frames()));
        cached_rate = source.bandwidth;
    }
    const auto bytes = chunk_input * source.channels * sample_bytes(source.format);
    if (pcm.size() < bytes)
        pcm.resize(bytes);
    tail_remaining = 0;
}

Result<std::size_t> Player::Slot::read_frames() noexcept
{
    if (at_end())
    {
        // Flush the FIR with zero input in the same slice size.
        const auto frames = std::min(tail_remaining, chunk_input);
        input.block(frames).clear();
        tail_remaining -= frames;
        return frames;
    }

    const auto spec = file.spec();
    const auto width = spec.channels * sample_bytes(spec.format);
    std::size_t frames = 0;
    while (frames < chunk_input)
    {
        if (file.tell() == file.frame_count())
        {
            if (!repeat)
                break;
            const auto code = file.seek(0);
            if (!code)
                return code;
            if (repeat > 0)
                --repeat;
        }
        const auto read = file.read({pcm.data() + frames * width, spec, chunk_input - frames});
        if (!read)
            return read;
        frames += read.value();
    }
    decode_pcm({pcm.data(), spec, frames}, resampler.needs_fir() ? input.block(frames) : output.block(frames));
    if (at_end())
        tail_remaining = resampler.tail_frames();
    return frames;
}

bool Player::Slot::pump(const std::atomic<float> &default_gain) noexcept
{
    const auto read = read_frames();
    auto frames = read ? read.value() : 0;
    if (frames && resampler.needs_fir())
    {
        const auto transfer = resampler.process(input.block(frames), output.block(chunk_output));
        assert(transfer.consumed == frames);
        frames = transfer.produced;
    }
    if (frames)
    {
        const auto target = requested_gain < 0.0f ? default_gain.load(std::memory_order_relaxed) : requested_gain;
        const auto block = output.block(frames);
        apply_gain(block, applied_gain, target);
        applied_gain = target;
        const auto written = write(block);
        assert(written == frames);
        (void)written;
    }

    const bool finished = !read || (at_end() && !tail_remaining);
    if (finished)
        file.close();
    return finished;
}

void Player::Slot::finish_slice(bool finished) noexcept
{
    if (phase == Phase::Priming)
    {
        // Short sounds can start as soon as their final frames are buffered.
        const auto queued = available();
        if (queued >= player.max_block_frames() || (finished && queued))
        {
            open(high_priority);
            phase = Phase::Playing;
        }
    }
    if (finished)
        phase = Phase::Draining;
}

void Player::Slot::reset_stream() noexcept
{
    file.close();
    close();
    path.clear();
}

} // namespace aereborn
