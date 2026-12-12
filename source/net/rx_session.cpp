#include "rx_session.h"
#include <cstring>

using namespace aereborn;

void RxScratch::prepare(std::size_t capacity)
{
    if (capacity <= packet_capacity)
        return;
    if (!packet_capacity)
    {
        decoded.resize(net_max_channels, net_max_packet_frames);
        mapped.resize(net_max_channels, net_max_packet_frames);
    }
    converted.resize(net_max_channels, capacity);
    packet_capacity = capacity;
}

void SourceSession::reset_processing() noexcept
{
    asrc_.reset_filter();
    decoder_.reset();
    wsola_.reset();
    wsola_mode_ = WsolaTimeScaler::Mode::Bypass;
    stretch_wait_ = 0;
    pending_plc_frames_ = 0;
    fade_in_pos_ = fade_in_total_ = 0;
    playout_packet_frames_ = 0;
}

void SourceSession::enter_standby() noexcept
{
    slot_.close();
    jitter_.reset(0);
    reset_processing();
    end_ = {};
    playout_deadline_ = NetTimePoint::max();
    recovery_pending_ = false;
    phase_ = Phase::Standby;
}

void SourceSession::restart_playout(NetTimePoint now) noexcept
{
    slot_.close();
    resampler_.reset();
    reset_processing();
    missing_since_ = {};
    recovery_pending_ = false;
    phase_ = Phase::Priming;
    const auto priming_delay = std::max(NetClock::duration(engine_duration_), net_duration_from_ms(histogram_.target_ms()));
    playout_deadline_ = muted_ ? NetTimePoint::max() : now + priming_delay;
}

void SourceSession::rebuffer(NetTimePoint now) noexcept
{
    restart_playout(now);
    jitter_.skip_gap();
    recovery_pending_ = true;
    ++stats_.rebuffers;
}

void SourceSession::configure_format(const AudioPacket &packet)
{
    const auto input_rate = packet.header.rate;
    const auto channels = packet.header.channels;
    const auto codec = packet.header.codec;
    NetDecoder decoder(codec, input_rate, channels);
    jitter_.ensure_capacity(std::max(packet.payload.size(), net_initial_slot_bytes(codec, input_rate, channels, packet.frames)));
    wsola_.prepare(output_.channels, input_rate);
    resampler_.prepare(output_.channels, input_rate, output_.bandwidth, asrc_.max_correction());
    if (rate() == BandWidth::Unknown)
        slot_.reset_underrun();
    decoder_ = std::move(decoder);
    wsola_mode_ = WsolaTimeScaler::Mode::Bypass;
    end_ = {};
    histogram_.reset();
    asrc_.reset();
    recovery_pending_ = false;
    initial_ = true;
}

void SourceSession::set_muted(bool muted, NetTimePoint now) noexcept
{
    if (muted_ == muted)
        return;
    muted_ = muted;
    if (standby())
        return;
    if (muted_ && end_.received)
    {
        enter_standby();
        return;
    }

    restart_playout(now);
    if (muted_)
        trim();
    else
    {
        jitter_.skip_gap();
        pump(now);
    }
}

SourceSession::Admission SourceSession::admit_packet(
    std::uint32_t sequence, NetTimePoint now, bool sequence_restart) const noexcept
{
    // A source coming out of standby establishes a new playout cursor, including sequence zero.
    if (standby() || sequence_restart || (phase_ != Phase::Draining && now >= silence_deadline()))
        return Admission::Restart;

    switch (jitter_.classify(sequence))
    {
    case JitterBuffer::Admission::Late:
        return Admission::Late;
    case JitterBuffer::Admission::Duplicate:
        return Admission::Reject;
    case JitterBuffer::Admission::OutsideWindow:
        // Retain queued packets until their playout budget expires. An empty window can restart immediately.
        if (jitter_.buffered_frames() &&
            now - last_arrival_ < net_duration_from_ms(net_max_buffer_ms(packet_ms_, engine_duration_.count())))
            return Admission::Reject;
        return Admission::Restart;
    case JitterBuffer::Admission::Accept:
        return Admission::Accept;
    }
    return Admission::Reject;
}

void SourceSession::update_asrc(const AudioPacket &packet, NetTimePoint now) noexcept
{
    const auto last_tick = receiver_.last_tick();
    if (last_tick == NetTimePoint{})
        return;
    // Remove any fixed engine phase from the arrival midpoint.
    const auto age = FractionalMilliseconds(now - last_tick).count();
    const double engine_ms = engine_duration_.count();
    const auto offset = engine_ms * 0.5 - std::max(0.0, std::min(engine_ms, age));
    const auto before = buffered_ms(slot_.available());
    const auto after = before + frame_duration(rate(), packet.frames).count();
    asrc_.update(frames_ceil_from_ms(output_.bandwidth, before),
                 frames_ceil_from_ms(output_.bandwidth, after),
                 frames_ceil_from_ms(output_.bandwidth, histogram_.target_ms() - offset),
                 output_.bandwidth, packet.frames, rate());
}

