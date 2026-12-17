#include "tx_session.h"
#include <algorithm>
#include <cmath>
#include <utility>

using namespace aereborn;

constexpr double tx_slack_base_ms = AEREBORN_OS_WINDOWS ? 1.0 : 0.4;
constexpr double tx_slack_max_ms = AEREBORN_OS_WINDOWS ? 4.0 : 2.5;
constexpr double tx_peak_tau_ms = 8000.0;

TxSession::TxSession(NetTx &node, NetEncoder encoder, BlockPeriod period, TxScratch &scratch)
    : node_(node), scratch_(scratch), encoder_(std::move(encoder)),
      engine_duration_(static_cast<unsigned>(period)), packet_duration_(static_cast<unsigned>(node.packet_period())),
      engine_frames_(max_block_frames(node.spec().bandwidth, period))
{
}

void TxSession::end_stream(NetTimePoint now, Output &output) noexcept
{
    paced_packet_at_ = eos_at_ = NetTimePoint::max();
    if (!streaming_)
        return;
    output.send(now, 0);
    encoder_.reset();
    streaming_ = false;
}

double TxSession::decay_jitter(NetTimePoint now) const noexcept
{
    if (jitter_peak_ms_ == 0.0 || now <= jitter_at_)
        return jitter_peak_ms_;
    const auto elapsed = FractionalMilliseconds(now - jitter_at_).count();
    return jitter_peak_ms_ * std::exp(-elapsed / tx_peak_tau_ms);
}

void TxSession::update_jitter(NetTimePoint now) noexcept
{
    const auto lateness_ms = FractionalMilliseconds(node_.take_max_lateness()).count();
    if (lateness_ms <= 0.0)
        return;
    constexpr double max_peak = tx_slack_max_ms - tx_slack_base_ms;
    jitter_peak_ms_ = std::min(max_peak, std::max(decay_jitter(now), lateness_ms));
    jitter_at_ = now;
}

void TxSession::encode(NetTimePoint now, std::size_t frames, Output &output) noexcept
{
    const OFBlock samples{scratch_.samples.data(), node_.spec().channels, frames, net_max_packet_frames};
    const auto read = node_.read(samples);
    samples.subblock(read, frames - read).clear();
    const auto payload_bytes = encoder_.encode(
        samples, {scratch_.packet.data() + net_header_size, scratch_.packet.size() - net_header_size});
    if (payload_bytes)
    {
        output.send(now, payload_bytes);
        streaming_ = true;
    }
    else
        ++encode_errors_;
}

void TxSession::pump(NetTimePoint now, bool poll_due, std::size_t fanout, Output &output) noexcept
{
    const auto never = NetTimePoint::max();
    const auto next_wakeup = wakeup();
    if (now < next_wakeup.deadline && !(poll_due && next_wakeup.periodic))
        return;

    update_jitter(now);
    const auto rate = node_.spec().bandwidth;
    const auto packet_period = node_.packet_period();
    const bool split = packet_duration_ < engine_duration_;
    // Yield after a batch of datagrams. Finish each packet's fanout before starting the next.
    constexpr std::size_t max_datagrams = 16;
    for (std::size_t sent_datagrams = 0;; sent_datagrams += fanout)
    {
        const auto frames = block_frames(rate, packet_period, packet_index_);
        const auto last_tick = node_.last_tick();
        const auto available = node_.available();
        const bool input_active = node_.input_active();
        const bool tail = available < frames;
        if (!available && !input_active)
        {
            paced_packet_at_ = never;
            if (streaming_ && eos_at_ == never)
                eos_at_ = now + net_tx_eos_grace;
            else if (now >= eos_at_)
                end_stream(now, output);
            return;
        }

        eos_at_ = never;
        if (tail && input_active)
        {
            paced_packet_at_ = never;
            if (last_tick != NetTimePoint{})
            {
                const auto ticks_needed = (frames - available + engine_frames_ - 1) / engine_frames_;
                const auto slack = net_duration_from_ms(tx_slack_base_ms + decay_jitter(now));
                const auto next = last_tick + static_cast<NetClock::rep>(ticks_needed) * engine_duration_ + slack;
                if (next > now)
                    paced_packet_at_ = next;
            }
            break;
        }
        if (sent_datagrams >= max_datagrams)
        {
            if (paced_packet_at_ == never)
                paced_packet_at_ = now;
            break;
        }

        encode(now, frames, output);
        ++packet_index_;

        if (split && available > frames)
        {
            const auto base = paced_packet_at_ == never ? now : paced_packet_at_;
            paced_packet_at_ = base + packet_duration_;
            if (paced_packet_at_ > now)
                break;
        }
    }
}
