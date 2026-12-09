#include "net_service.h"
#include "audio_plugins.h"
#include "graph_service.h"
#include "core/sinc_resampler.h"
#include "net/jitter_buffer.h"
#include "net/net_codec.h"
#include "plugins/net_node.h"

#include <asio/bind_allocator.hpp>
#include <asio/post.hpp>
#if defined(_WIN32)
#include <mstcpip.h>
#endif

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <exception>
#include <memory>
#include <mutex>
#include <tuple>
#include <utility>

using namespace aereborn;

// Only the NetIO worker borrows these blocks. Sessions own their queues and resampling state.
struct aereborn::RxScratch
{
    void prepare(std::size_t capacity)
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

    std::size_t packet_capacity = 0;
    Buffer decoded;
    Buffer mapped;
    Buffer converted;
};

namespace
{

using asio::ip::udp;
using std::chrono::milliseconds;

constexpr double tx_slack_base_ms = AEREBORN_OS_WINDOWS ? 1.0 : 0.4;
constexpr double tx_slack_max_ms = AEREBORN_OS_WINDOWS ? 4.0 : 2.5;
constexpr double tx_peak_tau_ms = 8000.0;
constexpr double tx_grid_relax = 0.005;

struct Wakeup
{
    void include(Wakeup other) noexcept
    {
        deadline = std::min(deadline, other.deadline);
        periodic = periodic || other.periodic;
    }

    NetTimePoint deadline = NetTimePoint::max();
    bool periodic = false;
};

asio::ip::address_v4 parse_ipv4(const std::string &ip)
{
    asio::error_code error;
    const auto address = asio::ip::make_address_v4(ip, error);
    if (error || ip.find('\0') != std::string::npos)
        throw Error(RetCode::EPARAM);
    return address;
}

asio::ip::address_v4 parse_unicast_address(const std::string &ip)
{
    const auto address = parse_ipv4(ip);
    if (address.is_unspecified() || address.is_multicast() || address == asio::ip::address_v4::broadcast())
        throw Error(RetCode::EPARAM);
    return address;
}

NetClock::duration from_ms(double ms) noexcept
{
    return std::chrono::duration_cast<NetClock::duration>(FractionalMilliseconds(ms));
}

struct RxStats
{
    std::uint64_t overflow = 0;
    std::uint64_t concealed = 0;
    std::uint64_t rebuffers = 0;
};

struct SourceSnapshot
{
    SourceKey key;
    const char *phase;
    bool high;
    bool muted;
    BandWidth rate;
    std::size_t channels;
    NetCodec codec;
    double target;
    double jitter_buffer;
    double playout_buffer;
    double clock;
    double drift;
    double jitter;
    double peak;
    std::size_t underruns;
    RxStats stats;
};

class SourceSession
{
  public:
    SourceSession(SourceKey key, NetRx &receiver, RxScratch &scratch, std::size_t slot, BlockPeriod period, bool muted)
        : key(key), receiver_(receiver), slot_(receiver.slot(slot)), output_(receiver.spec()),
          engine_duration_(static_cast<std::uint32_t>(period)),
          block_frames_(max_block_frames(output_.bandwidth, period)),
          scratch_(scratch), muted_(muted)
    {
    }

    bool receive(const AudioPacket &packet, NetTimePoint now);
    bool receive_eos(const PacketHeader &header, NetTimePoint now) noexcept;
    void pump(NetTimePoint now) noexcept; // The session has left standby.
    void set_muted(bool muted, NetTimePoint now) noexcept;
    bool standby() const noexcept { return phase_ == Phase::Standby; }
    NetTimePoint last_arrival() const noexcept { return last_arrival_; }
    NetTimePoint idle_deadline() const noexcept { return last_arrival_ + net_idle_timeout; }
    Wakeup wakeup() const noexcept
    {
        return standby() ? Wakeup{idle_deadline(), false} : Wakeup{playout_deadline_, true};
    }
    SourceSnapshot snapshot(NetTimePoint now) const noexcept;

    const SourceKey key;

  private:
    enum class Phase { Priming, Playing, Draining, Standby };
    enum class Admission { Reject, Accept, Restart };

    struct EndMarker
    {
        std::uint32_t sequence = 0;
        bool received = false;
    };

    Admission admit_packet(std::uint32_t sequence, NetTimePoint now, bool sequence_restart) const noexcept;
    void configure_format(const AudioPacket &packet);
    void update_asrc(const AudioPacket &packet, NetTimePoint now) noexcept;
    void reset_decoder() noexcept;
    void enter_standby() noexcept;
    void restart_playout(NetTimePoint now) noexcept;
    void rebuffer(NetTimePoint now) noexcept;
    void trim(NetTimePoint now) noexcept;
    bool advance_draining(NetTimePoint now) noexcept;
    bool try_start_playing(NetTimePoint now) noexcept;
    bool handle_missing_or_empty(JitterBuffer::Next next, NetTimePoint now) noexcept;
    bool matches_format(const PacketHeader &header) const noexcept
    {
        return decoder_ && header.rate == rate_ && header.channels == channels_ && header.codec == decoder_->codec();
    }
    OFBlock decoded_block(std::size_t frames) noexcept
    {
        return scratch_.decoded.block(frames).first_channels(channels_);
    }
    void emit_decoded(IFBlock samples) noexcept;
    void emit_unplayed(OFBlock samples) noexcept;
    void conceal(std::size_t frames, View<const std::uint8_t> lookahead = {},
                 NetDecoder::Loss loss = NetDecoder::Loss::Confirmed) noexcept;
    void resample(IFBlock input) noexcept;
    bool missing() const noexcept { return missing_since_ != NetTimePoint{}; }
    NetTimePoint silence_deadline() const noexcept { return last_arrival_ + from_ms(net_standby_delay_ms(packet_ms_)); }
    bool reached_eos() const noexcept { return end_.received && end_.sequence == jitter_.next_sequence(); }
    double jitter_buffer_ms() const noexcept { return frame_duration(rate_, jitter_.buffered_frames()).count(); }
    double playout_buffer_ms() const noexcept { return frame_duration(output_.bandwidth, slot_.available()).count(); }
    double buffered_ms() const noexcept { return jitter_buffer_ms() + playout_buffer_ms(); }
    std::size_t priming_frames(double target) const noexcept
    {
        return std::max(frames_ceil_from_ms(rate_, std::max(target, static_cast<double>(engine_duration_.count()))),
                        resampler_.required_input(block_frames_, asrc_.scale()));
    }

