#include "jitter_buffer.h"
#include <cstring>

using namespace aereborn;

JitterBuffer::JitterBuffer(std::size_t initial_slot_bytes)
    : stride_(initial_slot_bytes), payloads_(slots * stride_)
{
}

void JitterBuffer::ensure_capacity(std::size_t payload_bytes)
{
    if (payload_bytes <= stride_)
        return;
    const auto stride = std::max(payload_bytes, std::min(2 * stride_, net_max_rx_bytes - net_header_size));
    std::vector<std::uint8_t> payloads(slots * stride);
    for (std::size_t i = 0; i < slots; ++i)
        if (packets_[i].frames)
            std::memcpy(payloads.data() + i * stride, payloads_.data() + i * stride_, packets_[i].bytes);
    payloads_.swap(payloads);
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
    assert(packet.frames && !packet.payload.empty() && packet.payload.size() <= stride_);
    std::memcpy(payloads_.data() + index * stride_, packet.payload.data(), packet.payload.size());
    packets_[index] = {packet.header, packet.frames, packet.payload.size()};
    frames_ += packet.frames;
}

JitterBuffer::Next JitterBuffer::front(AudioPacket *packet) const noexcept
{
    const auto index = next_ % slots;
    if (!packets_[index].frames)
        return frames_ ? Next::Missing : Next::Empty;
    if (packet)
        *packet = read_slot(index);
    return Next::Packet;
}

bool JitterBuffer::peek(std::size_t offset, AudioPacket &packet) const noexcept
{
    if (offset >= slots)
        return false;
    const auto index = (next_ + static_cast<std::uint32_t>(offset)) % slots;
    if (!packets_[index].frames)
        return false;
    packet = read_slot(index);
    return true;
}

AudioPacket JitterBuffer::read_slot(std::size_t index) const noexcept
{
    const auto &slot = packets_[index];
    return {slot.header, slot.frames, {payloads_.data() + index * stride_, slot.bytes}};
}

void JitterBuffer::advance() noexcept
{
    auto &slot = packets_[next_ % slots];
    frames_ -= slot.frames;
    slot.frames = 0;
    ++next_;
}

JitterBuffer::Contiguous JitterBuffer::contiguous() const noexcept
{
    Contiguous result;
    for (; result.packets < slots; ++result.packets)
    {
        const auto &slot = packets_[(next_ + static_cast<std::uint32_t>(result.packets)) % slots];
        if (!slot.frames)
            break;
        result.frames += slot.frames;
    }
    return result;
}

void JitterBuffer::skip_gap() noexcept
{
    if (!frames_)
        return;
    while (!packets_[next_ % slots].frames)
        ++next_;
}
