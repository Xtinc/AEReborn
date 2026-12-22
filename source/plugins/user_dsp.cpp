#include "user_dsp.h"
#include "core/sinc_resampler.h"
#include <cerrno>
#include <cstdio>
#if AEREBORN_OS_WINDOWS
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

using namespace aereborn;

namespace
{
thread_local bool dsp_worker = false;

std::int64_t now_us() noexcept
{
    using namespace std::chrono;
    return duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count();
}
} // namespace

UserDsp::UserDsp(PortSpec input, std::size_t output_channels, std::uint32_t period_multiplier,
                 ae_dsp_callback callback, void *user)
    : NodeT({PortSpec{input.bandwidth, input.channels, SampleFormat::F32P}},
            {PortSpec{input.bandwidth, output_channels, SampleFormat::F32P}}),
      input_spec_(input), output_spec_(input.bandwidth, output_channels, input.format),
      period_multiplier_(period_multiplier), callback_(callback), user_(user)
{
    if (!period_multiplier || !callback || !is_interleaved_pcm(input.format))
        throw Error(RetCode::EPARAM);
#if AEREBORN_OS_LINUX
    if (sem_init(&wake_, 0, 0) != 0)
#else
    wake_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!wake_)
#endif
        throw Error(RetCode::IOFAILED);
}

UserDsp::~UserDsp()
{
    stop();
#if AEREBORN_OS_LINUX
    sem_destroy(&wake_);
#else
    CloseHandle(wake_);
#endif
}

bool UserDsp::on_worker() noexcept
{
    return dsp_worker;
}

void UserDsp::prepare(BlockPeriod period)
{
    engine_period_us_ = static_cast<std::uint32_t>(period) * 1000;
    const auto duration = std::chrono::microseconds(engine_period_us_ * period_multiplier_);
    const auto capacity = frames_ceil(input_spec_.bandwidth, duration);
    const auto channels = std::max(input_spec_.channels, output_spec_.channels);
    constexpr std::size_t max_bytes = 64 * 1024 * 1024;
    if (channels > max_bytes / sizeof(float))
        throw Error(RetCode::TOOLARGE);
    const auto bytes_per_frame = 2 * channels * sizeof(float) + frame_bytes(input_spec_) + frame_bytes(output_spec_);
    if (capacity > max_bytes / bytes_per_frame)
        throw Error(RetCode::TOOLARGE);

    const auto frames = static_cast<std::size_t>(capacity);
    for (auto &slot : slots_)
        slot.resize(channels, frames);
    input_pcm_.resize(frames * frame_bytes(input_spec_));
    output_pcm_.resize(frames * frame_bytes(output_spec_));
}

void UserDsp::start()
{
    last_us_ = missed_ = 0;
    pending_ticks_ = 0;
    pending_frames_ = 0;
    state_ = State::Idle;
    gate_.open();
    worker_ = std::thread(&UserDsp::run, this);
}

void UserDsp::stop() noexcept
{
    gate_.close();
    if (worker_.joinable())
    {
        signal();
        worker_.join();
    }
}

// A retained wake avoids both lost notifications and a mutex on the clock thread.
void UserDsp::signal() noexcept
{
#if AEREBORN_OS_LINUX
    sem_post(&wake_);
#else
    SetEvent(wake_);
#endif
}

bool UserDsp::wait() noexcept
{
#if AEREBORN_OS_LINUX
    while (sem_wait(&wake_) != 0)
        if (errno != EINTR)
            return false;
    return true;
#else
    return WaitForSingleObject(wake_, INFINITE) == WAIT_OBJECT_0;
#endif
}

void UserDsp::run() noexcept
{
    dsp_worker = true;
    configure_audio_thread("ae-dsp", AUDIO_THREAD_PRIO_DSP);
    while (wait())
    {
        if (!gate_.status().open)
            return;
        // A stop wake can remain pending if the previous worker failed.
        if (state_.load(std::memory_order_acquire) != State::Busy)
            continue;

        const OBBlock input(input_pcm_.data(), input_spec_, worker_frames_);
        const OBBlock output(output_pcm_.data(), output_spec_, worker_frames_);
        auto &slot = slots_[worker_slot_];
        encode_pcm(slot.block(worker_frames_).first_channels(input_spec_.channels), input);
        output.clear();
        const auto start = now_us();
        started_us_.store(start, std::memory_order_relaxed);
        try
        {
            callback_(input_pcm_.data(), output_pcm_.data(), worker_frames_, user_);
        }
        catch (...)
        {
            started_us_.store(0, std::memory_order_relaxed);
            failure_ = "callback exception";
            state_ = State::Failed;
            return;
        }
        last_us_.store(static_cast<std::uint64_t>(now_us() - start), std::memory_order_relaxed);
        started_us_.store(0, std::memory_order_relaxed);
        // Right-align short batches to leave room for the preceding sample.
        const auto block = slot.block(slot.capacity()).first_channels(output_spec_.channels);
        decode_pcm(output, block.subblock(block.frames() - worker_frames_, worker_frames_));
        state_.store(State::Ready, std::memory_order_release);
    }
    failure_ = "worker wait failed";
    state_ = State::Failed;
}

