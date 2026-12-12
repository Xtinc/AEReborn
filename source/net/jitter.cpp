#include "jitter.h"
#include "core/sinc_resampler.h"
#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstring>

using namespace aereborn;

void JitterBuffer::ensure_capacity(std::size_t payload_bytes)
{
    if (payload_bytes <= stride_)
        return;
    assert(payload_bytes <= net_max_rx_bytes - net_header_size);
    const auto stride = std::max(payload_bytes, std::min(2 * stride_, net_max_rx_bytes - net_header_size));
    std::vector<std::uint8_t> payloads(slots * stride);
    for (std::size_t i = 0; i < slots; ++i)
        if (packets_[i].frames)
            std::memcpy(payloads.data() + i * stride, payloads_.data() + i * stride_, packets_[i].bytes);
    payloads_.swap(payloads);
    stride_ = stride;
}

void JitterBuffer::reset(std::uint32_t next) noexcept
{
    for (auto &slot : packets_)
        slot.frames = 0;
    frames_ = 0;
    next_ = next;
}

JitterBuffer::Admission JitterBuffer::classify(std::uint32_t sequence) const noexcept
{
    if (net_sequence_before(sequence, next_))
        return Admission::Late;
    if (sequence - next_ >= slots)
        return Admission::OutsideWindow;
    return packets_[sequence % slots].frames ? Admission::Duplicate : Admission::Accept;
}

void JitterBuffer::push(const AudioPacket &packet) noexcept
{
    const auto index = packet.header.sequence % slots;
    assert(packet.frames && packet.frames <= net_max_packet_frames && !packet.payload.empty() &&
           packet.payload.size() <= stride_);
    std::memcpy(payloads_.data() + index * stride_, packet.payload.data(), packet.payload.size());
    packets_[index] = {static_cast<std::uint32_t>(packet.frames), static_cast<std::uint32_t>(packet.payload.size()),
                       packet.header.high};
    frames_ += packet.frames;
}

JitterBuffer::Next JitterBuffer::front(QueuedPacket *packet) const noexcept
{
    const auto index = next_ % slots;
    if (!packets_[index].frames)
        return frames_ ? Next::Missing : Next::Empty;
    if (packet)
        *packet = read_slot(index);
    return Next::Packet;
}

bool JitterBuffer::peek(std::size_t offset, QueuedPacket &packet) const noexcept
{
    if (offset >= slots)
        return false;
    const auto index = (next_ + static_cast<std::uint32_t>(offset)) % slots;
    if (!packets_[index].frames)
        return false;
    packet = read_slot(index);
    return true;
}

JitterBuffer::QueuedPacket JitterBuffer::read_slot(std::size_t index) const noexcept
{
    const auto &slot = packets_[index];
    return {slot.frames, {payloads_.data() + index * stride_, slot.bytes}, slot.high};
}

void JitterBuffer::advance() noexcept
{
    auto &slot = packets_[next_ % slots];
    frames_ -= slot.frames;
    slot.frames = 0;
    ++next_;
}

JitterBuffer::Contiguous JitterBuffer::contiguous() const noexcept
{
    Contiguous result;
    for (; result.packets < slots; ++result.packets)
    {
        const auto &slot = packets_[(next_ + static_cast<std::uint32_t>(result.packets)) % slots];
        if (!slot.frames)
            break;
        result.frames += slot.frames;
    }
    return result;
}

void JitterBuffer::skip_gap() noexcept
{
    if (!frames_)
        return;
    while (!packets_[next_ % slots].frames)
        ++next_;
}

namespace
{

constexpr auto max_seq_step = static_cast<std::int32_t>(net_jitter_slots);
constexpr double packet_duration_tolerance_ms = 0.2;
constexpr double dtx_gap_min_ms = 100.0;

constexpr double skew_window_ms = 5000.0;
constexpr double skew_min_span_ms = 2500.0;
constexpr std::size_t skew_gate_anchors = 4;
constexpr double skew_gate_ms = 5.0;

constexpr double baseline_tau_ms = 12000.0;
constexpr double histogram_tau_ms = 15000.0;
constexpr double max_histogram_step_ms = 1000.0;
constexpr double min_bin_weight = 1e-12;
constexpr double target_quantile = 0.99;

bool sender_paused(std::uint64_t previous_ms, std::uint64_t send_ms, double media_step_ms, double packet_ms) noexcept
{
    if (!previous_ms || !send_ms)
        return false;
    const auto send_delta_ms = send_ms >= previous_ms ? static_cast<double>(send_ms - previous_ms)
                                                      : -static_cast<double>(previous_ms - send_ms);
    return std::abs(send_delta_ms - media_step_ms) > std::max(dtx_gap_min_ms, 2.0 * packet_ms);
}

} // namespace

void Histogram::reset() noexcept
{
    *this = {};
}

void Histogram::break_timing() noexcept
{
    has_previous_ = false;
    missing_sequences_.reset();
    skew_.break_segment();
    queue_delay_ms_ = 0.0;
}

double Histogram::skew_ppm() const noexcept
{
    return skew_.value() * ppm_per_unit;
}

