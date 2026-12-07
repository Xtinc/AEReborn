#include "net_service.h"
#include "audio_plugins.h"
#include "graph_service.h"
#include "core/sinc_resampler.h"
#include "net/jitter_buffer.h"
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

namespace
{

using asio::ip::udp;
using std::chrono::milliseconds;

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

// Only the NetIO worker uses these blocks. Sessions keep their own resampling state and queues.
struct RxScratch
{
    void prepare(const NetRx &receiver)
    {
        if (packet_capacity)
            return;
        const auto capacity = receiver.packet_capacity();
        decoded.resize(net_max_channels, net_max_packet_frames);
        mapped.resize(receiver.spec().channels, net_max_packet_frames);
        converted.resize(receiver.spec().channels, capacity);
        packet_capacity = capacity;
    }

    std::size_t packet_capacity = 0;
    Buffer decoded;
    Buffer mapped;
    Buffer converted;
};

class SourceSession
{
  public:
    SourceSession(SourceKey key, NetRx &receiver, RxScratch &scratch, std::size_t slot, BlockPeriod period,
                  milliseconds poll_interval, bool muted)
        : key(key), receiver_(receiver), slot_(receiver.slot(slot)), output_(receiver.spec()),
          engine_duration_(static_cast<std::uint32_t>(period)),
          poll_interval_(poll_interval), block_frames_(max_block_frames(output_.bandwidth, period)),
          refill_frames_(receiver.refill_frames()),
          scratch_(scratch), muted_(muted)
    {
    }

    bool receive(const AudioPacket &packet, NetTimePoint now);
    bool receive_eos(std::uint32_t end_sequence, NetTimePoint now) noexcept;
    void pump(NetTimePoint now, bool from_poll) noexcept;
    void set_muted(bool muted, NetTimePoint now) noexcept;
    bool standby() const noexcept { return phase_ == Phase::Standby; }
    NetTimePoint last_arrival() const noexcept { return last_arrival_; }
    NetTimePoint idle_deadline() const noexcept { return last_arrival_ + net_idle_timeout; }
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
    void enter_standby() noexcept;
    void restart_playout(NetTimePoint now) noexcept;
    void rebuffer(NetTimePoint now) noexcept;
    void trim(NetTimePoint now) noexcept;
    bool advance_draining(NetTimePoint now) noexcept;
    bool try_start_playing(NetTimePoint now) noexcept;
    bool handle_missing_or_empty(JitterBuffer::Next next, NetTimePoint now, bool from_poll) noexcept;
    void write_pcm(const AudioPacket &packet) noexcept;
    void write_conceal(std::size_t src_frames) noexcept;
    void resample(IFBlock input) noexcept;
    bool missing() const noexcept { return missing_since_ != NetTimePoint{}; }
    bool silence_timed_out(NetTimePoint now) const noexcept
    {
        return now - last_arrival_ >= from_ms(net_standby_delay_ms(packet_ms_));
    }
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
    const milliseconds poll_interval_;
    const std::size_t block_frames_;
    const std::size_t refill_frames_;
    RxScratch &scratch_;
    JitterBuffer jitter_;
    JitterStats timing_;
    // A whole network packet can overshoot the startup target by tens of milliseconds.
    AsrcController asrc_{0.9, 0.20};
    SincResampler resampler_;
    std::array<float, net_max_channels> last_sample_{};
    RxStats stats_;
    BandWidth rate_ = BandWidth::Unknown;
    std::size_t channels_ = 0;
    std::size_t packet_frames_ = 0;
    double packet_ms_ = 0.0;
    NetTimePoint last_arrival_{};
    NetTimePoint priming_deadline_{};
    NetTimePoint missing_since_{};
    std::uint32_t highest_sequence_ = 0;
    EndMarker end_;
    std::size_t last_seen_underrun_ = 0;
    bool initial_ = true;
    bool muted_ = false;
    bool high_ = false;
    Phase phase_ = Phase::Standby;
};

void SourceSession::enter_standby() noexcept
{
    slot_.close();
    jitter_.reset(0);
    end_ = {};
    phase_ = Phase::Standby;
}

void SourceSession::restart_playout(NetTimePoint now) noexcept
{
    slot_.close();
    resampler_.reset();
    asrc_.reset_filter();
    last_sample_.fill(0.0f);
    missing_since_ = {};
    phase_ = Phase::Priming;
    priming_deadline_ = now + std::max(NetClock::duration(engine_duration_), from_ms(timing_.target_ms()));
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
    JitterBuffer jitter(rate, channels, packet.frames);
    resampler_.prepare(output_.channels, rate, output_.bandwidth, max_asrc_correction);
    if (rate_ == BandWidth::Unknown)
        slot_.reset_underrun();
    jitter_ = std::move(jitter);
    rate_ = rate;
    channels_ = channels;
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
        pump(now, false);
    }
}

