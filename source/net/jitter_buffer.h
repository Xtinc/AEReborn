#ifndef AEREBORN_NET_JITTER_BUFFER_H
#define AEREBORN_NET_JITTER_BUFFER_H

#include "net_protocol.h"
#include <array>
#include <chrono>

namespace aereborn
{
namespace net
{

using Clock = std::chrono::steady_clock;
using Milliseconds = std::chrono::milliseconds;
using TimePoint = Clock::time_point;
constexpr double max_buffer_ms = 120.0;
constexpr auto standby_delay = Milliseconds(150);
constexpr auto idle_timeout = Milliseconds(10000);
constexpr auto rebuffer_delay = Milliseconds(40);

inline double milliseconds(Clock::duration duration) noexcept
{
    return std::chrono::duration<double, std::milli>(duration).count();
}
inline double frames_ms(std::size_t frames, BandWidth rate) noexcept
{
    return frames * 1000.0 / static_cast<std::uint32_t>(rate);
}
inline Clock::duration as_duration(double ms) noexcept
{
    return std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double, std::milli>(ms));
}

class JitterStats
{
  public:
    void observe(TimePoint arrival, std::uint64_t send_ms) noexcept;
    void break_timing() noexcept { have_previous_ = false; }
    double jitter_ms() const noexcept { return jitter_ms_; }
    double peak_ms() const noexcept { return peak_ms_; }
    double floor_ms(double packet_ms, double engine_ms) const noexcept;
    double target_ms(double packet_ms, double engine_ms) const noexcept;

  private:
    TimePoint previous_arrival_{};
    std::uint64_t previous_send_ms_ = 0;
    bool have_arrival_ = false;
    bool have_previous_ = false;
    double jitter_ms_ = 0.0;
    double peak_ms_ = 0.0;
};

class JitterBuffer
{
  public:
    static constexpr std::size_t slots = 64; // 128 ms at the shortest standard (2 ms) packet.
    enum class Admission { Accept, Late, Duplicate, OutsideWindow };
    enum class Next { Packet, Missing, Empty };

    JitterBuffer() = default;
    JitterBuffer(BandWidth rate, std::size_t channels);
    void reset(std::uint32_t next) noexcept;
    Admission classify(std::uint32_t sequence) const noexcept;
    // The packet matches the prepared format and its sequence has been admitted.
    void push(const Packet &packet) noexcept;
    Next front(Packet &packet) const noexcept;
    void advance() noexcept;
    std::size_t buffered_frames() const noexcept { return frames_; }
    std::size_t contiguous_frames() const noexcept;

    // Advance to the first stored packet if a discontinuity leaves an empty prefix.
    std::uint32_t skip_gap() noexcept;

  private:
    struct Slot
    {
        Header header{};
        std::size_t frames = 0;
    };
    std::array<Slot, slots> packets_{};
    std::size_t frame_bytes_ = 0;
    std::size_t stride_ = 0;
    std::vector<std::uint8_t> pcm_;
    std::size_t frames_ = 0;
    std::uint32_t next_ = 0;
};

} // namespace net
} // namespace aereborn

#endif
