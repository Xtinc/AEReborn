#ifndef AEREBORN_NET_RX_SESSION_H
#define AEREBORN_NET_RX_SESSION_H

#include "jitter.h"
#include "net_codec.h"
#include "core/sinc_resampler.h"
#include "net_nodes.h"
#include "wsola.h"
#include <cstdint>

namespace aereborn
{

// Only the NetIO worker borrows these blocks. Sessions own their queues and resampling state.
struct RxScratch
{
    void prepare(std::size_t capacity);

    Buffer decoded;
    Buffer mapped;
    Buffer converted;
};

struct RxStats
{
    std::uint64_t overflow = 0;
    std::uint64_t concealed = 0;
    std::uint64_t rebuffers = 0;
    std::uint64_t expansions = 0;
    std::uint64_t compressions = 0;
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
    std::uint64_t underruns;
    RxStats stats;
};

class SourceSession
{
  public:
    SourceSession(SourceKey key, NetRx &receiver, RxScratch &scratch, std::size_t slot, BlockPeriod period, bool muted)
        : key(key), receiver_(receiver), slot_(receiver.slot(slot)), output_(receiver.spec()),
          engine_duration_(static_cast<std::uint32_t>(period)),
          block_frames_(max_block_frames(output_.bandwidth, period)),
          pipeline_(receiver, slot_, scratch), muted_(muted)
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

    class PlayoutPipeline
    {
      public:
        PlayoutPipeline(NetRx &receiver, PlaybackSlot &slot, RxScratch &scratch) noexcept
            : receiver_(receiver), slot_(slot), output_(receiver.spec()), scratch_(scratch)
        {
        }

        void configure(NetCodec codec, BandWidth input_rate, std::size_t channels, double max_asrc_offset);
        void reset() noexcept;
        void reset_resampler() noexcept { resampler_.reset(); }
        void break_history() noexcept { wsola_.break_history(); }
        void arm_fade_in() noexcept;
        void flush_pending_input() noexcept { wsola_.flush(); }
        void flush_tail(double asrc_scale) noexcept;
        void drain_one_chunk(double asrc_scale) noexcept;
        bool push_audio(View<const std::uint8_t> payload, std::size_t packet_frames,
                        double asrc_scale, RxStats &stats) noexcept;
        void conceal(std::size_t frames, View<const std::uint8_t> lookahead, NetDecoder::Loss loss,
                     double asrc_scale, RxStats &stats) noexcept;

        void set_wsola_mode(WsolaTimeScaler::Mode mode) noexcept { wsola_mode_ = mode; }
        WsolaTimeScaler::Mode wsola_mode() const noexcept { return wsola_mode_; }
        bool wsola_idle() const noexcept
        {
            return wsola_mode_ == WsolaTimeScaler::Mode::Bypass && !wsola_.buffered_frames();
        }
        bool has_pending_output() const noexcept { return wsola_.has_output(); }
        bool has_pending_input() const noexcept { return wsola_.pending_input() != 0; }
        std::size_t buffered_frames() const noexcept { return wsola_.buffered_frames(); }
        std::size_t required_input(std::size_t output_frames, double asrc_scale) const noexcept
        {
            return resampler_.required_input(output_frames, asrc_scale);
        }
        bool matches_format(const PacketHeader &header) const noexcept
        {
            const auto spec = decoder_.spec();
            return header.rate == spec.bandwidth && header.channels == spec.channels && header.codec == decoder_.codec();
        }
        PortSpec spec() const noexcept { return decoder_.spec(); }
        BandWidth rate() const noexcept { return decoder_.spec().bandwidth; }
        NetCodec codec() const noexcept { return decoder_.codec(); }

      private:
        OFBlock decoded_block(std::size_t frames) noexcept
        {
            return scratch_.decoded.block(frames).first_channels(decoder_.spec().channels);
        }
        IFBlock map_channels(IFBlock samples) noexcept;
        void apply_fade_and_resample(IFBlock samples, double asrc_scale) noexcept;
        void emit_decoded(IFBlock samples, double asrc_scale, RxStats &stats) noexcept;
        void resample(IFBlock input, double asrc_scale) noexcept;