    NetRx &receiver_;
    PlaybackSlot &slot_;
    const PortSpec output_;
    const milliseconds engine_duration_;
    const std::size_t block_frames_;
    RxScratch &scratch_;
    JitterBuffer jitter_;
    JitterStats timing_;
    // A whole network packet can overshoot the startup target by tens of milliseconds.
    AsrcController asrc_{0.8, 0.05};
    SincResampler resampler_;
    std::unique_ptr<NetDecoder> decoder_;
    RxStats stats_;
    BandWidth rate_ = BandWidth::Unknown;
    std::size_t channels_ = 0;
    std::size_t packet_frames_ = 0;
    std::size_t playout_packet_frames_ = 0;
    std::size_t conceal_debt_ = 0;
    std::size_t fade_in_pos_ = 0;
    std::size_t fade_in_total_ = 0;
    double packet_ms_ = 0.0;
    NetTimePoint last_arrival_{};
    NetTimePoint playout_deadline_ = NetTimePoint::max();
    NetTimePoint missing_since_{};
    std::uint32_t highest_sequence_ = 0;
    EndMarker end_;
    bool initial_ = true;
    bool muted_ = false;
    bool high_ = false;
    Phase phase_ = Phase::Standby;
};

void SourceSession::reset_decoder() noexcept
{
    decoder_->reset();
    conceal_debt_ = 0;
    fade_in_pos_ = fade_in_total_ = 0;
    playout_packet_frames_ = 0;
}

void SourceSession::enter_standby() noexcept
{
    slot_.close();
    jitter_.reset(0);
    reset_decoder();
    end_ = {};
    playout_deadline_ = NetTimePoint::max();
    phase_ = Phase::Standby;
}

void SourceSession::restart_playout(NetTimePoint now) noexcept
{
    slot_.close();
    resampler_.reset();
    asrc_.reset_filter();
    reset_decoder();
    missing_since_ = {};
    phase_ = Phase::Priming;
    const auto priming_delay = std::max(NetClock::duration(engine_duration_), from_ms(timing_.target_ms()));
    playout_deadline_ = muted_ ? NetTimePoint::max() : now + priming_delay;
}

void SourceSession::rebuffer(NetTimePoint now) noexcept
{
    restart_playout(now);
    jitter_.skip_gap();
    ++stats_.rebuffers;
}

void SourceSession::configure_format(const AudioPacket &packet)
{
    const auto rate = packet.header.rate;
    const auto channels = packet.header.channels;
    const auto codec = packet.header.codec;
    auto decoder = NetDecoder::create(codec, rate, channels);
    JitterBuffer jitter(std::max(packet.payload.size(), decoder->initial_slot_bytes(packet.frames)));
    resampler_.prepare(output_.channels, rate, output_.bandwidth, max_asrc_correction);
    if (rate_ == BandWidth::Unknown)
        slot_.reset_underrun();
    jitter_ = std::move(jitter);
    decoder_ = std::move(decoder);
    rate_ = rate;
    channels_ = channels;
    end_ = {};
    timing_ = {};
    asrc_.reset();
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
        trim(now);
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
    case JitterBuffer::Admission::Duplicate:
        return Admission::Reject;
    case JitterBuffer::Admission::OutsideWindow:
        // Retain queued packets until their playout budget expires. An empty window can restart immediately.
        if (jitter_.buffered_frames() &&
            now - last_arrival_ < from_ms(std::min(net_max_buffer_ms(packet_ms_, engine_duration_.count()),
                                                   JitterBuffer::slots * packet_ms_)))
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
    const auto before = buffered_ms();
    const auto after = before + frame_duration(rate_, packet.frames).count();
    asrc_.update(frames_ceil_from_ms(output_.bandwidth, before),
                 frames_ceil_from_ms(output_.bandwidth, after),
                 frames_ceil_from_ms(output_.bandwidth, timing_.target_ms() - offset),
                 output_.bandwidth, packet.frames, rate_);
}

bool SourceSession::receive(const AudioPacket &packet, NetTimePoint now)
{
    const auto sequence = packet.header.sequence;
    const auto delta = static_cast<std::int32_t>(sequence - highest_sequence_);
    const bool sequence_restart = delta > net_restart_gap || delta < -net_restart_gap;
    const auto admission = admit_packet(sequence, now, sequence_restart);
    if (admission == Admission::Reject)
        return false;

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
        jitter_.ensure_capacity(packet.payload.size());

    const auto duration = net_media_packet_ms(packet.header.rate, packet.frames);
    if (!reordered)
    {
        highest_sequence_ = sequence;
        packet_frames_ = packet.frames;
        packet_ms_ = duration;
    }
    if (admission == Admission::Restart && !format_changed)
        timing_.break_timing();
    if (!reordered || std::abs(duration - packet_ms_) <= 0.2)
        timing_.observe(now, sequence, duration, packet.header.timestamp, engine_duration_.count());

    const bool draining = phase_ == Phase::Draining;
    if (admission == Admission::Restart || format_changed)
    {
        jitter_.reset(sequence);
        if (!draining)
            restart_playout(now);
    }
    if (end_.received && (sequence_restart || !net_sequence_before(sequence, end_.sequence)))
        end_ = {};
    if (phase_ == Phase::Playing && !muted_ && !reordered && !missing() &&
        jitter_.front(nullptr) != JitterBuffer::Next::Missing && slot_.status().online)
        update_asrc(packet, now);

    jitter_.push(packet);
    last_arrival_ = now;
    if (!draining)
        trim(now);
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

void SourceSession::trim(NetTimePoint now) noexcept
{
    const double engine_ms = engine_duration_.count();
    const auto cap_ms = net_max_buffer_ms(packet_ms_, engine_ms);
    if (muted_)
    {
        const auto ready = std::max(packet_frames_, priming_frames(timing_.target_ms()));
        const auto cap = frames_ceil_from_ms(rate_, cap_ms);
        while (jitter_.buffered_frames() > ready)
        {
            jitter_.skip_gap();
            AudioPacket oldest;
            jitter_.front(&oldest);
            const auto buffered = jitter_.buffered_frames();
            // Packet sizes can change. Preserve enough frames after removing this packet.
            if (buffered <= cap && buffered - oldest.frames < ready)
                break;
            jitter_.advance();
        }
        return;
    }

    if (buffered_ms() <= cap_ms)
        return;
    const auto keep = std::max({packet_ms_, timing_.target_ms(), engine_ms});
    const bool playing = slot_.status().online;
    if (!playing && jitter_buffer_ms() <= keep + packet_ms_)
        return; // Keep a whole packet of headroom when the priming target is at the cap.

    // Preserve frames already queued for the graph. When playing, trim back toward target + 1 packet
    // instead of hovering near cap_ms where ASRC takes tens of seconds to drain.
    const auto trim_target = std::min(cap_ms - packet_ms_, keep + packet_ms_);
    const auto limit = playing ? std::max(0.0, trim_target - playout_buffer_ms()) : keep;
    if (jitter_buffer_ms() <= limit)
        return;
    if (!playing)
        rebuffer(now);
    else
    {
        jitter_.skip_gap();
        asrc_.reset_filter();
        reset_decoder();
    }
    while (jitter_buffer_ms() > limit)
    {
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

void SourceSession::emit_decoded(IFBlock samples) noexcept
{
    if (channels_ != output_.channels)
    {
        const auto mapped = scratch_.mapped.block(samples.frames()).first_channels(output_.channels);
        constexpr float mono[] = {1.0f, 1.0f};
        constexpr float stereo[] = {0.5f, 0.5f};
        apply_channel_map(samples, mapped, {channels_ == 1 ? mono : stereo, 2});
        samples = mapped;
    }
    resample(samples);
}

void SourceSession::emit_unplayed(OFBlock samples) noexcept
{
    const auto skip = std::min(conceal_debt_, samples.frames());
    conceal_debt_ -= skip;
    if (skip == samples.frames())
        return;

    const auto unplayed = samples.subblock(skip, samples.frames() - skip);
    if (fade_in_pos_ < fade_in_total_)
    {
        const auto ramp = std::min(unplayed.frames(), fade_in_total_ - fade_in_pos_);
        for (std::size_t ch = 0; ch < unplayed.channels(); ++ch)
        {
            auto *channel = unplayed.channel(ch);
            for (std::size_t frame = 0; frame < ramp; ++frame)
                channel[frame] *= static_cast<float>(fade_in_pos_ + frame + 1) / static_cast<float>(fade_in_total_);
        }
        fade_in_pos_ += ramp;
    }
    emit_decoded(unplayed);
}

void SourceSession::conceal(std::size_t frames, View<const std::uint8_t> lookahead, NetDecoder::Loss loss) noexcept
{
    const auto decoded = decoded_block(net_max_frames(rate_));
    while (frames)
    {
        const auto produced = decoder_->conceal(frames, lookahead, decoded, loss);
        const auto samples = decoded.subblock(0, produced);
        if (loss == NetDecoder::Loss::Confirmed)
        {
            emit_unplayed(samples);
            break;
        }
        conceal_debt_ += produced;
        fade_in_total_ = frames_ceil_from_ms(rate_, net_fade_ms);
        fade_in_pos_ = 0;
        emit_decoded(samples);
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
    const auto target = initial_ ? JitterStats::floor_ms(packet_ms_, engine_duration_.count()) : timing_.target_ms();
    const auto ready = priming_frames(target);
    const auto window_end = jitter_.next_sequence() + static_cast<std::uint32_t>(JitterBuffer::slots);
    // Short packets can fill every slot before their audio duration reaches the target.
    if (jitter_.contiguous_frames() < ready && !jitter_.complete_until(window_end))
    {
        // Once the priming deadline elapses, wait for more packets without rearming it.
        const bool expired = now >= playout_deadline_ || playout_deadline_ == NetTimePoint::max();
        const bool finish_short = end_.received && (expired || jitter_.complete_until(end_.sequence));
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
        jitter_buffer_ms() + frame_duration(output_.bandwidth, available).count() >= timing_.target_ms() + packet_ms_;
    if (!gap_budget_expired)
    {
        if (available >= block_frames_)
            return false;
        const auto last_tick = receiver_.last_tick();
        const auto read_at = (last_tick == NetTimePoint{} ? last_arrival_ : last_tick) + engine_duration_;
        const auto lead = std::min(from_ms(net_plc_lead_ms), NetClock::duration(engine_duration_) / 2);
        const auto deadline = read_at - lead;
        if (now < deadline)
        {
            playout_deadline_ = deadline;
            return false;
        }
    }
    if (!gap && end_.received)
    {
        conceal(frames_ceil_from_ms(rate_, net_fade_ms));
        jitter_.reset(end_.sequence);
        return false;
    }
    if (!missing())
        missing_since_ = now;
    else if (now - missing_since_ >= from_ms(net_rebuffer_delay_ms(packet_ms_)))
    {
        rebuffer(now);
        return false;
    }

    if (gap)
    {
        const auto frames = playout_packet_frames_ ? playout_packet_frames_ : packet_frames_;
        AudioPacket lookahead;
        const auto payload = jitter_.peek(1, lookahead) && lookahead.frames == frames
                                 ? lookahead.payload : View<const std::uint8_t>{};
        conceal(frames, payload);
        jitter_.advance();
        return true;
    }
    const auto needed = resampler_.required_input(block_frames_ - available, asrc_.scale());
    conceal(std::max<std::size_t>(1, needed), {}, NetDecoder::Loss::Pending);
    return false;
}

void SourceSession::pump(NetTimePoint now) noexcept
{
    const auto engine_ms = static_cast<double>(engine_duration_.count());
    const auto hold_floor = phase_ == Phase::Playing && !missing()
                                ? buffered_ms() + 0.5 * (packet_ms_ + engine_ms) : -1.0;
    timing_.advance_target(now, packet_ms_, engine_ms, hold_floor);

    if (phase_ == Phase::Draining)
    {
        if (!advance_draining(now))
            return;
    }
    else if (!end_.received && now >= silence_deadline() && !slot_.available() &&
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
    while (!reached_eos() && slot_.available() < receiver_.refill_frames())
    {
        AudioPacket packet;
        const auto next = jitter_.front(&packet);
        if (next == JitterBuffer::Next::Packet)
        {
            if (high_ != packet.header.high)
            {
                // The graph reads each slot on one port per block. Play its queued frames before switching ports.
                if (slot_.available())
                {
                    slot_.begin_drain(high_);
                    return;
                }
                slot_.close();
                high_ = packet.header.high;
            }
            const auto decoded = decoded_block(packet.frames);
            const auto frames = decoder_->decode(packet.payload, decoded);
            if (frames)
                emit_unplayed(decoded.subblock(0, frames));
            else
                conceal(packet.frames);
            playout_packet_frames_ = packet.frames;
            jitter_.advance();
            missing_since_ = {};
            continue;
        }
        if (!handle_missing_or_empty(next, now))
            break;
    }
    if (phase_ != Phase::Playing)
        return;

    if (reached_eos())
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
        slot_.open(high_, false);
}

SourceSnapshot SourceSession::snapshot(NetTimePoint now) const noexcept
{
    constexpr const char *names[] = {"priming", "playing", "draining", "standby"};
    const auto jitter_buffer = jitter_buffer_ms();
    const auto playout_buffer = playout_buffer_ms();
    return {key, names[static_cast<unsigned>(phase_)], high_, muted_, rate_, channels_, decoder_->codec(),
            timing_.target_ms(), jitter_buffer, playout_buffer, asrc_.clock_ppm(), asrc_.drift_ppm(),
            timing_.jitter_ms(), timing_.peak_ms(now), slot_.underrun_frames(), stats_};
}

struct Target
{
    udp::endpoint endpoint;
    std::uint8_t token;
    bool operator==(const Target &other) const noexcept
    {
        return endpoint == other.endpoint && token == other.token;
    }
};

Target destination_target(const NetDestination &destination)
{
    if (destination.port == 0)
        throw Error(RetCode::EPARAM);
    return {udp::endpoint(parse_unicast_address(destination.ip), destination.port), destination.recv_token};
}

constexpr auto any_source_address = std::uint64_t{1} << 32;

std::uint64_t parse_source_address(const std::string &ip)
{
    return ip.empty() ? any_source_address : parse_ipv4(ip).to_uint();
}

std::string format_source_address(std::uint64_t address)
{
    if (address == any_source_address)
        return {};
    return asio::ip::address_v4(static_cast<std::uint32_t>(address)).to_string();
}

struct MuteRule
{
    std::uint64_t session_ip;
    std::uint64_t gateway_ip;
    std::uint8_t send_token;

    bool matches(const SourceKey &source) const noexcept
    {
        return send_token == source.send_token &&
               (session_ip == any_source_address || session_ip == source.session_ip) &&
               (gateway_ip == any_source_address || gateway_ip == source.gateway_ip);
    }

    bool operator==(const MuteRule &other) const noexcept
    {
        return std::tie(session_ip, gateway_ip, send_token) ==
               std::tie(other.session_ip, other.gateway_ip, other.send_token);
    }
};

} // namespace

// Each call site lends storage for one operation. Asio releases it before invoking the handler.
template <class T> class NetService::HandlerAllocator
{
  public:
    using value_type = T;
    explicit HandlerAllocator(HandlerStorage &storage) noexcept : storage_(&storage) {}
    template <class U> HandlerAllocator(HandlerAllocator<U> other) noexcept : storage_(other.storage_) {}

    T *allocate(std::size_t count) const noexcept
    {
        static_assert(sizeof(T) <= sizeof(HandlerStorage::bytes), "Operation exceeds reserved storage");
        static_assert(alignof(T) <= alignof(HandlerStorage), "Operation exceeds reserved alignment");
        assert(count == 1);
        (void)count;
        return reinterpret_cast<T *>(storage_->bytes);
    }
    void deallocate(T *, std::size_t) const noexcept {}

  private:
    template <class> friend class HandlerAllocator;
    HandlerStorage *storage_;
};

template <class Fn> void NetService::sync(Fn &&fn)
{
    if (!worker_.joinable())
    {
        fn(); // The control thread owns the bindings once NetIO has joined.
        return;
    }
    HandlerStorage storage;
    std::mutex mutex;
    std::condition_variable ready;
    std::exception_ptr error;
    bool complete = false;
    std::unique_lock<std::mutex> lock(mutex);
    asio::post(io_, asio::bind_allocator(HandlerAllocator<unsigned char>(storage), [&] {
        try
        {
            fn();
        }
        catch (...)
        {
            error = std::current_exception();
        }
        const std::lock_guard<std::mutex> done(mutex);
        complete = true;
        ready.notify_one();
    }));
    ready.wait(lock, [&] { return complete; });
    if (error)
        std::rethrow_exception(error);
}

class NetService::NetBinding : public NodeBinding
{
  public:
    virtual void service(NetTimePoint now, bool poll_due) noexcept = 0;
    virtual Wakeup wakeup() const noexcept = 0;
};

template <class Endpoint>
class NetService::EndpointBinding : public NetBinding
{
  public:
    EndpointBinding(NetService &service, std::uint8_t token) noexcept
        : service_(service), token_(token)
    {
    }

    void bind(Node &node) final
    {
        service_.sync([&] {
            claim_token();
            try
            {
                service_.bindings_.push_back(this);
            }
            catch (...)
            {
                release_token();
                throw;
            }
            endpoint_ = &static_cast<Endpoint &>(node);
        });
    }
    void stop() noexcept final
    {
        service_.sync([this] {
            close_endpoint();
            service_.sync_timer();
        });
    }
    void unbind() noexcept final
    {
        if (!endpoint_)
            return;
        service_.sync([this] {
            close_endpoint();
            auto &bindings = service_.bindings_;
            bindings.erase(std::find(bindings.begin(), bindings.end(), this));
            release_token();
            endpoint_ = nullptr;
            service_.sync_timer();
        });
    }

  protected:
    virtual void close_endpoint() noexcept = 0;

    NetService &service_;
    const std::uint8_t token_;
    Endpoint *endpoint_ = nullptr;

  private:
    virtual void claim_token() = 0;
    virtual void release_token() noexcept = 0;
};

class NetService::TxBinding final : public EndpointBinding<NetTx>
{
  public:
    TxBinding(NetService &service, std::uint8_t token, PortSpec spec, BlockPeriod period,
              std::unique_ptr<NetEncoder> encoder)
        : EndpointBinding(service, token), spec_(spec), period_(period), encoder_(std::move(encoder))
    {
    }

    void start() override
    {
        service_.sync([this] {
            if (started_)
                return;
            started_ = true;
            if (destinations_.empty())
                return;
            try
            {
                activate();
            }
            catch (...)
            {
                started_ = false;
                throw;
            }
        });
    }

    void add(Target target)
    {
        service_.sync([&] {
            if (std::find(destinations_.begin(), destinations_.end(), target) != destinations_.end())
                throw Error(RetCode::DUPLICATE);
            destinations_.push_back(target);
            if (started_ && destinations_.size() == 1)
            {
                try
                {
                    activate();
                }
                catch (...)
                {
                    destinations_.pop_back();
                    throw;
                }
            }
        });
    }
    void remove(const NetDestination &destination)
    {
        const auto all = destination.ip.empty() && destination.port == 0 && destination.recv_token == 0;
        const auto target = all ? Target{} : destination_target(destination);
        service_.sync([&] {
            const auto now = NetClock::now();
            const auto entry = all ? destinations_.end() :
                                     std::find(destinations_.begin(), destinations_.end(), target);
            if (!all && entry == destinations_.end())
                throw Error(RetCode::ECONN);
            if (all || destinations_.size() == 1)
            {
                if (active())
                    deactivate(now);
                destinations_.clear();
                service_.sync_timer();
                return;
            }
            if (streaming_)
                send_datagram(now, 0, {&*entry, 1});
            destinations_.erase(entry);
        });
    }
    void set_high(bool high) noexcept { high_.store(high, std::memory_order_release); }

    void service(NetTimePoint now, bool poll_due) noexcept override;
    Wakeup wakeup() const noexcept override
    {
        return {paced_packet_at_, active() && paced_packet_at_ == NetTimePoint::max()};
    }
    void inspect(DiagWriter &out) const override;

  private:
    void claim_token() override
    {
        if (service_.send_tokens_.test(token_))
            throw Error(RetCode::BUSY);
        service_.send_tokens_.set(token_);
    }
    void release_token() noexcept override { service_.send_tokens_.reset(token_); }

    bool active() const noexcept { return started_ && !destinations_.empty(); }
    void activate()
    {
        service_.sync_timer();
        endpoint_->open();
    }
    void deactivate(NetTimePoint now) noexcept
    {
        end_stream(now);
        observed_tick_ = {};
        endpoint_->close();
    }
    void close_endpoint() noexcept override
    {
        if (active())
            deactivate(NetClock::now());
        reset_pacing();
        observed_tick_ = {};
        jitter_peak_ms_ = 0.0;
        jitter_at_ = {};
        started_ = false;
    }

    void send_datagram(NetTimePoint now, std::size_t payload_bytes, View<const Target> targets) noexcept;
    void send_audio(NetTimePoint now, std::size_t frames) noexcept;
    void end_stream(NetTimePoint now) noexcept
    {
        reset_pacing();
        if (!streaming_)
            return;
        send_datagram(now, 0, {destinations_.data(), destinations_.size()});
        encoder_->reset();
        streaming_ = false;
    }
    void reset_pacing() noexcept
    {
        paced_packet_at_ = NetTimePoint::max();
        tick_grid_ = {};
    }
    double decay_jitter(NetTimePoint now) const noexcept
    {
        if (jitter_peak_ms_ == 0.0 || now <= jitter_at_)
            return jitter_peak_ms_;
        const auto elapsed = FractionalMilliseconds(now - jitter_at_).count();
        return jitter_peak_ms_ * std::exp(-elapsed / tx_peak_tau_ms);
    }
    void observe_tick(NetTimePoint last_tick, NetTimePoint now, milliseconds engine_duration) noexcept
    {
        if (last_tick == NetTimePoint{} || last_tick == observed_tick_)
            return;
        observed_tick_ = last_tick;
        const auto engine_ms = static_cast<double>(engine_duration.count());
        const auto delta_ms = tick_grid_ == NetTimePoint{} ? -1.0
                                                           : FractionalMilliseconds(last_tick - tick_grid_).count();
        if (delta_ms <= 0.0 || delta_ms > 500.0)
        {
            tick_grid_ = last_tick;
            return;
        }
        const auto ticks = std::max<std::int64_t>(
            1, static_cast<std::int64_t>(std::floor((delta_ms + 0.2 * engine_ms) / engine_ms)));
        const auto expected = tick_grid_ + static_cast<NetClock::rep>(ticks) * engine_duration;
        const auto error_ms = FractionalMilliseconds(last_tick - expected).count();
        if (error_ms <= 0.0)
        {
            tick_grid_ = last_tick;
            return;
        }
        constexpr double max_peak = tx_slack_max_ms - tx_slack_base_ms;
        jitter_peak_ms_ = std::min(max_peak, std::max(decay_jitter(now), error_ms));
        jitter_at_ = now;
        tick_grid_ = expected + from_ms(error_ms * tx_grid_relax);
    }

    const PortSpec spec_;
    const BlockPeriod period_;
    const std::unique_ptr<NetEncoder> encoder_;
    std::vector<Target> destinations_;
    NetTimePoint paced_packet_at_ = NetTimePoint::max();
    NetTimePoint tick_grid_{};
    NetTimePoint observed_tick_{};
    NetTimePoint jitter_at_{};
    double jitter_peak_ms_ = 0.0;
    std::uint64_t packet_index_ = 0;
    std::uint64_t packets_sent_ = 0;
    std::uint64_t send_errors_ = 0;
    std::atomic<bool> high_{false};
    bool started_ = false;
    bool streaming_ = false;
};

void NetService::TxBinding::send_datagram(NetTimePoint now, std::size_t payload_bytes,
                                          View<const Target> targets) noexcept
{
    const auto timestamp = std::chrono::duration_cast<milliseconds>(now.time_since_epoch()).count();
    const auto high = high_.load(std::memory_order_acquire);
    auto *packet = service_.tx_buffer_.data();
    encode_net_header(packet, {token_, 0, static_cast<std::uint8_t>(spec_.channels), spec_.bandwidth,
                               static_cast<std::uint32_t>(packet_index_), service_.session_ip_,
                               static_cast<std::uint64_t>(timestamp), high, encoder_->codec()});
    const auto size = net_header_size + payload_bytes;
    for (const auto &destination : targets)
    {
        packet[net_recv_token_offset] = destination.token;
        asio::error_code error;
        service_.socket_.send_to(asio::buffer(packet, size), destination.endpoint, 0, error);
        if (error)
            ++send_errors_;
        else if (payload_bytes)
            ++packets_sent_;
    }
}

void NetService::TxBinding::send_audio(NetTimePoint now, std::size_t frames) noexcept
{
    const OFBlock samples{service_.tx_samples_.data(), spec_.channels, frames, net_max_packet_frames};
    const auto read = endpoint_->read(samples);
    samples.subblock(read, frames - read).clear();
    const auto payload_bytes = encoder_->encode(samples, {service_.tx_buffer_.data() + net_header_size,
                                                           service_.tx_buffer_.size() - net_header_size});
    if (payload_bytes)
    {
        send_datagram(now, payload_bytes, {destinations_.data(), destinations_.size()});
        streaming_ = true;
    }
    else
        ++send_errors_;
}

void NetService::TxBinding::service(NetTimePoint now, bool poll_due) noexcept
{
    const auto never = NetTimePoint::max();
    if (!active() || (paced_packet_at_ == never ? !poll_due : now < paced_packet_at_))
        return;

    const auto engine_duration = milliseconds(static_cast<std::uint32_t>(service_.period_));
    const auto packet_duration = milliseconds(static_cast<std::uint32_t>(period_));
    const auto engine_frames = max_block_frames(spec_.bandwidth, service_.period_);
    const bool split = period_ < service_.period_;
    // Yield after a batch of datagrams. Finish each packet's fanout before starting the next.
    constexpr std::size_t max_datagrams = 16;
    const auto fanout = destinations_.size();
    for (std::size_t sent_datagrams = 0;; sent_datagrams += fanout)
    {
        const auto frames = block_frames(spec_.bandwidth, period_, packet_index_);
        const auto last_tick = endpoint_->last_tick();
        const auto available = endpoint_->available();
        const bool input_active = endpoint_->input_active();
        if (input_active)
            observe_tick(last_tick, now, engine_duration);
        const bool tail = available < frames;
        if (!available || (tail && input_active))
        {
            paced_packet_at_ = never;
            if (input_active && tick_grid_ != NetTimePoint{})
            {
                const auto ticks_needed = (frames - available + engine_frames - 1) / engine_frames;
                const auto slack = from_ms(std::min(tx_slack_max_ms, tx_slack_base_ms + decay_jitter(now)));
                const auto next = tick_grid_ + static_cast<NetClock::rep>(ticks_needed) * engine_duration + slack;
                if (next > now)
                    paced_packet_at_ = next;
            }
            break;
        }
        if (sent_datagrams >= max_datagrams)
            break;

        send_audio(now, frames);
        ++packet_index_;

        if (tail)
            break;
        if (split && available > frames)
        {
            const auto base = paced_packet_at_ == never ? now : paced_packet_at_;
            paced_packet_at_ = base + packet_duration;
            if (paced_packet_at_ > now)
                break;
        }
    }
    if (streaming_ && !endpoint_->input_active() && !endpoint_->available())
        end_stream(now);
}

void NetService::TxBinding::inspect(DiagWriter &out) const
{
    const auto high = high_.load(std::memory_order_acquire);
    std::size_t queued = 0;
    std::uint64_t sent = 0;
    std::uint64_t errors = 0;
    std::vector<Target> destinations;
    service_.sync([&] {
        queued = endpoint_->available();
        sent = packets_sent_;
        errors = send_errors_;
        destinations = destinations_;
    });
    out.begin_object("queue");
    out.field_uint("capacity", endpoint_->capacity());
    out.field_uint("frames", queued);
    out.field_uint("overflow", endpoint_->overflow());
    out.end_object();
    out.begin_object("net_tx");
    out.field_uint("send_token", token_);
    out.field_bool("high_priority", high);
    out.field_uint("listen_port", service_.listen_port_);
    out.field_string("session_ip", format_source_address(service_.session_ip_).c_str());
    out.field_uint("packet_period_ms", static_cast<std::uint32_t>(period_));
    out.field_string("codec", net_codec_name(encoder_->codec()));
    out.field_uint("packets_sent", sent);
    out.field_uint("send_errors", errors);
    out.begin_array("destinations");
    for (const auto &destination : destinations)
    {
        const auto ip = destination.endpoint.address().to_string();
        out.begin_object();
        out.field_string("ip", ip.c_str());
        out.field_uint("port", destination.endpoint.port());
        out.field_uint("recv_token", destination.token);
        out.end_object();
    }
    out.end_array();
    out.end_object();
}

class NetService::RxBinding final : public EndpointBinding<NetRx>
{
  public:
    RxBinding(NetService &service, std::uint8_t token) : EndpointBinding(service, token) {}

    void start() override
    {
        service_.sync([this] {
            service_.rx_scratch_->prepare(endpoint_->packet_capacity());
            online_ = true;
        });
    }
    bool online() const noexcept { return online_; }
    void receive_datagram(View<const std::uint8_t> datagram, std::uint32_t gateway_ip, NetTimePoint now);
    void service(NetTimePoint now, bool poll_due) noexcept override;
    Wakeup wakeup() const noexcept override;
    void set_muted(const NetSourceId &source, bool muted);
    void inspect(DiagWriter &out) const override;

  private:
    void claim_token() override
    {
        auto &slot = service_.receivers_by_token_[token_];
        if (slot)
            throw Error(RetCode::BUSY);
        slot = this;
    }
    void release_token() noexcept override { service_.receivers_by_token_[token_] = nullptr; }

    bool is_muted(const SourceKey &source) const noexcept;
    void close_endpoint() noexcept override
    {
        if (!online_)
            return;
        online_ = false;
        for (std::size_t i = 0; i < sessions_.size(); ++i)
            if (sessions_[i])
            {
                endpoint_->slot(i).close();
                sessions_[i].reset();
            }
    }

    std::array<std::unique_ptr<SourceSession>, NetRx::slot_count> sessions_;
    std::vector<MuteRule> mute_rules_;
    std::uint64_t unsupported_ = 0;
    std::uint64_t invalid_ = 0;
    std::uint64_t source_drops_ = 0;
    bool online_ = false;
};

void NetService::RxBinding::receive_datagram(View<const std::uint8_t> datagram, std::uint32_t gateway_ip,
                                             NetTimePoint now)
{
    AudioPacket packet;
    const auto parsed = parse_net_packet(datagram, packet);
    switch (parsed)
    {
    case ParseResult::Invalid:
        ++invalid_;
        return;
    case ParseResult::UnsupportedCodec:
        ++unsupported_;
        return;
    case ParseResult::Audio:
    case ParseResult::Eos:
        break;
    }

    const SourceKey source{packet.header.session_ip, gateway_ip, packet.header.send_token};
    const bool eos = parsed == ParseResult::Eos;
    SourceSession *target = nullptr;
    auto available = sessions_.size();
    auto standby_slot = sessions_.size();
    for (std::size_t i = 0; i < sessions_.size(); ++i)
    {
        auto &session = sessions_[i];
        if (session && session->key == source)
        {
            target = session.get();
            break;
        }
        if (eos)
            continue;
        if (!session && available == sessions_.size())
            available = i;
        else if (session && session->standby() &&
                 (standby_slot == sessions_.size() || session->last_arrival() < sessions_[standby_slot]->last_arrival()))
            standby_slot = i;
    }

    std::unique_ptr<SourceSession> created;
    if (!target)
    {
        if (eos)
            return;
        if (available == sessions_.size())
            available = standby_slot;
        if (available == sessions_.size())
        {
            ++source_drops_;
            return;
        }
        created = std::make_unique<SourceSession>(source, *endpoint_, *service_.rx_scratch_, available, service_.period_,
                                                  is_muted(source));
        target = created.get();
    }

    const auto previous = target->wakeup();
    const auto accepted = eos ? target->receive_eos(packet.header, now) : target->receive(packet, now);
    if (!accepted)
        return;
    if (created)
        sessions_[available] = std::move(created);
    const auto current = target->wakeup();
    if (previous.periodic != current.periodic || previous.deadline != current.deadline)
        service_.sync_timer();
}

void NetService::RxBinding::service(NetTimePoint now, bool poll_due) noexcept
{
    for (auto &session : sessions_)
    {
        if (!session)
            continue;
        const auto wakeup = session->wakeup();
        if (!poll_due && wakeup.deadline > now)
            continue;
        if (wakeup.periodic)
            session->pump(now);
        if (session->standby() && now >= session->idle_deadline())
            session.reset();
    }
}

Wakeup NetService::RxBinding::wakeup() const noexcept
{
    Wakeup next;
    for (const auto &session : sessions_)
        if (session)
            next.include(session->wakeup());
    return next;
}

bool NetService::RxBinding::is_muted(const SourceKey &source) const noexcept
{
    return std::any_of(mute_rules_.begin(), mute_rules_.end(),
                       [&](const MuteRule &rule) { return rule.matches(source); });
}

void NetService::RxBinding::set_muted(const NetSourceId &source, bool muted)
{
    const MuteRule selector{parse_source_address(source.session_ip), parse_source_address(source.gateway_ip),
                            source.send_token};
    service_.sync([&] {
        const auto rule = std::find(mute_rules_.begin(), mute_rules_.end(), selector);
        if (muted == (rule != mute_rules_.end()))
            return;
        if (muted)
            mute_rules_.push_back(selector);
        else
            mute_rules_.erase(rule);
        const auto now = NetClock::now();
        for (auto &session : sessions_)
            if (session && selector.matches(session->key))
                session->set_muted(muted || is_muted(session->key), now);
        service_.sync_timer();
    });
}

void NetService::RxBinding::inspect(DiagWriter &out) const
{
    std::array<SourceSnapshot, NetRx::slot_count> sources{};
    std::vector<MuteRule> mute_rules;
    std::size_t count = 0;
    std::uint64_t unsupported = 0;
    std::uint64_t invalid = 0;
    std::uint64_t dropped_sources = 0;
    std::uint64_t errors = 0;
    service_.sync([&] {
        unsupported = unsupported_;
        invalid = invalid_;
        dropped_sources = source_drops_;
        errors = service_.receive_errors_;
        mute_rules = mute_rules_;
        const auto now = NetClock::now();
        for (const auto &session : sessions_)
            if (session)
                sources[count++] = session->snapshot(now);
    });
    out.begin_object("net_rx");
    out.field_uint("recv_token", token_);
    out.field_uint("listen_port", service_.listen_port_);
    out.field_uint("dropped_unsupported_codec", unsupported);
    out.field_uint("dropped_invalid_packets", invalid);
    out.field_uint("dropped_sources", dropped_sources);
    out.field_uint("receive_errors", errors);
    out.begin_array("mute_rules");
    for (const auto &rule : mute_rules)
    {
        out.begin_object();
        out.field_string("session_ip", format_source_address(rule.session_ip).c_str());
        out.field_string("gateway_ip", format_source_address(rule.gateway_ip).c_str());
        out.field_uint("send_token", rule.send_token);
        out.end_object();
    }
    out.end_array();
    out.begin_array("sources");
    for (std::size_t i = 0; i < count; ++i)
    {
        const auto &source = sources[i];
        out.begin_object();
        out.field_string("session_ip", format_source_address(source.key.session_ip).c_str());
        out.field_string("gateway_ip", format_source_address(source.key.gateway_ip).c_str());
        out.field_uint("send_token", source.key.send_token);
        out.field_string("phase", source.phase);
        out.field_bool("high", source.high);
        out.field_bool("muted", source.muted);
        out.field_uint("rate", static_cast<std::uint32_t>(source.rate));
        out.field_uint("channels", source.channels);
        out.field_string("codec", net_codec_name(source.codec));
        out.field_double("target_ms", source.target);
        out.field_double("buffered_ms", source.jitter_buffer + source.playout_buffer);
        out.field_double("jitter_buffer_ms", source.jitter_buffer);
        out.field_double("playout_buffer_ms", source.playout_buffer);
        out.field_double("clock_ppm", source.clock);
        out.field_double("drift_ppm", source.drift);
        out.field_double("jitter_avg_ms", source.jitter);
        out.field_double("jitter_max_ms", source.peak);
        out.field_uint("overflow_drops", source.stats.overflow);
        out.field_uint("concealed_packets", source.stats.concealed);
        out.field_uint("rebuffer_count", source.stats.rebuffers);
        out.field_uint("underrun_frames", source.underruns);
        out.end_object();
    }
    out.end_array();
    out.end_object();
}

NetService::NetService(std::uint16_t port, const std::string &session_ip, BlockPeriod period)
    : listen_port_(port), session_ip_(parse_unicast_address(session_ip).to_uint()), period_(period),
      poll_interval_(net_poll_interval(period)), rx_scratch_(std::make_unique<RxScratch>())
{
    try
    {
        socket_.open(udp::v4());
        // Keep one owner per unicast port so a second AudioCenter cannot steal datagrams.
        socket_.bind(udp::endpoint(udp::v4(), port));
        if (port == 0)
            listen_port_ = socket_.local_endpoint().port();
        socket_.non_blocking(true);
    }
    catch (const asio::system_error &error)
    {
        throw Error(RetCode::IOFAILED, error.what());
    }

    asio::error_code error;
    socket_.set_option(asio::socket_base::receive_buffer_size(256 * 1024), error);
    socket_.set_option(asio::socket_base::send_buffer_size(256 * 1024), error);
#if defined(_WIN32)
    BOOL reset = FALSE;
    DWORD bytes = 0;
    ::WSAIoctl(socket_.native_handle(), SIO_UDP_CONNRESET, &reset, sizeof(reset), nullptr, 0, &bytes, nullptr, nullptr);
#endif

    worker_ = std::thread([this] {
        configure_audio_thread("ae-netio", AUDIO_THREAD_PRIO_NET_IO);
        while (!io_.stopped())
        {
            try
            {
                // A failed receive handler leaves the socket ready to rearm here.
                if (!receive_pending_)
                    start_receive();
                sync_timer();
                io_.run();
            }
            catch (const std::exception &)
            {
                ++receive_errors_;
            }
        }
    });
}

NetService::~NetService() noexcept
{
    shutdown();
}

void NetService::shutdown() noexcept
{
    if (worker_.joinable())
    {
        io_.stop();
        worker_.join();
    }
}

void NetService::start_receive()
{
    socket_.async_receive_from(asio::buffer(rx_buffer_), peer_, [this](const asio::error_code &error, std::size_t size) {
        receive_pending_ = false;
        if (error == asio::error::operation_aborted)
            return;
        if (error)
            ++receive_errors_;
        else
            route_datagram(size);
        start_receive();
    });
    receive_pending_ = true;
}

void NetService::route_datagram(std::size_t size)
{
    if (size <= net_recv_token_offset)
        return;
    auto *binding = receivers_by_token_[rx_buffer_[net_recv_token_offset]];
    if (!binding || !binding->online())
        return;

    binding->receive_datagram({rx_buffer_.data(), size}, peer_.address().to_v4().to_uint(), NetClock::now());
}

void NetService::sync_timer()
{
    if (io_.stopped())
        return;

    const auto never = NetTimePoint::max();
    Wakeup wakeup;
    for (const auto *binding : bindings_)
        wakeup.include(binding->wakeup());
    if (!wakeup.periodic)
        poll_at_ = never;
    else if (poll_at_ == never)
        poll_at_ = NetClock::now() + poll_interval_;
    const auto next = std::min(wakeup.deadline, poll_at_);
    // Keep only one wait outstanding. A successful completion may already be queued when canceled.
    if (timer_pending_)
    {
        if (timer_at_ != never && timer_at_ != next)
        {
            timer_at_ = never;
            timer_.cancel();
        }
        return;
    }
    if (next == never)
        return;

    timer_.expires_at(next);
    const auto on_wait = [this](const asio::error_code &error) {
        timer_pending_ = false;
        const bool due = !error && timer_at_ != NetTimePoint::max();
        timer_at_ = NetTimePoint::max();
        if (due)
        {
            const auto now = NetClock::now();
            const bool poll_due = now >= poll_at_;
            if (poll_due)
                poll_at_ += ((now - poll_at_) / poll_interval_ + 1) * poll_interval_;
            for (auto *binding : bindings_)
                binding->service(now, poll_due);
        }
        sync_timer();
    };
    timer_.async_wait(asio::bind_allocator(HandlerAllocator<unsigned char>(timer_storage_), on_wait));
    timer_at_ = next;
    timer_pending_ = true;
}

void NetService::require_configuration(std::uint16_t port, const std::string &session_ip) const
{
    const auto ip = parse_unicast_address(session_ip).to_uint();
    if ((port != 0 && port != listen_port_) || ip != session_ip_)
        throw Error(RetCode::BUSY);
}

NodeId NetService::create_tx(GraphService &graph, std::uint8_t token, PortSpec spec, NetCodec codec)
{
    auto encoder = NetEncoder::create(codec, spec);
    const auto packet_period = encoder->suggest_period(period_);
    auto binding = std::make_shared<TxBinding>(*this, token, spec, packet_period, std::move(encoder));
    return graph.add_endpoint(std::make_unique<NetTx>(spec, packet_period), std::move(binding));
}

NodeId NetService::create_rx(GraphService &graph, std::uint8_t token, PortSpec spec)
{
    auto binding = std::make_shared<RxBinding>(*this, token);
    return graph.add_endpoint(std::make_unique<NetRx>(spec), std::move(binding));
}

void NetService::add_destination(GraphService &graph, NodeId sender, const NetDestination &destination)
{
    graph.binding<TxBinding>(sender).add(destination_target(destination));
}

void NetService::remove_destination(GraphService &graph, NodeId sender, const NetDestination &destination)
{
    graph.binding<TxBinding>(sender).remove(destination);
}

void NetService::set_high_priority(GraphService &graph, NodeId sender, bool high)
{
    graph.binding<TxBinding>(sender).set_high(high);
}

void NetService::set_muted(GraphService &graph, NodeId receiver, const NetSourceId &source, bool muted)
{
    graph.binding<RxBinding>(receiver).set_muted(source, muted);
}
