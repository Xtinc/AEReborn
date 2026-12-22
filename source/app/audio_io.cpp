#include "audio_io.h"
#include "backend/pcm_backend.h"
#include "backend/wav_backend.h"
#include "core/audio_primitives.h"
#include "plugins/user_dsp.h"
#include <cassert>
#include <limits>
#include <mutex>
#include <utility>

namespace
{
using namespace aereborn;

constexpr std::chrono::milliseconds wav_io_period{10};

void check_wav_path(const std::string &path)
{
    if (path.find('\0') != std::string::npos)
        throw Error(RetCode::EPARAM, "WAV path contains NUL");
}

template <class Endpoint, class Driver> void bind_driver(Driver &driver, Node &node)
{
    assert(dynamic_cast<Endpoint *>(&node));
    driver.bind(static_cast<Endpoint &>(node));
}

template <class Endpoint, class Driver>
struct ActiveBinding : NodeBinding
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

struct DspBinding final : NodeBinding
{
    void bind(NodeId, Node &node) override { dsp = &static_cast<UserDsp &>(node); }
    void start() override { dsp->start(); }
    void stop() noexcept override { dsp->stop(); }
    void unbind() noexcept override
    {
        if (dsp)
            dsp->stop();
        dsp = nullptr;
    }

    UserDsp *dsp = nullptr;
};

struct WavOutputBinding final : ActiveBinding<Playback, WavPlayback>
{
    WavOutputBinding(DiagJournal &journal, const std::string &path, SampleFormat format, std::chrono::seconds duration)
        : ActiveBinding(path, format, duration), journal(journal), file(path.substr(file_name_offset(path))) {}

    void bind(NodeId node, Node &endpoint) override
    {
        ActiveBinding::bind(node, endpoint);
        id = node;
        driver.set_exit_signal([](void *context) noexcept {
            static_cast<WavOutputBinding *>(context)->report_failure();
        }, this);
    }

    void start() override
    {
        if (driver.running())
            throw Error(RetCode::BUSY);
        driver.stop(); // Join any worker that exited on its own before resetting reported.
        reported = false;
        driver.start();
    }

    void stop() noexcept override
    {
        driver.stop();
        report_failure(); // Flushing may fail on an explicit stop.
    }

    void unbind() noexcept override
    {
        driver.unbind();
        report_failure(); // Finalizing the WAV header may also fail.
    }

    void report_failure() noexcept
    {
        const auto error = driver.last_error();
        if (!reported && !error)
        {
            journal.record(JournalLevel::Error, "wav", id, error, "write failed: %s", file.c_str());
            reported = true;
        }
    }

    DiagJournal &journal;
    std::string file;
    NodeId id;
    bool reported = false; // Read on the control thread only after joining the worker.
};

template <class Endpoint, class Driver>
struct PassiveBinding : TransferBinding
{
    // Constructing the driver validates the PCM spec before the frame limit is calculated.
    explicit PassiveBinding(PortSpec spec)
        : driver_(spec),
          max_frames_(std::numeric_limits<std::size_t>::max() / spec.channels / sample_bytes(spec.format))
    {
    }

    void bind(NodeId, Node &node) override { bind_driver<Endpoint>(driver_, node); }
    const Backend *backend() const noexcept override { return &driver_; }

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

  protected:
    template <class Byte> std::size_t transfer_pcm(Byte *data, std::size_t frames) noexcept
    {
        if (frames > max_frames_)
            return 0;

        const std::lock_guard<std::mutex> lock(mutex_);
        return driver_.transfer_pcm(data, frames);
    }

