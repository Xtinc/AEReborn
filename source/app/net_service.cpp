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
#include <cmath>
#include <condition_variable>
#include <exception>
#include <memory>
#include <mutex>
#include <utility>

namespace aereborn
{
namespace
{

using namespace net;
using asio::ip::udp;

asio::ip::address_v4 parse_address(const std::string &ip)
{
    asio::error_code error;
    const auto address = asio::ip::make_address_v4(ip, error);
    if (error || ip.find('\0') != std::string::npos || address.is_unspecified() || address.is_multicast() ||
        address == asio::ip::address_v4::broadcast())
        throw Error(RetCode::EPARAM);
    return address;
}

std::uint16_t checked_port(std::uint16_t port)
{
    if (!port)
        throw Error(RetCode::EPARAM);
    return port;
}

std::size_t frames_for_ms(double ms, BandWidth rate) noexcept
{
    return static_cast<std::size_t>(std::ceil(ms * static_cast<std::uint32_t>(rate) / 1000.0));
}

struct RxStats
{
    std::uint64_t received = 0;
    std::uint64_t lost = 0;
    std::uint64_t reordered = 0;
    std::uint64_t late = 0;
    std::uint64_t duplicates = 0;
    std::uint64_t dropped = 0;
};

struct SourceSnapshot
{
    SourceUUID id;
    const char *phase;
    bool high;
    bool muted;
    BandWidth rate;
    std::size_t channels;
    double target;
    double jitter_buffer;
    double playout_buffer;
    double drift;
    double jitter;
    double peak;
    RxStats stats;
};

class Session
{
  public:
    Session(SourceUUID id, NetRx &receiver, std::size_t slot, BlockPeriod period, bool muted)
        : id(id), slot_(receiver.slot(slot)), output_(receiver.spec()), engine_ms_(static_cast<std::uint32_t>(period)),
          poll_interval_(as_duration(std::max(1.0, std::min(5.0, engine_ms_ / 2.0)))),
          block_frames_(max_block_frames(output_.bandwidth, period)), refill_frames_(receiver.refill_frames()),
          packet_capacity_(receiver.packet_capacity()), muted_(muted)
    {
        decoded_.resize(max_channels, max_packet_frames);
        mapped_.resize(output_.channels, max_packet_frames);
        converted_.resize(output_.channels, packet_capacity_);
    }

    bool receive(const Packet &packet, TimePoint now);
    void pump(TimePoint now) noexcept;
    void set_muted(bool muted) noexcept;
    bool standby() const noexcept { return phase_ == Phase::Standby; }
    bool expired(TimePoint now) const noexcept { return now - last_arrival_ >= idle_timeout; }
    TimePoint next_service(TimePoint now) const noexcept
    {
        if (standby())
            return last_arrival_ + idle_timeout;
        const auto standby_at = last_arrival_ + standby_delay;
        if (muted_)
            return standby_at;
        if (phase_ == Phase::Priming)
            return priming_deadline_ > now ? std::min(standby_at, priming_deadline_) : standby_at;
        return now + poll_interval_;
    }
    SourceSnapshot snapshot() const noexcept;

    const SourceUUID id;

  private:
    enum class Phase { Priming, Playing, Standby };

    void configure_format(const Packet &packet);
    void reset_playout(TimePoint now) noexcept;
    void trim(TimePoint now) noexcept;
    std::size_t write_pcm(const Packet &packet) noexcept;
    void write_fade() noexcept;
    std::size_t resample(IFBlock input) noexcept;
    double jitter_buffer_ms() const noexcept { return frames_ms(jitter_.buffered_frames(), rate_); }
    double playout_buffer_ms() const noexcept { return frames_ms(slot_.available(), output_.bandwidth); }
    double buffered_ms() const noexcept { return jitter_buffer_ms() + playout_buffer_ms(); }
    double packet_ms() const noexcept { return frames_ms(packet_frames_, rate_); }
    double target_ms() const noexcept { return timing_.target_ms(packet_ms(), engine_ms_); }
    std::size_t priming_frames(double target) const noexcept
    {
        return std::max(frames_for_ms(std::max(target, engine_ms_), rate_),
                        resampler_.required_input(block_frames_, asrc_.scale()));
    }