SourceSession::Admission SourceSession::admit_packet(
    std::uint32_t sequence, NetTimePoint now, bool sequence_restart) const noexcept
{
    // A source coming out of standby establishes a new playout cursor, including sequence zero.
    if (standby() || sequence_restart || (phase_ != Phase::Draining && silence_timed_out(now)))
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
    const bool format_changed = packet.header.rate != rate_ || packet.header.channels != channels_;
    if (format_changed)
    {
        // A reordered packet in the previous format must not roll back a live format change.
        if (reordered)
            return false;
        configure_format(packet);
    }
    else
        jitter_.ensure_capacity(rate_, packet.frames);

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
    if (phase_ == Phase::Playing && !muted_ && !reordered && !missing() && slot_.status().online)
        update_asrc(packet, now);

    jitter_.push(packet);
    last_arrival_ = now;
    if (!draining)
        trim(now);
    pump(now, false);
    return true;
}

bool SourceSession::receive_eos(std::uint32_t end_sequence, NetTimePoint now) noexcept
{
    const auto distance = end_sequence - highest_sequence_;
    if (standby() || !distance || distance > JitterBuffer::slots ||
        (end_.received && !net_sequence_before(end_.sequence, end_sequence)) ||
        (phase_ == Phase::Draining && end_sequence == jitter_.next_sequence()))
        return false;
    if (muted_)
        enter_standby();
    else
    {
        end_ = {end_sequence, true};
        pump(now, false);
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
            jitter_.front(oldest);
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
    if (!slot_.status().online && jitter_buffer_ms() <= keep + packet_ms_)
        return; // Keep a whole packet of headroom when the priming target is at the cap.
    rebuffer(now);
    while (jitter_buffer_ms() > keep)
    {
        jitter_.advance();
        jitter_.skip_gap();
        ++stats_.overflow;
    }
}

void SourceSession::resample(IFBlock input) noexcept
{
    const auto output = scratch_.converted.block(scratch_.packet_capacity);
    const auto count = resampler_.process(input, output, asrc_.scale());
    assert(count.consumed == input.frames());
    const auto written = slot_.write(output.subblock(0, count.produced));
    assert(written == count.produced);
    (void)written;
}

void SourceSession::write_pcm(const AudioPacket &packet) noexcept
{
    const auto frames = packet.frames;
    const auto decoded = scratch_.decoded.block(frames);
    const OFBlock input(decoded.channel(0), channels_, frames, net_max_packet_frames);
    decode_pcm({packet.pcm.data(), {rate_, channels_, SampleFormat::S16LE}, frames}, input);
    IFBlock samples = input;
    if (channels_ != output_.channels)
    {
        const auto mapped = scratch_.mapped.block(frames);
        constexpr float mono[] = {1.0f, 1.0f};
        constexpr float stereo[] = {0.5f, 0.5f};
        apply_channel_map(input, mapped, {channels_ == 1 ? mono : stereo, 2});
        samples = mapped;
    }
    for (std::size_t ch = 0; ch < output_.channels; ++ch)
        last_sample_[ch] = samples.channel(ch)[frames - 1];
    resample(samples);
}

void SourceSession::write_conceal(std::size_t src_frames) noexcept
{
    const auto fade_frames = std::min(src_frames, frames_ceil_from_ms(rate_, net_fade_ms));
    const auto chunk_frames = net_max_frames(rate_);
    for (std::size_t offset = 0; offset < src_frames;)
    {
        const auto frames = std::min(chunk_frames, src_frames - offset);
        const auto block = scratch_.mapped.block(frames);
        block.clear();
        if (!offset)
            for (std::size_t ch = 0; ch < output_.channels; ++ch)
                for (std::size_t frame = 0; frame < fade_frames; ++frame)
                    block.channel(ch)[frame] = last_sample_[ch] * static_cast<float>(fade_frames - frame - 1) /
                                               static_cast<float>(fade_frames);
        resample(block);
        offset += frames;
    }
    last_sample_.fill(0.0f);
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
    if (jitter_.contiguous_frames() < ready)
    {
        const bool finish_short = end_.received && (jitter_.complete_until(end_.sequence) || now >= priming_deadline_);
        if (!finish_short && (now < priming_deadline_ || jitter_.buffered_frames() < ready))
            return false;
        jitter_.skip_gap();
    }
    phase_ = Phase::Playing;
    initial_ = false;
    last_seen_underrun_ = slot_.underrun_frames();
    return true;
}

bool SourceSession::handle_missing_or_empty(JitterBuffer::Next next, NetTimePoint now,
                                            bool from_poll) noexcept
{
    const auto available = slot_.available();
    if (available >= block_frames_)
        return false;
    const auto underruns = slot_.underrun_frames();
    const bool underran = underruns != last_seen_underrun_;
    const auto last_tick = receiver_.last_tick();
    const auto lead = from_poll ? NetClock::duration(poll_interval_) : from_ms(net_floor_margin_ms);
    if (!underran && (last_tick == NetTimePoint{} || now + lead < last_tick + engine_duration_))
        return false;
    if (next == JitterBuffer::Next::Empty)
    {
        if (end_.received)
        {
            write_conceal(frames_ceil_from_ms(rate_, net_fade_ms));
            jitter_.reset(end_.sequence);
            return false;
        }
        if (!underran && now - last_arrival_ < from_ms(packet_ms_ + net_floor_margin_ms))
            return false;
    }
    if (!missing())
        missing_since_ = now;
    else if (now - missing_since_ >= from_ms(net_rebuffer_delay_ms(packet_ms_)))
    {
        rebuffer(now);
        return false;
    }

    last_seen_underrun_ = underruns;
    if (next == JitterBuffer::Next::Missing)
    {
        jitter_.advance();
        write_conceal(packet_frames_);
        return true;
    }
    const auto needed = resampler_.required_input(block_frames_ - available, asrc_.scale());
    write_conceal(std::max<std::size_t>(1, needed));
    return false;
}

void SourceSession::pump(NetTimePoint now, bool from_poll) noexcept
{
    if (standby())
        return;
    if (from_poll)
        timing_.advance_target(now, packet_ms_, engine_duration_.count());

    if (phase_ == Phase::Draining)
    {
        if (!advance_draining(now))
            return;
    }
    else if (!end_.received && silence_timed_out(now) && !slot_.available())
    {
        enter_standby();
        return;
    }
    if (muted_)
        return;
    if (phase_ == Phase::Priming && !try_start_playing(now))
        return;

    // The slot reserves room for a full packet beyond its refill threshold.
    while (!reached_eos() && slot_.available() < refill_frames_)
    {
        AudioPacket packet;
        const auto next = jitter_.front(packet);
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
            write_pcm(packet);
            jitter_.advance();
            missing_since_ = {};
            last_seen_underrun_ = slot_.underrun_frames();
            continue;
        }
        if (!handle_missing_or_empty(next, now, from_poll))
            break;
    }
    if (phase_ != Phase::Playing)
        return;

    if (reached_eos())
    {
        // Drain the resampler history with the last packet before releasing the slot.
        const auto tail = scratch_.mapped.block(resampler_.tail_frames());
        tail.clear();
        resample(tail);
        slot_.begin_drain(high_);
        end_ = {};
        phase_ = Phase::Draining;
    }
    else if (!slot_.status().online && slot_.available() >= block_frames_)
        slot_.open(high_);
}

