#ifndef AEREBORN_NET_POLICY_H
#define AEREBORN_NET_POLICY_H

#include "net_protocol.h"
#include <algorithm>

namespace aereborn
{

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

} // namespace aereborn

#endif
