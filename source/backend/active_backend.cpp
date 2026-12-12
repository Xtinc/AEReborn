#include "backend.h"
#include "core/audio_message.h"

#include "aereborn_cpp.h"
#include "core/error_handling.h"
#include "core/audio_primitives.h"
#include <algorithm>
#include <cassert>
#include <cmath>
#include <limits>

using namespace aereborn;

namespace
{

using Clock = std::chrono::steady_clock;
using Milliseconds = std::chrono::milliseconds;
using Microseconds = std::chrono::microseconds;

bool is_identity_map(std::size_t channels, View<const float> coefficients) noexcept
{
    for (std::size_t out_ch = 0; out_ch < channels; ++out_ch)
        for (std::size_t in_ch = 0; in_ch < channels; ++in_ch)
            if (coefficients[out_ch * channels + in_ch] != (out_ch == in_ch ? 1.0f : 0.0f))
                return false;
    return true;
}

} // namespace

void ActiveBackend::bind(Endpoint &endpoint, View<const float> coefficients)
{
    claim(endpoint);
    auto rollback = make_scope_exit([this]() noexcept {
        on_close();
        release();
    });

    const auto logical = endpoint.spec();
    auto requested = logical;
    if (!coefficients.empty())
    {
        assert(coefficients.size() % logical.channels == 0);
        requested.channels = coefficients.size() / logical.channels;
        if (requested.channels == logical.channels && is_identity_map(logical.channels, coefficients))
            coefficients = {};
    }

    const auto config = on_open(is_capture(), requested, endpoint_period()).value_or_throw();
    const auto device = config.spec;
    if (!valid_pcm_spec(device))
        throw Error(RetCode::EPARAM);
    validate_channels(requested.channels, device.channels);
    const auto limit = endpoint_batch_limit(device.bandwidth).value_or_throw();
    const auto frames = config.max_frames ? config.max_frames : limit;
    if (frames > limit)
        throw Error(RetCode::TOOLARGE);

    prepare(device, frames, async_ ? asrc_.max_correction() : 0.0, coefficients);
    const auto width = sample_bytes(device.format);
    if (frames > device_bytes_.max_size() / device.channels / width)
        throw Error(RetCode::TOOLARGE);
    std::vector<std::uint8_t> device_bytes(frames * device.channels * width);
    throw_if_error(on_bind_ready(device));
    device_bytes_.swap(device_bytes);
    complete_binding(device, frames);
    last_error_.store({}, std::memory_order_release);
    rollback.dismiss();
    AUDIO_INFO_PRINT("type=%s logical=%uHz/%zuch dev=%uHz/%zuch/fmt=%u max_frames=%zu async=%d fir=%d map=%d",
                     type_name(), static_cast<unsigned>(logical.bandwidth), logical.channels,
                     static_cast<unsigned>(device.bandwidth), device.channels, static_cast<unsigned>(device.format),
                     frames, async_, uses_resampler(), uses_channel_map());
}

bool ActiveBackend::running() const noexcept
{
    return state() != State::Stopped;
}

const char *ActiveBackend::state_name() const noexcept
{
    switch (state())
    {
    case State::Stopped: return "Stopped";
    case State::Running: return "Running";
    case State::Stopping: return drains_on_stop() ? "Draining" : "Stopping";
    }
    return "?";
}

void ActiveBackend::set_exit_signal(void (*signal)(void *), void *context) noexcept
{
    assert(!worker_.joinable());
    exit_signal_ = signal;
    exit_context_ = context;
}

float ActiveBackend::drift_ppm() const noexcept
{
    return static_cast<float>(asrc_.drift_ppm());
}

Milliseconds ActiveBackend::io_timeout() const noexcept
{
    // Ten periods, rounded up to the wait API's millisecond resolution.
    const auto us = endpoint_period().count();
    const auto ms = us / 100 + (us % 100 != 0);
    return Milliseconds(std::max<std::int64_t>(500, std::min<std::int64_t>(ms, std::numeric_limits<int>::max())));
}

int ActiveBackend::remaining_io_ms() const noexcept
{
    const auto remaining = io_deadline_ - Clock::now();
    if (remaining <= Clock::duration::zero())
        return 0;
    const auto ms = std::chrono::duration_cast<Milliseconds>(remaining);
    return static_cast<int>(ms.count() + (ms < remaining));
}

