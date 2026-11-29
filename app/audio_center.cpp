#include "audio_interface.h"
#include "backend/pull_sink.h"
#include "backend/push_source.h"
#include "backend/usr_capture.h"
#include "backend/usr_playback.h"
#include "backend/wav_backend.h"
#include "core/command_queue.h"
#include "device_service.h"
#include "graph_service.h"
#include "player_service.h"
#include <cassert>
#include <functional>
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
        : driver(spec), max_frames_(std::numeric_limits<std::size_t>::max() / spec.channels / sample_bytes(spec.format))
    {
    }

    void bind(Node &node) override { bind_driver<Endpoint>(driver, node); }
    const Backend *backend() const noexcept override { return &driver; }

    void start() override
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        driver.start();
    }

    void stop() noexcept override
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        driver.stop();
    }

    void unbind() noexcept override
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        driver.unbind();
    }

    Driver driver;

    template <class Byte> std::size_t transfer(Byte *data, std::size_t frames) noexcept
    {
        if (frames > max_frames_)
            return 0;

        const std::lock_guard<std::mutex> lock(mutex_);
        return driver.transfer_pcm(data, frames);
    }

  private:
    std::mutex mutex_;
    const std::size_t max_frames_;
};

using PushBinding = PassiveBinding<Capture, PushSource>;
using PullBinding = PassiveBinding<Playback, PullSink>;

template <class Endpoint, class Binding>
NodeId add_pcm_endpoint(GraphService &graph, PortSpec spec, std::chrono::microseconds io_period,
                        std::shared_ptr<Binding> binding)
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

template <class Binding, class Byte>
std::size_t transfer_pcm(GraphService &graph, NodeId node, Byte *data, std::size_t frames) noexcept
{
    if (!data || !frames)
        return 0;
    const auto binding = graph.find_binding(node);
    auto *endpoint = dynamic_cast<Binding *>(binding.get());
    return endpoint ? endpoint->transfer(data, frames) : 0;
}

} // namespace

AudioCenter::AudioCenter(BlockPeriod period)
    : commands_(std::make_unique<CommandQueue>())
{
    commands_->sync([&] {
        auto graph = std::make_unique<GraphService>(*commands_, period);
        auto devices = std::make_unique<DeviceService>(*commands_, *graph);
        auto players = std::make_unique<PlayerService>(*commands_, *graph);
        devices_ = std::move(devices);
        players_ = std::move(players);
        graph_ = std::move(graph);
    });
}

AudioCenter::~AudioCenter() noexcept
{
    const auto shutdown = [this]() noexcept {
        devices_->shutdown();
        players_->shutdown();
        graph_.reset();
        players_.reset();
        devices_.reset();
    };
    commands_->stop(std::cref(shutdown)); // stop() joins before the borrowed callable goes out of scope.
}

NodeId AudioCenter::create_idev(const DevConfig &config, DevFlags flags)
{
    return commands_->sync([&] { return devices_->create_idev(config, flags); });
}

NodeId AudioCenter::create_odev(const DevConfig &config, DevFlags flags)
{
    return commands_->sync([&] { return devices_->create_odev(config, flags); });
}

void AudioCenter::set_device_callback(DeviceNotifyCallback callback, void *user_data)
{
    commands_->sync([&] { devices_->set_callback(callback, user_data); });
}

NodeId AudioCenter::create_player(BandWidth bandwidth, std::size_t channels, std::size_t voices,
                                  std::chrono::microseconds io_period)
{
    return commands_->sync([&] { return players_->create_player(bandwidth, channels, voices, io_period); });
}

void AudioCenter::play(NodeId player, const std::string &path, int repeat, bool high_priority, float gain)
{
    commands_->sync([&] { players_->play(player, path, repeat, high_priority, gain); });
}

void AudioCenter::stop_play(NodeId player, const std::string &path)
{
    commands_->sync([&] { players_->stop_play(player, path); });
}

void AudioCenter::stop_play(NodeId player)
{
    commands_->sync([&] { players_->stop_play(player); });
}

void AudioCenter::stop_play(const std::string &path)
{
    commands_->sync([&] { players_->stop_play(path); });
}

void AudioCenter::set_player_gain(float gain)
{
    commands_->sync([&] { players_->set_gain(gain); });
}

NodeId AudioCenter::create_iwav(const std::string &path, int repeat)
{
    return commands_->sync([&] {
        using Binding = ActiveBinding<Capture, WavCapture>;
        auto binding = repeat > 0 ? std::make_shared<Binding>(path, WavCapture::Repeat{static_cast<std::size_t>(repeat)})
                                  : std::make_shared<Binding>(path, repeat < 0);
        const auto spec = binding->driver.probe().value_or_throw();
        auto endpoint = std::make_unique<Capture>(spec.bandwidth, spec.channels, wav_io_period);
        return graph_->add_endpoint(std::move(endpoint), std::move(binding));
    });
}

