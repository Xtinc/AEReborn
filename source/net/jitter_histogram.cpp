#include "jitter_histogram.h"
#include "jitter_buffer.h"
#include <algorithm>
#include <cmath>
#include <limits>

using namespace aereborn;

namespace
{

constexpr auto max_seq_step = std::numeric_limits<std::uint64_t>::digits;
constexpr double packet_duration_tolerance_ms = 0.2;
constexpr double dtx_gap_min_ms = 100.0;

constexpr double skew_window_ms = 5000.0;
constexpr double skew_min_span_ms = 2500.0;
constexpr double skew_alpha = 0.2;
constexpr double skew_limit = 0.002;

constexpr double baseline_tau_ms = 10000.0;
constexpr double bin_width_ms = 1.0;
constexpr double histogram_tau_ms = 15000.0;
constexpr double max_histogram_step_ms = 1000.0;
constexpr double min_bin_weight = 1e-12;
constexpr double target_quantile = 0.99;
constexpr double max_target_fall_ms_per_second = 1.0;

bool sender_paused(std::uint64_t previous_ms, std::uint64_t send_ms, double media_step_ms, double packet_ms) noexcept
{
    if (!previous_ms || !send_ms)
        return false;
    const auto send_delta_ms = send_ms >= previous_ms ? static_cast<double>(send_ms - previous_ms)
                                                      : -static_cast<double>(previous_ms - send_ms);
    return std::abs(send_delta_ms - media_step_ms) > std::max(dtx_gap_min_ms, 2.0 * packet_ms);
}

} // namespace

void JitterHistogram::reset() noexcept
{
    *this = {};
}

void JitterHistogram::break_timing() noexcept
{
    has_previous_ = false;
    missing_sequences_ = 0;
    skew_window_ = {};
    queue_delay_ms_ = 0.0;
}

void JitterHistogram::observe(NetTimePoint arrival, std::uint32_t sequence, std::uint64_t send_ms,
                              double packet_ms, double engine_ms) noexcept
{
    if (has_previous_)
    {
        const auto seq_step = static_cast<std::int32_t>(sequence - previous_sequence_);
        if (seq_step == 0 || seq_step < -max_seq_step)
            return;

        const auto media_step_ms = seq_step * packet_ms;
        const bool continuous = seq_step <= max_seq_step &&
                                std::abs(packet_ms - previous_packet_ms_) <= packet_duration_tolerance_ms &&
                                !sender_paused(previous_send_ms_, send_ms, media_step_ms, packet_ms);
        if (seq_step < 0)
        {
            const auto gap = std::uint64_t{1} << (-seq_step - 1);
            if (continuous && (missing_sequences_ & gap))
            {
                missing_sequences_ &= ~gap;
                const auto arrival_step_ms = FractionalMilliseconds(arrival - previous_arrival_).count();
                const auto delay_ms = std::max(0.0, queue_delay_ms_ + arrival_step_ms - media_step_ms / (1.0 + skew_));
                add_sample(delay_ms, packet_ms, 0.0);
                advance_target(arrival, previous_packet_ms_, engine_ms);
            }
            return;
        }

        if (continuous)
        {
            update_skew(arrival, media_step_ms);
            const auto arrival_step_ms = FractionalMilliseconds(arrival - previous_arrival_).count();
            const auto delay_step_ms = arrival_step_ms - media_step_ms / (1.0 + skew_);
            queue_delay_ms_ = std::max(0.0, std::exp(-media_step_ms / baseline_tau_ms) * queue_delay_ms_ + delay_step_ms);
            add_sample(queue_delay_ms_, packet_ms, media_step_ms);
            const auto gaps = (std::uint64_t{1} << (seq_step - 1)) - 1;
            missing_sequences_ = (seq_step == max_seq_step ? 0 : missing_sequences_ << seq_step) | gaps;
        }
        else
            break_timing();
    }
    if (!has_previous_)
    {
        skew_window_.start = {0.0, arrival};
        skew_window_.minimum = skew_window_.start;
    }
    previous_arrival_ = arrival;
    previous_sequence_ = sequence;
    previous_send_ms_ = send_ms;
    previous_packet_ms_ = packet_ms;
    has_previous_ = true;
    advance_target(arrival, packet_ms, engine_ms);
}

