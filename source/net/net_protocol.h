#ifndef AEREBORN_NET_NET_PROTOCOL_H
#define AEREBORN_NET_NET_PROTOCOL_H

#include "core/audio_primitives.h"
#include <chrono>
#include <tuple>
#include <algorithm>
#include <asio/ip/udp.hpp>
#if defined(_WIN32)
#include <mstcpip.h>
#endif
#include <string>

namespace aereborn
{

/// @brief Wire audio codec for a network sender.
enum class NetCodec : std::uint8_t { Pcm = AE_PCM, Opus = AE_OPUS };

/// @brief IPv4 unicast destination for a network sender.
struct NetDestination
{
    std::string ip;
    std::uint16_t port = 0;
    std::uint8_t recv_token = 0;
};

/// @brief Remote sender selector. An empty IPv4 string matches any address in that field.
struct NetSourceId
{
    std::string session_ip;      ///< Header IPv4 in dotted decimal.
    std::string gateway_ip;      ///< UDP peer IPv4 in dotted decimal.
    std::uint8_t send_token = 0; ///< Exact sender token.
};

using NetClock = std::chrono::steady_clock;
using NetTimePoint = NetClock::time_point;

constexpr std::chrono::milliseconds net_poll_interval(BlockPeriod period) noexcept
{
    return period == BlockPeriod::INR_05MS ? std::chrono::milliseconds(1)
         : period == BlockPeriod::INR_10MS ? std::chrono::milliseconds(5)
                                           : std::chrono::milliseconds(10);
}

constexpr std::uint8_t net_header_magic = 0xB1;
constexpr std::uint8_t net_header_magic_mask = 0xF1;
constexpr std::uint8_t net_priority_mask = 0x0C;
constexpr std::uint8_t net_normal_priority = 0x04;
constexpr std::uint8_t net_high_priority = 0x08;
constexpr std::uint8_t net_pcm_flag = 0x02;

constexpr std::size_t net_header_size = 24;
constexpr std::size_t net_recv_token_offset = 2;
constexpr std::size_t net_max_tx_bytes = 1400;
constexpr std::size_t net_max_rx_bytes = 16384;
constexpr std::size_t net_max_channels = 2;

inline bool valid_net_format(BandWidth rate, std::size_t channels) noexcept
{
    return is_bandwidth(rate) && channels > 0 && channels <= net_max_channels;
}

inline PortSpec net_spec(BandWidth bandwidth, std::size_t channels)
{
    if (!valid_net_format(bandwidth, channels))
        throw Error(RetCode::EPARAM);
    return {bandwidth, channels, SampleFormat::F32P};
}

struct SourceKey
{
    std::uint32_t session_ip;
    std::uint32_t gateway_ip;
    std::uint8_t send_token;

    bool operator==(const SourceKey &other) const noexcept
    {
        return std::tie(session_ip, gateway_ip, send_token) ==
               std::tie(other.session_ip, other.gateway_ip, other.send_token);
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
    NetCodec codec = NetCodec::Pcm;
};

struct AudioPacket
{
    PacketHeader header{};
    std::size_t frames = 0;
    View<const std::uint8_t> payload;
};

enum class ParseResult { Audio, Eos, UnsupportedCodec, Invalid };

/// @brief Largest payload in frames that one packet may carry at this rate (20 ms).
constexpr std::size_t net_max_frames(BandWidth rate) noexcept { return max_block_frames(rate, BlockPeriod::INR_20MS); }

constexpr std::size_t net_max_packet_frames = net_max_frames(BandWidth::Full);

/// @brief Smallest standard period whose block holds this many frames.
/// @pre frames <= net_max_frames(rate)
inline BlockPeriod net_frames_period(BandWidth rate, std::size_t frames) noexcept
{
    for (const auto period : {BlockPeriod::INR_05MS, BlockPeriod::INR_10MS, BlockPeriod::INR_20MS})
        if (frames <= max_block_frames(rate, period))
            return period;
    assert(false);
    return BlockPeriod::INR_20MS;
}

/// @brief Media duration of one packet. A whole period counts as its nominal length, a short tail as its frames.
inline double net_media_packet_ms(BandWidth rate, std::size_t frames) noexcept
{
    const auto period = std::chrono::milliseconds(static_cast<unsigned>(net_frames_period(rate, frames)));
    return frames >= frames_floor(rate, period) ? period.count() : frame_duration(rate, frames).count();
}

inline void encode_net_header(std::uint8_t *dst, const PacketHeader &header) noexcept
{
    dst[0] = static_cast<std::uint8_t>(net_header_magic | (header.high ? net_high_priority : net_normal_priority) |
                                      (header.codec == NetCodec::Pcm ? net_pcm_flag : 0));
    dst[1] = header.send_token;
    dst[net_recv_token_offset] = header.recv_token;
    dst[3] = header.channels;
    write_le(dst + 4, static_cast<std::uint32_t>(header.rate));
    write_le(dst + 8, header.sequence);
    write_le(dst + 12, header.session_ip);
    write_le(dst + 16, header.timestamp);
}

ParseResult parse_net_packet(View<const std::uint8_t> datagram, AudioPacket &packet) noexcept;

inline bool net_sequence_before(std::uint32_t seq, std::uint32_t reference) noexcept
{
    return (seq - reference) >= (std::uint32_t{1} << 31);
}

struct Wakeup
{
    void include(Wakeup other) noexcept
    {
        deadline = std::min(deadline, other.deadline);
        periodic = periodic || other.periodic;
    }

