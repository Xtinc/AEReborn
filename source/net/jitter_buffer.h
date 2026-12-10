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

/// Adaptive playout target ceiling.
constexpr double net_max_target_ms(double packet_ms, double engine_ms) noexcept
{
    return std::max(140.0, 2.0 * (packet_ms + engine_ms) + 40.0);
}

/// Upper bound of jitter plus playout buffering before trimming.
constexpr double net_max_buffer_ms(double packet_ms, double engine_ms) noexcept
{
    return net_max_target_ms(packet_ms, engine_ms) + 80.0;
}

/// A gap that lasts this long stops concealment and primes the source again.
constexpr double net_rebuffer_delay_ms(double packet_ms) noexcept { return std::max(100.0, 4.0 * packet_ms); }
/// Silence after which a source without an end marker enters standby.
constexpr double net_standby_delay_ms(double packet_ms) noexcept { return std::max(250.0, 6.0 * packet_ms); }

class JitterStats
{
  public:
    void observe(NetTimePoint arrival, std::uint32_t sequence, double packet_ms, std::uint64_t send_ms,
                 double engine_ms) noexcept;
    void advance_target(NetTimePoint now, double packet_ms, double engine_ms, double hold_floor_ms = -1.0) noexcept;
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

} // namespace aereborn

#endif
