#include "aereborn_cpp.h"
#include "center_access.h"
#include "audio_io.h"
#include "backend/wav_backend.h"
#include "core/audio_primitives.h"
#include <cassert>
#include <limits>
#include <mutex>
#include <utility>

namespace
{
using namespace aereborn;

constexpr std::chrono::milliseconds wav_io_period{10};

NodeName wav_name(const std::string &path)
{
    if (path.find('\0') != std::string::npos)
        throw Error(RetCode::EPARAM, "WAV path contains NUL");
    return {path.substr(file_name_offset(path)), true};
}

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

    void bind(NodeId, Node &node) override { bind_driver<Endpoint>(driver, node); }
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
        : driver_(spec),
          max_frames_(std::numeric_limits<std::size_t>::max() / spec.channels / sample_bytes(spec.format))
    {
    }

    void bind(NodeId, Node &node) override { bind_driver<Endpoint>(driver_, node); }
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

template <class Callback>
auto pcm_transfer(Callback callback, void *user_data, const char *name)
{
    if (!callback)
        throw Error(RetCode::EPARAM, std::string(name) + ": callback must not be null");
    return [callback, user_data](auto block) noexcept {
        callback(block.byte_view().data(), block.frames(), block.spec(), user_data);
    };
}

template <class Endpoint, class Driver>
NodeId create_callback_endpoint(AudioCenter &center, PortSpec spec, typename Driver::Callback transfer,
                                std::size_t frames, const std::string &name)
{
    return CenterAccess::sync(center, [&](auto &state) {
        const auto batch = frames ? frames : max_block_frames(spec.bandwidth, state.graph->block_period());
        auto binding = std::make_unique<ActiveBinding<Endpoint, Driver>>(spec, std::move(transfer));
        const auto period = frame_duration_ceil(spec.bandwidth, batch);
        auto endpoint = std::make_unique<Endpoint>(spec.bandwidth, spec.channels, period, batch, EndpointClock::Graph);
        return state.graph->add_endpoint(std::move(endpoint), std::move(binding), {name});
    });
}

template <class Endpoint, class Binding>
NodeId create_transfer_endpoint(AudioCenter &center, PortSpec spec, const std::string &name)
{
    return CenterAccess::sync(center, [&](auto &state) {
        auto binding = std::make_unique<Binding>(spec);
        auto endpoint = std::make_unique<Endpoint>(spec.bandwidth, spec.channels, state.graph->block_duration(), 0,
                                                   EndpointClock::Graph);
        return state.graph->add_transfer_endpoint(std::move(endpoint), std::move(binding), name);
    });
}

} // namespace

namespace aereborn
{

NodeId create_iwav(AudioCenter &center, const std::string &path, int repeat)
{
    return CenterAccess::sync(center, [&](auto &state) {
        auto name = wav_name(path);
        using Binding = ActiveBinding<Capture, WavCapture>;
        auto binding = std::make_unique<Binding>(path, repeat);
        const auto input = binding->driver.probe();
        if (!input)
        {
            const auto status = input.ret_code();
            throw Error(status, "create_iwav \"" + path + "\": " + status.what());
        }
        const auto spec = input.value();
        auto endpoint = std::make_unique<Capture>(spec.bandwidth, spec.channels, wav_io_period, 0, EndpointClock::Graph);
        return state.graph->add_endpoint(std::move(endpoint), std::move(binding), std::move(name));
    });
}

NodeId create_owav(AudioCenter &center, const std::string &path, PortSpec spec, std::chrono::seconds segment_duration)
{
    return CenterAccess::sync(center, [&](auto &state) {
        auto name = wav_name(path);
        try
        {
            throw_if_error(WavFile::max_write_frames(spec).ret_code());
            auto endpoint = std::make_unique<Playback>(spec.bandwidth, spec.channels, wav_io_period, 0, EndpointClock::Graph);
            auto binding = std::make_unique<ActiveBinding<Playback, WavPlayback>>(path, spec.format, segment_duration);
            return state.graph->add_endpoint(std::move(endpoint), std::move(binding), std::move(name));
        }
        catch (const Error &error)
        {
            throw Error(error.code(), "create_owav \"" + path + "\": " + error.what());
        }
    });
}

NodeId add_icallback(AudioCenter &center, PortSpec spec, UsrCapture::Callback transfer, std::size_t frames,
                     const std::string &name)
{
    return create_callback_endpoint<Capture, UsrCapture>(center, spec, std::move(transfer), frames, name);
}

NodeId add_ocallback(AudioCenter &center, PortSpec spec, UsrPlayback::Callback transfer, std::size_t frames,
                     const std::string &name)
{
    return create_callback_endpoint<Playback, UsrPlayback>(center, spec, std::move(transfer), frames, name);
}

NodeId create_icallback(AudioCenter &center, PortSpec spec, ICallback callback, void *user_data,
                        std::size_t frames, const std::string &name)
{
    return add_icallback(center, spec, pcm_transfer(callback, user_data, __func__), frames, name);
}

NodeId create_ocallback(AudioCenter &center, PortSpec spec, OCallback callback, void *user_data,
                        std::size_t frames, const std::string &name)
{
    return add_ocallback(center, spec, pcm_transfer(callback, user_data, __func__), frames, name);
}

NodeId create_ipush(AudioCenter &center, PortSpec spec, const std::string &name)
{
    return create_transfer_endpoint<Capture, PushBinding>(center, spec, name);
}

NodeId create_opull(AudioCenter &center, PortSpec spec, const std::string &name)
{
    return create_transfer_endpoint<Playback, PullBinding>(center, spec, name);
}

std::size_t push(AudioCenter &center, NodeId node, const void *data, std::size_t frames) noexcept
{
    return transfer_pcm<PushBinding>(center, node, static_cast<const std::uint8_t *>(data), frames);
}

std::size_t pull(AudioCenter &center, NodeId node, void *data, std::size_t frames) noexcept
{
    return transfer_pcm<PullBinding>(center, node, static_cast<std::uint8_t *>(data), frames);
}

} // namespace aereborn