void JitterHistogram::update_skew(NetTimePoint arrival, double media_step_ms) noexcept
{
    auto &window = skew_window_;
    window.media_ms += media_step_ms;
    const auto media_span_ms = window.media_ms - window.start.media_ms;
    if (media_span_ms >= skew_window_ms)
    {
        const auto anchor_media_ms = window.minimum.media_ms - window.previous_minimum.media_ms;
        const auto anchor_arrival_ms = FractionalMilliseconds(window.minimum.arrival - window.previous_minimum.arrival).count();
        if (window.has_previous_minimum && anchor_media_ms >= skew_min_span_ms && anchor_arrival_ms > 0.0)
        {
            const auto measured = std::max(-skew_limit, std::min(skew_limit, anchor_media_ms / anchor_arrival_ms - 1.0));
            // Waiting for the first pair already takes two windows. Smooth subsequent estimates.
            skew_ = has_skew_ ? skew_ + skew_alpha * (measured - skew_) : measured;
            has_skew_ = true;
        }
        window.previous_minimum = window.minimum;
        window.has_previous_minimum = true;
        window.start = {window.media_ms, arrival};
        window.minimum = window.start;
        window.min_offset_ms = 0.0;
        return;
    }

    const auto offset_ms = FractionalMilliseconds(arrival - window.start.arrival).count() - media_span_ms / (1.0 + skew_);
    if (offset_ms < window.min_offset_ms)
    {
        window.minimum = {window.media_ms, arrival};
        window.min_offset_ms = offset_ms;
    }
}

void JitterHistogram::add_sample(double delay_ms, double packet_ms, double media_step_ms) noexcept
{
    const auto rounded = delay_ms / bin_width_ms + 0.5;
    const auto bin = static_cast<std::size_t>(std::min(rounded, static_cast<double>(bin_count - 1)));
    const auto packet_decay = std::exp(-std::min(max_histogram_step_ms, packet_ms) / histogram_tau_ms);
    const auto old_mass = bins_[bin];
    auto decay = 1.0;
    auto total = weight_;
    if (media_step_ms > 0.0)
    {
        decay = media_step_ms == packet_ms ? packet_decay :
            std::exp(-std::min(max_histogram_step_ms, media_step_ms) / histogram_tau_ms);
        // Drop negligible mass before converting to float, and normalize using the stored bins.
        total = 0.0;
        for (auto &mass : bins_)
        {
            const auto decayed_mass = mass * decay;
            mass = decayed_mass >= min_bin_weight ? static_cast<float>(decayed_mass) : 0.0f;
            total += mass;
        }
    }
    const auto sampled_mass = static_cast<float>(decay * old_mass + (1.0 - packet_decay));
    weight_ = total - bins_[bin] + sampled_mass;
    bins_[bin] = sampled_mass;
    tail_ms_ = quantile_ms(target_quantile);
}

double JitterHistogram::quantile_ms(double q) const noexcept
{
    if (weight_ <= 0.0)
        return 0.0;
    if (q < 1.0)
    {
        const auto threshold = q * weight_;
        double cumulative = 0.0;
        for (std::size_t bin = 0; bin < bins_.size(); ++bin)
        {
            cumulative += bins_[bin];
            if (cumulative >= threshold && cumulative > 0.0)
                return bin * bin_width_ms;
        }
    }
    // P100 and any threshold missed due to rounding use the highest occupied bin.
    for (auto count = bins_.size(); count > 0; --count)
        if (bins_[count - 1] > 0.0f)
            return (count - 1) * bin_width_ms;
    return 0.0;
}

double JitterHistogram::floor_ms(double packet_ms, double engine_ms) noexcept
{
    return (packet_ms + engine_ms) * 0.5 + net_floor_margin_ms;
}

void JitterHistogram::advance_target(NetTimePoint now, double packet_ms, double engine_ms, double hold_floor_ms) noexcept
{
    const auto maximum = net_max_target_ms(packet_ms, engine_ms);
    const auto raw = std::min(maximum, floor_ms(packet_ms, engine_ms) + tail_ms());
    const auto elapsed = std::chrono::duration<double>(now - target_at_).count();
    const auto fall = max_target_fall_ms_per_second * std::max(0.0, elapsed);
    const auto falling_target = std::min(maximum, smoothed_target_ms_) - fall;
    const auto limit = hold_floor_ms >= 0.0 ? std::min(falling_target, hold_floor_ms) : falling_target;
    smoothed_target_ms_ = std::max(raw, limit);
    target_at_ = now;
}
