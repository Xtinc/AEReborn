#include "audio_plugins.h"
#include "center_access.h"
#include "device_service.h"
#include "player_service.h"
#include "backend/callback_capture.h"
#include "backend/callback_playback.h"
#include "backend/pull_playback.h"
#include "backend/push_capture.h"
#include "backend/wav_backend.h"
#include "plugins/convert.h"
#include "plugins/matrix.h"
#include "plugins/mixer.h"
#include <cassert>
#include <limits>
#include <mutex>
#include <utility>

namespace aereborn
{
namespace
{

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
    const auto binding = CenterAccess::find_transfer_binding(center, node);
    if (auto *endpoint = dynamic_cast<Binding *>(binding.get()))
        return endpoint->transfer_pcm(data, frames);
    return 0;
}

template <class Endpoint>
NodeId add_pcm_endpoint(GraphService &graph, PortSpec spec, std::chrono::microseconds io_period,
                        std::shared_ptr<NodeBinding> binding)
{
    // The binding validates bandwidth. Reject sub-frame periods before allocating the queue.
    constexpr auto micros_per_second = 1000000u;
    const auto rate = static_cast<std::uint32_t>(spec.bandwidth);
    const std::chrono::microseconds min_period{(micros_per_second + rate - 1) / rate};
    if (io_period < min_period)
        throw Error(RetCode::EPARAM);
    auto endpoint = std::make_unique<Endpoint>(spec.bandwidth, spec.channels, io_period);
    return graph.add_endpoint(std::move(endpoint), std::move(binding));
}

} // namespace

NodeId create_idev(AudioCenter &center, const DevConfig &config, DevFlags flags)
{
    return CenterAccess::sync(center, [&] {
        return CenterAccess::devices(center).create_idev(CenterAccess::graph(center), config, flags);
    });
}

NodeId create_odev(AudioCenter &center, const DevConfig &config, DevFlags flags)
{
    return CenterAccess::sync(center, [&] {
        return CenterAccess::devices(center).create_odev(CenterAccess::graph(center), config, flags);
    });
}

void set_device_callback(AudioCenter &center, DeviceNotifyCallback callback, void *user_data)
{
    CenterAccess::sync(center, [&] { CenterAccess::devices(center).set_callback(callback, user_data); });
}

NodeId create_player(AudioCenter &center, BandWidth bandwidth, std::size_t channels, std::size_t voices,
                     std::chrono::microseconds io_period)
{
    return CenterAccess::sync(center, [&] {
        return CenterAccess::players(center).create_player(CenterAccess::graph(center), bandwidth, channels, voices,
                                                           io_period);
    });
}

void play(AudioCenter &center, NodeId player, const std::string &path, int repeat, bool high_priority, float gain)
{
    CenterAccess::sync(center, [&] {
        CenterAccess::players(center).play(CenterAccess::graph(center), player, path, repeat, high_priority, gain);
    });
}

void stop_play(AudioCenter &center, NodeId player, const std::string &path)
{
    CenterAccess::sync(center, [&] {
        CenterAccess::players(center).stop_play(CenterAccess::graph(center), player, path);
    });
}

void stop_play(AudioCenter &center, NodeId player)
{
    CenterAccess::sync(center, [&] { CenterAccess::players(center).stop_play(CenterAccess::graph(center), player); });
}

void stop_play(AudioCenter &center, const std::string &path)
{
    CenterAccess::sync(center, [&] { CenterAccess::players(center).stop_play(path); });
}

void set_player_gain(AudioCenter &center, float gain)
{
    CenterAccess::sync(center, [&] { CenterAccess::players(center).set_gain(gain); });
}

NodeId create_iwav(AudioCenter &center, const std::string &path, int repeat)
{
    return CenterAccess::sync(center, [&] {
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
        if (!spec.valid())
            throw Error(RetCode::EPARAM);
        throw_if_error(WavFile::max_write_frames(spec).ret_code());
        auto endpoint = std::make_unique<Playback>(spec.bandwidth, spec.channels, wav_io_period);
        auto binding = std::make_shared<ActiveBinding<Playback, WavPlayback>>(path, spec.format, segment_duration,
                                                                             WavFile::WriteMode::Exclusive);
        return CenterAccess::graph(center).add_endpoint(std::move(endpoint), std::move(binding));
    });
}

NodeId create_icallback(AudioCenter &center, PortSpec spec, AudioCallback callback, void *user_data,
                        std::chrono::microseconds io_period)
{
    return CenterAccess::sync(center, [&] {
        if (!callback)
            throw Error(RetCode::EPARAM);
        const auto transfer = [callback, user_data](OBBlock block) noexcept {
            callback(nullptr, block.byte_view().data(), block.frames(), block.spec(), user_data);
        };
        auto binding = std::make_shared<ActiveBinding<Capture, UsrCapture>>(spec, transfer);
        return add_pcm_endpoint<Capture>(CenterAccess::graph(center), spec, io_period, std::move(binding));
    });
}

NodeId create_ocallback(AudioCenter &center, PortSpec spec, AudioCallback callback, void *user_data,
                        std::chrono::microseconds io_period)
{
    return CenterAccess::sync(center, [&] {
        if (!callback)
            throw Error(RetCode::EPARAM);
        const auto transfer = [callback, user_data](IBBlock block) noexcept {
            callback(block.byte_view().data(), nullptr, block.frames(), block.spec(), user_data);
        };
        auto binding = std::make_shared<ActiveBinding<Playback, UsrPlayback>>(spec, transfer);
        return add_pcm_endpoint<Playback>(CenterAccess::graph(center), spec, io_period, std::move(binding));
    });
}

NodeId create_ipush(AudioCenter &center, PortSpec spec, std::chrono::microseconds io_period)
{
    return CenterAccess::sync(center, [&] {
        auto binding = std::make_shared<PushBinding>(spec);
        return add_pcm_endpoint<Capture>(CenterAccess::graph(center), spec, io_period, std::move(binding));
    });
}

NodeId create_opull(AudioCenter &center, PortSpec spec, std::chrono::microseconds io_period)
{
    return CenterAccess::sync(center, [&] {
        auto binding = std::make_shared<PullBinding>(spec);
        return add_pcm_endpoint<Playback>(CenterAccess::graph(center), spec, io_period, std::move(binding));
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

NodeId create_convert(AudioCenter &center, PortSpec input, PortSpec output)
{
    return CenterAccess::sync(center, [&] {
        return CenterAccess::graph(center).add_node(std::make_unique<Convert>(input, output));
    });
}

void set_gain(AudioCenter &center, NodeId matrix, float gain)
{
    CenterAccess::sync(center, [&] { CenterAccess::graph(center).node<Matrix>(matrix).set_gain(gain); });
}

void set_muted(AudioCenter &center, NodeId mixer_port, bool muted)
{
    CenterAccess::sync(center, [&] {
        CenterAccess::graph(center).node<Mixer>(mixer_port.base()).set_muted(mixer_port.port(), muted);
    });
}

void set_high_priority(AudioCenter &center, NodeId mixer_port, bool high)
{
    CenterAccess::sync(center, [&] {
        CenterAccess::graph(center).node<Mixer>(mixer_port.base()).set_high_priority(mixer_port.port(), high);
    });
}

} // namespace aereborn
