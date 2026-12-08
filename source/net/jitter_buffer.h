#ifndef AEREBORN_NET_JITTER_BUFFER_H
#define AEREBORN_NET_JITTER_BUFFER_H

#include "net_protocol.h"
#include <array>

namespace aereborn
{

// Receive timing policy. Each source applies these thresholds in SourceSession.

/// Headroom added to half a packet plus half a graph block for the minimum playout target.
constexpr double net_floor_margin_ms = 2.0;
/// Budget for scheduling and processing variation beyond the nominal refill interval.
constexpr std::chrono::milliseconds net_refill_slack{6};
/// Maximum lead time before the next audio tick when scheduling concealment for a missing or empty queue.
constexpr double net_plc_lead_ms = 3.0;
/// Length of the fade to silence that conceals a missing packet.
constexpr double net_fade_ms = 3.0;
/// A source in standby for this long releases its session.
constexpr std::chrono::milliseconds net_idle_timeout{10000};
/// A sequence jump larger than this in either direction means the sender restarted.
constexpr std::int32_t net_restart_gap = 10000;

/// Upper bound of jitter plus playout buffering before trimming.
constexpr double net_max_buffer_ms(double packet_ms, double engine_ms) noexcept
{
    return std::max(120.0, 2.0 * (packet_ms + engine_ms) + 40.0);
}

/// A gap that lasts this long stops concealment and primes the source again.
constexpr double net_rebuffer_delay_ms(double packet_ms) noexcept { return std::max(40.0, 2.0 * packet_ms); }
/// Silence after which a source without an end marker enters standby.
constexpr double net_standby_delay_ms(double packet_ms) noexcept { return std::max(150.0, 4.0 * packet_ms); }

class JitterStats
{
  public:
    void observe(NetTimePoint arrival, std::uint32_t sequence, double packet_ms, std::uint64_t send_ms,
                 double engine_ms) noexcept;
    void advance_target(NetTimePoint now, double packet_ms, double engine_ms) noexcept;
    void break_timing() noexcept { have_previous_ = false; }
    double jitter_ms() const noexcept { return jitter_ms_; }
    double peak_ms(NetTimePoint now) const noexcept;
    static double floor_ms(double packet_ms, double engine_ms) noexcept;
    double target_ms() const noexcept { return smoothed_target_ms_; }

  private:
    NetTimePoint previous_arrival_{};
    NetTimePoint target_at_{};
    std::uint64_t previous_send_ms_ = 0;
    std::uint32_t previous_sequence_ = 0;
    double previous_packet_ms_ = 0.0;
    bool have_previous_ = false;
    double jitter_ms_ = 0.0;
    double peak_ms_ = 0.0;
    double smoothed_target_ms_ = 0.0;
};

class JitterBuffer
{
  public:
    static constexpr std::size_t slots = 64; // 128 ms at the shortest standard (2 ms) packet.
    enum class Admission { Accept, Late, Duplicate, OutsideWindow };
    enum class Next { Packet, Missing, Empty };

    JitterBuffer() = default;
    JitterBuffer(BandWidth rate, std::size_t channels, std::size_t packet_frames);
    std::size_t slot_capacity_frames() const noexcept { return frame_bytes_ ? stride_ / frame_bytes_ : 0; }
    void ensure_capacity(BandWidth rate, std::size_t packet_frames);
    void reset(std::uint32_t next) noexcept;
    Admission classify(std::uint32_t sequence) const noexcept;
    // The packet matches the prepared format and its sequence has been admitted.
    void push(const AudioPacket &packet) noexcept;
    // Report the cursor state and optionally borrow the packet at that position.
    Next front(AudioPacket *packet) const noexcept;
    void advance() noexcept;
    std::uint32_t next_sequence() const noexcept { return next_; }
    std::size_t buffered_frames() const noexcept { return frames_; }
    std::size_t contiguous_frames() const noexcept;
    bool complete_until(std::uint32_t end) const noexcept;

    // Advance to the first stored packet if a discontinuity leaves an empty prefix.
    void skip_gap() noexcept;

  private:
    struct Slot
    {
        PacketHeader header{};
        std::size_t frames = 0;
    };
    std::array<Slot, slots> packets_{};
    std::size_t frame_bytes_ = 0;
    std::size_t stride_ = 0;
    std::vector<std::uint8_t> pcm_;
    std::size_t frames_ = 0;
    std::uint32_t next_ = 0;
};

} // namespace aereborn

#endif
