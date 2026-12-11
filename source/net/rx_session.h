#ifndef AEREBORN_NET_RX_SESSION_H
#define AEREBORN_NET_RX_SESSION_H

#include "jitter.h"
#include "net_codec.h"
#include "core/sinc_resampler.h"
#include "plugins/stream_nodes.h"

namespace aereborn
{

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

// Only the NetIO worker borrows these blocks. Sessions own their queues and resampling state.
struct RxScratch
{
    void prepare(std::size_t capacity);

    std::size_t packet_capacity = 0;
    Buffer decoded;
    Buffer mapped;
    Buffer converted;
};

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
    double jitter_p50;
    double jitter_p99;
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
    SourceSnapshot snapshot() const noexcept;

    const SourceKey key;

  private:
    enum class Phase { Priming, Playing, Draining, Standby };
    enum class Admission { Reject, Late, Accept, Restart };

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
        const auto spec = decoder_.spec();
        return header.rate == spec.bandwidth && header.channels == spec.channels && header.codec == decoder_.codec();
    }
    BandWidth rate() const noexcept { return decoder_.spec().bandwidth; }
    OFBlock decoded_block(std::size_t frames) noexcept
    {
        return scratch_.decoded.block(frames).first_channels(decoder_.spec().channels);
    }
    void emit_decoded(IFBlock samples) noexcept;
    void emit_unplayed(OFBlock samples) noexcept;
    void conceal(std::size_t frames, View<const std::uint8_t> lookahead = {},
                 NetDecoder::Loss loss = NetDecoder::Loss::Confirmed) noexcept;
    void resample(IFBlock input) noexcept;
    bool missing() const noexcept { return missing_since_ != NetTimePoint{}; }
    NetTimePoint silence_deadline() const noexcept
    {
        return last_arrival_ + net_duration_from_ms(net_standby_delay_ms(packet_ms_, engine_duration_.count()));
    }
    bool reached_eos() const noexcept { return end_.received && end_.sequence == jitter_.next_sequence(); }
    double jitter_buffer_ms() const noexcept { return frame_duration(rate(), jitter_.buffered_frames()).count(); }
    double playout_buffer_ms(std::size_t frames) const noexcept { return frame_duration(output_.bandwidth, frames).count(); }
    double buffered_ms(std::size_t playout_frames) const noexcept { return jitter_buffer_ms() + playout_buffer_ms(playout_frames); }
    double queue_adjusted_level_ms() const noexcept { return buffered_ms(slot_.available()) + histogram_.queue_delay_ms(); }
    std::size_t priming_frames(double target) const noexcept
    {
        return std::max(frames_ceil_from_ms(rate(), std::max(target, static_cast<double>(engine_duration_.count()))),
                        resampler_.required_input(block_frames_, asrc_.scale()));
    }

    NetRx &receiver_;
    PlaybackSlot &slot_;
    const PortSpec output_;
    const std::chrono::milliseconds engine_duration_;
    const std::size_t block_frames_;
    RxScratch &scratch_;
    JitterBuffer jitter_;
    Histogram histogram_;
    // A whole network packet can overshoot the startup target by tens of milliseconds.
    AsrcController asrc_{0.8, 0.05};
    SincResampler resampler_;
    NetDecoder decoder_;
    RxStats stats_;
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

} // namespace aereborn

#endif
