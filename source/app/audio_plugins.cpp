#include "audio_plugins.h"
#include "center_access.h"
#include "device_service.h"
#include "net_service.h"
#include "player_service.h"
#include "backend/callback_capture.h"
#include "backend/callback_playback.h"
#include "backend/pull_playback.h"
#include "backend/push_capture.h"
#include "backend/wav_backend.h"
#include "plugins/convert.h"
#include "plugins/matrix.h"
#include "plugins/meter.h"
#include "plugins/mixer.h"
#include "plugins/tone.h"
#include <cassert>
#include <limits>
#include <mutex>
#include <utility>

namespace
{
using namespace aereborn;

constexpr std::chrono::milliseconds wav_io_period{10};

template <class Endpoint, class Driver> void bind_driver(Driver &driver, Node &node)
{
    assert(dynamic_cast<Endpoint *>(&node));
    driver.bind(static_cast<Endpoint &>(node));
}

template <class Endpoint, class Driver>
struct ActiveBinding final : NodeBinding
{
    template <class... Args>
    explicit ActiveBinding(Args &&...args) : driver(std::forward<Args>(args)...) {}

    void bind(Node &node) override { bind_driver<Endpoint>(driver, node); }
    const Backend *backend() const noexcept override { return &driver; }
    void start() override { driver.start(); }
    void stop() noexcept override { driver.stop(); }
    void unbind() noexcept override { driver.unbind(); }

    Driver driver;
};

template <class Endpoint, class Driver>
struct PassiveBinding final : NodeBinding
{
    // Constructing the driver validates the PCM spec before the frame limit is calculated.
    explicit PassiveBinding(PortSpec spec)
        : NodeBinding(true), driver_(spec),
          max_frames_(std::numeric_limits<std::size_t>::max() / spec.channels / sample_bytes(spec.format))
    {
    }

    void bind(Node &node) override { bind_driver<Endpoint>(driver_, node); }
    const Backend *backend() const noexcept override { return &driver_; }

    template <class Byte> std::size_t transfer_pcm(Byte *data, std::size_t frames) noexcept
    {
        if (frames > max_frames_)
            return 0;

        const std::lock_guard<std::mutex> lock(mutex_);
        return driver_.transfer_pcm(data, frames);
    }

    void start() override
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        driver_.start();
    }
    void stop() noexcept override
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        driver_.stop();
    }
    void unbind() noexcept override
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        driver_.unbind();
    }

  private:
    Driver driver_;
    std::mutex mutex_;
    const std::size_t max_frames_;
};

using PushBinding = PassiveBinding<Capture, PushSource>;
using PullBinding = PassiveBinding<Playback, PullSink>;

template <class Binding, class Byte>
std::size_t transfer_pcm(AudioCenter &center, NodeId node, Byte *data, std::size_t frames) noexcept
{
    if (!data || !frames)
        return 0;
    if (const auto binding = CenterAccess::find_transfer_binding<Binding>(center, node))
        return binding->transfer_pcm(data, frames);
    return 0;
}

template <class Endpoint, class Driver, class Callback>
NodeId add_callback_endpoint(GraphService &graph, PortSpec spec, Callback callback, std::size_t frames)
{
    const auto batch = frames ? frames : max_block_frames(spec.bandwidth, graph.block_period());
    auto binding = std::make_shared<ActiveBinding<Endpoint, Driver>>(spec, callback);
    return graph.add_endpoint(
        std::make_unique<Endpoint>(spec.bandwidth, spec.channels, graph.block_duration(), batch),
        std::move(binding));
}

PortSpec net_spec(BandWidth bandwidth, std::size_t channels)
{
    if (!is_bandwidth(bandwidth) || channels == 0 || channels > net_max_channels)
        throw Error(RetCode::EPARAM);
    return {bandwidth, channels, SampleFormat::F32P};
}

} // namespace

