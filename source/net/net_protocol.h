#ifndef AEREBORN_NET_NET_PROTOCOL_H
#define AEREBORN_NET_NET_PROTOCOL_H

#include "core/audio_primitives.h"
#include <chrono>
#include <tuple>

namespace aereborn
{

using NetClock = std::chrono::steady_clock;
using NetTimePoint = NetClock::time_point;

constexpr std::size_t net_header_size = 24;
constexpr std::size_t net_recv_token_offset = 2;
constexpr std::size_t net_max_tx_bytes = 1400;
constexpr std::size_t net_max_rx_bytes = 16384;
constexpr std::size_t net_max_channels = 2;
constexpr std::size_t net_max_packet_frames = 3840; // 96 kHz at 40 ms

struct SourceKey
{
    std::uint32_t session_ip;
    std::uint32_t gateway_ip;
    std::uint8_t send_token;
    std::uint8_t recv_token;

    bool operator==(const SourceKey &other) const noexcept
    {
        return std::tie(session_ip, gateway_ip, send_token, recv_token) ==
               std::tie(other.session_ip, other.gateway_ip, other.send_token, other.recv_token);
    }
};

struct PacketHeader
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

struct AudioPacket
{
    PacketHeader header{};
    std::size_t frames = 0;
    View<const std::uint8_t> pcm;
};

enum class ParseResult { Pcm, UnsupportedCodec, Invalid };

inline void encode_net_header(std::uint8_t *dst, const PacketHeader &header) noexcept
{
    dst[0] = header.high ? 0xBB : 0xB7;
    dst[1] = header.send_token;
    dst[net_recv_token_offset] = header.recv_token;
    dst[3] = header.channels;
    write_le(dst + 4, static_cast<std::uint32_t>(header.rate));
    write_le(dst + 8, header.sequence);
    write_le(dst + 12, header.session_ip);
    write_le(dst + 16, header.timestamp);
}

inline ParseResult parse_net_packet(View<const std::uint8_t> datagram, AudioPacket &packet) noexcept
{
    if (datagram.size() <= net_header_size || datagram.size() > net_max_rx_bytes || (datagram[0] & 0xF1) != 0xB1)
        return ParseResult::Invalid;
    const auto *src = datagram.data();
    const PacketHeader header{src[1], src[net_recv_token_offset], src[3],
                              static_cast<BandWidth>(read_le<std::uint32_t>(src + 4)),
                              read_le<std::uint32_t>(src + 8), read_le<std::uint32_t>(src + 12),
                              read_le<std::uint64_t>(src + 16), (src[0] & 0x0C) == 0x08};
    if (!is_bandwidth(header.rate) || header.channels == 0 || header.channels > net_max_channels)
        return ParseResult::Invalid;
    if (!(src[0] & 0x02))
        return ParseResult::UnsupportedCodec;

    const auto bytes = datagram.size() - net_header_size;
    const auto frame_bytes = header.channels * sample_bytes(SampleFormat::S16LE);
    const auto frames = bytes / frame_bytes;
    if (bytes % frame_bytes || frames > max_block_frames(header.rate, BlockPeriod::INR_40MS))
        return ParseResult::Invalid;
    packet = {header, frames, {src + net_header_size, bytes}};
    return ParseResult::Pcm;
}

inline bool net_sequence_before(std::uint32_t seq, std::uint32_t reference) noexcept
{
    return (seq - reference) >= (std::uint32_t{1} << 31);
}

inline BlockPeriod net_packet_period(PortSpec spec, BlockPeriod graph_period) noexcept
{
    const BlockPeriod periods[] = {BlockPeriod::INR_40MS, BlockPeriod::INR_20MS, BlockPeriod::INR_10MS,
                                   BlockPeriod::INR_05MS};
    const auto frame_bytes = spec.channels * sample_bytes(SampleFormat::S16LE);
    for (const auto period : periods)
        if (period <= graph_period &&
            net_header_size + max_block_frames(spec.bandwidth, period) * frame_bytes <= net_max_tx_bytes)
            return period;
    // All supported mono/stereo rates fit the smallest period.
    return BlockPeriod::INR_02MS;
}

} // namespace aereborn

#endif