void Histogram::observe(NetTimePoint arrival, std::uint32_t sequence, std::uint64_t send_ms,
                        double packet_ms, double engine_ms, Arrival kind) noexcept
{
    if (has_previous_)
    {
        const auto seq_step = static_cast<std::int32_t>(sequence - previous_sequence_);
        if (seq_step == 0 || seq_step < -max_seq_step || (kind == Arrival::Late && seq_step > 0))
            return;

        const auto media_step_ms = seq_step * packet_ms;
        const bool continuous = seq_step <= max_seq_step &&
                                std::abs(packet_ms - previous_packet_ms_) <= packet_duration_tolerance_ms &&
                                !sender_paused(previous_send_ms_, send_ms, media_step_ms, packet_ms);
        if (!continuous)
        {
            if (seq_step < 0)
                return;
            break_timing();
        }
        else
        {
            const auto arrival_step_ms = FractionalMilliseconds(arrival - previous_arrival_).count();
            if (seq_step < 0)
            {
                const auto gap = static_cast<std::size_t>(-seq_step - 1);
                if (!missing_sequences_[gap])
                    return;
                missing_sequences_.reset(gap);
                const auto delay_ms = std::max(0.0, queue_delay_ms_ + arrival_step_ms - media_step_ms / (1.0 + skew_.value()));
                add_sample(delay_ms, packet_ms, 0.0);
                advance_target(arrival, previous_packet_ms_, engine_ms);
                return;
            }

            skew_.update(arrival, media_step_ms);
            const auto delay_step_ms = arrival_step_ms - media_step_ms / (1.0 + skew_.value());
            queue_delay_ms_ = std::max(0.0, std::exp(-media_step_ms / baseline_tau_ms) * queue_delay_ms_ + delay_step_ms);
            add_sample(queue_delay_ms_, packet_ms, media_step_ms);
            missing_sequences_ <<= seq_step;
            for (int gap = 0; gap < seq_step - 1; ++gap)
                missing_sequences_[gap] = true;
        }
    }
    else if (kind == Arrival::Late)
        return;
    if (!has_previous_)
        skew_.start(arrival);
    previous_arrival_ = arrival;
    previous_sequence_ = sequence;
    previous_send_ms_ = send_ms;
    previous_packet_ms_ = packet_ms;
    has_previous_ = true;
    advance_target(arrival, packet_ms, engine_ms, kind == Arrival::Recovery);
}

void Histogram::SkewEstimator::break_segment() noexcept
{
    start_ = {};
    minimum_ = {};
    media_ms_ = min_offset_ms_ = 0.0;
    history_ = {};
    pending_count_ = 0;
    pending_late_ = false;
}

void Histogram::SkewEstimator::start(NetTimePoint arrival) noexcept
{
    start_ = minimum_ = {0.0, arrival};
}

void Histogram::SkewEstimator::update(NetTimePoint arrival, double media_step_ms) noexcept
{
    media_ms_ += media_step_ms;
    const Anchor current{media_ms_, arrival};
    const auto media_span_ms = media_ms_ - start_.media_ms;
    if (media_span_ms >= skew_window_ms)
    {
        submit(minimum_);
        start_ = minimum_ = current;
        min_offset_ms_ = 0.0;
        return;
    }

    const auto offset_ms = FractionalMilliseconds(arrival - start_.arrival).count() - media_span_ms / (1.0 + skew_);
    if (offset_ms < min_offset_ms_)
    {
        minimum_ = current;
        min_offset_ms_ = offset_ms;
    }
}

double Histogram::SkewEstimator::Anchor::offset_from(const Anchor &origin) const noexcept
{
    return FractionalMilliseconds(arrival - origin.arrival).count() - (media_ms - origin.media_ms);
}

const Histogram::SkewEstimator::Anchor &Histogram::SkewEstimator::History::at(std::size_t index) const noexcept
{
    return anchors[(oldest + index) % anchors.size()];
}

void Histogram::SkewEstimator::History::push(const Anchor &anchor) noexcept
{
    anchors[(oldest + count) % anchors.size()] = anchor;
    if (count == anchors.size())
        oldest = (oldest + 1) % anchors.size();
    else
        ++count;
}

void Histogram::SkewEstimator::submit(const Anchor &anchor) noexcept
{
    auto &history = history_;
    double residual_ms = 0.0;
    if (history.count >= skew_gate_anchors && history.fitted)
    {
        const auto &origin = history.at(0);
        const auto media_ms = anchor.media_ms - origin.media_ms;
        const auto slope = -skew_ / (1.0 + skew_);
        const auto predicted_ms = history.mean_offset_ms + slope * (media_ms - history.mean_media_ms);
        residual_ms = anchor.offset_from(origin) - predicted_ms;
    }

    if (std::abs(residual_ms) > skew_gate_ms)
    {
        const bool late = residual_ms > 0.0;
        if (late != pending_late_)
            pending_count_ = 0;
        pending_late_ = late;
        pending_[pending_count_++] = anchor;
        if (pending_count_ < pending_.size())
            return;

        // Rebase on the new path and keep the current correction until the next anchor.
        history = {};
        std::copy(pending_.begin(), pending_.end(), history.anchors.begin());
        history.count = pending_count_;
        pending_count_ = 0;
        return;
    }

    pending_count_ = 0;
    history.push(anchor);
    fit();
}

