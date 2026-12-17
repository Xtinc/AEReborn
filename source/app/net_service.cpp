#include "net_service.h"
#include "net/net_protocol.h"
#include "graph_service.h"

#include <asio/bind_allocator.hpp>
#include <asio/post.hpp>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdio>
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
    asio::ip::address_v4 address;
    if (!aereborn::parse_ipv4(ip, address))
        throw Error(RetCode::EPARAM);
    return address;
}

asio::ip::address_v4 parse_unicast_address(const std::string &ip)
{
    const auto address = parse_ipv4(ip);
    if (!is_unicast(address))
        throw Error(RetCode::EPARAM);
    return address;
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

std::uint32_t parse_source_address(const std::string &ip)
{
    return ip.empty() ? 0 : parse_ipv4(ip).to_uint();
}

// Empty addresses represent wildcard mute rules. No allocation on the network worker.
std::array<char, 16> format_source_address(std::uint32_t ip, bool any = false) noexcept
{
    std::array<char, 16> value{};
    if (!any)
        std::snprintf(value.data(), value.size(), "%u.%u.%u.%u",
                      ip >> 24, (ip >> 16) & 255u, (ip >> 8) & 255u, ip & 255u);
    return value;
}

struct MuteRule
{
    std::uint32_t session_ip;
    std::uint32_t gateway_ip;
    std::uint8_t send_token;
    bool any_session;
    bool any_gateway;

    bool matches(const SourceKey &source) const noexcept
    {
        return send_token == source.send_token && (any_session || session_ip == source.session_ip) &&
               (any_gateway || gateway_ip == source.gateway_ip);
    }

    bool operator==(const MuteRule &other) const noexcept
    {
        return std::tie(session_ip, gateway_ip, send_token, any_session, any_gateway) ==
               std::tie(other.session_ip, other.gateway_ip, other.send_token, other.any_session, other.any_gateway);
    }
};

} // namespace

// Each call site lends storage for one operation, falling back to the heap if busy or oversized.
template <class T> class NetService::HandlerAllocator
{
  public:
    using value_type = T;
    explicit HandlerAllocator(HandlerStorage &storage) noexcept : storage_(&storage) {}
    template <class U> HandlerAllocator(const HandlerAllocator<U> &other) noexcept : storage_(other.storage_) {}

    T *allocate(std::size_t count) const
    {
        if (!storage_->in_use && alignof(T) <= alignof(HandlerStorage) &&
            count <= sizeof(HandlerStorage::bytes) / sizeof(T))
        {
            storage_->in_use = true;
            return reinterpret_cast<T *>(storage_->bytes);
        }
        return std::allocator<T>{}.allocate(count);
    }
    void deallocate(T *ptr, std::size_t count) const noexcept
    {
        if (static_cast<const void *>(ptr) == static_cast<const void *>(storage_->bytes))
            storage_->in_use = false;
        else
            std::allocator<T>{}.deallocate(ptr, count);
    }

    template <class U> bool operator==(const HandlerAllocator<U> &other) const noexcept
    {
        return storage_ == other.storage_;
    }
    template <class U> bool operator!=(const HandlerAllocator<U> &other) const noexcept
    {
        return storage_ != other.storage_;
    }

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
    // io_context releases the posted operation before invoking the handler.
    // The caller keeps this storage alive through that invocation's final unlock.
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
    virtual void capture_snapshot() = 0;
};

template <class Endpoint>
class NetService::EndpointBinding : public NetBinding
{
  public:
    EndpointBinding(NetService &service, std::uint8_t token) noexcept
        : service_(service), token_(token)
    {
    }

