#include "jitter_buffer.h"
#include <cmath>
#include <cstring>

using namespace aereborn;

void JitterStats::observe(NetTimePoint arrival, std::uint32_t sequence, double packet_ms, std::uint64_t send_ms,
                          double engine_ms) noexcept
{
    peak_ms_ = peak_ms(arrival);
    if (have_previous_)
    {
        const auto arrival_ms = FractionalMilliseconds(arrival - previous_arrival_).count();
        const auto diff = static_cast<std::int32_t>(sequence - previous_sequence_);
        const auto expected = diff * packet_ms;
        const auto send_delta = send_ms >= previous_send_ms_
                                    ? static_cast<double>(send_ms - previous_send_ms_)
                                    : -static_cast<double>(previous_send_ms_ - send_ms);
        const bool paused = send_ms && previous_send_ms_ &&
                            std::abs(send_delta - expected) > std::max(100.0, 2.0 * packet_ms);
        if (diff && diff >= -64 && diff <= 64 && std::abs(packet_ms - previous_packet_ms_) <= 0.2 && !paused)
        {
            const auto deviation = std::abs(arrival_ms - expected);
            const auto elapsed = std::min(1000.0, std::abs(expected));
            jitter_ms_ += -std::expm1(-elapsed / 1000.0) * (deviation - jitter_ms_);
            peak_ms_ = std::max(deviation, peak_ms_);
        }
    }
    previous_arrival_ = arrival;
    previous_send_ms_ = send_ms;
    previous_sequence_ = sequence;
    previous_packet_ms_ = packet_ms;
    have_previous_ = true;
    advance_target(arrival, packet_ms, engine_ms);
}

double JitterStats::peak_ms(NetTimePoint now) const noexcept
{
    if (now <= previous_arrival_ || peak_ms_ == 0.0)
        return peak_ms_;
    const auto elapsed = FractionalMilliseconds(now - previous_arrival_).count();
    return peak_ms_ * std::exp(-elapsed / 8000.0);
}

double JitterStats::floor_ms(double packet_ms, double engine_ms) noexcept
{
    return (packet_ms + engine_ms) * 0.5 + net_floor_margin_ms;
}

void JitterStats::advance_target(NetTimePoint now, double packet_ms, double engine_ms) noexcept
{
    constexpr double max_fall_ms_per_second = 1.0;
    const auto maximum = net_max_buffer_ms(packet_ms, engine_ms);
    const auto jitter_margin = std::max(4.0 * jitter_ms_, peak_ms(now));
    const auto raw = std::min(maximum, floor_ms(packet_ms, engine_ms) + jitter_margin);
    const auto elapsed = std::chrono::duration<double>(now - target_at_).count();
    const auto fall = max_fall_ms_per_second * std::max(0.0, elapsed);
    smoothed_target_ms_ = std::max(raw, std::min(maximum, smoothed_target_ms_) - fall);
    target_at_ = now;
}

JitterBuffer::JitterBuffer(BandWidth rate, std::size_t channels, std::size_t packet_frames)
    : frame_bytes_(channels * sample_bytes(SampleFormat::S16LE)),
      stride_(max_block_frames(rate, net_frames_period(rate, packet_frames)) * frame_bytes_), pcm_(slots * stride_)
{
}

void JitterBuffer::ensure_capacity(BandWidth rate, std::size_t packet_frames)
{
    if (packet_frames <= slot_capacity_frames())
        return;
    const auto stride = max_block_frames(rate, net_frames_period(rate, packet_frames)) * frame_bytes_;
    std::vector<std::uint8_t> pcm(slots * stride);
    for (std::size_t i = 0; i < slots; ++i)
        if (packets_[i].frames)
            std::memcpy(pcm.data() + i * stride, pcm_.data() + i * stride_, packets_[i].frames * frame_bytes_);
    pcm_.swap(pcm);
    stride_ = stride;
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

JitterBuffer::Next JitterBuffer::front(AudioPacket *packet) const noexcept
{
    const auto index = next_ % slots;
    const auto &slot = packets_[index];
    if (!slot.frames)
        return frames_ ? Next::Missing : Next::Empty;
    if (packet)
        *packet = {slot.header, slot.frames, {pcm_.data() + index * stride_, slot.frames * frame_bytes_}};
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

bool JitterBuffer::complete_until(std::uint32_t end) const noexcept
{
    if (end - next_ > slots)
        return false;
    for (auto sequence = next_; sequence != end; ++sequence)
        if (!packets_[sequence % slots].frames)
            return false;
    return true;
}

void JitterBuffer::skip_gap() noexcept
{
    if (!frames_)
        return;
    while (!packets_[next_ % slots].frames)
        ++next_;
}