void Histogram::SkewEstimator::fit() noexcept
{
    auto &history = history_;
    history.fitted = false;
    const auto &origin = history.at(0);
    if (history.count < 2 || history.at(history.count - 1).media_ms - origin.media_ms < skew_min_span_ms)
        return;

    // Regress receiver time minus media time against elapsed media time, relative to the oldest anchor.
    double media_sum = 0.0;
    double offset_sum = 0.0;
    for (std::size_t i = 0; i < history.count; ++i)
    {
        const auto &anchor = history.at(i);
        media_sum += anchor.media_ms - origin.media_ms;
        offset_sum += anchor.offset_from(origin);
    }
    const auto mean_media_ms = media_sum / history.count;
    const auto mean_offset_ms = offset_sum / history.count;

    double media_variance = 0.0;
    double media_offset_covariance = 0.0;
    for (std::size_t i = 0; i < history.count; ++i)
    {
        const auto &anchor = history.at(i);
        const auto media = (anchor.media_ms - origin.media_ms) - mean_media_ms;
        const auto offset = anchor.offset_from(origin) - mean_offset_ms;
        media_variance += media * media;
        media_offset_covariance += media * offset;
    }
    if (!(media_variance > 0.0))
        return;
    const auto slope = media_offset_covariance / media_variance;
    if (!(1.0 + slope > 0.5) || !std::isfinite(slope))
        return;

    const auto measured = -slope / (1.0 + slope);
    skew_ = std::max(-max_clock_drift, std::min(max_clock_drift, measured));
    history.mean_media_ms = mean_media_ms;
    history.mean_offset_ms = mean_offset_ms;
    history.fitted = true;
}

void Histogram::add_sample(double delay_ms, double packet_ms, double media_step_ms) noexcept
{
    const double rounded = delay_ms <= fine_bins ? delay_ms + 0.5
                                                 : fine_bins + std::ceil((delay_ms - fine_bins) / coarse_width);
    const auto index = static_cast<std::size_t>(std::min(rounded, static_cast<double>(bin_count - 1)));
    auto &bin = bins_[index];
    const auto packet_decay = std::exp(-std::min(max_histogram_step_ms, packet_ms) / histogram_tau_ms);
    double decayed_bin_mass = bin;
    if (media_step_ms > 0.0)
    {
        const auto decay = media_step_ms == packet_ms ? packet_decay :
            std::exp(-std::min(max_histogram_step_ms, media_step_ms) / histogram_tau_ms);
        decayed_bin_mass *= decay;
        // Drop negligible mass before converting to float, and normalize using the stored bins.
        weight_ = 0.0;
        for (auto &mass : bins_)
        {
            const auto decayed_mass = mass * decay;
            mass = decayed_mass >= min_bin_weight ? static_cast<float>(decayed_mass) : 0.0f;
            weight_ += mass;
        }
    }
    const auto updated_mass = static_cast<float>(decayed_bin_mass + (1.0 - packet_decay));
    weight_ = weight_ - bin + updated_mass;
    bin = updated_mass;
    tail_ms_ = quantile_ms(target_quantile);
}

double Histogram::quantile_ms(double q) const noexcept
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
                return bin_ms(bin);
        }
    }
    // P100 and any threshold missed due to rounding use the highest occupied bin.
    for (auto count = bins_.size(); count > 0; --count)
        if (bins_[count - 1] > 0.0f)
            return bin_ms(count - 1);
    return 0.0;
}

double Histogram::floor_ms(double packet_ms, double engine_ms) noexcept
{
    return (packet_ms + engine_ms) * 0.5 + net_floor_margin_ms;
}

void Histogram::advance_target(NetTimePoint now, double packet_ms, double engine_ms, bool recovering) noexcept
{
    const auto maximum = net_max_target_ms(packet_ms, engine_ms);
    // An arrival after concealment can raise the target before its delay moves the percentile.
    const auto jitter = recovering ? std::max(tail_ms(), queue_delay_ms_) : tail_ms();
    const auto floor = floor_ms(packet_ms, engine_ms);
    const auto raw = std::min(maximum, floor + jitter);
    const auto elapsed = std::chrono::duration<double>(now - target_at_).count();
    // Release at 1..4 ms/s, reserving 2 ms/s of ASRC range for clock skew.
    const double excess = smoothed_target_ms_ - floor;
    constexpr double max_fall = (net_asrc_max_ppm / ppm_per_unit - max_clock_drift) * 1000.0;
    const double speed = std::max(1.0, std::min(max_fall, excess / 20.0));
    const auto fall = speed * std::max(0.0, elapsed);
    const auto falling_target = std::min(maximum, smoothed_target_ms_) - fall;
    smoothed_target_ms_ = std::max(raw, falling_target);
    target_at_ = now;
}
