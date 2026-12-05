#include "jitter_buffer.h"
#include <cmath>
#include <cstring>

using namespace aereborn;

void JitterStats::observe(NetTimePoint arrival, std::uint64_t send_ms) noexcept
{
    const auto arrival_ms =
        have_arrival_ ? std::chrono::duration<double, std::milli>(arrival - previous_arrival_).count() : 0.0;
    peak_ms_ *= std::exp(-arrival_ms / 8000.0);
    if (have_previous_)
    {
        const auto send_delta = send_ms >= previous_send_ms_
                                    ? static_cast<double>(send_ms - previous_send_ms_)
                                    : -static_cast<double>(previous_send_ms_ - send_ms);
        const auto deviation = std::abs(arrival_ms - send_delta);
        jitter_ms_ += (deviation - jitter_ms_) / 16.0;
        peak_ms_ = std::max(deviation, peak_ms_);
    }
    previous_arrival_ = arrival;
    previous_send_ms_ = send_ms;
    have_arrival_ = true;
    have_previous_ = true;
}

double JitterStats::floor_ms(double packet_ms, double engine_ms) const noexcept
{
    constexpr double margin_ms = AEREBORN_OS_WINDOWS ? 2.0 : 1.5;
    return (packet_ms + engine_ms) * 0.5 + margin_ms;
}

double JitterStats::target_ms(double packet_ms, double engine_ms) const noexcept
{
    const auto floor = floor_ms(packet_ms, engine_ms);
    return std::min(net_max_buffer_ms, floor + std::max(4.0 * jitter_ms_, peak_ms_));
}

JitterBuffer::JitterBuffer(BandWidth rate, std::size_t channels)
    : frame_bytes_(channels * sample_bytes(SampleFormat::S16LE)),
      stride_(max_block_frames(rate, BlockPeriod::INR_40MS) * frame_bytes_), pcm_(slots * stride_)
{
}

void JitterBuffer::reset(std::uint32_t next) noexcept
{
    for (auto &slot : packets_)
        slot.frames = 0;
    frames_ = 0;
    next_ = next;
}

JitterBuffer::Admission JitterBuffer::classify(std::uint32_t sequence) const noexcept
{
    if (net_sequence_before(sequence, next_))
        return Admission::Late;
    if (sequence - next_ >= slots)
        return Admission::OutsideWindow;
    return packets_[sequence % slots].frames ? Admission::Duplicate : Admission::Accept;
}

void JitterBuffer::push(const AudioPacket &packet) noexcept
{
    const auto index = packet.header.sequence % slots;
    assert(packet.pcm.size() <= stride_);
    std::memcpy(pcm_.data() + index * stride_, packet.pcm.data(), packet.pcm.size());
    packets_[index] = {packet.header, packet.frames};
    frames_ += packet.frames;
}

JitterBuffer::Next JitterBuffer::front(AudioPacket &packet) const noexcept
{
    const auto index = next_ % slots;
    const auto &slot = packets_[index];
    if (!slot.frames)
        return frames_ ? Next::Missing : Next::Empty;
    packet = {slot.header, slot.frames, {pcm_.data() + index * stride_, slot.frames * frame_bytes_}};
    return Next::Packet;
}

void JitterBuffer::advance() noexcept
{
    auto &slot = packets_[next_ % slots];
    frames_ -= slot.frames;
    slot.frames = 0;
    ++next_;
}

std::size_t JitterBuffer::contiguous_frames() const noexcept
{
    std::size_t frames = 0;
    for (std::size_t offset = 0; offset < slots; ++offset)
    {
        const auto &slot = packets_[(next_ + static_cast<std::uint32_t>(offset)) % slots];
        if (!slot.frames)
            break;
        frames += slot.frames;
    }
    return frames;
}

std::uint32_t JitterBuffer::skip_gap() noexcept
{
    const auto start = next_;
    if (frames_)
        while (!packets_[next_ % slots].frames)
            ++next_;
    return next_ - start;
}