void ActiveBackend::start()
{
    if (!bound())
        throw Error(RetCode::ESTATE);
    if (running())
        throw Error(RetCode::BUSY);
    if (worker_.joinable())
        worker_.join();
    last_error_.store({}, std::memory_order_release);

    RetCode start_result;
    bool start_done = false;
    worker_ = std::thread([this, &start_result, &start_done]() noexcept {
        if (async_)
            configure_audio_thread(is_capture() ? "ae-capture" : "ae-playback", io_thread_priority());

        const auto code = on_start();
        if (code)
        {
            open_queue(async_);
            worker_state_.store(State::Running, std::memory_order_release);
        }
        {
            const std::lock_guard<std::mutex> lock(wait_mutex_);
            start_result = code;
            start_done = true;
        }
        wait_cv_.notify_one();
        if (code)
            run();
    });

    std::unique_lock<std::mutex> lock(wait_mutex_);
    wait_cv_.wait(lock, [&] { return start_done; });
    lock.unlock();
    if (!start_result)
    {
        worker_.join();
        AUDIO_ERROR_PRINT("type=%s start failed: %s", type_name(), start_result.what());
        throw Error(start_result);
    }
}

void ActiveBackend::stop() noexcept
{
    if (!worker_.joinable())
        return;
    if (running())
    {
        const auto drain = drains_on_stop();
        if (drain)
            close_playback_graph();

        bool stopping;
        {
            const std::lock_guard<std::mutex> lock(wait_mutex_);
            auto expected = State::Running;
            stopping = worker_state_.compare_exchange_strong(expected, State::Stopping, std::memory_order_acq_rel);
        }
        if (stopping)
        {
            wait_cv_.notify_one();
            if (!drain)
                on_cancel();
        }
    }
    worker_.join();
}

void ActiveBackend::unbind() noexcept
{
    if (!bound())
        return;
    stop();
    on_close();
    std::vector<std::uint8_t>().swap(device_bytes_);
    release();
}

void ActiveBackend::record_io_error(RetCode error) noexcept
{
    if (error || error == RetCode::CANCELLED)
        return;

    // Finalization can report the same failure as the transfer that ended the stream.
    const auto previous = last_error_.exchange(error, std::memory_order_release);
    if (previous == error)
        return;

    if (error == RetCode::EOS)
        AUDIO_INFO_PRINT("type=%s end of stream", type_name());
    else
        AUDIO_ERROR_PRINT("type=%s I/O failed: %s", type_name(), error.what());
}

Result<std::size_t> ActiveBackend::on_read(OBBlock) noexcept
{
    return RetCode::EPARAM;
}

RetCode ActiveBackend::on_write(IBBlock) noexcept
{
    return RetCode::EPARAM;
}

RetCode ActiveBackend::on_write_silence(OBBlock scratch) noexcept
{
    scratch.clear();
    return on_write(scratch);
}

void ActiveBackend::wait_backpressure() noexcept
{
    const auto wait = std::max(Microseconds(200), std::min(Microseconds(2000), endpoint_period() / 2));
    std::unique_lock<std::mutex> lock(wait_mutex_);
    wait_cv_.wait_for(lock, wait, [this] { return state() != State::Running; });
}

OBBlock ActiveBackend::device_block(std::size_t frames) noexcept
{
    return {device_bytes_.data(), device_spec(), frames};
}

RetCode ActiveBackend::transfer_capture(std::size_t &device_frames) noexcept
{
    const auto batch = device_block(device_max_frames());
    const auto read = on_read(batch);
    if (!read)
        return read.ret_code();
    device_frames = read.value();
    if (device_frames > batch.frames())
        return RetCode::IOFAILED;
    if (!device_frames)
        return {};

    const auto primed = async_ && steady();
    const auto queued_before = primed ? available() : 0;
    decode_to_capture(device_block(device_frames), asrc_.scale());
    if (primed)
        asrc_.update(queued_before, available(), target_frames(), logical_spec().bandwidth,
                     device_frames, batch.spec().bandwidth);
    return {};
}

RetCode ActiveBackend::run_sync_capture() noexcept
{
    bool has_input = false;
    while (state() == State::Running)
    {
        if (capture_free_frames() < logical_frames())
        {
            wait_backpressure();
            continue;
        }
        std::size_t frames = 0;
        const auto result = transfer_capture(frames);
        if (!result)
            return result == RetCode::EOS ? drain_capture(has_input) : result;
        has_input |= frames != 0;
        if (!frames)
            wait_backpressure();
    }
    return {};
}

