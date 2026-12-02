#ifndef AEREBORN_NET_NET_PROTOCOL_H
#define AEREBORN_NET_NET_PROTOCOL_H

#include "core/audio_primitives.h"
#include <tuple>

namespace aereborn
{
namespace net
{

constexpr std::size_t header_size = 24;
constexpr std::size_t recv_token_offset = 2;
constexpr std::size_t send_datagram_size = 1400;
constexpr std::size_t receive_datagram_size = 16384;
constexpr std::size_t max_channels = 2;
constexpr std::size_t max_packet_frames = 3840; // 96 kHz at 40 ms

struct SourceUUID
{
    std::uint32_t session_ip;
    std::uint32_t gateway_ip;
    std::uint8_t send_token;
    std::uint8_t recv_token;

    bool operator==(const SourceUUID &other) const noexcept
    {
        return std::tie(session_ip, gateway_ip, send_token, recv_token) ==
               std::tie(other.session_ip, other.gateway_ip, other.send_token, other.recv_token);
    }
};

struct Header
{
    std::uint8_t send_token;
    std::uint8_t recv_token;
    std::uint8_t channels;
    BandWidth rate;
    std::uint32_t sequence;
    std::uint32_t session_ip;
    std::uint64_t timestamp;
    bool high;
};

struct Packet
{
    Header header{};
    std::size_t frames = 0;
    View<const std::uint8_t> pcm;
};

enum class ParseResult { Pcm, UnsupportedCodec, Invalid };

template <class UInt> UInt read_le(const std::uint8_t *src) noexcept
{
    UInt value = 0;
    for (std::size_t i = 0; i < sizeof(UInt); ++i)
        value |= static_cast<UInt>(src[i]) << (8 * i);
    return value;
}

template <class UInt> void write_le(std::uint8_t *dst, UInt value) noexcept
{
    for (std::size_t i = 0; i < sizeof(UInt); ++i)
        dst[i] = static_cast<std::uint8_t>(value >> (8 * i));
}

inline void encode_header(std::uint8_t *dst, const Header &header) noexcept
{
    dst[0] = header.high ? 0xBB : 0xB7;
    dst[1] = header.send_token;
    dst[recv_token_offset] = header.recv_token;
    dst[3] = header.channels;
    write_le(dst + 4, static_cast<std::uint32_t>(header.rate));
    write_le(dst + 8, header.sequence);
    write_le(dst + 12, header.session_ip);
    write_le(dst + 16, header.timestamp);
}

inline ParseResult parse(View<const std::uint8_t> datagram, Packet &packet) noexcept
{
    if (datagram.size() <= header_size || datagram.size() > receive_datagram_size || (datagram[0] & 0xF1) != 0xB1)
        return ParseResult::Invalid;
    const auto *src = datagram.data();
    const Header header{src[1], src[recv_token_offset], src[3],
                        static_cast<BandWidth>(read_le<std::uint32_t>(src + 4)),
                        read_le<std::uint32_t>(src + 8), read_le<std::uint32_t>(src + 12),
                        read_le<std::uint64_t>(src + 16), (src[0] & 0x0C) == 0x08};
    if (!is_bandwidth(header.rate) || header.channels == 0 || header.channels > max_channels)
        return ParseResult::Invalid;
    if (!(src[0] & 0x02))
        return ParseResult::UnsupportedCodec;

    const auto bytes = datagram.size() - header_size;
    const auto frame_bytes = header.channels * sample_bytes(SampleFormat::S16LE);
    const auto frames = bytes / frame_bytes;
    if (bytes % frame_bytes || frames > max_block_frames(header.rate, BlockPeriod::INR_40MS))
        return ParseResult::Invalid;
    packet = {header, frames, {src + header_size, bytes}};
    return ParseResult::Pcm;
}

inline bool earlier(std::uint32_t seq, std::uint32_t reference) noexcept
{
    return (seq - reference) >= (std::uint32_t{1} << 31);
}

inline BlockPeriod packet_period(PortSpec spec, BlockPeriod graph_period) noexcept
{
    const BlockPeriod periods[] = {BlockPeriod::INR_40MS, BlockPeriod::INR_20MS, BlockPeriod::INR_10MS,
                                   BlockPeriod::INR_05MS, BlockPeriod::INR_02MS};
    for (const auto period : periods)
        if (period <= graph_period &&
            header_size + max_block_frames(spec.bandwidth, period) * spec.channels * 2 <= send_datagram_size)
            return period;
    // All supported mono/stereo rates fit the smallest period.
    return BlockPeriod::INR_02MS;
}

} // namespace net
} // namespace aereborn

#endif