bool SourceSession::receive(const AudioPacket &packet, NetTimePoint now)
{
    const auto sequence = packet.header.sequence;
    const auto delta = static_cast<std::int32_t>(sequence - highest_sequence_);
    const bool sequence_restart = delta > net_restart_gap || delta < -net_restart_gap;
    const auto admission = admit_packet(sequence, now, sequence_restart);
    if (admission == Admission::Reject)
        return false;

    const auto duration = net_media_packet_ms(packet.header.rate, packet.frames);
    const auto engine_ms = engine_duration_.count();
    if (admission == Admission::Late)
    {
        if (delta < 0 && matches_format(packet.header))
            histogram_.observe(now, sequence, packet.header.timestamp, duration, engine_ms, Histogram::Arrival::Late);
        return false;
    }

    const bool reordered = admission == Admission::Accept && delta < 0;
    const bool format_changed = !matches_format(packet.header);
    if (format_changed)
    {
        // A reordered packet in the previous format must not roll back a live format change.
        if (reordered)
            return false;
        configure_format(packet);
    }
    else
    {
        jitter_.ensure_capacity(packet.payload.size());
        if (admission == Admission::Restart)
            histogram_.break_timing();
    }

    if (!reordered)
    {
        highest_sequence_ = sequence;
        packet_frames_ = packet.frames;
        packet_ms_ = duration;
    }
    const bool restarting = admission == Admission::Restart || format_changed;
    const bool forward = !restarting && !reordered;
    const bool recovery_arrival = forward && recovery_pending_;
    if (recovery_arrival)
        recovery_pending_ = false;
    histogram_.observe(now, sequence, packet.header.timestamp, duration, engine_ms,
                       recovery_arrival ? Histogram::Arrival::Recovery : Histogram::Arrival::InWindow);

    const bool draining = phase_ == Phase::Draining;
    if (restarting)
    {
        jitter_.reset(sequence);
        if (!draining)
            restart_playout(now);
    }
    if (end_.received && (sequence_restart || !net_sequence_before(sequence, end_.sequence)))
        end_ = {};

    const bool steady_arrival = forward && !recovery_arrival &&
                                now - last_arrival_ >= net_duration_from_ms(0.5 * packet_ms_);
    // The controller weights updates by media duration, so skip bursts and coarse WSOLA transitions.
    if (phase_ == Phase::Playing && !muted_ && steady_arrival && !missing() &&
        wsola_mode_ == WsolaTimeScaler::Mode::Bypass && !wsola_.buffered_frames() &&
        slot_.status().online && sequence - jitter_.next_sequence() == jitter_.contiguous().packets)
        update_asrc(packet, now);

    jitter_.push(packet);
    last_arrival_ = now;
    if (!draining)
        trim();
    if (!muted_ && (phase_ != Phase::Playing || slot_.available() < receiver_.refill_frames()))
        pump(now);
    return true;
}

bool SourceSession::receive_eos(const PacketHeader &header, NetTimePoint now) noexcept
{
    const auto end_sequence = header.sequence;
    const auto distance = end_sequence - highest_sequence_;
    if (standby() || !matches_format(header) || !distance || distance > JitterBuffer::slots ||
        (end_.received && !net_sequence_before(end_.sequence, end_sequence)) ||
        (phase_ == Phase::Draining && end_sequence == jitter_.next_sequence()))
        return false;
    if (muted_)
        enter_standby();
    else
    {
        end_ = {end_sequence, true};
        pump(now);
    }
    return true;
}

