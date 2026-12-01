#include "backend.h"
#include "core/audio_message.h"

#include "audio_types.h"
#include "core/error_handling.h"
#include "core/audio_primitives.h"
#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstring>
#include <limits>

namespace aereborn
{
namespace
{

using Clock = std::chrono::steady_clock;
using Milliseconds = std::chrono::milliseconds;
using Microseconds = std::chrono::microseconds;

constexpr double ppm_per_unit = 1000000.0;
constexpr double max_asrc_correction = max_clock_drift_ppm / ppm_per_unit;

bool is_identity_map(std::size_t channels, View<const float> coefficients) noexcept
{
    for (std::size_t out_ch = 0; out_ch < channels; ++out_ch)
        for (std::size_t in_ch = 0; in_ch < channels; ++in_ch)
            if (coefficients[out_ch * channels + in_ch] != (out_ch == in_ch ? 1.0f : 0.0f))
                return false;
    return true;
}

} // namespace

Backend::~Backend()
{
    assert(!capture_ && !playback_ && "Backend must release its endpoint before destruction");
}

void Backend::claim(Capture &endpoint)
{
    claim_endpoint(endpoint, capture_);
}

void Backend::claim(Playback &endpoint)
{
    claim_endpoint(endpoint, playback_);
}

template <class Endpoint> void Backend::claim_endpoint(Endpoint &endpoint, Endpoint *&slot)
{
    if (capture_ || playback_)
        throw Error(RetCode::BUSY);
    if (!endpoint.capacity())
        throw Error(RetCode::ESTATE);
    if (endpoint.backend_bound_.exchange(true, std::memory_order_acq_rel))
        throw Error(RetCode::BUSY);
    slot = &endpoint;
}

void Backend::validate_channels(std::size_t requested_channels, std::size_t device_channels)
{
    if (device_channels != requested_channels)
        throw Error(RetCode::INVFMT);
}

void Backend::prepare(PortSpec logical, PortSpec device, double max_rate_offset, View<const float> coefficients)
{
    const auto frames = device_max_frames_;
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

void Backend::reset_workspace() noexcept
{
    device_spec_ = {};
    device_max_frames_ = 0;
    logical_frames_ = 0;
    resampler_ = {};
    device_planar_ = {};
    logical_planar_ = {};
    raw_planar_ = {};
    std::vector<float>().swap(channel_map_);
}

void Backend::release_endpoint() noexcept
{
    assert(!bound() && (capture_ || playback_));
    auto &occupied = capture_ ? capture_->backend_bound_ : playback_->backend_bound_;
    occupied.store(false, std::memory_order_release);
    capture_ = nullptr;
    playback_ = nullptr;
}

void Backend::release() noexcept
{
    reset_workspace();
    release_endpoint();
}

void Backend::open_queue(bool prefill) noexcept
{
    if (capture_)
        capture_->open(prefill);
    else
        playback_->open(prefill);
}

void Backend::close_queue() noexcept
{
    if (capture_)
        capture_->close();
    else
        playback_->close();
    resampler_.reset();
}

void Backend::close_playback_graph() noexcept
{
    playback_->close_graph();
}

const Node *Backend::endpoint_node() const noexcept
{
    if (!bound())
        return nullptr;
    if (capture_)
        return capture_;
    return playback_;
}

PortSpec Backend::logical_spec() const noexcept
{
    if (capture_)
        return capture_->spec();
    return playback_ ? playback_->spec() : PortSpec{};
}

std::chrono::microseconds Backend::endpoint_period() const noexcept
{
    return capture_ ? capture_->io_period() : playback_->io_period();
}

Result<std::size_t> Backend::endpoint_batch_limit(BandWidth rate) const noexcept
{
    const auto frames = capture_ ? capture_->io_frames() : playback_->io_frames();
    return frames ? Result<std::size_t>(frames) : frames_in_period(rate, endpoint_period());
}

bool Backend::steady() const noexcept
{
    return capture_ ? capture_->steady() : playback_->steady();
}

std::size_t Backend::available() const noexcept
{
    return capture_ ? capture_->available() : playback_->available();
}

std::size_t Backend::target_frames() const noexcept
{
    return capture_ ? capture_->target_frames() : playback_->target_frames();
}

std::size_t Backend::capture_free_frames() const noexcept
{
    return capture_->capacity() - capture_->available();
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
        capture_->write(planar);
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
    capture_->write(output.subblock(0, result.produced));
}

std::size_t Backend::read_playback(OFBlock output) noexcept
{
    // A zero-frame batch must leave the playback prefill gate untouched.
    return output.frames() ? playback_->read(output) : 0;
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
    const OBBlock encoded(output.byte_view().data(), output.spec(), source.frames());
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

Result<std::size_t> Backend::frames_in_period(BandWidth rate, std::chrono::microseconds period) noexcept
{
    constexpr std::uint64_t micros_per_second = 1000000;
    const auto hz = static_cast<std::uint32_t>(rate);
    const auto micros = static_cast<std::uint64_t>(period.count());
    const auto frames = (micros / micros_per_second) * hz + (micros % micros_per_second) * hz / micros_per_second;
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

void ActiveBackend::bind(Capture &endpoint, View<const float> coefficients)
{
    bind_endpoint(endpoint, coefficients);
}

void ActiveBackend::bind(Playback &endpoint, View<const float> coefficients)
{
    bind_endpoint(endpoint, coefficients);
}

template <class Endpoint>
void ActiveBackend::bind_endpoint(Endpoint &endpoint, View<const float> coefficients)
{
    claim(endpoint);
    auto rollback = make_scope_exit([this]() noexcept {
        reset_workspace();
        on_close();
        release_endpoint();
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

    const auto device = on_open(is_capture(), requested, endpoint_period()).value_or_throw();
    const auto frames = device_max_frames();
    if (!valid_pcm_spec(device) || !frames)
        throw Error(RetCode::EPARAM);
    validate_channels(requested.channels, device.channels);
    if (frames > endpoint_batch_limit(device.bandwidth).value_or_throw())
        throw Error(RetCode::TOOLARGE);

    prepare(logical, device, async_ ? max_asrc_correction : 0.0, coefficients);
    const auto width = sample_bytes(device.format);
    if (frames > device_bytes_.max_size() / device.channels / width)
        throw Error(RetCode::TOOLARGE);
    std::vector<std::uint8_t> device_bytes(frames * device.channels * width);
    throw_if_error(on_bind_ready(device));
    device_bytes_.swap(device_bytes);
    complete_binding(device);
    last_error_.store({}, std::memory_order_release);
    rollback.dismiss();
    // DeviceService logs its bindings once the device has started.
    if (!exit_signal_)
        AUDIO_INFO_PRINT("type=%s logical=%uHz/%zuch dev=%uHz/%zuch/fmt=%u max_frames=%zu async=%d fir=%d map=%d",
                         type_name(), static_cast<unsigned>(logical.bandwidth), logical.channels,
                         static_cast<unsigned>(device.bandwidth), device.channels, static_cast<unsigned>(device.format),
                         frames, async_, uses_resampler(), uses_channel_map());
}

bool ActiveBackend::running() const noexcept
{
    return state() != State::Stopped;
}

void ActiveBackend::set_exit_signal(void (*signal)(void *), void *context) noexcept
{
    assert(!worker_.joinable());
    exit_signal_ = signal;
    exit_context_ = context;
}

float ActiveBackend::drift_ppm() const noexcept
{
    return static_cast<float>(asrc_.correction.load(std::memory_order_relaxed) * ppm_per_unit);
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
            configure_audio_thread(is_capture() ? "ae-capture" : "ae-playback");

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
        if (!exit_signal_)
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
        const auto drain = !async_ && !is_capture();
        if (drain)
            close_playback_graph();

        bool stopping;
        {
            const std::lock_guard<std::mutex> lock(wait_mutex_);
            auto expected = State::Running;
            stopping = worker_state_.compare_exchange_strong(expected, drain ? State::Draining : State::Stopping,
                                                             std::memory_order_acq_rel);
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

void ActiveBackend::go_offline(RetCode error) noexcept
{
    close_queue();
    asrc_.reset();
    has_input_ = false;
    record_io_error(error);
}

void ActiveBackend::record_io_error(RetCode error) noexcept
{
    if (error || error == RetCode::CANCELLED)
        return;

    // Finalization can report the same failure as the transfer that ended the stream.
    const auto previous = last_error_.exchange(error, std::memory_order_release);
    if (exit_signal_ || previous == error)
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
    const auto bytes = scratch.byte_view();
    std::memset(bytes.data(), 0, bytes.size());
    return on_write(scratch);
}

void ActiveBackend::wait_backpressure() noexcept
{
    const auto wait = std::max(Microseconds(200), std::min(Microseconds(2000), endpoint_period() / 2));
    std::unique_lock<std::mutex> lock(wait_mutex_);
    wait_cv_.wait_for(lock, wait, [this] { return worker_state_.load(std::memory_order_acquire) != State::Running; });
}

void ActiveBackend::ASRC::reset() noexcept
{
    filtered_error = 0;
    integral = 0;
    correction.store(0.0, std::memory_order_relaxed);
}

void ActiveBackend::ASRC::update(std::size_t queued_before, std::size_t queued_after, std::size_t target_frames,
                           BandWidth logical_rate, std::size_t device_frames, BandWidth device_rate) noexcept
{
    constexpr double filter_seconds = 0.25;
    constexpr double proportional_gain = 0.5;
    constexpr double integral_gain = 0.06;

    const auto batch_seconds = static_cast<double>(device_frames) / static_cast<std::uint32_t>(device_rate);
    const auto fill_frames = (static_cast<double>(queued_before) + static_cast<double>(queued_after)) * 0.5;
    const auto error_seconds =
        (fill_frames - static_cast<double>(target_frames)) / static_cast<std::uint32_t>(logical_rate);
    filtered_error += -std::expm1(-batch_seconds / filter_seconds) * (error_seconds - filtered_error);
    const auto proportional = proportional_gain * filtered_error;
    const auto next_integral = integral + integral_gain * filtered_error * batch_seconds;
    const auto requested_correction = proportional + next_integral;
    if (std::abs(requested_correction) <= max_asrc_correction || requested_correction * filtered_error < 0)
        integral = next_integral;
    const auto bounded = std::max(-max_asrc_correction, std::min(max_asrc_correction, proportional + integral));
    correction.store(bounded, std::memory_order_relaxed);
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

    has_input_ = true;
    const auto primed = async_ && steady();
    const auto queued_before = primed ? available() : 0;
    decode_to_capture(device_block(device_frames), asrc_.scale());
    if (primed)
        asrc_.update(queued_before, available(), target_frames(), logical_spec().bandwidth,
                     device_frames, batch.spec().bandwidth);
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
        const auto bytes = batch.byte_view();
        const auto encoded = samples.byte_view().size();
        std::memset(bytes.data() + encoded, 0, bytes.size() - encoded);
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

RetCode ActiveBackend::run_sync_capture() noexcept
{
    while (worker_state_.load(std::memory_order_acquire) == State::Running)
    {
        if (capture_free_frames() < logical_frames())
        {
            wait_backpressure();
            continue;
        }
        std::size_t frames = 0;
        const auto result = transfer_capture(frames);
        if (!result)
            return result == RetCode::EOS ? drain_capture() : result;
        if (!frames)
            wait_backpressure();
    }
    return {};
}

RetCode ActiveBackend::drain_capture() noexcept
{
    auto tail = has_input_ ? tail_frames() : 0;
    while (worker_state_.load(std::memory_order_acquire) == State::Running)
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

RetCode ActiveBackend::run_sync_playback() noexcept
{
    while (worker_state_.load(std::memory_order_acquire) == State::Running)
    {
        const auto batch = next_playback_batch();
        if (!batch)
            return batch.ret_code();
        const auto requested = required_input(batch.value());

        while (available() < requested && worker_state_.load(std::memory_order_acquire) == State::Running)
            wait_backpressure();
        if (worker_state_.load(std::memory_order_acquire) != State::Running)
            break;

        const auto logical = logical_block(requested);
        const auto received = read_playback(logical);
        assert(received == requested);
        has_input_ |= received != 0;
        const auto result = emit_playback(logical, batch.value(), 1.0);
        if (!result)
            return result;
    }
    return worker_state_.load(std::memory_order_acquire) == State::Draining ? drain_playback() : RetCode{};
}

RetCode ActiveBackend::drain_playback() noexcept
{
    auto tail = has_input_ || available() ? tail_frames() : 0;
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
    while (worker_state_.load(std::memory_order_acquire) == State::Running)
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
    if (worker_state_.load(std::memory_order_acquire) == State::Stopping)
        error = {};
    go_offline(error);
    const auto previous = worker_state_.exchange(State::Stopped, std::memory_order_acq_rel);
    if (previous == State::Running && exit_signal_)
        exit_signal_(exit_context_);
}

} // namespace aereborn
