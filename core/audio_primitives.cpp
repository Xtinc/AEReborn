#include "audio_primitives.h"
#include "platform.h"

#include <algorithm>

#if AEREBORN_OS_LINUX || defined(__APPLE__)
#include <pthread.h>
#include <sched.h>
#elif AEREBORN_OS_WINDOWS
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <timeapi.h>
#endif

namespace aereborn
{

void configure_audio_thread(const char *name) noexcept
{
#if AEREBORN_OS_LINUX || defined(__APPLE__)
    const auto thread = pthread_self();
#if AEREBORN_OS_LINUX
    if (name && *name)
        pthread_setname_np(thread, name);
    constexpr auto policy = SCHED_RR;
    const auto priority = sched_get_priority_max(policy) - 1;
#else
    if (name && *name)
        pthread_setname_np(name);
    constexpr auto policy = SCHED_FIFO;
    const auto priority = sched_get_priority_min(policy);
#endif
    if (priority >= 0)
    {
        sched_param params{};
        params.sched_priority = priority;
        pthread_setschedparam(thread, policy, &params);
    }
#elif AEREBORN_OS_WINDOWS
    (void)name;
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);

    constexpr UINT timer_period_ms = 1;
    struct TimerResolution
    {
        const bool requested = timeBeginPeriod(timer_period_ms) == TIMERR_NOERROR;

        ~TimerResolution()
        {
            if (requested)
                timeEndPeriod(timer_period_ms);
        }
    };
    thread_local const TimerResolution timer_resolution{};
#else
    (void)name;
#endif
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
constexpr std::size_t NodeId::invalid_port;

bool PortSpec::valid() const noexcept
{
    return is_bandwidth(bandwidth) && channels > 0 && sample_bytes(format) != 0;
}

} // namespace aereborn