void SourceSession::trim() noexcept
{
    const double engine_ms = engine_duration_.count();
    const auto keep = std::max({packet_ms_, histogram_.target_ms(), engine_ms});
    // Short legacy packets can make the slot-based cap smaller than the priming target.
    const auto priming_cap_ms = keep + packet_ms_;
    const auto dynamic_cap_ms = std::min(net_max_buffer_ms(packet_ms_, engine_ms),
                                         keep + std::max(net_trim_headroom_ms, keep));
    const auto cap_ms = std::max(dynamic_cap_ms, priming_cap_ms);
    if (muted_)
    {
        const auto ready = std::max(packet_frames_, priming_frames());
        const auto cap = frames_ceil_from_ms(rate(), cap_ms);
        while (jitter_.buffered_frames() > ready)
        {
            jitter_.skip_gap();
            JitterBuffer::QueuedPacket oldest;
            jitter_.front(&oldest);
            const auto buffered = jitter_.buffered_frames();
            // Packet sizes can change. Preserve enough frames after removing this packet.
            if (buffered <= cap && buffered - oldest.frames < ready)
                break;
            jitter_.advance();
        }
        return;
    }

    const auto slot_ms = playout_buffer_ms(slot_.available());
    if (!jitter_.buffered_frames() || queued_ms() + slot_ms <= cap_ms)
        return;

    if (slot_.status().online)
    {
        // Preserve frames already queued for the graph and leave two packets above the target.
        const auto trim_target = std::min(cap_ms - packet_ms_, keep + 2.0 * packet_ms_);
        const auto limit_ms = std::max(0.0, trim_target - slot_ms);
        jitter_.skip_gap();
        reset_processing();
        fade_in_total_ = frames_ceil_from_ms(rate(), net_fade_ms);
        histogram_.break_timing();
        while (jitter_buffer_ms() > limit_ms)
        {
            jitter_.advance();
            jitter_.skip_gap();
            ++stats_.overflow;
        }
        return;
    }

    if (jitter_buffer_ms() <= priming_cap_ms)
        return;
    const auto ready = std::max(packet_frames_, priming_frames());
    jitter_.skip_gap();
    while (jitter_buffer_ms() > priming_cap_ms)
    {
        JitterBuffer::QueuedPacket oldest;
        if (jitter_.front(&oldest) != JitterBuffer::Next::Packet ||
            jitter_.buffered_frames() - oldest.frames < ready)
            break;
        jitter_.advance();
        jitter_.skip_gap();
        ++stats_.overflow;
    }
}

void SourceSession::resample(IFBlock input) noexcept
{
    const auto output = scratch_.converted.block(receiver_.packet_capacity()).first_channels(output_.channels);
    const auto count = resampler_.process(input, output, asrc_.scale());
    assert(count.consumed == input.frames());
    const auto written = slot_.write(output.subblock(0, count.produced));
    assert(written == count.produced);
    (void)written;
}

IFBlock SourceSession::map_channels(IFBlock samples) noexcept
{
    const auto channels = samples.channels();
    if (channels != output_.channels)
    {
        const auto mapped = scratch_.mapped.block(samples.frames()).first_channels(output_.channels);
        constexpr float mono[] = {1.0f, 1.0f};
        constexpr float stereo[] = {0.5f, 0.5f};
        apply_channel_map(samples, mapped, {channels == 1 ? mono : stereo, 2});
        return mapped;
    }
    return samples;
}

void SourceSession::apply_fade_and_resample(IFBlock samples) noexcept
{
    if (fade_in_pos_ < fade_in_total_)
    {
        const auto faded = scratch_.mapped.block(samples.frames()).first_channels(samples.channels());
        const auto ramp = std::min(samples.frames(), fade_in_total_ - fade_in_pos_);
        for (std::size_t ch = 0; ch < samples.channels(); ++ch)
        {
            const auto *src = samples.channel(ch);
            auto *dst = faded.channel(ch);
            for (std::size_t frame = 0; frame < ramp; ++frame)
                dst[frame] = src[frame] * static_cast<float>(fade_in_pos_ + frame + 1) / static_cast<float>(fade_in_total_);
            if (ramp < samples.frames() && dst != src)
                std::memcpy(dst + ramp, src + ramp, (samples.frames() - ramp) * sizeof(float));
        }
        fade_in_pos_ += ramp;
        resample(faded);
        return;
    }
    resample(samples);
}

void SourceSession::update_wsola_mode() noexcept
{
    using Mode = WsolaTimeScaler::Mode;
    const auto previous = wsola_mode_;
    wsola_mode_ = Mode::Bypass;
    if (end_.received)
        return;

    const double enter = std::max(net_wsola_enter_ms, 2.0 * packet_ms_);
    const double exit = std::max(net_wsola_exit_ms, packet_ms_);
    const double error = buffered_ms(slot_.available()) - histogram_.target_ms();

    if (error > (previous == Mode::Compress ? exit : enter))
        wsola_mode_ = Mode::Compress;
    else if (-error > (previous == Mode::Expand ? exit : enter))
        wsola_mode_ = Mode::Expand;

    // Resolve holes with the normal deadline and PLC before changing speed.
    if (wsola_mode_ != Mode::Bypass && jitter_.contiguous().frames != jitter_.buffered_frames())
        wsola_mode_ = Mode::Bypass;
    if (previous != wsola_mode_ && wsola_mode_ != Mode::Bypass)
        asrc_.reset_filter();
}