SourceSnapshot SourceSession::snapshot(NetTimePoint now) const noexcept
{
    constexpr const char *names[] = {"priming", "playing", "draining", "standby"};
    const auto jitter_buffer = jitter_buffer_ms();
    const auto playout_buffer = playout_buffer_ms();
    return {key, names[static_cast<unsigned>(phase_)], high_, muted_, rate_, channels_, timing_.target_ms(), jitter_buffer,
            playout_buffer, asrc_.clock_ppm(), asrc_.drift_ppm(), timing_.jitter_ms(), timing_.peak_ms(now),
            slot_.underrun_frames(), stats_};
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

// A synchronous control command borrows its caller's stack until the socket worker replies.
// This keeps noexcept lifecycle calls (stop/unbind) heap-free so asio::post cannot throw bad_alloc.
// ASIO releases the posted operation before calling its handler.
struct CommandStorage
{
    alignas(std::max_align_t) std::array<unsigned char, 1024> bytes;
    bool in_use = false;
};

template <class T> class CommandAllocator
{
  public:
    using value_type = T;
    explicit CommandAllocator(CommandStorage &storage) noexcept : storage_(&storage) {}
    template <class U> CommandAllocator(CommandAllocator<U> other) noexcept : storage_(other.storage_) {}

    T *allocate(std::size_t count)
    {
        if (alignof(T) <= alignof(std::max_align_t) && count <= storage_->bytes.size() / sizeof(T) && !storage_->in_use)
        {
            storage_->in_use = true;
            return reinterpret_cast<T *>(storage_->bytes.data());
        }
        return std::allocator<T>{}.allocate(count);
    }
    void deallocate(T *data, std::size_t count) noexcept
    {
        if (static_cast<void *>(data) == storage_->bytes.data())
            storage_->in_use = false;
        else
            std::allocator<T>{}.deallocate(data, count);
    }

  private:
    template <class> friend class CommandAllocator;
    CommandStorage *storage_;
};

} // namespace

