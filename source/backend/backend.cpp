#include "backend.h"

#include "core/audio_types.h"
#include "core/audio_primitives.h"
#include <algorithm>
#include <cassert>
#include <cmath>
#include <limits>

using namespace aereborn;

DeviceMap::DeviceMap(ae_map map)
    : weights(channel_weights(map)), inputs(map.inputs), outputs(map.outputs)
{
}

Backend::~Backend()
{
    assert(!endpoint_ && "Backend must release its endpoint before destruction");
}

void Backend::claim(Endpoint &endpoint)
{
    if (endpoint_)
        throw Error(RetCode::BUSY);
    if (!endpoint.capacity())
        throw Error(RetCode::ESTATE);
    if (endpoint.backend_bound_.exchange(true, std::memory_order_acq_rel))
        throw Error(RetCode::BUSY);
    endpoint_ = &endpoint;
}

void Backend::validate_channels(std::size_t requested_channels, std::size_t device_channels)
{
    if (device_channels != requested_channels)
        throw Error(RetCode::INVFMT);
}

void Backend::prepare(PortSpec device, std::size_t frames, double max_rate_offset, View<const float> coefficients)
{
    const auto logical = endpoint_->spec();
    const auto capture = is_capture();
    const auto src_fs = capture ? device.bandwidth : logical.bandwidth;
    const auto dst_fs = capture ? logical.bandwidth : device.bandwidth;
    const auto logical_frames = capture ? SincResampler::max_output_frames(src_fs, dst_fs, frames, max_rate_offset)
                                        : SincResampler::max_input_frames(src_fs, dst_fs, frames, max_rate_offset);
    if (logical_frames > target_frames())
        throw Error(RetCode::TOOLARGE);

    resampler_.prepare(logical.channels, src_fs, dst_fs, max_rate_offset);
    if (resampler_.needs_fir())
        device_planar_.resize(logical.channels, frames);
    logical_planar_.resize(logical.channels, logical_frames);
    if (!coefficients.empty())
    {
        raw_planar_.resize(device.channels, frames);
        channel_map_.assign(coefficients.begin(), coefficients.end());
    }
    logical_frames_ = logical_frames;
}

void Backend::release() noexcept
{
    assert(endpoint_);
    device_spec_ = {};
    device_max_frames_ = 0;
    logical_frames_ = 0;
    resampler_ = {};
    device_planar_ = {};
    logical_planar_ = {};
    raw_planar_ = {};
    std::vector<float>().swap(channel_map_);
    endpoint_->backend_bound_.store(false, std::memory_order_release);
    endpoint_ = nullptr;
}

void Backend::close_queue() noexcept
{
    endpoint_->close();
    resampler_.reset();
}

const Node *Backend::endpoint_node() const noexcept
{
    return bound() ? endpoint_ : nullptr;
}

PortSpec Backend::logical_spec() const noexcept
{
    return endpoint_ ? endpoint_->spec() : PortSpec{};
}

Result<std::size_t> Backend::endpoint_batch_limit(BandWidth rate) const noexcept
{
    const auto frames = endpoint_->io_frames();
    return frames ? Result<std::size_t>(frames) : frames_in_period(rate, endpoint_period());
}

void Backend::decode_to_capture(IBBlock input, double scale) noexcept
{
    const auto fir = resampler_.needs_fir();
    const auto planar = (fir ? device_planar_ : logical_planar_).block(input.frames());
    if (!uses_channel_map())
        decode_pcm(input, planar);
    else
    {
        const auto raw = raw_planar_.block(input.frames());
        decode_pcm(input, raw);
        apply_channel_map(raw, planar, {channel_map_.data(), channel_map_.size()});
    }
    if (fir)
        emit_capture(planar, scale);
    else
        endpoint_->ring_.write(planar);
}

void Backend::flush_capture_tail(std::size_t frames) noexcept
{
    const auto input = device_planar_.block(frames);
    input.clear();
    emit_capture(input, 1.0);
}

void Backend::emit_capture(IFBlock input, double scale) noexcept
{
    const auto output = logical_block(logical_frames_);
    const auto result = resampler_.process(input, output, scale);
    assert(result.consumed == input.frames());
    endpoint_->ring_.write(output.subblock(0, result.produced));
}

std::size_t Backend::read_playback(OFBlock output) noexcept
{
    // A zero-frame batch must leave the playback prefill gate untouched.
    return output.frames() && endpoint_->prefill_ready() ? endpoint_->ring_.read(output) : 0;
}

OBBlock Backend::encode_from_playback(IFBlock input, OBBlock output, double scale) noexcept
{
    auto source = input;
    if (resampler_.needs_fir())
    {
        const auto device = device_planar_.block(output.frames());
        const auto result = resampler_.process(input, device, scale);
        assert(result.consumed == input.frames());
        source = device.subblock(0, result.produced);
    }

    assert(source.frames() <= output.frames());
    const auto encoded = output.subblock(0, source.frames());
    if (encoded.frames())
    {
        if (uses_channel_map())
        {
            const auto mapped = raw_planar_.block(encoded.frames());
            apply_channel_map(source, mapped, {channel_map_.data(), channel_map_.size()});
            source = mapped;
        }
        encode_pcm(source, encoded);
    }
    return encoded;
}

Result<std::size_t> aereborn::frames_in_period(BandWidth rate, std::chrono::microseconds period) noexcept
{
    if (period.count() <= 0)
        return RetCode::EPARAM;
    const auto frames = frames_floor(rate, period);
    if (frames > std::numeric_limits<std::size_t>::max())
        return RetCode::TOOLARGE;
    if (!frames)
        return RetCode::EPARAM;
    return static_cast<std::size_t>(frames);
}

void PassiveBackend::start()
{
    if (!bound())
        throw Error(RetCode::ESTATE);
    if (running_)
        throw Error(RetCode::BUSY);
    open_queue(false);
    running_ = true;
}

void PassiveBackend::stop() noexcept
{
    if (!running_)
        return;
    close_queue();
    running_ = false;
}

void PassiveBackend::unbind() noexcept
{
    if (!bound())
        return;
    stop();
    release();
}
