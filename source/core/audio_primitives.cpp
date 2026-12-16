#include "audio_primitives.h"

#include <algorithm>
#include <cassert>
#include <cstring>

#if AEREBORN_OS_LINUX || defined(__APPLE__)
#include <pthread.h>
#include <sched.h>
#elif AEREBORN_OS_WINDOWS
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <timeapi.h>
#endif

using namespace aereborn;

std::vector<float> aereborn::channel_weights(ae_map map)
{
    if (!map.inputs || !map.outputs || (!map.weights && map.inputs != map.outputs))
        throw Error(RetCode::EPARAM);
    std::vector<float> weights;
    if (map.outputs > weights.max_size() / map.inputs)
        throw Error(RetCode::TOOLARGE);
    const auto count = map.inputs * map.outputs;
    if (map.weights)
    {
        weights.assign(map.weights, map.weights + count);
        for (const auto value : weights)
            if (!std::isfinite(value))
                throw Error(RetCode::EPARAM, "Matrix coefficients must be finite");
    }
    else
    {
        weights.resize(count);
        for (std::size_t i = 0; i < map.inputs; ++i)
            weights[i * map.inputs + i] = 1.0f;
    }
    return weights;
}

static std::size_t find_unity_source(const float *row, std::size_t input_channels, float gain) noexcept
{
    auto found = input_channels;
    for (std::size_t ch = 0; ch < input_channels; ++ch)
    {
        if (row[ch] == 0.0f)
            continue;
        if (found != input_channels || row[ch] * gain != 1.0f)
            return input_channels;
        found = ch;
    }
    return found;
}

void aereborn::configure_audio_thread(const char *name, int priority) noexcept
{
#if AEREBORN_OS_LINUX || defined(__APPLE__)
    const auto thread = pthread_self();
#if AEREBORN_OS_LINUX
    if (name && *name)
        pthread_setname_np(thread, name);
#else
    if (name && *name)
        pthread_setname_np(name);
    priority = sched_get_priority_min(SCHED_FIFO);
#endif
    if (priority > 0)
    {
        sched_param params{};
        params.sched_priority = priority;
        pthread_setschedparam(thread, SCHED_FIFO, &params);
    }
#elif AEREBORN_OS_WINDOWS
    (void)name;
    SetThreadPriority(GetCurrentThread(), priority);
#else
    (void)name;
    (void)priority;
#endif
}

void aereborn::configure_audio_clock_thread() noexcept
{
    configure_audio_thread("ae-clock", AUDIO_THREAD_PRIO_CLOCK);
#if AEREBORN_OS_WINDOWS
    struct TimerResolution
    {
        const bool requested = timeBeginPeriod(1) == TIMERR_NOERROR;
        ~TimerResolution()
        {
            if (requested)
                timeEndPeriod(1);
        }
    };
    thread_local const TimerResolution timer_resolution{};
#endif
}

void aereborn::apply_channel_map(IFBlock input, OFBlock output, View<const float> coefficients, float gain) noexcept
{
    const auto frames = output.frames();
    const auto input_channels = input.channels();
    assert(input.frames() == frames && coefficients.size() == input_channels * output.channels());

    for (std::size_t dst_ch = 0; dst_ch < output.channels(); ++dst_ch)
    {
        auto *dst = output.channel(dst_ch);
        const auto *row = coefficients.data() + dst_ch * input_channels;
        const auto unity_src = find_unity_source(row, input_channels, gain);
        if (unity_src < input_channels)
        {
            std::memcpy(dst, input.channel(unity_src), frames * sizeof(float));
            continue;
        }

        std::fill_n(dst, frames, 0.0f);
        for (std::size_t src_ch = 0; src_ch < input_channels; ++src_ch)
        {
            const auto weight = row[src_ch] * gain;
            if (weight == 0.0f)
                continue;
            const auto *src = input.channel(src_ch);
            for (std::size_t frame = 0; frame < frames; ++frame)
                dst[frame] += src[frame] * weight;
        }
    }
}

void Buffer::resize(std::size_t channels, std::size_t capacity_frames)
{
    if (channels == 0 || capacity_frames == 0)
        throw Error(RetCode::EPARAM);
    if (channels > samples_.max_size() / capacity_frames)
        throw Error(RetCode::TOOLARGE);
    const auto sample_count = channels * capacity_frames;
    const auto retained_samples = std::min(samples_.size(), sample_count);
    samples_.resize(sample_count);
    std::fill_n(samples_.begin(), retained_samples, 0.0f);
    channels_ = channels;
    capacity_frames_ = capacity_frames;
}

OFBlock Buffer::block(std::size_t frames) noexcept
{
    return {samples_.data(), channels_, frames, capacity_frames_};
}

void Buffer::clear() noexcept
{
    std::fill(samples_.begin(), samples_.end(), 0.0f);
}

constexpr std::uint64_t NodeId::port_mask;
constexpr std::uint64_t NodeId::max_node;
constexpr std::size_t NodeId::auto_port;
constexpr std::size_t NodeId::invalid_port;

bool PortSpec::valid() const noexcept
{
    return is_bandwidth(bandwidth) && channels > 0 && sample_bytes(format) != 0;
}
