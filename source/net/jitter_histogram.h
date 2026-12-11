#ifndef AEREBORN_NET_JITTER_HISTOGRAM_H
#define AEREBORN_NET_JITTER_HISTOGRAM_H

#include "net_protocol.h"
#include <array>
#include <cstddef>
#include <cstdint>

namespace aereborn
{

class Histogram
{
  public:
    enum class Arrival { InWindow, Late, Recovery };

    void reset() noexcept;
    // Start a new timing segment while retaining the distribution and estimated clock skew.
    void break_timing() noexcept;
    // Late packets can fill a measured gap, but only packets in the playout window can anchor timing.
    void observe(NetTimePoint arrival, std::uint32_t sequence, std::uint64_t send_ms,
                 double packet_ms, double engine_ms, Arrival kind = Arrival::InWindow) noexcept;
    void advance_target(NetTimePoint now, double packet_ms, double engine_ms, bool recovering = false) noexcept;

    double target_ms() const noexcept { return smoothed_target_ms_; }
    double queue_delay_ms() const noexcept { return queue_delay_ms_; }
    // q is a fraction in [0, 1].
    double quantile_ms(double q) const noexcept;
    double median_ms() const noexcept { return quantile_ms(0.50); }
    double tail_ms() const noexcept { return tail_ms_; }
    // Positive skew means the sender clock runs faster than the receiver clock.
    double skew_ppm() const noexcept;
    static double floor_ms(double packet_ms, double engine_ms) noexcept;

  private:
    static constexpr std::size_t bin_count = 160;
    static constexpr std::size_t skew_history_size = 24;
    static constexpr std::size_t skew_step_windows = 3;

    struct SkewAnchor
    {
        double media_ms = 0.0;
        NetTimePoint arrival{};

        double offset_from(const SkewAnchor &origin) const noexcept;
    };

    struct SkewWindow
    {
        SkewAnchor start;
        SkewAnchor minimum;
        double media_ms = 0.0;
        double min_offset_ms = 0.0;
    };

    struct SkewHistory
    {
        const SkewAnchor &at(std::size_t index) const noexcept;
        void push(const SkewAnchor &anchor) noexcept;

        std::array<SkewAnchor, skew_history_size> anchors{};
        std::size_t oldest = 0;
        std::size_t count = 0;
        double mean_media_ms = 0.0;
        double mean_offset_ms = 0.0;
        bool fitted = false;
    };

    void update_skew(NetTimePoint arrival, double media_step_ms) noexcept;
    void submit_skew_anchor(const SkewAnchor &anchor) noexcept;
    void fit_skew() noexcept;
    void add_sample(double delay_ms, double packet_ms, double media_step_ms) noexcept;

    NetTimePoint previous_arrival_{};
    std::uint32_t previous_sequence_ = 0;
    std::uint64_t previous_send_ms_ = 0;
    // Bit zero is the gap one sequence behind the latest forward packet.
    std::uint64_t missing_sequences_ = 0;
    double previous_packet_ms_ = 0.0;
    bool has_previous_ = false;

    SkewWindow skew_window_;
    SkewHistory skew_history_;
    std::array<SkewAnchor, skew_step_windows> skew_pending_{};
    std::size_t skew_pending_count_ = 0;
    bool skew_pending_late_ = false;
    double skew_ = 0.0;
    double queue_delay_ms_ = 0.0;
    std::array<float, bin_count> bins_{};
    double weight_ = 0.0;
    double tail_ms_ = 0.0;

    NetTimePoint target_at_{};
    double smoothed_target_ms_ = 0.0;
};

} // namespace aereborn

#endif