template <class Fn> void NetService::sync(Fn &&fn)
{
    if (!worker_.joinable())
    {
        fn(); // The control thread owns the bindings once NetIO has joined.
        return;
    }
    CommandStorage storage;
    std::mutex mutex;
    std::condition_variable ready;
    std::exception_ptr error;
    bool complete = false;
    std::unique_lock<std::mutex> lock(mutex);
    asio::post(io_, asio::bind_allocator(CommandAllocator<unsigned char>(storage), [&] {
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
    virtual NetTimePoint service(NetTimePoint now) noexcept = 0;
    virtual NetTimePoint next_wakeup() const noexcept = 0;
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
        service_.sync([this] { close_endpoint(); });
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
    TxBinding(NetService &service, std::uint8_t token, PortSpec spec)
        : EndpointBinding(service, token), spec_(spec), period_(net_packet_period(spec, service.period_)),
          interval_(static_cast<std::uint32_t>(period_))
    {
    }

    void start() override
    {
        service_.sync([this] {
            if (state_ != State::Offline)
                return;
            if (destinations_.empty())
                state_ = State::Idle;
            else
                activate(State::Offline);
        });
    }

    void add(Target target)
    {
        service_.sync([&] {
            if (std::find(destinations_.begin(), destinations_.end(), target) != destinations_.end())
                throw Error(RetCode::DUPLICATE);
            destinations_.push_back(target);
            if (state_ == State::Idle)
            {
                try
                {
                    activate(State::Idle);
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
                if (state_ != State::Offline)
                    deactivate(State::Idle, now);
                destinations_.clear();
                return;
            }
            if (state_ == State::Streaming)
                send_datagram(now, 0, {&*entry, 1});
            destinations_.erase(entry);
        });
    }
    void set_high(bool high) noexcept { high_.store(high, std::memory_order_release); }

    NetTimePoint service(NetTimePoint now) noexcept override;
    NetTimePoint next_wakeup() const noexcept override { return next_wakeup_; }
    void inspect(DiagWriter &out) const override;

  private:
    enum class State { Offline, Idle, Waiting, Streaming };

    void claim_token() override
    {
        if (service_.send_tokens_.test(token_))
            throw Error(RetCode::BUSY);
        service_.send_tokens_.set(token_);
    }
    void release_token() noexcept override { service_.send_tokens_.reset(token_); }

    void activate(State rollback_state)
    {
        endpoint_->open();
        state_ = State::Waiting;
        next_packet_at_ = NetTimePoint::max();
        next_wakeup_ = NetClock::now() + service_.poll_interval_;
        try
        {
            service_.rearm_timer();
        }
        catch (...)
        {
            endpoint_->close();
            state_ = rollback_state;
            next_wakeup_ = NetTimePoint::max();
            throw;
        }
    }
    void deactivate(State next_state, NetTimePoint now) noexcept
    {
        end_stream(now);
        if (state_ == State::Waiting)
            endpoint_->close();
        state_ = next_state;
        next_packet_at_ = NetTimePoint::max();
        next_wakeup_ = NetTimePoint::max();
        service_.cancel_if_idle();
    }
    void close_endpoint() noexcept override
    {
        if (state_ != State::Offline)
            deactivate(State::Offline, NetClock::now());
    }

    void send_datagram(NetTimePoint now, std::size_t payload_bytes, View<const Target> targets) noexcept;
    void send_pcm(NetTimePoint now, std::size_t frames) noexcept;
    void end_stream(NetTimePoint now) noexcept
    {
        if (state_ != State::Streaming)
            return;
        send_datagram(now, 0, {destinations_.data(), destinations_.size()});
        state_ = State::Waiting;
        next_packet_at_ = NetTimePoint::max();
    }

    const PortSpec spec_;
    const BlockPeriod period_;
    const milliseconds interval_;
    std::vector<Target> destinations_;
    NetTimePoint next_packet_at_ = NetTimePoint::max();
    NetTimePoint next_wakeup_ = NetTimePoint::max();
    std::uint64_t packet_index_ = 0;
    std::uint64_t packets_sent_ = 0;
    std::uint64_t send_errors_ = 0;
    std::atomic<bool> high_{false};
    State state_ = State::Offline;
};

void NetService::TxBinding::send_datagram(NetTimePoint now, std::size_t payload_bytes,
                                          View<const Target> targets) noexcept
{
    const auto timestamp = std::chrono::duration_cast<milliseconds>(now.time_since_epoch()).count();
    const auto high = high_.load(std::memory_order_acquire);
    auto *packet = service_.tx_buffer_.data();
    encode_net_header(packet, {token_, 0, static_cast<std::uint8_t>(spec_.channels), spec_.bandwidth,
                               static_cast<std::uint32_t>(packet_index_), service_.session_ip_,
                               static_cast<std::uint64_t>(timestamp), high});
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

void NetService::TxBinding::send_pcm(NetTimePoint now, std::size_t frames) noexcept
{
    const auto samples = service_.tx_sample_block(spec_.channels, frames);
    const auto read = endpoint_->read(samples);
    samples.subblock(read, frames - read).clear();
    const auto payload_bytes = frames * spec_.channels * sample_bytes(SampleFormat::S16LE);
    encode_pcm(samples, {service_.tx_buffer_.data() + net_header_size,
                         {spec_.bandwidth, spec_.channels, SampleFormat::S16LE}, frames});
    send_datagram(now, payload_bytes, {destinations_.data(), destinations_.size()});
}

NetTimePoint NetService::TxBinding::service(NetTimePoint now) noexcept
{
    if (state_ != State::Waiting && state_ != State::Streaming)
        return NetTimePoint::max();

    // Bound work in one wakeup so incoming datagrams and other senders get serviced.
    constexpr unsigned max_batch = 32;
    for (unsigned batch = 0; batch < max_batch; ++batch)
    {
        if (next_packet_at_ != NetTimePoint::max() && next_packet_at_ > now)
            break;

        const auto frames = block_frames(spec_.bandwidth, period_, packet_index_);
        const auto active = endpoint_->input_active();
        const auto available = endpoint_->available();
        const bool tail = available < frames;
        if (!available || (tail && active))
        {
            next_packet_at_ = NetTimePoint::max();
            break;
        }

        next_packet_at_ = next_packet_at_ == NetTimePoint::max() ? now + interval_ : next_packet_at_ + interval_;
        send_pcm(now, frames);
        ++packet_index_;
        state_ = State::Streaming;

        if (tail)
            break;
    }
    if (state_ == State::Streaming && !endpoint_->input_active() && !endpoint_->available())
        end_stream(now);

    if (next_packet_at_ != NetTimePoint::max())
        next_wakeup_ = next_packet_at_;
    else
    {
        const auto wait =
            state_ == State::Streaming ? std::min(interval_, service_.poll_interval_) : service_.poll_interval_;
        next_wakeup_ = now + wait;
    }
    return next_wakeup_;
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
            scratch_.prepare(*endpoint_);
            online_ = true;
        });
    }
    bool online() const noexcept { return online_; }
    bool receive_datagram(View<const std::uint8_t> datagram, std::uint32_t gateway_ip, NetTimePoint now);
    NetTimePoint service(NetTimePoint now) noexcept override;
    NetTimePoint next_wakeup() const noexcept override;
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
        poll_at_ = NetTimePoint::max();
        service_.cancel_if_idle();
    }

    RxScratch scratch_;
    std::array<std::unique_ptr<SourceSession>, NetRx::slot_count> sessions_;
    std::vector<MuteRule> mute_rules_;
    NetTimePoint poll_at_ = NetTimePoint::max();
    std::uint64_t unsupported_ = 0;
    std::uint64_t invalid_ = 0;
    std::uint64_t source_drops_ = 0;
    bool online_ = false;
};

bool NetService::RxBinding::receive_datagram(View<const std::uint8_t> datagram, std::uint32_t gateway_ip,
                                             NetTimePoint now)
{
    AudioPacket packet;
    const auto parsed = parse_net_packet(datagram, packet);
    switch (parsed)
    {
    case ParseResult::Invalid:
        ++invalid_;
        return false;
    case ParseResult::UnsupportedCodec:
        ++unsupported_;
        return false;
    case ParseResult::Pcm:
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

    if (target)
    {
        const bool accepted =
            eos ? target->receive_eos(packet.header.sequence, now) : target->receive(packet, now);
        if (!accepted)
            return false;
    }
    else
    {
        if (eos)
            return false;
        if (available == sessions_.size())
            available = standby_slot;
        if (available == sessions_.size())
        {
            ++source_drops_;
            return false;
        }
        auto session = std::make_unique<SourceSession>(source, *endpoint_, scratch_, available, service_.period_,
                                                       service_.poll_interval_, is_muted(source));
        session->receive(packet, now);
        target = session.get();
        sessions_[available] = std::move(session);
    }

    if (target->standby() || poll_at_ != NetTimePoint::max())
        return false;
    poll_at_ = now + service_.poll_interval_;
    return true;
}

NetTimePoint NetService::RxBinding::service(NetTimePoint now) noexcept
{
    if (!online_)
        return NetTimePoint::max();

    const bool poll_due = poll_at_ <= now;
    bool any_active = false;
    auto next_idle = NetTimePoint::max();
    for (auto &session : sessions_)
    {
        if (!session)
            continue;
        if (poll_due)
            session->pump(now, true);
        if (session->standby())
        {
            if (now >= session->idle_deadline())
                session.reset();
            else
                next_idle = std::min(next_idle, session->idle_deadline());
        }
        else
            any_active = true;
    }

    if (any_active)
    {
        if (poll_at_ == NetTimePoint::max())
            poll_at_ = now + service_.poll_interval_;
        else if (poll_at_ <= now)
            poll_at_ += ((now - poll_at_) / service_.poll_interval_ + 1) * service_.poll_interval_;
    }
    else
        poll_at_ = NetTimePoint::max();

    return std::min(poll_at_, next_idle);
}

NetTimePoint NetService::RxBinding::next_wakeup() const noexcept
{
    if (!online_)
        return NetTimePoint::max();
    auto next = poll_at_;
    for (const auto &session : sessions_)
        if (session && session->standby())
            next = std::min(next, session->idle_deadline());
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
        if (muted != (rule != mute_rules_.end()))
        {
            if (muted)
                mute_rules_.push_back(selector);
            else
                mute_rules_.erase(rule);
            const auto now = NetClock::now();
            bool any_active = false;
            for (auto &session : sessions_)
                if (session)
                {
                    session->set_muted(is_muted(session->key), now);
                    any_active |= !session->standby();
                }
            if (!any_active)
                poll_at_ = NetTimePoint::max();
            else if (poll_at_ == NetTimePoint::max())
                poll_at_ = now + service_.poll_interval_;
            service_.rearm_timer();
        }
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
      poll_interval_(net_poll_interval(period))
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
        configure_audio_thread("ae-netio", AUDIO_THREAD_PRIO_BG_IO);
        while (!io_.stopped())
        {
            try
            {
                // A failed receive handler leaves the socket ready to rearm here.
                if (!receive_pending_)
                    start_receive();
                rearm_timer();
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
        const auto wake = !error && route_datagram(size);
        if (error)
            ++receive_errors_;
        start_receive();
        if (wake)
            rearm_timer();
    });
    receive_pending_ = true;
}

bool NetService::route_datagram(std::size_t size)
{
    if (size <= net_recv_token_offset)
        return false;
    auto *binding = receivers_by_token_[rx_buffer_[net_recv_token_offset]];
    if (!binding || !binding->online())
        return false;

    return binding->receive_datagram({rx_buffer_.data(), size}, peer_.address().to_v4().to_uint(), NetClock::now());
}

void NetService::cancel_timer() noexcept
{
    if (timer_at_ == NetTimePoint::max())
        return;
    ++timer_generation_;
    timer_.cancel();
    timer_at_ = NetTimePoint::max();
}

void NetService::cancel_if_idle() noexcept
{
    if (io_.stopped() || timer_at_ == NetTimePoint::max())
        return;
    for (const auto *binding : bindings_)
        if (binding->next_wakeup() != NetTimePoint::max())
            return;
    cancel_timer();
}

void NetService::arm_timer(NetTimePoint next)
{
    if (io_.stopped())
        return;
    if (next == NetTimePoint::max())
    {
        cancel_timer();
        return;
    }
    if (timer_at_ <= next)
        return;

    const auto generation = ++timer_generation_;
    timer_.expires_at(next);
    timer_at_ = NetTimePoint::max();
    timer_.async_wait([this, generation](const asio::error_code &error) {
        if (error || generation != timer_generation_)
            return;
        timer_at_ = NetTimePoint::max();
        const auto now = NetClock::now();
        auto earliest = NetTimePoint::max();
        for (auto *binding : bindings_)
            earliest = std::min(earliest, binding->service(now));
        arm_timer(earliest);
    });
    timer_at_ = next;
}

void NetService::rearm_timer()
{
    if (io_.stopped())
        return;
    auto earliest = NetTimePoint::max();
    for (const auto *binding : bindings_)
        earliest = std::min(earliest, binding->next_wakeup());
    arm_timer(earliest);
}

void NetService::require_configuration(std::uint16_t port, const std::string &session_ip) const
{
    const auto ip = parse_unicast_address(session_ip).to_uint();
    if ((port != 0 && port != listen_port_) || ip != session_ip_)
        throw Error(RetCode::BUSY);
}

NodeId NetService::create_tx(GraphService &graph, std::uint8_t token, PortSpec spec)
{
    auto binding = std::make_shared<TxBinding>(*this, token, spec);
    return graph.add_endpoint(std::make_unique<NetTx>(spec), std::move(binding));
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