namespace aereborn
{

NodeId create_idev(AudioCenter &center, const DevConfig &config)
{
    return CenterAccess::sync(center, [&] {
        return CenterAccess::devices(center).create_idev(config);
    });
}

NodeId create_odev(AudioCenter &center, const DevConfig &config)
{
    return CenterAccess::sync(center, [&] {
        return CenterAccess::devices(center).create_odev(config);
    });
}

void set_device_callback(AudioCenter &center, DeviceNotifyCallback callback, void *user_data)
{
    CenterAccess::sync(center, [&] { CenterAccess::devices(center).set_callback(callback, user_data); });
}

NodeId create_player(AudioCenter &center, BandWidth bandwidth, std::size_t channels)
{
    return CenterAccess::sync(center, [&] {
        return CenterAccess::player(center).create_player(CenterAccess::graph(center), bandwidth, channels);
    });
}

void play(AudioCenter &center, NodeId player, const std::string &path, int repeat, bool high_priority, float gain)
{
    CenterAccess::sync(center, [&] {
        CenterAccess::player(center).play(CenterAccess::graph(center), player, path, repeat, high_priority, gain);
    });
}

void stop_play(AudioCenter &center, NodeId player, const std::string &path)
{
    CenterAccess::sync(center, [&] {
        CenterAccess::player(center).stop_play(CenterAccess::graph(center), player, path);
    });
}

NodeId create_iwav(AudioCenter &center, const std::string &path, int repeat)
{
    return CenterAccess::sync(center, [&] {
        if (path.find('\0') != std::string::npos)
            throw Error(RetCode::EPARAM);
        using Binding = ActiveBinding<Capture, WavCapture>;
        auto binding = std::make_shared<Binding>(path, repeat);
        const auto spec = binding->driver.probe().value_or_throw();
        auto endpoint = std::make_unique<Capture>(spec.bandwidth, spec.channels, wav_io_period);
        return CenterAccess::graph(center).add_endpoint(std::move(endpoint), std::move(binding));
    });
}

NodeId create_owav(AudioCenter &center, const std::string &path, PortSpec spec, std::chrono::seconds segment_duration)
{
    return CenterAccess::sync(center, [&] {
        if (path.find('\0') != std::string::npos)
            throw Error(RetCode::EPARAM);
        throw_if_error(WavFile::max_write_frames(spec).ret_code());
        auto endpoint = std::make_unique<Playback>(spec.bandwidth, spec.channels, wav_io_period);
        auto binding = std::make_shared<ActiveBinding<Playback, WavPlayback>>(path, spec.format, segment_duration);
        return CenterAccess::graph(center).add_endpoint(std::move(endpoint), std::move(binding));
    });
}

NodeId create_icallback(AudioCenter &center, PortSpec spec, AudioCallback callback, void *user_data,
                        std::size_t frames)
{
    return CenterAccess::sync(center, [&] {
        if (!callback)
            throw Error(RetCode::EPARAM);
        const auto transfer = [callback, user_data](OBBlock block) noexcept {
            callback(nullptr, block.byte_view().data(), block.frames(), block.spec(), user_data);
        };
        return add_callback_endpoint<Capture, UsrCapture>(CenterAccess::graph(center), spec, transfer, frames);
    });
}

NodeId create_ocallback(AudioCenter &center, PortSpec spec, AudioCallback callback, void *user_data,
                        std::size_t frames)
{
    return CenterAccess::sync(center, [&] {
        if (!callback)
            throw Error(RetCode::EPARAM);
        const auto transfer = [callback, user_data](IBBlock block) noexcept {
            callback(block.byte_view().data(), nullptr, block.frames(), block.spec(), user_data);
        };
        return add_callback_endpoint<Playback, UsrPlayback>(CenterAccess::graph(center), spec, transfer, frames);
    });
}

NodeId create_ipush(AudioCenter &center, PortSpec spec)
{
    return CenterAccess::sync(center, [&] {
        auto &graph = CenterAccess::graph(center);
        auto binding = std::make_shared<PushBinding>(spec);
        auto endpoint = std::make_unique<Capture>(spec.bandwidth, spec.channels, graph.block_duration());
        return graph.add_endpoint(std::move(endpoint), std::move(binding));
    });
}

NodeId create_opull(AudioCenter &center, PortSpec spec)
{
    return CenterAccess::sync(center, [&] {
        auto &graph = CenterAccess::graph(center);
        auto binding = std::make_shared<PullBinding>(spec);
        auto endpoint = std::make_unique<Playback>(spec.bandwidth, spec.channels, graph.block_duration());
        return graph.add_endpoint(std::move(endpoint), std::move(binding));
    });
}

std::size_t push(AudioCenter &center, NodeId node, const void *data, std::size_t frames) noexcept
{
    return transfer_pcm<PushBinding>(center, node, static_cast<const std::uint8_t *>(data), frames);
}

std::size_t pull(AudioCenter &center, NodeId node, void *data, std::size_t frames) noexcept
{
    return transfer_pcm<PullBinding>(center, node, static_cast<std::uint8_t *>(data), frames);
}

NodeId create_mixer(AudioCenter &center, BandWidth bandwidth, std::size_t channels, std::size_t inputs)
{
    return CenterAccess::sync(center, [&] {
        return CenterAccess::graph(center).add_node(std::make_unique<Mixer>(bandwidth, channels, inputs));
    });
}

NodeId create_matrix(AudioCenter &center, BandWidth bandwidth, const ChannelMap &map, float gain)
{
    return CenterAccess::sync(center, [&] {
        const auto &coefficients = map.coefficients();
        return CenterAccess::graph(center).add_node(std::make_unique<Matrix>(
            bandwidth, map.input_channels(), map.output_channels(),
            View<const float>{coefficients.data(), coefficients.size()}, gain));
    });
}

NodeId create_convert(AudioCenter &center, BandWidth from, BandWidth to, std::size_t channels)
{
    return CenterAccess::sync(center, [&] {
        const PortSpec input{from, channels, SampleFormat::F32P};
        const PortSpec output{to, channels, SampleFormat::F32P};
        return CenterAccess::graph(center).add_node(std::make_unique<Convert>(input, output));
    });
}

NodeId create_tone(AudioCenter &center, BandWidth bandwidth, std::size_t channels, float frequency, float gain)
{
    return CenterAccess::sync(center, [&] {
        return CenterAccess::graph(center).add_node(std::make_unique<Tone>(bandwidth, channels, frequency, gain));
    });
}

void set_frequency(AudioCenter &center, NodeId tone, float frequency)
{
    CenterAccess::sync(center, [&] { CenterAccess::graph(center).node<Tone>(tone).set_frequency(frequency); });
}

NodeId create_meter(AudioCenter &center, BandWidth bandwidth, std::size_t channels)
{
    return CenterAccess::sync(center, [&] {
        return CenterAccess::graph(center).add_node(std::make_unique<Meter>(bandwidth, channels));
    });
}

MeterStats meter_stats(AudioCenter &center, NodeId meter)
{
    return CenterAccess::sync(center, [&] { return CenterAccess::graph(center).node<Meter>(meter).stats(); });
}

void reset_meter(AudioCenter &center, NodeId meter)
{
    CenterAccess::sync(center, [&] { CenterAccess::graph(center).node<Meter>(meter).reset_hold(); });
}

void set_gain(AudioCenter &center, NodeId id, float gain)
{
    CenterAccess::sync(center, [&] {
        auto &node = CenterAccess::graph(center).node<Node>(id);
        if (auto *matrix = dynamic_cast<Matrix *>(&node))
            matrix->set_gain(gain);
        else if (auto *tone = dynamic_cast<Tone *>(&node))
            tone->set_gain(gain);
        else
            throw_unexpected_node_type(id, node);
    });
}

void set_muted(AudioCenter &center, NodeId mixer_port, bool muted)
{
    CenterAccess::sync(center, [&] {
        CenterAccess::graph(center).node<Mixer>(mixer_port.base()).set_muted(mixer_port.port(), muted);
    });
}

void set_high_priority(AudioCenter &center, NodeId node_or_port, bool high)
{
    CenterAccess::sync(center, [&] {
        auto &graph = CenterAccess::graph(center);
        auto &node = graph.node<Node>(node_or_port.base());
        if (auto *mixer = dynamic_cast<Mixer *>(&node))
            mixer->set_high_priority(node_or_port.port(), high);
        else
            NetService::set_high_priority(graph, node_or_port, high);
    });
}

std::uint16_t configure_network(AudioCenter &center, std::uint16_t listen_port, const std::string &session_ip)
{
    return CenterAccess::sync(center, [&] { return CenterAccess::configure_net(center, listen_port, session_ip); });
}

NodeId create_onet(AudioCenter &center, std::uint8_t send_token, BandWidth bandwidth, std::size_t channels)
{
    return CenterAccess::sync(center, [&] {
        const auto spec = net_spec(bandwidth, channels);
        return CenterAccess::net(center).create_tx(CenterAccess::graph(center), send_token, spec);
    });
}

NodeId create_inet(AudioCenter &center, std::uint8_t recv_token, BandWidth bandwidth, std::size_t channels)
{
    return CenterAccess::sync(center, [&] {
        const auto spec = net_spec(bandwidth, channels);
        return CenterAccess::net(center).create_rx(CenterAccess::graph(center), recv_token, spec);
    });
}

void add_net_destination(AudioCenter &center, NodeId sender, const NetDestination &dest)
{
    CenterAccess::sync(center, [&] {
        NetService::add_destination(CenterAccess::graph(center), sender, dest);
    });
}

void remove_net_destination(AudioCenter &center, NodeId sender, const NetDestination &dest)
{
    CenterAccess::sync(center, [&] {
        NetService::remove_destination(CenterAccess::graph(center), sender, dest);
    });
}

void set_muted(AudioCenter &center, NodeId receiver, const NetSourceId &source, bool muted)
{
    CenterAccess::sync(center, [&] {
        NetService::set_muted(CenterAccess::graph(center), receiver, source, muted);
    });
}

} // namespace aereborn
