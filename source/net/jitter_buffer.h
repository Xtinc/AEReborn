#ifndef AEREBORN_NET_JITTER_BUFFER_H
#define AEREBORN_NET_JITTER_BUFFER_H

#include "net_protocol.h"
#include <algorithm>
#include <array>
#include <vector>

namespace aereborn
{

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

/// Playout target ceiling required by the packet and engine periods.
constexpr double net_scaled_target_ms(double packet_ms, double engine_ms) noexcept
{
    return 2.0 * (packet_ms + engine_ms) + 40.0;
}

/// Adaptive playout target ceiling.
constexpr double net_max_target_ms(double packet_ms, double engine_ms) noexcept
{
    return std::max(150.0, net_scaled_target_ms(packet_ms, engine_ms));
}

class JitterBuffer
{
  public:
    static constexpr std::size_t slots = 64; // 320 ms at the shortest standard (5 ms) packet.
    enum class Admission { Accept, Late, Duplicate, OutsideWindow };
    enum class Next { Packet, Missing, Empty };

    struct Contiguous
    {
        std::size_t frames = 0;
        std::size_t packets = 0;
    };

    JitterBuffer() = default;
    explicit JitterBuffer(std::size_t initial_slot_bytes);
    void ensure_capacity(std::size_t payload_bytes);
    void reset(std::uint32_t next) noexcept;
    Admission classify(std::uint32_t sequence) const noexcept;
    // The packet matches the prepared format and its sequence has been admitted.
    void push(const AudioPacket &packet) noexcept;
    // Report the cursor state and optionally borrow the packet at that position.
    Next front(AudioPacket *packet) const noexcept;
    // Borrow a packet at an offset from the cursor until the buffer is next modified.
    bool peek(std::size_t offset, AudioPacket &packet) const noexcept;
    void advance() noexcept;
    std::uint32_t next_sequence() const noexcept { return next_; }
    std::size_t buffered_frames() const noexcept { return frames_; }
    Contiguous contiguous() const noexcept;

    // Advance to the first stored packet if a discontinuity leaves an empty prefix.
    void skip_gap() noexcept;

  private:
    struct Slot
    {
        PacketHeader header{};
        std::size_t frames = 0;
        std::size_t bytes = 0;
    };
    AudioPacket read_slot(std::size_t index) const noexcept;

    std::array<Slot, slots> packets_{};
    std::size_t stride_ = 0;
    std::vector<std::uint8_t> payloads_;
    std::size_t frames_ = 0;
    std::uint32_t next_ = 0;
};

/// Upper bound of jitter plus playout buffering before trimming at standard packet periods.
constexpr double net_max_buffer_ms(double packet_ms, double engine_ms) noexcept
{
    const auto target_max = net_max_target_ms(packet_ms, engine_ms);
    const auto desired = target_max + std::max(160.0, target_max);
    return std::min(desired, (JitterBuffer::slots - 2) * packet_ms);
}

/// A gap that lasts this long stops concealment and primes the source again.
constexpr double net_rebuffer_delay_ms(double packet_ms, double engine_ms) noexcept
{
    return std::max(170.0, net_scaled_target_ms(packet_ms, engine_ms) + 2.0 * packet_ms);
}

/// Silence after which a source without an end marker enters standby.
constexpr double net_standby_delay_ms(double packet_ms, double engine_ms) noexcept
{
    const auto drain_budget = net_max_target_ms(packet_ms, engine_ms) + net_rebuffer_delay_ms(packet_ms, engine_ms);
    return std::max(480.0, drain_budget + 150.0);
}

} // namespace aereborn

#endif