void SourceSession::emit_decoded(IFBlock samples) noexcept
{
    using Mode = WsolaTimeScaler::Mode;
    const auto mapped = map_channels(samples);
    const bool allow = !stretch_wait_;
    stretch_wait_ -= std::min(stretch_wait_, samples.frames());
    // Expansion still needs history between edits. Idle compression needs no copying.
    const bool bypass = wsola_mode_ == Mode::Bypass || (wsola_mode_ == Mode::Compress && !allow);
    if (bypass && !wsola_.pending_input())
    {
        wsola_.break_history();
        apply_fade_and_resample(mapped);
        return;
    }

    const auto before = wsola_.buffered_frames() + mapped.frames();
    wsola_.push(mapped, wsola_mode_, allow);
    const auto after = wsola_.buffered_frames();
    if (before == after)
        return;
    const auto changed = std::max(before, after) - std::min(before, after);
    const auto interval = changed * net_stretch_interval;
    stretch_wait_ = interval - std::min(interval, before);
    if (after > before)
        ++stats_.expansions;
    else
        ++stats_.compressions;
}

void SourceSession::conceal(std::size_t frames, View<const std::uint8_t> lookahead, NetDecoder::Loss loss) noexcept
{
    wsola_mode_ = WsolaTimeScaler::Mode::Bypass;
    wsola_.break_history();
    const auto decoded = decoded_block(net_max_frames(rate()));
    while (frames)
    {
        const auto produced = decoder_.conceal(frames, lookahead, decoded, loss);
        const auto samples = decoded.subblock(0, produced);
        if (loss == NetDecoder::Loss::Confirmed)
        {
            // Pending audio already covered this part of the gap. Advance the codec once,
            // but never discard a real packet to repay a temporary shortage.
            const auto covered = std::min(pending_plc_frames_, produced);
            pending_plc_frames_ -= covered;
            if (covered < produced)
                emit_decoded(samples.subblock(covered, produced - covered));
            break;
        }
        pending_plc_frames_ += produced;
        recovery_pending_ = true;
        resample(map_channels(samples));
        frames -= produced;
    }
    ++stats_.concealed;
}

bool SourceSession::advance_draining(NetTimePoint now) noexcept
{
    if (slot_.available())
        return false;
    if (!jitter_.buffered_frames())
    {
        enter_standby();
        return false;
    }
    restart_playout(now);
    return true;
}

bool SourceSession::try_start_playing(NetTimePoint now) noexcept
{
    const auto ready = priming_frames();
    const auto queued = jitter_.contiguous();
    // Short packets can fill every slot before their audio duration reaches the target.
    if (queued.frames < ready && queued.packets < JitterBuffer::slots)
    {
        // Once the priming deadline elapses, wait for more packets without rearming it.
        const bool expired = now >= playout_deadline_ || playout_deadline_ == NetTimePoint::max();
        const auto packets_until_end = end_.sequence - jitter_.next_sequence();
        const bool finish_short = end_.received && (expired || packets_until_end <= queued.packets);
        if (!finish_short && (!expired || jitter_.buffered_frames() < ready))
        {
            if (expired)
                playout_deadline_ = NetTimePoint::max();
            return false;
        }
        jitter_.skip_gap();
    }
    phase_ = Phase::Playing;
    initial_ = false;
    return true;
}

bool SourceSession::handle_missing_or_empty(JitterBuffer::Next next, NetTimePoint now) noexcept
{
    const auto available = slot_.available();
    const bool gap = next == JitterBuffer::Next::Missing;
    const bool gap_budget_expired = gap &&
        buffered_ms(available) >= histogram_.target_ms() + packet_ms_;
    if (!gap_budget_expired)
    {
        if (available >= block_frames_)
            return false;
        const auto last_tick = receiver_.last_tick();
        const auto read_at = (last_tick == NetTimePoint{} ? last_arrival_ : last_tick) + engine_duration_;
        const auto lead = std::min(net_duration_from_ms(net_plc_lead_ms), NetClock::duration(engine_duration_) / 2);
        const auto deadline = read_at - lead;
        if (now < deadline)
        {
            playout_deadline_ = deadline;
            return false;
        }
    }
    if (!gap && end_.received)
    {
        conceal(frames_ceil_from_ms(rate(), net_fade_ms));
        jitter_.reset(end_.sequence);
        return false;
    }
    if (!missing())
        missing_since_ = now;
    else if (now - missing_since_ >= net_duration_from_ms(net_rebuffer_delay_ms(packet_ms_, engine_duration_.count())))
    {
        rebuffer(now);
        return false;
    }

    if (gap)
    {
        const auto frames = playout_packet_frames_ ? playout_packet_frames_ : packet_frames_;
        JitterBuffer::QueuedPacket lookahead;
        const auto payload = jitter_.peek(1, lookahead) && lookahead.frames == frames
                                 ? lookahead.payload : View<const std::uint8_t>{};
        conceal(frames, payload);
        jitter_.advance();
        return true;
    }
    if (asrc_.drift_ppm() > asrc_.clock_ppm())
        asrc_.reset_filter();
    const auto needed = resampler_.required_input(block_frames_ - available, asrc_.scale());
    fade_in_total_ = frames_ceil_from_ms(rate(), net_fade_ms);
    fade_in_pos_ = 0;
    conceal(std::max<std::size_t>(1, needed), {}, NetDecoder::Loss::Pending);
    return false;
}