    NetTimePoint deadline = NetTimePoint::max();
    bool periodic = false;
};

/// Tolerate brief input gaps without sending silence. Keep below net_rebuffer_delay_ms().
constexpr std::chrono::milliseconds net_tx_eos_grace{120};

// Receive timing policy. Each source applies these thresholds in SourceSession.

/// Headroom added to half a packet plus half a graph block for the minimum playout target.
constexpr double net_floor_margin_ms = 4.0;
/// Budget for scheduling and processing variation beyond the nominal refill interval.
constexpr std::chrono::milliseconds net_refill_slack{6};
/// Maximum lead time before the next audio tick when scheduling concealment for a missing or empty queue.
constexpr double net_plc_lead_ms = 2.0;
/// A source in standby for this long releases its session.
constexpr std::chrono::milliseconds net_idle_timeout{10000};
/// A sequence jump larger than this in either direction means the sender restarted.
constexpr std::int32_t net_restart_gap = 10000;
/// Total rate correction for network playout, including the clock estimate.
constexpr std::uint64_t net_asrc_max_ppm = 6000;
/// One frame inserted or removed per eight input frames on average during coarse recovery.
constexpr std::size_t net_stretch_interval = 8;
constexpr double net_target_ceiling_ms = 400.0;
constexpr double net_trim_headroom_ms = 300.0;
/// Buffer error magnitude above which WSOLA takes over from ASRC for fast convergence.
constexpr double net_wsola_enter_ms = 32.0;
/// Buffer error magnitude at which WSOLA hands back fine tracking to ASRC.
constexpr double net_wsola_exit_ms = 12.0;

/// Playout target ceiling required by the packet and engine periods.
constexpr double net_scaled_target_ms(double packet_ms, double engine_ms) noexcept
{
    return 2.0 * (packet_ms + engine_ms) + 40.0;
}

/// Adaptive playout target ceiling.
constexpr double net_max_target_ms(double packet_ms, double engine_ms) noexcept
{
    return std::max(net_target_ceiling_ms, net_scaled_target_ms(packet_ms, engine_ms));
}

constexpr std::size_t net_jitter_slots = 256; // 1280 ms at 5 ms per packet.

/// Upper bound of jitter plus playout buffering before trimming at standard packet periods.
constexpr double net_max_buffer_ms(double packet_ms, double engine_ms) noexcept
{
    const auto target_max = net_max_target_ms(packet_ms, engine_ms);
    const auto desired = 2.0 * target_max;
    return std::min(desired, (net_jitter_slots - 2) * packet_ms);
}

/// A gap that lasts this long stops concealment and primes the source again.
constexpr double net_rebuffer_delay_ms(double packet_ms, double engine_ms) noexcept
{
    return std::max(300.0, net_scaled_target_ms(packet_ms, engine_ms) + 2.0 * packet_ms);
}

/// Silence after which a source without an end marker enters standby.
constexpr double net_standby_delay_ms(double packet_ms, double engine_ms) noexcept
{
    const auto drain_budget = net_max_target_ms(packet_ms, engine_ms) + net_rebuffer_delay_ms(packet_ms, engine_ms);
    return std::max(850.0, drain_budget + 150.0);
}

inline NetClock::duration net_duration_from_ms(double ms) noexcept
{
    return std::chrono::duration_cast<NetClock::duration>(FractionalMilliseconds(ms));
}

inline void configure_udp_socket(asio::ip::udp::socket &socket) noexcept
{
    asio::error_code error;
    socket.set_option(asio::socket_base::receive_buffer_size(256 * 1024), error);
    socket.set_option(asio::socket_base::send_buffer_size(256 * 1024), error);
#if defined(_WIN32)
    BOOL reset = FALSE;
    DWORD bytes = 0;
    ::WSAIoctl(socket.native_handle(), SIO_UDP_CONNRESET, &reset, sizeof(reset), nullptr, 0, &bytes, nullptr, nullptr);
#endif
}

inline bool parse_ipv4(const std::string &ip, asio::ip::address_v4 &address) noexcept
{
    if (ip.empty() || ip.find('\0') != std::string::npos)
        return false;
    asio::error_code error;
    address = asio::ip::make_address_v4(ip, error);
    return !error;
}

inline bool valid_source_ipv4(const std::string &ip, const char *wildcard = "") noexcept
{
    asio::ip::address_v4 address;
    return ip == wildcard || parse_ipv4(ip, address);
}

inline bool parse_unicast_ipv4(const std::string &ip, asio::ip::address_v4 &address) noexcept
{
    return parse_ipv4(ip, address) && !address.is_unspecified() && !address.is_multicast() &&
           address != asio::ip::address_v4::broadcast();
}

inline bool parse_destination(const NetDestination &dest, asio::ip::address_v4 &address) noexcept
{
    return dest.port && parse_unicast_ipv4(dest.ip, address);
}

} // namespace aereborn

#endif