  private:
    Driver driver_;
    std::mutex mutex_;
    const std::size_t max_frames_;
};

struct PushBinding final : PassiveBinding<Capture, PushSource>
{
    using PassiveBinding::PassiveBinding;
    std::size_t push_pcm(const void *data, std::size_t frames) noexcept override
    {
        return transfer_pcm(static_cast<const std::uint8_t *>(data), frames);
    }
};

struct PullBinding final : PassiveBinding<Playback, PullSink>
{
    using PassiveBinding::PassiveBinding;
    std::size_t pull_pcm(void *data, std::size_t frames) noexcept override
    {
        return transfer_pcm(static_cast<std::uint8_t *>(data), frames);
    }
};

template <class Callback>
auto pcm_transfer(Callback callback, void *user_data, const char *name)
{
    if (!callback)
        throw Error(RetCode::EPARAM, std::string(name) + ": callback must not be null");
    return [callback, user_data](auto block) noexcept {
        callback(block.byte_view().data(), block.frames(), describe(block.spec()), user_data);
    };
}

// PCM, callback and WAV endpoints all follow the graph clock.
template <class Endpoint>
NodeId add_pcm_endpoint(GraphService &graph, PortSpec spec, std::chrono::microseconds period,
                        std::unique_ptr<NodeBinding> binding, std::size_t batch = 0)
{
    auto endpoint = std::make_unique<Endpoint>(spec.bandwidth, spec.channels, period, batch, EndpointClock::Graph);
    return graph.add_endpoint(std::move(endpoint), std::move(binding));
}

template <class Endpoint, class Driver>
NodeId create_callback_endpoint(GraphService &graph, PortSpec spec, typename Driver::Callback transfer,
                                std::size_t frames)
{
    const auto batch = frames ? frames : max_block_frames(spec.bandwidth, graph.block_period());
    auto binding = std::make_unique<ActiveBinding<Endpoint, Driver>>(spec, std::move(transfer));
    const auto period = frame_duration_ceil(spec.bandwidth, batch);
    return add_pcm_endpoint<Endpoint>(graph, spec, period, std::move(binding), batch);
}

} // namespace

namespace aereborn
{

namespace io
{

NodeId create_iwav(GraphService &graph, const std::string &path, int repeat)
{
    check_wav_path(path);
    using Binding = ActiveBinding<Capture, WavCapture>;
    auto binding = std::make_unique<Binding>(path, repeat);
    const auto input = binding->driver.probe();
    if (!input)
    {
        const auto status = input.ret_code();
        throw Error(status, "create_iwav \"" + path + "\": " + status.what());
    }
    return add_pcm_endpoint<Capture>(graph, input.value(), wav_io_period, std::move(binding));
}

NodeId create_owav(GraphService &graph, const std::string &path, PortSpec spec, std::chrono::seconds segment_duration)
{
    check_wav_path(path);
    try
    {
        throw_if_error(WavFile::max_write_frames(spec).ret_code());
        auto binding = std::make_unique<WavOutputBinding>(graph.journal(), path, spec.format, segment_duration);
        return add_pcm_endpoint<Playback>(graph, spec, wav_io_period, std::move(binding));
    }
    catch (const Error &error)
    {
        throw Error(error.code(), "create_owav \"" + path + "\": " + error.what());
    }
}

NodeId create_icallback(GraphService &graph, PortSpec spec, ae_icallback callback, void *user_data, std::size_t frames)
{
    return create_callback_endpoint<Capture, UsrCapture>(graph, spec, pcm_transfer(callback, user_data, __func__), frames);
}

NodeId create_ocallback(GraphService &graph, PortSpec spec, ae_ocallback callback, void *user_data, std::size_t frames)
{
    return create_callback_endpoint<Playback, UsrPlayback>(graph, spec, pcm_transfer(callback, user_data, __func__), frames);
}

NodeId create_dsp(GraphService &graph, const std::string &name, PortSpec input, std::size_t output_channels,
                  std::uint32_t period_multiplier, ae_dsp_callback callback, void *user)
{
    return graph.add_endpoint(std::make_unique<UserDsp>(input, output_channels, period_multiplier, callback, user),
                              std::make_unique<DspBinding>(), name);
}

NodeId create_ipush(GraphService &graph, PortSpec spec)
{
    return add_pcm_endpoint<Capture>(graph, spec, graph.block_duration(), std::make_unique<PushBinding>(spec));
}

NodeId create_opull(GraphService &graph, PortSpec spec)
{
    return add_pcm_endpoint<Playback>(graph, spec, graph.block_duration(), std::make_unique<PullBinding>(spec));
}

std::size_t push(GraphService &graph, NodeId node, const void *data, std::size_t frames) noexcept
{
    if (!data || !frames)
        return 0;
    if (const auto binding = graph.find_transfer_binding(node))
        return binding->push_pcm(data, frames);
    return 0;
}

std::size_t pull(GraphService &graph, NodeId node, void *data, std::size_t frames) noexcept
{
    if (!data || !frames)
        return 0;
    if (const auto binding = graph.find_transfer_binding(node))
        return binding->pull_pcm(data, frames);
    return 0;
}

} // namespace io
} // namespace aereborn
