#include "pcm_backend.h"
#include <algorithm>
#include <utility>

using namespace aereborn;

PassiveBackend::PassiveBackend(PortSpec spec, const char *invalid_spec) : spec_(spec)
{
    if (!valid_pcm_spec(spec_))
        throw Error(RetCode::EPARAM, invalid_spec);
}

void PassiveBackend::bind_pcm(Endpoint &endpoint)
{
    claim(endpoint);
    auto rollback = make_scope_exit([this]() noexcept { release(); });

    // Bound scratch size and the queue threshold for large endpoints.
    const auto period = std::min(endpoint_period(), std::chrono::microseconds(10000));
    const auto frames = frames_in_period(spec_.bandwidth, period).value_or_throw();
    validate_channels(endpoint.spec().channels, spec_.channels);
    prepare(spec_, frames, 0.0);
    complete_binding(spec_, frames);
    rollback.dismiss();
}

void PassiveBackend::validate_block(IBBlock block) const
{
    if (block.spec() != spec_)
        throw Error(RetCode::INVFMT);
    if (block.frames() && !block.byte_view().data())
        throw Error(RetCode::EPARAM);
}

PushSource::PushSource(PortSpec spec)
    : PassiveBackend(spec, "PushSource requires a valid interleaved PCM PortSpec")
{
}

void PushSource::bind(Capture &endpoint)
{
    bind_pcm(endpoint);
}

std::size_t PushSource::push(IBBlock input)
{
    validate_block(input);
    return transfer_pcm(input.byte_view().data(), input.frames());
}

std::size_t PushSource::transfer_pcm(const std::uint8_t *bytes, std::size_t total_frames) noexcept
{
    if (!running())
        return 0;

    const IBBlock input(bytes, spec_, total_frames);
    const auto max_frames = device_max_frames();
    const auto fir = uses_resampler();
    // FIR output depends on stream phase. Reserve room for the entire prepared output bound.
    const auto min_free_frames = fir ? logical_frames() : std::size_t{1};

    std::size_t accepted = 0;
    while (accepted < total_frames)
    {
        const auto free_frames = capture_free_frames();
        if (free_frames < min_free_frames)
            break;
        const auto limit = std::min(total_frames - accepted, max_frames);
        const auto frames = fir ? limit : std::min(limit, free_frames);
        decode_to_capture(input.subblock(accepted, frames), 1.0);
        accepted += frames;
    }
    return accepted;
}

PullSink::PullSink(PortSpec spec)
    : PassiveBackend(spec, "PullSink requires a valid interleaved PCM PortSpec")
{
}

void PullSink::bind(Playback &endpoint)
{
    bind_pcm(endpoint);
}

std::size_t PullSink::pull(OBBlock output)
{
    validate_block(output);
    return transfer_pcm(output.byte_view().data(), output.frames());
}

std::size_t PullSink::transfer_pcm(std::uint8_t *bytes, std::size_t total_frames) noexcept
{
    if (!running())
        return 0;

    const OBBlock output(bytes, spec_, total_frames);
    const auto max_frames = device_max_frames();
    std::size_t produced = 0;
    while (produced < total_frames)
    {
        const auto queued = available();
        const auto frames = std::min(total_frames - produced, max_frames);
        const auto requested = required_input(frames);
        if (queued < requested && (frames == 1 || queued < required_input(1)))
            break;

        const auto logical = logical_block(std::min(requested, queued));
        const auto received = read_playback(logical);
        const auto destination = output.subblock(produced, frames);
        const auto written = encode_from_playback(logical.subblock(0, received), destination, 1.0).frames();
        produced += written;
        if (written < frames)
            break;
    }
    return produced;
}

UsrCapture::UsrCapture(PortSpec spec, Callback callback)
    : ActiveBackend(false), spec_(spec), callback_(std::move(callback))
{
    if (!valid_pcm_spec(spec_) || !callback_)
        throw Error(RetCode::EPARAM, "UsrCapture requires valid interleaved PCM and a callback");
}

Result<OpenConfig> UsrCapture::on_open(bool capture, PortSpec, std::chrono::microseconds)
{
    if (!capture)
        return RetCode::EPARAM;
    return OpenConfig{spec_};
}

Result<std::size_t> UsrCapture::on_read(OBBlock output) noexcept
{
    output.clear();
    callback_(output);
    return output.frames();
}

UsrPlayback::UsrPlayback(PortSpec spec, Callback callback)
    : ActiveBackend(false), spec_(spec), callback_(std::move(callback))
{
    if (!valid_pcm_spec(spec_) || !callback_)
        throw Error(RetCode::EPARAM, "UsrPlayback requires valid interleaved PCM and a callback");
}

Result<OpenConfig> UsrPlayback::on_open(bool capture, PortSpec, std::chrono::microseconds)
{
    if (capture)
        return RetCode::EPARAM;
    return OpenConfig{spec_};
}

RetCode UsrPlayback::on_write(IBBlock input) noexcept
{
    callback_(input);
    return {};
}

NullBackend::NullBackend(SampleFormat format) : ActiveBackend(false), format_(format)
{
    if (!is_interleaved_pcm(format_))
        throw Error(RetCode::EPARAM);
}

Result<OpenConfig> NullBackend::on_open(bool, PortSpec logical, std::chrono::microseconds period)
{
    const auto count = frames_in_period(logical.bandwidth, period);
    if (!count)
        return count.ret_code();
    logical.format = format_;
    return OpenConfig{logical, count.value()};
}

Result<std::size_t> NullBackend::on_read(OBBlock output) noexcept
{
    output.clear();
    return output.frames();
}

RetCode NullBackend::on_write(IBBlock) noexcept
{
    return {};
}