NodeId AudioCenter::create_owav(const std::string &path, PortSpec spec, std::chrono::seconds segment_duration)
{
    return commands_->sync([&] {
        if (!spec.valid())
            throw Error(RetCode::EPARAM);
        throw_if_error(WavFile::max_write_frames(spec).ret_code());
        auto endpoint = std::make_unique<Playback>(spec.bandwidth, spec.channels, wav_io_period);
        auto binding = std::make_shared<ActiveBinding<Playback, WavPlayback>>(path, spec.format, segment_duration,
                                                                             WavFile::WriteMode::Exclusive);
        return graph_->add_endpoint(std::move(endpoint), std::move(binding));
    });
}

NodeId AudioCenter::create_icallback(PortSpec spec, AudioCallback callback, void *user_data,
                                    std::chrono::microseconds io_period)
{
    return commands_->sync([&] {
        if (!callback)
            throw Error(RetCode::EPARAM);
        const auto transfer = [callback, user_data](OBBlock block) noexcept {
            callback(nullptr, block.byte_view().data(), block.frames(), block.spec(), user_data);
        };
        auto binding = std::make_shared<ActiveBinding<Capture, UsrCapture>>(spec, transfer);
        return add_pcm_endpoint<Capture>(*graph_, spec, io_period, std::move(binding));
    });
}

NodeId AudioCenter::create_ocallback(PortSpec spec, AudioCallback callback, void *user_data,
                                    std::chrono::microseconds io_period)
{
    return commands_->sync([&] {
        if (!callback)
            throw Error(RetCode::EPARAM);
        const auto transfer = [callback, user_data](IBBlock block) noexcept {
            callback(block.byte_view().data(), nullptr, block.frames(), block.spec(), user_data);
        };
        auto binding = std::make_shared<ActiveBinding<Playback, UsrPlayback>>(spec, transfer);
        return add_pcm_endpoint<Playback>(*graph_, spec, io_period, std::move(binding));
    });
}

NodeId AudioCenter::create_ipush(PortSpec spec, std::chrono::microseconds io_period)
{
    return commands_->sync([&] {
        auto binding = std::make_shared<PushBinding>(spec);
        return add_pcm_endpoint<Capture>(*graph_, spec, io_period, std::move(binding));
    });
}

NodeId AudioCenter::create_opull(PortSpec spec, std::chrono::microseconds io_period)
{
    return commands_->sync([&] {
        auto binding = std::make_shared<PullBinding>(spec);
        return add_pcm_endpoint<Playback>(*graph_, spec, io_period, std::move(binding));
    });
}

std::size_t AudioCenter::push(NodeId node, const void *data, std::size_t frames) noexcept
{
    return transfer_pcm<PushBinding>(*graph_, node, static_cast<const std::uint8_t *>(data), frames);
}

std::size_t AudioCenter::pull(NodeId node, void *data, std::size_t frames) noexcept
{
    return transfer_pcm<PullBinding>(*graph_, node, static_cast<std::uint8_t *>(data), frames);
}

NodeId AudioCenter::create_mixer(BandWidth bandwidth, std::size_t channels, std::size_t inputs)
{
    return commands_->sync([&] { return graph_->create_mixer(bandwidth, channels, inputs); });
}

NodeId AudioCenter::create_matrix(BandWidth bandwidth, const ChannelMap &map, float gain)
{
    return commands_->sync([&] {
        const auto &coefficients = map.coefficients();
        return graph_->create_matrix(bandwidth, map.input_channels(), map.output_channels(),
                                     {coefficients.data(), coefficients.size()}, gain);
    });
}

NodeId AudioCenter::create_convert(PortSpec input, PortSpec output)
{
    return commands_->sync([&] { return graph_->create_convert(input, output); });
}

PortSpec AudioCenter::output_spec(NodeId port) const
{
    return commands_->sync([&] { return graph_->output_spec(port); });
}

void AudioCenter::connect(NodeId from, NodeId to)
{
    commands_->sync([&] { graph_->connect(from, to); });
}

void AudioCenter::disconnect(NodeId from, NodeId to)
{
    commands_->sync([&] { graph_->disconnect(from, to); });
}

void AudioCenter::disconnect(NodeId to)
{
    commands_->sync([&] { graph_->disconnect(to); });
}

void AudioCenter::remove(NodeId node)
{
    commands_->sync([&] { graph_->remove(node); });
}

void AudioCenter::commit()
{
    commands_->sync([&] {
        graph_->commit();
        devices_->publish_starts();
    });
}

void AudioCenter::start()
{
    commands_->sync([&] {
        graph_->start();
        devices_->publish_starts();
    });
}

void AudioCenter::stop() noexcept
{
    commands_->sync([&]() noexcept { graph_->stop(); });
}

void AudioCenter::set_paused(NodeId node, bool paused)
{
    commands_->sync([&] { graph_->set_paused(node, paused); });
}

void AudioCenter::set_gain(NodeId matrix, float gain)
{
    commands_->sync([&] { graph_->set_gain(matrix, gain); });
}

void AudioCenter::set_muted(NodeId mixer_port, bool muted)
{
    commands_->sync([&] { graph_->set_muted(mixer_port, muted); });
}

void AudioCenter::set_high_priority(NodeId mixer_port, bool high)
{
    commands_->sync([&] { graph_->set_high_priority(mixer_port, high); });
}

std::string AudioCenter::dump_json() const
{
    return commands_->sync([&] { return graph_->dump_json(); });
}

} // namespace aereborn