void UserDsp::process(const ProcessContext &context) noexcept
{
    GraphGate::Guard guard(gate_);
    const auto state = state_.load(std::memory_order_acquire);
    if (!guard || state == State::Failed)
    {
        context.silence_output(0);
        return;
    }

    const auto capacity = slots_[0].capacity();
    const auto pending_slot = 1 - worker_slot_;
    const auto pending = slots_[pending_slot].block(capacity);
    const auto result = slots_[worker_slot_].block(capacity);
    if (!pending_ticks_)
    {
        // Reject late results for the whole batch, even if the worker finishes mid-batch.
        const bool previous_played = playing_;
        playing_ = state == State::Ready && submitted_ + 1 == context.tick_position;
        // A fractional batch may leave one sample in the old slot. Carry it
        // directly into the reserved prefix before reusing that slot for input.
        if (playing_ && worker_frames_ < capacity)
            for (std::size_t ch = 0; ch < output_spec_.channels; ++ch)
                result.channel(ch)[0] = previous_played ? pending.channel(ch)[worker_frames_] : 0.0f;
    }

    const auto input = context.inputs[0].f32p_view();
    for (std::size_t ch = 0; ch < input.channels(); ++ch)
        std::copy_n(input.channel(ch), input.frames(), pending.channel(ch) + pending_frames_);

    if (playing_)
    {
        const auto output = context.outputs[0].f32p_view();
        for (std::size_t ch = 0; ch < output.channels(); ++ch)
            std::copy_n(result.channel(ch) + pending_frames_, output.frames(), output.channel(ch));
        context.set_output_active(0, true);
    }
    else
    {
        context.silence_output(0);
        if (state != State::Idle)
            missed_.fetch_add(1, std::memory_order_relaxed);
    }

    pending_frames_ += input.frames();
    if (++pending_ticks_ == period_multiplier_)
    {
        if (state != State::Busy)
        {
            worker_slot_ = pending_slot;
            worker_frames_ = pending_frames_;
            submitted_ = context.tick_position;
            state_.store(State::Busy, std::memory_order_release);
            signal();
        }
        pending_ticks_ = 0;
        pending_frames_ = 0;
    }
}

void UserDsp::inspect(DiagWriter &out) const
{
    const bool running = gate_.status().open;
    const bool failed = running && state_.load(std::memory_order_acquire) == State::Failed;
    const char *status = !running ? "stopped" : failed ? "offline" : "online";
    const auto started = started_us_.load(std::memory_order_relaxed);
    const auto elapsed = started ? now_us() - started : 0;
    const auto last = last_us_.load(std::memory_order_relaxed);
    const auto missed = missed_.load(std::memory_order_relaxed);
    char summary[80];
    std::snprintf(summary, sizeof(summary), "%s  last=%lluus  missed=%llu", status,
                  static_cast<unsigned long long>(last), static_cast<unsigned long long>(missed));
    out.field_string("summary", summary);
    out.begin_object("dsp");
    out.field_string("state", status);
    if (failed)
        out.field_string("error", failure_);
    out.field_string("format", sample_format_name(input_spec_.format));
    out.field_uint("delay_frames", slots_[0].capacity());
    out.field_uint("period_multiplier", period_multiplier_);
    out.field_uint("period_us", engine_period_us_ * period_multiplier_);
    out.field_uint("last_us", last);
    out.field_int("running_us", elapsed);
    out.field_uint("missed_outputs", missed);
    out.end_object();
    if (failed || elapsed > static_cast<std::int64_t>(engine_period_us_))
    {
        out.begin_array("alerts");
        out.field_string(nullptr, failed ? "DSP OFFLINE" : "DSP OVERRUN");
        out.end_array();
    }
}