    void bind(NodeId id, Node &node) final
    {
        id_ = id;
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
    NodeId id_;
    const std::uint8_t token_;
    Endpoint *endpoint_ = nullptr;

  private:
    virtual void claim_token() = 0;
    virtual void release_token() noexcept = 0;
};

class NetService::TxBinding final : public EndpointBinding<NetTx>, private TxSession::Output
{
  public:
    TxBinding(NetService &service, std::uint8_t token, NetTx &node, NetEncoder encoder)
        : EndpointBinding(service, token), session_(node, std::move(encoder), service.period_, service.tx_scratch_)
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
    void remove(const Target *target)
    {
        const bool all = !target;
        service_.sync([&] {
            const auto now = NetClock::now();
            const auto entry = all ? destinations_.end() :
                                     std::find(destinations_.begin(), destinations_.end(), *target);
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
            if (session_.streaming())
                send_datagram(now, 0, {&*entry, 1});
            destinations_.erase(entry);
        });
    }
    void set_high(bool high) noexcept { high_.store(high, std::memory_order_release); }

    void service(NetTimePoint now, bool poll_due) noexcept override
    {
        if (active())
            session_.pump(now, poll_due, destinations_.size(), *this);
    }
    Wakeup wakeup() const noexcept override { return active() ? session_.wakeup() : Wakeup{}; }
    void inspect(DiagWriter &out) const override;

  private:
    struct Snapshot
    {
        std::size_t queued = 0;
        std::uint64_t sent = 0;
        std::uint64_t errors = 0;
    };

    void capture_snapshot() override
    {
        auto &snap = snapshot_;
        snap.queued = endpoint_->available();
        snap.sent = packets_sent_;
        snap.errors = send_errors_ + session_.encode_errors();
    }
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
        session_.end_stream(now, *this);
        endpoint_->close();
    }
    void close_endpoint() noexcept override
    {
        if (active())
            deactivate(NetClock::now());
        session_.reset_jitter();
        started_ = false;
    }

    void send_datagram(NetTimePoint now, std::size_t payload_bytes, View<const Target> targets) noexcept;
    void send(NetTimePoint now, std::size_t payload_bytes) noexcept override
    {
        send_datagram(now, payload_bytes, {destinations_.data(), destinations_.size()});
    }

    TxSession session_;
    std::vector<Target> destinations_;
    std::uint64_t packets_sent_ = 0;
    std::uint64_t send_errors_ = 0;
    std::atomic<bool> high_{false};
    bool started_ = false;
    Snapshot snapshot_;
};

void NetService::TxBinding::send_datagram(NetTimePoint now, std::size_t payload_bytes,
                                          View<const Target> targets) noexcept
{
    const auto timestamp = std::chrono::duration_cast<milliseconds>(now.time_since_epoch()).count();
    const auto high = high_.load(std::memory_order_acquire);
    const auto spec = endpoint_->spec();
    auto *packet = service_.tx_scratch_.packet.data();
    encode_net_header(packet, {token_, 0, static_cast<std::uint8_t>(spec.channels), spec.bandwidth,
                               session_.sequence(), service_.session_ip_,
                               static_cast<std::uint64_t>(timestamp), high, session_.codec()});
    const auto size = net_header_size + payload_bytes;
    for (const auto &destination : targets)
    {
        packet[net_recv_token_offset] = destination.token;
        asio::error_code error;
        service_.socket_.send_to(asio::buffer(packet, size), destination.endpoint, 0, error);
        if (error)
        {
            if (send_errors_++ == 0)
                service_.journal_.record(JournalLevel::Error, "net", id_, RetCode::IOFAILED,
                                         "send to %s:%u failed %s=%d",
                                         format_source_address(destination.endpoint.address().to_v4().to_uint()).data(),
                                         static_cast<unsigned>(destination.endpoint.port()), error.category().name(),
                                         error.value());
        }
        else if (payload_bytes)
            ++packets_sent_;
    }
}