RetCode ActiveBackend::drain_capture(bool has_input) noexcept
{
    auto tail = has_input ? tail_frames() : 0;
    while (state() == State::Running)
    {
        if (!tail && !available())
            return RetCode::EOS;
        if (tail && capture_free_frames() >= logical_frames())
        {
            const auto frames = std::min(tail, device_max_frames());
            flush_capture_tail(frames);
            tail -= frames;
        }
        else
            wait_backpressure();
    }
    return {};
}

Result<std::size_t> ActiveBackend::next_playback_batch() noexcept
{
    const auto batch = on_wait_writable();
    if (!batch)
        return batch;
    const auto frames = batch.value();
    if (!frames || frames > device_max_frames())
        return RetCode::IOFAILED;
    return batch;
}

RetCode ActiveBackend::emit_playback(IFBlock input, std::size_t device_frames, double scale) noexcept
{
    const auto batch = device_block(device_frames);
    const auto samples = encode_from_playback(input, batch, scale);
    if (!samples.frames())
        return async_ ? on_write_silence(batch) : RetCode{};

    if (async_ && samples.frames() < device_frames)
    {
        batch.subblock(samples.frames(), device_frames - samples.frames()).clear();
        return on_write(batch);
    }
    return on_write(samples);
}

RetCode ActiveBackend::transfer_playback_async(std::size_t &device_frames) noexcept
{
    const auto batch = next_playback_batch();
    if (!batch)
        return batch.ret_code();
    device_frames = batch.value();
    const auto scale = asrc_.scale();
    const auto requested = required_input(device_frames, scale);
    const auto primed = steady();
    const auto queued_before = primed ? available() : 0;
    const auto logical = logical_block(requested);
    const auto received = read_playback(logical);
    const auto result = received || (!requested && primed)
                            ? emit_playback(logical.subblock(0, received), device_frames, scale)
                            : on_write_silence(device_block(device_frames));
    if (result && primed)
        asrc_.update(queued_before, available(), target_frames(), logical_spec().bandwidth,
                     device_frames, device_spec().bandwidth);
    return result;
}

RetCode ActiveBackend::run_sync_playback() noexcept
{
    bool has_input = false;
    while (state() == State::Running)
    {
        const auto batch = next_playback_batch();
        if (!batch)
            return batch.ret_code();
        const auto requested = required_input(batch.value());

        while (available() < requested && state() == State::Running)
            wait_backpressure();
        if (state() != State::Running)
            break;

        const auto logical = logical_block(requested);
        const auto received = read_playback(logical);
        assert(received == requested);
        has_input |= received != 0;
        const auto result = emit_playback(logical, batch.value(), 1.0);
        if (!result)
            return result;
    }
    return drain_playback(has_input);
}

RetCode ActiveBackend::drain_playback(bool has_input) noexcept
{
    auto tail = has_input || available() ? tail_frames() : 0;
    for (;;)
    {
        if (!tail && !available())
        {
            // Upsampling can still have output at the current phase after consuming the last input frame.
            if (required_input(1))
                return {};
        }
        const auto batch = next_playback_batch();
        if (!batch)
            return batch.ret_code();
        const auto requested = required_input(batch.value());
        const auto logical = logical_block(requested);
        const auto received = read_playback(logical);
        const auto padding = std::min(tail, requested - received);
        if (padding)
        {
            logical.subblock(received, padding).clear();
            tail -= padding;
        }
        const auto result = emit_playback(logical.subblock(0, received + padding), batch.value(), 1.0);
        if (!result)
            return result;
    }
}

RetCode ActiveBackend::run_async() noexcept
{
    const auto timeout = io_timeout();
    io_deadline_ = Clock::now() + timeout;
    while (state() == State::Running)
    {
        std::size_t frames = 0;
        const auto result = is_capture() ? transfer_capture(frames) : transfer_playback_async(frames);
        if (!result && result != RetCode::TIMEOUT)
            return result;

        const auto now = Clock::now();
        const auto timed_out = !result || now >= io_deadline_;
        if (timed_out && fail_on_timeout_)
            return RetCode::TIMEOUT;
        if (frames || timed_out)
            io_deadline_ = now + timeout;
    }
    return {};
}

void ActiveBackend::run() noexcept
{
    auto error = async_ ? run_async() : (is_capture() ? run_sync_capture() : run_sync_playback());
    on_stop();
    if (state() == State::Stopping && !drains_on_stop())
        error = {};
    close_queue();
    asrc_.reset();
    record_io_error(error);
    const auto previous = worker_state_.exchange(State::Stopped, std::memory_order_acq_rel);
    if (previous == State::Running && exit_signal_)
        exit_signal_(exit_context_);
}