    PlaybackSlot &slot_;
    const PortSpec output_;
    const double engine_ms_;
    const Clock::duration poll_interval_;
    const std::size_t block_frames_;
    const std::size_t refill_frames_;
    const std::size_t packet_capacity_;
    JitterBuffer jitter_;
    JitterStats timing_;
    AsrcController asrc_;
    SincResampler resampler_;
    Buffer decoded_;
    Buffer mapped_;
    Buffer converted_;
    std::array<float, max_channels> last_sample_{};
    RxStats stats_;
    BandWidth rate_ = BandWidth::Unknown;
    std::size_t channels_ = 0;
    std::size_t packet_frames_ = 0;
    TimePoint last_arrival_{};
    TimePoint next_playout_{};
    TimePoint priming_deadline_{};
    TimePoint missing_since_{};
    std::uint32_t highest_sequence_ = 0;
    bool initial_ = true;
    bool muted_ = false;
    bool high_ = false;
    Phase phase_ = Phase::Standby;
};

void Session::reset_playout(TimePoint now) noexcept
{
    slot_.close();
    resampler_.reset();
    last_sample_.fill(0);
    missing_since_ = {};
    phase_ = Phase::Priming;
    priming_deadline_ = now + as_duration(std::max(target_ms(), engine_ms_));
}

void Session::configure_format(const Packet &packet)
{
    const auto rate = packet.header.rate;
    const auto channels = packet.header.channels;
    JitterBuffer jitter(rate, channels);
    resampler_.prepare(output_.channels, rate, output_.bandwidth, max_asrc_correction);
    jitter_ = std::move(jitter);
    rate_ = rate;
    channels_ = channels;
    timing_ = {};
    asrc_.reset();
    initial_ = true;
}

void Session::set_muted(bool muted) noexcept
{
    if (muted_ == muted)
        return;
    muted_ = muted;
    if (standby())
        return;

    const auto now = Clock::now();
    reset_playout(now);
    if (muted_)
        trim(now);
    else
    {
        jitter_.skip_gap();
        pump(now);
    }
}

bool Session::receive(const Packet &packet, TimePoint now)
{
    const auto sequence = packet.header.sequence;
    const auto silence = now - last_arrival_;
    bool restart = standby() || silence >= standby_delay;
    if (!restart)
    {
        switch (jitter_.classify(sequence))
        {
        case JitterBuffer::Admission::Late:
            ++stats_.late;
            return false;
        case JitterBuffer::Admission::Duplicate:
            ++stats_.duplicates;
            return false;
        case JitterBuffer::Admission::OutsideWindow:
            // A forward jump can start a new window once the old playout budget has elapsed.
            if (silence < as_duration(std::min(max_buffer_ms, JitterBuffer::slots * packet_ms())))
            {
                ++stats_.dropped;
                return false;
            }
            restart = true;
            break;
        case JitterBuffer::Admission::Accept:
            break;
        }
    }

    const bool reordered = !restart && earlier(sequence, highest_sequence_);
    if (packet.header.rate != rate_ || packet.header.channels != channels_)
    {
        // A reordered packet in the previous format must not roll back a live format change.
        if (reordered)
        {
            ++stats_.late;
            return false;
        }
        configure_format(packet);
        restart = true;
    }
    if (reordered)
        ++stats_.reordered;
    else
    {
        highest_sequence_ = sequence;
        packet_frames_ = packet.frames;
    }
    if (restart)
    {
        reset_playout(now);
        jitter_.reset(sequence);
        timing_.break_timing();
    }
    jitter_.push(packet);

    last_arrival_ = now;
    ++stats_.received;
    timing_.observe(now, packet.header.timestamp);
    trim(now);
    pump(now);
    return true;
}

void Session::trim(TimePoint now) noexcept
{
    if (muted_)
    {
        const auto ready = std::max(packet_frames_, priming_frames(target_ms()));
        const auto cap = frames_for_ms(max_buffer_ms, rate_);
        while (jitter_.buffered_frames() > ready)
        {
            jitter_.skip_gap();
            Packet oldest;
            jitter_.front(oldest);
            const auto buffered = jitter_.buffered_frames();
            // Packet sizes can change. Preserve enough frames after removing this packet.
            if (buffered <= cap && buffered - oldest.frames < ready)
                break;
            jitter_.advance();
        }
        return;
    }

    if (buffered_ms() <= max_buffer_ms)
        return;
    const auto keep = std::max({packet_ms(), target_ms(), engine_ms_});
    reset_playout(now);
    asrc_.reset_filter();
    while (jitter_buffer_ms() > keep)
    {
        jitter_.skip_gap();
        jitter_.advance();
        ++stats_.dropped;
    }
    jitter_.skip_gap();
}

std::size_t Session::resample(IFBlock input) noexcept
{
    const auto output = converted_.block(packet_capacity_);
    const auto count = resampler_.process(input, output, asrc_.scale());
    assert(count.consumed == input.frames());
    const auto written = slot_.write(output.subblock(0, count.produced));
    assert(written == count.produced);
    (void)written;
    return count.produced;
}

std::size_t Session::write_pcm(const Packet &packet) noexcept
{
    const auto frames = packet.frames;
    if (high_ != packet.header.high)
    {
        slot_.close();
        high_ = packet.header.high;
    }
    const auto decoded = decoded_.block(frames);
    const OFBlock input(decoded.channel(0), channels_, frames, max_packet_frames);
    decode_pcm({packet.pcm.data(), {rate_, channels_, SampleFormat::S16LE}, frames}, input);
    const auto mapped = mapped_.block(frames);
    IFBlock samples = input;
    if (channels_ != output_.channels)
    {
        constexpr float mono[] = {1.0f, 1.0f};
        constexpr float stereo[] = {0.5f, 0.5f};
        apply_channel_map(input, mapped, {channels_ == 1 ? mono : stereo, 2});
        samples = mapped;
    }
    for (std::size_t ch = 0; ch < output_.channels; ++ch)
        last_sample_[ch] = samples.channel(ch)[frames - 1];
    return resample(samples);
}

void Session::write_fade() noexcept
{
    const auto fade = mapped_.block(packet_frames_);
    for (std::size_t ch = 0; ch < output_.channels; ++ch)
        for (std::size_t frame = 0; frame < packet_frames_; ++frame)
            fade.channel(ch)[frame] =
                last_sample_[ch] * static_cast<float>(packet_frames_ - frame - 1) / static_cast<float>(packet_frames_);
    resample(fade);
}

void Session::pump(TimePoint now) noexcept
{
    if (standby())
        return;
    if (now - last_arrival_ >= standby_delay && !slot_.available())
    {
        slot_.close();
        jitter_.reset(0);
        phase_ = Phase::Standby;
        return;
    }
    if (muted_)
        return;
    if (phase_ == Phase::Priming)
    {
        const auto target = initial_ ? timing_.floor_ms(packet_ms(), engine_ms_) : target_ms();
        const auto ready = priming_frames(target);
        if (jitter_.contiguous_frames() < ready)
        {
            if (now < priming_deadline_ || jitter_.buffered_frames() < ready)
                return;
            // After a full buffering interval, start through any remaining internal holes.
            stats_.lost += jitter_.skip_gap();
        }
        phase_ = Phase::Playing;
        initial_ = false;
        next_playout_ = now;
    }

    // The slot reserves room for a full packet beyond its refill threshold.
    while (slot_.available() < refill_frames_)
    {
        Packet packet;
        const auto next = jitter_.front(packet);
        if (next == JitterBuffer::Next::Packet)
        {
            const auto before = buffered_ms();
            const auto produced = write_pcm(packet);
            jitter_.advance();
            const auto fill = frames_ms(slot_.available(), output_.bandwidth);
            const auto latest = now + as_duration(fill);
            if (missing_since_ != TimePoint{})
            {
                missing_since_ = {};
                next_playout_ = latest;
            }
            else
            {
                // The queue reader advances in graph blocks. Bound the deadline by its fill.
                const auto earliest = now + as_duration(std::max(0.0, fill - engine_ms_));
                const auto deadline = next_playout_ + as_duration(frames_ms(produced, output_.bandwidth));
                next_playout_ = std::max(earliest, std::min(latest, deadline));
                if (slot_.status().online)
                    asrc_.update(frames_for_ms(before, output_.bandwidth),
                                 frames_for_ms(buffered_ms(), output_.bandwidth),
                                 frames_for_ms(target_ms(), output_.bandwidth),
                                 output_.bandwidth, packet.frames, rate_);
            }
            continue;
        }
        if (now < next_playout_ || slot_.available() >= block_frames_)
            break;
        if (missing_since_ == TimePoint{})
        {
            missing_since_ = now;
            write_fade();
        }
        else if (now - missing_since_ >= rebuffer_delay)
        {
            reset_playout(now);
            stats_.lost += jitter_.skip_gap();
            return;
        }
        // A silent sender does not advance its sequence. Count loss only after a newer
        // packet confirms a gap. An empty buffer still gets one short fade and can re-prime.
        if (next == JitterBuffer::Next::Missing)
        {
            ++stats_.lost;
            jitter_.advance();
            next_playout_ += as_duration(packet_ms());
        }
        break;
    }
    if (!slot_.status().online && slot_.available() >= block_frames_)
        slot_.open(high_);
}

SourceSnapshot Session::snapshot() const noexcept
{
    constexpr const char *names[] = {"priming", "playing", "standby"};
    return {id, names[static_cast<unsigned>(phase_)], high_, muted_, rate_, channels_, target_ms(),
            jitter_buffer_ms(), playout_buffer_ms(), asrc_.drift_ppm(), timing_.jitter_ms(), timing_.peak_ms(), stats_};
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
    return {udp::endpoint(parse_address(destination.ip), checked_port(destination.port)), destination.recv_token};
}

bool source_matches(const NetSourceId &selector, const SourceUUID &source) noexcept
{
    return selector.send_token == source.send_token &&
           (selector.session_ip == 0 || selector.session_ip == source.session_ip) &&
           (selector.gateway_ip == 0 || selector.gateway_ip == source.gateway_ip);
}

// A synchronous control command borrows its caller's stack until the socket worker replies.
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

template <class Fn> void NetService::sync(Fn &&fn, bool reschedule)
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
    asio::post(io_, asio::bind_allocator(CommandAllocator<unsigned char>(storage), [&, reschedule] {
        try
        {
            fn();
            if (reschedule)
                schedule();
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

template <class Binding, class Endpoint>
class NetService::EndpointBinding : public NodeBinding
{
  public:
    EndpointBinding(NetService &service, Binding *&registration, std::uint8_t token) noexcept
        : service_(service), token_(token), registration_(registration)
    {
    }

    void bind(Node &node) final
    {
        service_.sync([&] {
            if (registration_)
                throw Error(RetCode::BUSY);
            endpoint_ = &static_cast<Endpoint &>(node);
            registration_ = static_cast<Binding *>(this);
        });
    }
    const Backend *backend() const noexcept final { return nullptr; }
    void start() final {}
    void stop() noexcept final
    {
        service_.sync([this] { stop_online(); }, true);
    }
    void unbind() noexcept final
    {
        if (!endpoint_)
            return;
        service_.sync([this] {
            stop_online();
            registration_ = nullptr;
            endpoint_ = nullptr;
        }, true);
    }

    bool online() const noexcept { return online_; }

  protected:
    virtual void close_endpoint() noexcept = 0;

    NetService &service_;
    const std::uint8_t token_;
    Endpoint *endpoint_ = nullptr;
    bool online_ = false;

  private:
    void stop_online() noexcept
    {
        if (online_)
        {
            close_endpoint();
            online_ = false;
        }
    }

    Binding *&registration_;
};

class NetService::TxBinding final : public EndpointBinding<TxBinding, NetTx>
{
  public:
    TxBinding(NetService &service, std::uint8_t token, PortSpec spec, BlockPeriod period)
        : EndpointBinding(service, service.senders_[token], token), spec_(spec), period_(packet_period(spec, period))
    {
        samples_.resize(spec.channels, max_block_frames(spec.bandwidth, period_));
    }

    void on_started() noexcept override
    {
        service_.sync([&] {
            online_ = true;
            if (!destinations_.empty())
                enable();
        }, true);
    }

    void add(Target target)
    {
        service_.sync([&] {
            if (std::find(destinations_.begin(), destinations_.end(), target) != destinations_.end())
                throw Error(RetCode::DUPLICATE);
            const bool first = destinations_.empty();
            destinations_.push_back(target);
            if (online_ && first)
                enable();
        }, true);
    }
    void remove(const NetDestination &destination)
    {
        const auto all = destination.ip.empty();
        const auto target = all ? Target{} : destination_target(destination);
        service_.sync([&] {
            if (all)
                destinations_.clear();
            else
            {
                const auto entry = std::find(destinations_.begin(), destinations_.end(), target);
                if (entry == destinations_.end())
                    throw Error(RetCode::ECONN);
                destinations_.erase(entry);
            }
            if (destinations_.empty())
                close_endpoint();
        }, true);
    }
    void set_high(bool high) { service_.sync([&] { high_ = high; }); }

    void poll(TimePoint now) noexcept;
    TimePoint next_service() const noexcept { return next_poll_; }
    void inspect(DiagWriter &out) const override;

  private:
    void enable() noexcept
    {
        endpoint_->open();
        next_poll_ = Clock::now();
    }
    void close_endpoint() noexcept override
    {
        if (next_poll_ != TimePoint::max())
        {
            endpoint_->close();
            next_poll_ = TimePoint::max();
        }
    }

    const PortSpec spec_;
    const BlockPeriod period_;
    Buffer samples_;
    std::array<std::uint8_t, send_datagram_size> bytes_;
    std::vector<Target> destinations_;
    TimePoint next_poll_ = TimePoint::max();
    std::uint64_t packet_index_ = 0;
    std::uint64_t packets_sent_ = 0;
    std::uint64_t send_errors_ = 0;
    bool high_ = false;
};

void NetService::TxBinding::poll(TimePoint now) noexcept
{
    const auto interval = Milliseconds(static_cast<std::uint32_t>(period_));

    // Bound work in one wakeup so incoming datagrams and other senders get serviced.
    constexpr unsigned max_batch = 32;
    for (unsigned batch = 0; batch < max_batch && next_poll_ <= now; ++batch)
    {
        next_poll_ += interval;
        const auto frames = block_frames(spec_.bandwidth, period_, packet_index_);
        const auto available = endpoint_->available();
        if (!available || (available < frames && endpoint_->input_active()))
        {
            if (next_poll_ <= now)
                next_poll_ = now + interval;
            return;
        }
        const auto samples = samples_.block(frames);
        const auto read = endpoint_->read(samples);
        samples.subblock(read, frames - read).clear();
        const auto timestamp = std::chrono::duration_cast<Milliseconds>(Clock::now().time_since_epoch()).count();
        encode_header(bytes_.data(), {token_, 0, static_cast<std::uint8_t>(spec_.channels), spec_.bandwidth,
                                     static_cast<std::uint32_t>(packet_index_), service_.session_ip_,
                                     static_cast<std::uint64_t>(timestamp), high_});
        ++packet_index_;
        const auto size = header_size + frames * spec_.channels * sample_bytes(SampleFormat::S16LE);
        encode_pcm(samples, {bytes_.data() + header_size, {spec_.bandwidth, spec_.channels, SampleFormat::S16LE}, frames});
        for (const auto &destination : destinations_)
        {
            bytes_[recv_token_offset] = destination.token;
            asio::error_code error;
            service_.socket_.send_to(asio::buffer(bytes_.data(), size), destination.endpoint, 0, error);
            if (error)
                ++send_errors_;
            else
                ++packets_sent_;
        }
    }
}

void NetService::TxBinding::inspect(DiagWriter &out) const
{
    bool high = false;
    std::size_t queued = 0;
    std::uint64_t sent = 0;
    std::uint64_t errors = 0;
    std::vector<Target> destinations;
    service_.sync([&] {
        high = high_;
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
    out.field_uint("session_ip", service_.session_ip_);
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

class NetService::RxBinding final : public EndpointBinding<RxBinding, NetRx>
{
  public:
    RxBinding(NetService &service, std::uint8_t token, BlockPeriod period)
        : EndpointBinding(service, service.receivers_[token], token), period_(period)
    {
    }

    void on_started() noexcept override { service_.sync([&] { online_ = true; }); }
    bool receive_datagram(View<const std::uint8_t> datagram, std::uint32_t gateway_ip, TimePoint now);
    void poll(TimePoint now) noexcept;
    TimePoint next_service(TimePoint now) const noexcept;
    void set_muted(NetSourceId source, bool muted);
    void inspect(DiagWriter &out) const override;

  private:
    bool is_muted(const SourceUUID &source) const noexcept;
    void close_endpoint() noexcept override
    {
        for (std::size_t i = 0; i < sessions_.size(); ++i)
            if (sessions_[i])
            {
                endpoint_->slot(i).close();
                sessions_[i].reset();
            }
    }

    const BlockPeriod period_;
    std::array<std::unique_ptr<Session>, NetRx::slot_count> sessions_;
    std::vector<NetSourceId> mute_rules_;
    std::uint64_t unsupported_ = 0;
    std::uint64_t invalid_ = 0;
    std::uint64_t source_drops_ = 0;
};

bool NetService::RxBinding::receive_datagram(View<const std::uint8_t> datagram, std::uint32_t gateway_ip,
                                                  TimePoint now)
{
    Packet packet;
    switch (parse(datagram, packet))
    {
    case ParseResult::Invalid:
        ++invalid_;
        return false;
    case ParseResult::UnsupportedCodec:
        ++unsupported_;
        return false;
    case ParseResult::Pcm:
        break;
    }

    const SourceUUID source{packet.header.session_ip, gateway_ip, packet.header.send_token, token_};
    auto available = sessions_.size();
    auto standby_slot = sessions_.size();
    for (std::size_t i = 0; i < sessions_.size(); ++i)
    {
        auto &session = sessions_[i];
        if (session && session->id == source)
            return session->receive(packet, now);
        if (!session && available == sessions_.size())
            available = i;
        else if (session && session->standby() && standby_slot == sessions_.size())
            standby_slot = i;
    }
    if (available == sessions_.size())
        available = standby_slot;
    if (available == sessions_.size())
    {
        ++source_drops_;
        return false;
    }

    auto session = std::make_unique<Session>(source, *endpoint_, available, period_, is_muted(source));
    session->receive(packet, now);
    sessions_[available] = std::move(session);
    return true;
}

void NetService::RxBinding::poll(TimePoint now) noexcept
{
    for (auto &session : sessions_)
        if (session)
        {
            session->pump(now);
            if (session->standby() && session->expired(now))
                session.reset();
        }
}

TimePoint NetService::RxBinding::next_service(TimePoint now) const noexcept
{
    auto next = TimePoint::max();
    for (const auto &session : sessions_)
        if (session)
            next = std::min(next, session->next_service(now));
    return next;
}

bool NetService::RxBinding::is_muted(const SourceUUID &source) const noexcept
{
    return std::any_of(mute_rules_.begin(), mute_rules_.end(),
                       [&](const NetSourceId &rule) { return source_matches(rule, source); });
}

void NetService::RxBinding::set_muted(NetSourceId source, bool muted)
{
    service_.sync([&] {
        const auto rule = std::find_if(mute_rules_.begin(), mute_rules_.end(), [&](const NetSourceId &existing) {
            return std::tie(existing.session_ip, existing.gateway_ip, existing.send_token) ==
                   std::tie(source.session_ip, source.gateway_ip, source.send_token);
        });
        if (muted == (rule != mute_rules_.end()))
            return;
        if (muted)
            mute_rules_.push_back(source);
        else
            mute_rules_.erase(rule);
        for (auto &session : sessions_)
            if (session)
                session->set_muted(is_muted(session->id));
    }, true);
}

void NetService::RxBinding::inspect(DiagWriter &out) const
{
    std::array<SourceSnapshot, NetRx::slot_count> sources{};
    std::vector<NetSourceId> mute_rules;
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
        for (const auto &session : sessions_)
            if (session)
                sources[count++] = session->snapshot();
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
        out.field_uint("session_ip", rule.session_ip);
        out.field_uint("gateway_ip", rule.gateway_ip);
        out.field_uint("send_token", rule.send_token);
        out.end_object();
    }
    out.end_array();
    out.begin_array("sources");
    for (std::size_t i = 0; i < count; ++i)
    {
        const auto &source = sources[i];
        out.begin_object();
        out.field_uint("session_ip", source.id.session_ip);
        out.field_uint("gateway_ip", source.id.gateway_ip);
        out.field_uint("send_token", source.id.send_token);
        out.field_string("phase", source.phase);
        out.field_bool("high", source.high);
        out.field_bool("muted", source.muted);
        out.field_uint("rate", static_cast<std::uint32_t>(source.rate));
        out.field_uint("channels", source.channels);
        out.field_double("target_ms", source.target);
        out.field_double("buffered_ms", source.jitter_buffer + source.playout_buffer);
        out.field_double("jitter_buffer_ms", source.jitter_buffer);
        out.field_double("playout_buffer_ms", source.playout_buffer);
        out.field_double("drift_ppm", source.drift);
        out.field_double("jitter_avg_ms", source.jitter);
        out.field_double("jitter_max_ms", source.peak);
        out.field_uint("rx_packets", source.stats.received);
        out.field_uint("lost_packets", source.stats.lost);
        out.field_uint("ooo_packets", source.stats.reordered);
        out.field_uint("late_packets", source.stats.late);
        out.field_uint("duplicate_packets", source.stats.duplicates);
        out.field_uint("dropped_packets", source.stats.dropped);
        out.end_object();
    }
    out.end_array();
    out.end_object();
}

NetService::NetService(std::uint16_t port, const std::string &session_ip)
    : listen_port_(checked_port(port)), session_ip_(parse_address(session_ip).to_uint())
{
    try
    {
        socket_.open(udp::v4());
        // Keep one owner per unicast port so a second AudioCenter cannot steal datagrams.
        socket_.bind(udp::endpoint(udp::v4(), listen_port_));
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
        while (!io_.stopped())
        {
            try
            {
                // A failed receive handler leaves the socket ready to rearm here.
                if (!receive_pending_)
                    start_receive();
                schedule();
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
        const auto accepted = !error && route_datagram(size);
        if (error)
            ++receive_errors_;
        start_receive();
        if (accepted)
            schedule();
    });
    receive_pending_ = true;
}

bool NetService::route_datagram(std::size_t size)
{
    if (size <= recv_token_offset)
        return false;
    auto *binding = receivers_[rx_buffer_[recv_token_offset]];
    if (!binding || !binding->online())
        return false;

    return binding->receive_datagram({rx_buffer_.data(), size}, peer_.address().to_v4().to_uint(), Clock::now());
}

void NetService::schedule()
{
    const auto now = Clock::now();
    auto next = TimePoint::max();
    for (const auto *sender : senders_)
        if (sender)
            next = std::min(next, sender->next_service());
    for (const auto *receiver : receivers_)
        if (receiver)
            next = std::min(next, receiver->next_service(now));

    if (next == TimePoint::max())
    {
        if (timer_at_ != next)
        {
            ++timer_generation_;
            timer_.cancel();
            timer_at_ = next;
        }
        return;
    }
    if (timer_at_ <= next)
        return;

    const auto generation = ++timer_generation_;
    timer_.expires_at(next);
    timer_at_ = TimePoint::max();
    timer_.async_wait([this, generation](const asio::error_code &error) {
        if (error || generation != timer_generation_)
            return;
        timer_at_ = TimePoint::max();
        poll_endpoints(Clock::now());
        schedule();
    });
    timer_at_ = next;
}

void NetService::poll_endpoints(TimePoint now) noexcept
{
    for (auto *sender : senders_)
        if (sender)
            sender->poll(now);
    for (auto *receiver : receivers_)
        if (receiver)
            receiver->poll(now);
}

void NetService::require_configuration(std::uint16_t port, const std::string &session_ip) const
{
    const auto valid_port = checked_port(port);
    const auto ip = parse_address(session_ip).to_uint();
    if (valid_port != listen_port_ || ip != session_ip_)
        throw Error(RetCode::BUSY);
}

NodeId NetService::create_tx(GraphService &graph, std::uint8_t token, PortSpec spec)
{
    auto binding = std::make_shared<TxBinding>(*this, token, spec, graph.block_period());
    return graph.add_endpoint(std::make_unique<NetTx>(spec), std::move(binding));
}

NodeId NetService::create_rx(GraphService &graph, std::uint8_t token, PortSpec spec)
{
    auto binding = std::make_shared<RxBinding>(*this, token, graph.block_period());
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

} // namespace aereborn