        NetRx &receiver_;
        PlaybackSlot &slot_;
        const PortSpec output_;
        RxScratch &scratch_;
        NetDecoder decoder_;
        WsolaTimeScaler wsola_;
        WsolaTimeScaler::Mode wsola_mode_ = WsolaTimeScaler::Mode::Bypass;
        SincResampler resampler_;
        std::size_t stretch_wait_ = 0;
        std::size_t pending_plc_frames_ = 0;
        std::size_t fade_in_pos_ = 0;
        std::size_t fade_in_total_ = 0;
    };

    Admission admit_packet(std::uint32_t sequence, NetTimePoint now, bool sequence_restart) const noexcept;
    void configure_format(const AudioPacket &packet);
    void update_asrc(const AudioPacket &packet, NetTimePoint now) noexcept;
    void reset_processing() noexcept;
    void enter_standby() noexcept;
    void restart_playout(NetTimePoint now) noexcept;
    void rebuffer(NetTimePoint now) noexcept;
    void trim() noexcept;
    bool advance_draining(NetTimePoint now) noexcept;
    bool try_start_playing(NetTimePoint now) noexcept;
    bool handle_missing_or_empty(JitterBuffer::Next next, NetTimePoint now) noexcept;
    void update_wsola_mode() noexcept;
    void conceal(std::size_t frames, View<const std::uint8_t> lookahead = {},
                 NetDecoder::Loss loss = NetDecoder::Loss::Confirmed) noexcept;
    BandWidth rate() const noexcept { return pipeline_.rate(); }
    bool missing() const noexcept { return missing_since_ != NetTimePoint{}; }
    NetTimePoint silence_deadline() const noexcept
    {
        return last_arrival_ + net_duration_from_ms(net_standby_delay_ms(packet_ms_, engine_duration_.count()));
    }
    bool reached_eos() const noexcept { return end_.received && end_.sequence == jitter_.next_sequence(); }
    double jitter_buffer_ms() const noexcept { return frame_duration(rate(), jitter_.buffered_frames()).count(); }
    double queued_ms() const noexcept
    {
        return frame_duration(rate(), jitter_.buffered_frames() + pipeline_.buffered_frames()).count();
    }
    double playout_buffer_ms(std::size_t frames) const noexcept { return frame_duration(output_.bandwidth, frames).count(); }
    double buffered_ms(std::size_t playout_frames) const noexcept
    {
        return queued_ms() + playout_buffer_ms(playout_frames);
    }
    std::size_t priming_frames() const noexcept
    {
        // Muted sources keep the adaptive target ready even before first playout.
        const double engine_ms = engine_duration_.count();
        const double target = initial_ && !muted_ ? Histogram::floor_ms(packet_ms_, engine_ms) : histogram_.target_ms();
        return std::max(frames_ceil_from_ms(rate(), std::max(target, engine_ms)),
                        pipeline_.required_input(block_frames_, asrc_.scale()));
    }

    NetRx &receiver_;
    PlaybackSlot &slot_;
    const PortSpec output_;
    const std::chrono::milliseconds engine_duration_;
    const std::size_t block_frames_;
    JitterBuffer jitter_;
    Histogram histogram_;
    // A whole network packet can overshoot the startup target by tens of milliseconds.
    AsrcController asrc_{0.8, 0.05, net_asrc_max_ppm};
    PlayoutPipeline pipeline_;
    RxStats stats_;
    std::size_t packet_frames_ = 0;
    std::size_t playout_packet_frames_ = 0;
    double packet_ms_ = 0.0;
    NetTimePoint last_arrival_{};
    NetTimePoint playout_deadline_ = NetTimePoint::max();
    NetTimePoint missing_since_{};
    std::uint32_t highest_sequence_ = 0;
    EndMarker end_;
    bool initial_ = true;
    bool muted_ = false;
    bool high_ = false;
    bool recovery_pending_ = false;
    Phase phase_ = Phase::Standby;
};

} // namespace aereborn

#endif
