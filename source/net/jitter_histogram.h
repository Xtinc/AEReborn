#ifndef AEREBORN_NET_JITTER_HISTOGRAM_H
#define AEREBORN_NET_JITTER_HISTOGRAM_H

#include "net_protocol.h"
#include <array>
#include <cstddef>
#include <cstdint>

namespace aereborn
{

class JitterHistogram
{
  public:
    void reset() noexcept;
    // Start a new timing segment while retaining the distribution and estimated clock skew.
    void break_timing() noexcept;
    void observe(NetTimePoint arrival, std::uint32_t sequence, std::uint64_t send_ms,
                 double packet_ms, double engine_ms) noexcept;
    void advance_target(NetTimePoint now, double packet_ms, double engine_ms, double hold_floor_ms = -1.0) noexcept;

    double target_ms() const noexcept { return smoothed_target_ms_; }
    // q is a fraction in [0, 1].
    double quantile_ms(double q) const noexcept;
    double median_ms() const noexcept { return quantile_ms(0.50); }
    double tail_ms() const noexcept { return tail_ms_; }
    static double floor_ms(double packet_ms, double engine_ms) noexcept;

  private:
    static constexpr std::size_t bin_count = 150;

    struct SkewAnchor
    {
        double media_ms = 0.0;
        NetTimePoint arrival{};
    };

    struct SkewWindow
    {
        SkewAnchor start;
        SkewAnchor minimum;
        SkewAnchor previous_minimum;
        double media_ms = 0.0;
        double min_offset_ms = 0.0;
        bool has_previous_minimum = false;
    };

    void update_skew(NetTimePoint arrival, double media_step_ms) noexcept;
    void add_sample(double delay_ms, double packet_ms, double media_step_ms) noexcept;

    NetTimePoint previous_arrival_{};
    std::uint32_t previous_sequence_ = 0;
    std::uint64_t previous_send_ms_ = 0;
    // Bit zero is the gap one sequence behind the latest forward packet.
    std::uint64_t missing_sequences_ = 0;
    double previous_packet_ms_ = 0.0;
    bool has_previous_ = false;

    SkewWindow skew_window_;
    double skew_ = 0.0;
    bool has_skew_ = false;
    double queue_delay_ms_ = 0.0;
    std::array<float, bin_count> bins_{};
    double weight_ = 0.0;
    double tail_ms_ = 0.0;

    NetTimePoint target_at_{};
    double smoothed_target_ms_ = 0.0;
};

} // namespace aereborn

#endif