void NetService::TxBinding::inspect(DiagWriter &out) const
{
    const auto &snap = snapshot_;
    const auto high = high_.load(std::memory_order_acquire);
    out.begin_object("queue");
    out.field_uint("capacity", endpoint_->capacity());
    out.field_uint("frames", snap.queued);
    out.field_uint("overflow", endpoint_->overflow());
    out.end_object();
    out.begin_object("net_tx");
    out.field_uint("send_token", token_);
    out.field_bool("high_priority", high);
    out.field_uint("listen_port", service_.listen_port_);
    out.field_string("session_ip", format_source_address(service_.session_ip_).data());
    out.field_uint("packet_period_ms", static_cast<std::uint32_t>(endpoint_->packet_period()));
    out.field_string("codec", net_codec_name(session_.codec()));
    out.field_uint("packets_sent", snap.sent);
    out.field_uint("send_errors", snap.errors);
    out.begin_array("destinations");
    for (const auto &destination : destinations_)
    {
        const auto ip = format_source_address(destination.endpoint.address().to_v4().to_uint());
        out.begin_object();
        out.field_string("ip", ip.data());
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
            service_.rx_scratch_.prepare(endpoint_->packet_capacity());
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
    struct Snapshot
    {
        std::array<SourceSnapshot, NetRx::slot_count> sources{};
        std::size_t count = 0;
        std::uint64_t unsupported = 0;
        std::uint64_t invalid = 0;
        std::uint64_t dropped_sources = 0;
        std::uint64_t errors = 0;
    };

    void capture_snapshot() override
    {
        auto &snap = snapshot_;
        snap.count = 0;
        snap.unsupported = unsupported_;
        snap.invalid = invalid_;
        snap.dropped_sources = source_drops_;
        snap.errors = service_.receive_errors_;
        for (const auto &session : sessions_)
            if (session)
                snap.sources[snap.count++] = session->snapshot();
    }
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
    Snapshot snapshot_;
};

void NetService::RxBinding::receive_datagram(View<const std::uint8_t> datagram, std::uint32_t gateway_ip,
                                             NetTimePoint now)
{
    AudioPacket packet;
    const auto parsed = parse_net_packet(datagram, packet);
    switch (parsed)
    {
    case ParseResult::Invalid:
        if (invalid_++ == 0)
            service_.journal_.record(JournalLevel::Warn, "net", id_, RetCode::INVFMT, "invalid packet");
        return;
    case ParseResult::UnsupportedCodec:
        if (unsupported_++ == 0)
            service_.journal_.record(JournalLevel::Warn, "net", id_, RetCode::INVFMT, "unsupported codec");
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
            if (source_drops_++ == 0)
                service_.journal_.record(JournalLevel::Warn, "net", id_, RetCode::BUSY, "source slots full");
            return;
        }
        created = std::make_unique<SourceSession>(source, *endpoint_, service_.rx_scratch_, available, service_.period_,
                                                  is_muted(source));
        target = created.get();
    }

    const auto previous = target->wakeup();
    const auto accepted = eos ? target->receive_eos(packet.header, now) : target->receive(packet, now);
    if (!accepted)
        return;
    if (created || eos)
        service_.journal_.record(JournalLevel::Info, "net", id_, eos ? RetCode::EOS : RetCode::OK,
                                 "%s session_ip=%s gateway_ip=%s send_token=%u codec=%s rate=%u",
                                 eos ? "EOS" : "connected", format_source_address(source.session_ip).data(),
                                 format_source_address(source.gateway_ip).data(), static_cast<unsigned>(source.send_token),
                                 net_codec_name(packet.header.codec), static_cast<unsigned>(packet.header.rate));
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
        {
            const auto &key = session->key;
            service_.journal_.record(JournalLevel::Info, "net", id_, RetCode::TIMEOUT,
                                     "idle_timeout session_ip=%s gateway_ip=%s send_token=%u",
                                     format_source_address(key.session_ip).data(), format_source_address(key.gateway_ip).data(),
                                     static_cast<unsigned>(key.send_token));
            session.reset();
        }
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
                            source.send_token, source.session_ip.empty(), source.gateway_ip.empty()};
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
    const auto &snap = snapshot_;
    out.begin_object("net_rx");
    out.field_uint("recv_token", token_);
    out.field_uint("listen_port", service_.listen_port_);
    out.field_uint("dropped_unsupported_codec", snap.unsupported);
    out.field_uint("dropped_invalid_packets", snap.invalid);
    out.field_uint("dropped_sources", snap.dropped_sources);
    out.field_uint("receive_errors", snap.errors);
    out.begin_array("mute_rules");
    for (const auto &rule : mute_rules_)
    {
        out.begin_object();
        out.field_string("session_ip", format_source_address(rule.session_ip, rule.any_session).data());
        out.field_string("gateway_ip", format_source_address(rule.gateway_ip, rule.any_gateway).data());
        out.field_uint("send_token", rule.send_token);
        out.end_object();
    }
    out.end_array();
    out.begin_array("sources");
    for (std::size_t i = 0; i < snap.count; ++i)
    {
        const auto &source = snap.sources[i];
        out.begin_object();
        out.field_string("session_ip", format_source_address(source.key.session_ip).data());
        out.field_string("gateway_ip", format_source_address(source.key.gateway_ip).data());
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
        out.field_double("jitter_avg_ms", source.jitter_p50);
        out.field_double("jitter_max_ms", source.jitter_p99);
        out.field_uint("overflow_drops", source.stats.overflow);
        out.field_uint("concealed_packets", source.stats.concealed);
        out.field_uint("rebuffer_count", source.stats.rebuffers);
        out.field_uint("wsola_expansions", source.stats.expansions);
        out.field_uint("wsola_compressions", source.stats.compressions);
        out.field_uint("underrun_frames", source.underruns);
        out.end_object();
    }
    out.end_array();
    out.end_object();
}