void SourceSession::pump(NetTimePoint now) noexcept
{
    histogram_.advance_target(now, packet_ms_, engine_duration_.count());

    if (phase_ == Phase::Draining)
    {
        if (!advance_draining(now))
            return;
    }
    else if (!end_.received && now >= silence_deadline() && !slot_.available() && !wsola_.buffered_frames() &&
             (muted_ || phase_ == Phase::Priming || jitter_.front(nullptr) != JitterBuffer::Next::Packet))
    {
        enter_standby();
        return;
    }
    if (muted_)
        return;
    if (phase_ == Phase::Priming && !try_start_playing(now))
        return;

    playout_deadline_ = NetTimePoint::max();
    // The slot reserves room for a full packet and FIR tail above the refill watermark.
    while (slot_.available() < receiver_.refill_frames())
    {
        // Always finish earlier output before decoding, switching ports or handling EOS.
        if (wsola_.has_output())
        {
            apply_fade_and_resample(wsola_.take(net_max_frames(rate())));
            continue;
        }
        JitterBuffer::QueuedPacket packet;
        const auto next = jitter_.front(&packet);
        const bool eos = reached_eos();
        const bool ready = next == JitterBuffer::Next::Packet;
        // A partial compression window belongs to the old continuous run.
        if (wsola_.pending_input() && (eos || !ready || high_ != packet.high))
        {
            wsola_.flush();
            continue;
        }
        if (eos)
            break;
        if (!ready)
        {
            if (!handle_missing_or_empty(next, now))
                break;
            continue;
        }
        if (high_ != packet.high)
        {
            // The graph reads one port per slot per tick. Drain before switching ports.
            if (slot_.available())
            {
                slot_.begin_drain(high_);
                return;
            }
            slot_.close();
            wsola_.break_history();
            high_ = packet.high;
        }
        update_wsola_mode();
        const auto decoded = decoded_block(packet.frames);
        const auto frames = decoder_.decode(packet.payload, decoded);
        if (frames)
        {
            pending_plc_frames_ = 0;
            emit_decoded(decoded.subblock(0, frames));
        }
        else
            conceal(packet.frames);
        playout_packet_frames_ = packet.frames;
        jitter_.advance();
        missing_since_ = {};
    }
    if (phase_ != Phase::Playing)
        return;

    if (reached_eos() && !wsola_.buffered_frames() && slot_.available() < receiver_.refill_frames())
    {
        // Drain the resampler history with the last packet before releasing the slot.
        const auto tail_frames = resampler_.tail_frames();
        if (tail_frames)
        {
            const auto tail = scratch_.mapped.block(tail_frames).first_channels(output_.channels);
            tail.clear();
            resample(tail);
        }
        if (!slot_.available())
        {
            enter_standby();
            return;
        }
        slot_.begin_drain(high_);
        end_ = {};
        phase_ = Phase::Draining;
    }
    else if (!slot_.status().online && slot_.available() >= block_frames_)
        slot_.open(high_, true);
}

SourceSnapshot SourceSession::snapshot() const noexcept
{
    constexpr const char *names[] = {"priming", "playing", "draining", "standby"};
    const auto jitter_buffer = queued_ms();
    const auto playout_buffer = playout_buffer_ms(slot_.available());
    const auto spec = decoder_.spec();
    return {key, names[static_cast<unsigned>(phase_)], high_, muted_, spec.bandwidth, spec.channels, decoder_.codec(),
            histogram_.target_ms(), jitter_buffer, playout_buffer, asrc_.clock_ppm(), asrc_.drift_ppm(),
            histogram_.median_ms(), histogram_.tail_ms(), slot_.underrun_frames(), stats_};
}