NetService::NetService(std::uint16_t port, const std::string &session_ip, BlockPeriod period, DiagJournal &journal)
    : journal_(journal), listen_port_(port), session_ip_(parse_unicast_address(session_ip).to_uint()), period_(period),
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

    configure_udp_socket(socket_);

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
            catch (const std::exception &error)
            {
                record_receive_error("receive: %s", error.what());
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

void NetService::capture_snapshot()
{
    // Refresh live counters and sessions in one NetIO turn. Destinations and mute rules
    // only change via synchronous control commands, so inspect() reads them directly.
    sync([this] {
        for (auto *binding : bindings_)
            binding->capture_snapshot();
    });
}

template <class T> void NetService::record_receive_error(const char *format, T detail) noexcept
{
    if (receive_errors_++ == 0)
        journal_.record(JournalLevel::Warn, "net", {}, RetCode::IOFAILED, format, detail);
}

void NetService::start_receive()
{
    const auto on_receive = [this](const asio::error_code &error, std::size_t size) {
        receive_pending_ = false;
        if (error == asio::error::operation_aborted)
            return;
        if (error)
            record_receive_error("receive failed: %d", error.value());
        else
            route_datagram(size);
        start_receive();
    };
    socket_.async_receive_from(asio::buffer(rx_buffer_), peer_,
                               asio::bind_allocator(HandlerAllocator<unsigned char>(receive_storage_), on_receive));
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
    NetEncoder encoder(codec, spec);
    const auto packet_period = net_packet_period(codec, spec, period_);
    auto node = std::make_unique<NetTx>(spec, packet_period);
    auto binding = std::make_unique<TxBinding>(*this, token, *node, std::move(encoder));
    return graph.add_endpoint(std::move(node), std::move(binding));
}

NodeId NetService::create_rx(GraphService &graph, std::uint8_t token, PortSpec spec)
{
    auto binding = std::make_unique<RxBinding>(*this, token);
    return graph.add_endpoint(std::make_unique<NetRx>(spec), std::move(binding));
}

void NetService::add_destination(GraphService &graph, NodeId sender, const NetDestination &destination)
{
    graph.binding<TxBinding>(sender).add(destination_target(destination));
}

void NetService::remove_destination(GraphService &graph, NodeId sender, const NetDestination &destination)
{
    auto &binding = graph.binding<TxBinding>(sender);
    const auto target = destination_target(destination);
    binding.remove(&target);
}

void NetService::clear_destinations(GraphService &graph, NodeId sender)
{
    graph.binding<TxBinding>(sender).remove(nullptr);
}

void NetService::set_high_priority(GraphService &graph, NodeId sender, bool high)
{
    graph.binding<TxBinding>(sender).set_high(high);
}

void NetService::set_muted(GraphService &graph, NodeId receiver, const NetSourceId &source, bool muted)
{
    graph.binding<RxBinding>(receiver).set_muted(source, muted);
}
