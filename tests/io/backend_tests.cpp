#include "tests/support/io_fixture.h"
#include "tests/support/test_backend.h"
#include "backend/pull_playback.h"
#include "backend/push_capture.h"
#include "backend/callback_capture.h"
#include "backend/callback_playback.h"
#include <fstream>

namespace
{
using namespace aereborn;
using namespace aereborn::test;
using namespace std::chrono_literals;
const PortSpec pcm(rate, 1, SampleFormat::F32LE);

void endpoint_prefill_bounds()
{
    const BlockPeriod periods[]{BlockPeriod::INR_02MS, BlockPeriod::INR_05MS, BlockPeriod::INR_10MS,
                                BlockPeriod::INR_20MS, BlockPeriod::INR_40MS};
    constexpr auto margin = AEREBORN_OS_WINDOWS ? 6ms : 3ms;
    const auto platform_frames = static_cast<std::size_t>(io_frame_budget(rate, margin, 0));
    const PortSpec planar(rate, 1, SampleFormat::F32P);
    for (const auto graph_period : periods)
        for (const auto io_period : periods)
        {
            const auto duration = std::chrono::milliseconds(static_cast<unsigned>(io_period));
            const auto block = max_block_frames(rate, graph_period);
            const auto batch = static_cast<std::size_t>(io_frame_budget(rate, duration, max_clock_drift_ppm));
            const auto device_batch = max_block_frames(rate, io_period);
            const auto high = std::max(block, batch);
            const auto phase_peak = (high + 1) / 2 + std::min(block, batch);
            const auto target = std::max(high, phase_peak) + platform_frames;
            Capture capture(rate, 1, duration);
            Playback playback(rate, 1, duration);
            capture.prepare(graph_period);
            playback.prepare(graph_period);
            check(capture.capacity() == 2 * target && playback.capacity() == 2 * target &&
                      capture.capacity() / 2 - phase_peak >= platform_frames,
                  "Both endpoints keep the full platform margin beyond the phase crossing");
            const auto prefill = std::min(target + batch / 2, playback.capacity() - block);

            std::vector<float> signal(block, 0.5f), captured(block);
            const IBBlock input(reinterpret_cast<const std::uint8_t *>(signal.data()), planar, block);
            const OBBlock output(reinterpret_cast<std::uint8_t *>(captured.data()), planar, block);
            TestBackend source(pcm, device_batch), sink(pcm, device_batch);
            source.gated = sink.gated = true;
            source.bind(capture);
            sink.bind(playback);
            source.start();
            sink.start();
            check(source.wait_for_io() && sink.wait_for_io(), "Both device batches are gated");

            for (std::size_t fill = 0; fill < target; fill += device_batch)
            {
                capture.process({graph_period, 0, {}, {&output, 1}});
                check(!capture.steady() && source.run_batch(), "Capture waits for its full startup watermark");
            }
            capture.process({graph_period, 0, {}, {&output, 1}});
            check(capture.steady() && capture.underrun_frames() == 0, "The first capture block is complete");

            for (std::size_t fill = 0; fill < prefill; fill += block)
            {
                check(sink.run_batch() && !playback.steady(), "Playback waits for its full startup watermark");
                playback.process({graph_period, 0, {&input, 1}, {}});
            }
            std::size_t before = 0, after = 0;
            check(playback.estimate_queued_frames(before) && before < playback.capacity() &&
                      playback.overflow_frames() == 0 && sink.run_batch() && playback.steady() &&
                      playback.estimate_queued_frames(after) && before == after + device_batch && after >= platform_frames,
                  "The first playback batch reads in full after crossing the watermark");
        }
}

void user_capture_contract()
{
    const auto ignore = [](OBBlock) noexcept {};
    expect_error(RetCode::EPARAM, [&] { UsrCapture invalid({rate, 1, SampleFormat::F32P}, ignore); });
    expect_error(RetCode::EPARAM, [] { UsrCapture invalid(pcm, {}); });
    Capture too_short(rate, 1, 20us);
    Capture capture(rate, 1, 21us);
    too_short.prepare(period);
    UsrCapture source(pcm, ignore);
    expect_error(RetCode::EPARAM, [&] { source.bind(too_short); });
    check(!source.bound() && !too_short.bound(), "Failed binding releases the capture endpoint");
    capture.prepare(period);
    source.bind(capture);
    check(source.device_max_frames() == 1, "The minimum whole-frame period at 48 kHz is 21 microseconds");
    UsrCapture other(pcm, ignore);
    expect_error(RetCode::BUSY, [&] { other.bind(capture); });
    source.unbind();
    other.bind(capture);
}

void user_capture_samples_and_restart()
{
    struct Sample
    {
        SampleFormat format;
        std::uint8_t positive[4];
        std::uint8_t negative[4];
    };
    const Sample samples[]{{SampleFormat::S16LE, {0, 0x20}, {0, 0xc0}},
                           {SampleFormat::S24_3LE, {0, 0, 0x20}, {0, 0, 0xc0}},
                           {SampleFormat::F32LE, {0, 0, 0x80, 0x3e}, {0, 0, 0, 0xbf}}};
    constexpr std::size_t frames = 240;
    for (const auto &sample : samples)
    {
        const PortSpec spec{rate, 2, sample.format};
        const auto width = sample_bytes(spec.format);
        Engine engine(period);
        ClockedGraph clock(engine);
        const auto from = engine.emplace_node<Capture>(rate, 2, 5ms);
        const auto to = engine.emplace_node<PacketSink>(PortSpec{rate, 2, SampleFormat::F32P});
        connect(engine, from, to);
        engine.commit();
        const auto *sink = engine.node<PacketSink>(to);
        bool valid = true;
        UsrCapture source(spec, [&](OBBlock block) noexcept {
            const auto bytes = block.byte_view();
            valid &= block.spec() == spec && block.frames() == frames &&
                     std::all_of(bytes.begin(), bytes.end(), [](std::uint8_t byte) { return byte == 0; });
            for (std::size_t frame = 0; frame < block.frames(); ++frame)
                std::memcpy(bytes.data() + frame * 2 * width, frame % 2 ? sample.negative : sample.positive, width);
        });
        source.bind(*engine.node<Capture>(from));
        check(!source.uses_resampler() && source.device_max_frames() == frames, "Same-rate PCM needs no FIR");
        for (int run = 0; run < 2; ++run)
        {
            source.start();
            clock.start();
            for (int block = 0; block < 3; ++block)
            {
                wait_for_capture(source, frames);
                clock.advance();
                check(sink->active && sink->frames == frames, "Each populated capture block is active");
                for (std::size_t frame = 0; frame < frames; ++frame)
                    check(sink->sample(frame, 0) == (frame % 2 ? -0.5f : 0.25f) && sink->sample(frame, 1) == 0,
                          "Decode each interleaved sample and leave unwritten samples silent");
            }
            clock.stop();
            source.stop();
            check(valid && !source.running() && !QueueState::queued(source),
                  "Stop joins the worker and clears queued frames before restart");
        }
    }
}

void channel_map_audio()
{
    constexpr std::size_t graph_frames = 240;
    constexpr std::size_t blocks = 8;
    const float capture_map[]{0, 0, 1, 0, 0, 0, 0, 1};
    const float playback_map[]{0.5f, 0.5f};
    for (const auto device_rate : {rate, BandWidth::SemiSuperWide})
    {
        const auto device_frames = static_cast<std::size_t>(device_rate) / 200;
        const auto fir = device_rate != rate;
        const auto tolerance = fir ? 0.00001f : 0.0f;
        const PortSpec capture_spec(device_rate, 4, SampleFormat::F32LE);
        const PortSpec playback_spec(device_rate, 1, SampleFormat::F32LE);
        const PortSpec graph_spec(rate, 2, SampleFormat::F32P);
        Pcm input(capture_spec, device_frames);
        for (std::size_t frame = 0; frame < device_frames; ++frame)
        {
            input.set(frame, 0, 0.75f);
            input.set(frame, 1, 1.0f);
            input.set(frame, 2, 0.5f);
            input.set(frame, 3, -0.25f);
        }

        Capture capture(rate, 2, 5ms);
        Playback playback(rate, 2, 5ms);
        capture.prepare(period);
        playback.prepare(period);
        std::size_t written = 0;
        bool valid = true;
        UsrCapture source(capture_spec, [&](OBBlock block) noexcept {
            std::memcpy(block.byte_view().data(), input.bytes.data(), input.bytes.size());
        });
        UsrPlayback sink(playback_spec, [&](IBBlock block) noexcept {
            valid &= block.spec() == playback_spec && block.frames() <= device_frames;
            const auto bytes = block.byte_view();
            for (std::size_t frame = 0; frame < block.frames(); ++frame, ++written)
                if (written >= (fir ? 2 * device_frames : 0) && written < (blocks - 1) * device_frames)
                    valid &= std::abs(read_f32le(bytes.data() + frame * sizeof(float)) - 0.125f) <= tolerance;
        });
        source.bind(capture, {capture_map, 8});
        sink.bind(playback, {playback_map, 2});
        check(source.uses_channel_map() && sink.uses_channel_map() &&
                  source.uses_resampler() == fir && sink.uses_resampler() == fir,
              "Both directions prepare the requested map and sample-rate conversion");

        float samples[2 * graph_frames]{};
        const OBBlock captured(reinterpret_cast<std::uint8_t *>(samples), graph_spec, graph_frames);
        const IBBlock played = captured;
        source.start();
        sink.start();
        for (std::size_t tick = 0; tick < blocks; ++tick)
        {
            wait_for_capture(source, graph_frames);
            capture.process({period, tick, {}, {&captured, 1}});
            if (!fir || tick > 0)
                for (std::size_t frame = 0; frame < graph_frames; ++frame)
                    check(std::abs(samples[frame] - 0.5f) <= tolerance &&
                              std::abs(samples[graph_frames + frame] + 0.25f) <= tolerance,
                          "Capture delivers hardware channels 2 and 3 in graph channel order");
            wait_for_playback(sink, graph_frames);
            playback.process({period, tick, {&played, 1}, {}});
        }
        source.stop();
        sink.stop();
        check(valid && written >= blocks * device_frames, "Playback encodes the mono mix and drains pending audio");
    }
}

void endpoint_ownership_and_restart()
{
    Capture capture(rate, 1, 5ms);
    Playback playback(rate, 1, 5ms);
    expect_error(RetCode::EPARAM, [] { Capture invalid(rate, 0, 5ms); });
    expect_error(RetCode::EPARAM, [] { Playback invalid(rate, 1, 0ms); });
    PushSource source(pcm), other(pcm);
    PullSink sink(pcm), competing(pcm);
    expect_error(RetCode::ESTATE, [&] { source.bind(capture); });
    expect_error(RetCode::ESTATE, [&] { sink.bind(playback); });
    capture.prepare(period);
    playback.prepare(period);
    PushSource wrong({rate, 2, SampleFormat::F32LE});
    expect_error(RetCode::INVFMT, [&] { wrong.bind(capture); });
    source.bind(capture);
    sink.bind(playback);
    expect_error(RetCode::BUSY, [&] { other.bind(capture); });
    expect_error(RetCode::BUSY, [&] { competing.bind(playback); });
    expect_error(RetCode::BUSY, [&] { capture.prepare(BlockPeriod::INR_10MS); });
    expect_error(RetCode::BUSY, [&] { playback.prepare(BlockPeriod::INR_10MS); });
    source.start();
    sink.start();
    expect_error(RetCode::BUSY, [&] { source.start(); });
    const PortSpec mismatched(rate, 1, SampleFormat::S16LE);
    std::uint8_t buffer[4]{};
    expect_error(RetCode::INVFMT, [&] { source.push({buffer, mismatched, 1}); });
    expect_error(RetCode::INVFMT, [&] { sink.pull({buffer, mismatched, 1}); });
    expect_error(RetCode::EPARAM, [&] { source.push({nullptr, pcm, 1}); });
    expect_error(RetCode::EPARAM, [&] { sink.pull({nullptr, pcm, 1}); });
    const std::uint8_t sample[4]{0, 0, 0x80, 0x3e};
    check(source.push({sample, pcm, 1}) == 1 && QueueState::queued(source) == 1, "Capture queues external PCM");
    source.stop();
    source.start();
    check(QueueState::queued(source) == 0, "A restarted endpoint starts empty");
    source.unbind();
    sink.unbind();
    other.bind(capture);
    competing.bind(playback);
    check(other.bound() && competing.bound(), "Unbind releases each endpoint for another handle");
}

void device_worker_errors()
{
    check(std::atomic<RetCode>{RetCode{}}.is_lock_free(), "Backend worker status uses lock-free atomics");
    Capture capture(rate, 1, 5ms);
    capture.prepare(period);
    BackendCalls calls;
    TestBackend source(pcm, 240, &calls);
    source.start_result = RetCode::IOFAILED;
    source.bind(capture);
    expect_error(RetCode::IOFAILED, [&] { source.start(); });
    check(source.bound() && !source.running(), "A worker startup failure leaves a retryable binding");
    source.start_result = {};
    source.cadence = 1ms;
    source.empty_capture = true;
    source.start();
    wait_for([&] { return !source.running(); }, "The worker times out with empty capture batches");
    check(source.last_error() == RetCode::TIMEOUT && calls.starts == 2 && calls.stops == 1 &&
              calls.start_thread == calls.stop_thread && calls.stop_thread != std::this_thread::get_id(),
          "The I/O worker owns its lifecycle and reports the progress timeout");
    source.stop();
    source.block = true;
    source.start();
    check(source.wait_for_io(), "The restarted worker reaches the blocking I/O call");
    source.unbind();
    check(!source.bound() && !source.running() && source.last_error() == RetCode::OK && calls.cancels == 1,
          "Unbind cancels blocked I/O and joins the worker");
}

void device_worker_ignores_timeouts()
{
    Capture capture(rate, 1, 5ms);
    capture.prepare(period);
    BackendCalls calls;
    TestBackend source(pcm, 240, &calls, true, false);
    source.gated = true;
    source.io_result = RetCode::TIMEOUT;
    source.bind(capture);
    source.start();
    check(source.wait_for_io(), "Capture enters its first transfer");
    for (int i = 0; i < 3; ++i)
        check(source.run_batch(), "Capture retries after an explicit TIMEOUT");
    source.stop();

    source.gated = false;
    source.io_result = {};
    source.cadence = 1ms;
    source.empty_capture = true;
    source.start();
    std::this_thread::sleep_for(1100ms);
    check(source.running() && source.last_error() == RetCode::OK, "Capture stays online across two progress deadlines");
    source.stop();
    check(calls.cancels == 2 && source.last_error() == RetCode::OK, "Stopping cancels even while timeouts are ignored");
}

void wav_seek_and_padding()
{
    TempWave files("wav-seek");
    const auto path = files.path();
    const auto invalid = files.path("-invalid.wav");
    const auto empty = files.path("-empty.wav");
    const PortSpec spec(rate, 1, SampleFormat::S24_3LE);
    const std::uint8_t original[]{1, 2, 3, 4, 5, 6, 7, 8, 9}, middle[]{10, 11, 12};
    WavFile file;
    throw_if_error(file.open_write(path, spec, WavFile::WriteMode::Exclusive));
    throw_if_error(file.write({original, spec, 3}));
    throw_if_error(file.seek(1));
    throw_if_error(file.write({middle, spec, 1}));
    check(file.tell() == 2 && file.frame_count() == 3, "Overwriting a frame keeps the existing tail");
    throw_if_error(file.close());
    {
        std::ifstream bytes(path, std::ios::binary | std::ios::ate);
        check(bytes.tellg() == std::streamoff(54), "The odd-sized payload has a RIFF pad byte");
        bytes.seekg(-1, std::ios::end);
        check(bytes.get() == 0, "The padding byte is zero");
    }
    throw_if_error(file.open_read(path));
    {
        std::ofstream bad(invalid, std::ios::binary);
        bad << "RIFF";
    }
    check(!file.open_read(invalid) && file.spec() == spec && file.frame_count() == 3,
          "An invalid file preserves the active reader");
    std::uint8_t readback[9]{};
    check(file.read({readback, spec, 3}).value_or_throw() == 3 && file.read({readback, spec, 1}).value_or_throw() == 0,
          "The reader returns the complete payload and then EOF");
    const std::uint8_t expected[]{1, 2, 3, 10, 11, 12, 7, 8, 9};
    check(std::equal(std::begin(readback), std::end(readback), std::begin(expected)), "Seeking updates exactly one frame");

    auto repeat = -1;
    std::uint8_t looped[12]{};
    check(file.read_looping({looped, spec, 4}, repeat).value_or_throw() == 4 && repeat == -1 &&
              std::equal(std::begin(expected), std::end(expected), looped) &&
              std::equal(std::begin(expected), std::begin(expected) + 3, looped + 9),
          "Infinite looping fills a batch across a pass boundary");
    throw_if_error(file.close());
    throw_if_error(file.open_write(empty, spec, WavFile::WriteMode::Exclusive));
    throw_if_error(file.close());
    throw_if_error(file.open_read(empty));
    check(file.read_looping({looped, spec, 4}, repeat).value_or_throw() == 0 && repeat == -1,
          "An empty WAV ends without seeking even with infinite repeats");
}

constexpr std::size_t drift_signal_period = 8;

class CrossingRate
{
  public:
    void add(float sample, bool measure)
    {
        check(sample > 0.125f && sample < 0.875f, "Clock correction keeps steady audio away from inserted silence");
        if (!measure)
            return;
        if (previous_ < 0.5f && sample >= 0.5f)
        {
            const auto position = frames_ - 1 + (0.5 - previous_) / (sample - previous_);
            if (crossings_++ == 0)
                first_ = position;
            last_ = position;
        }
        ++frames_;
        previous_ = sample;
    }

    double scale() const
    {
        check(crossings_ > 1, "The steady signal contains measurable zero crossings");
        return static_cast<double>(drift_signal_period) * (crossings_ - 1) / (last_ - first_);
    }

  private:
    double first_ = 0, last_ = 0;
    std::size_t frames_ = 0, crossings_ = 0;
    float previous_ = 0.5f;
};

void verify_sample_clock_drift(BlockPeriod graph_period, std::chrono::milliseconds batch_period,
                               bool verify_rate = true)
{
    constexpr auto sample_rate = BandWidth::Narrow;
    const auto block_frames = max_block_frames(sample_rate, graph_period);
    const auto batch_frames = static_cast<std::size_t>(sample_rate) * batch_period.count() / 1000;
    const auto graph_seconds = static_cast<unsigned>(graph_period) / 1000.0;
    const auto device_seconds = std::chrono::duration<double>(batch_period).count();
    const PortSpec native(sample_rate, 1, SampleFormat::F32LE), planar(sample_rate, 1, SampleFormat::F32P);
    Pcm wire_input(native, batch_frames), wire_output(native, batch_frames);
    std::vector<float> graph_samples(block_frames), signal(block_frames);
    for (std::size_t i = 0; i < wire_input.frames; ++i)
    {
        const auto phase = two_pi * (i % drift_signal_period) / drift_signal_period;
        const auto value = static_cast<float>(0.5 + 0.25 * std::sin(phase));
        wire_input.set(i, 0, value);
        signal[i % block_frames] = value;
    }
    const OBBlock input(reinterpret_cast<std::uint8_t *>(graph_samples.data()), planar, block_frames);
    const IBBlock output(reinterpret_cast<std::uint8_t *>(signal.data()), planar, block_frames);
    for (const auto ppm : {-300, 300})
    {
        Capture capture(sample_rate, 1, batch_period);
        Playback playback(sample_rate, 1, batch_period);
        capture.prepare(graph_period);
        playback.prepare(graph_period);
        TestBackend device_in(native, batch_frames), device_out(native, batch_frames);
        device_in.input = wire_input.input(0, batch_frames);
        device_out.output = wire_output.output(0, batch_frames);
        device_in.gated = device_out.gated = true;
        device_in.bind(capture);
        device_out.bind(playback);
        device_in.start();
        device_out.start();
        check(device_in.wait_for_io() && device_out.wait_for_io(), "Both external clocks reach their first batch");
        CrossingRate captured, played;
        const auto device_period = device_seconds / (1 + ppm * 1e-6);
        constexpr double jitter[]{-0.000375, 0.00075, 0.0, -0.00075, 0.000375};
        std::uint64_t tick = 0, packet = 0;
        for (;;)
        {
            const auto graph_time = (tick + 1) * graph_seconds + jitter[tick % 5];
            const auto device_time = (packet + 1) * device_period + jitter[(packet + 2) % 5];
            if (std::min(graph_time, device_time) > 100)
                break;
            if (graph_time <= device_time)
            {
                capture.process({graph_period, tick, {}, {&input, 1}});
                playback.process({graph_period, tick++, {&output, 1}, {}});
                if (graph_time > 2)
                    for (const auto value : graph_samples)
                        captured.add(value, graph_time > 70);
            }
            else
            {
                check(device_in.run_batch() && device_out.run_batch(), "Each gated device completes its scheduled batch");
                ++packet;
                if (device_time > 2)
                    for (std::size_t frame = 0; frame < batch_frames; ++frame)
                        played.add(wire_output.sample(frame), device_time > 70);
            }
        }
        device_in.stop();
        device_out.stop();
        check(capture.underrun_frames() == 0 && playback.overflow_frames() == 0 &&
                  device_in.last_error() == RetCode::OK && device_out.last_error() == RetCode::OK,
              "Both directions sustain the device clock without dropping or inserting frames at the queue");
        if (verify_rate)
            check(std::abs(captured.scale() - 1 - ppm * 1e-6) < 0.0002 &&
                      std::abs(played.scale() - 1 + ppm * 1e-6) < 0.0002,
                  "Both resamplers converge on the device clock across jitter and signed drift");
    }
}

void sample_clock_drift()
{
    verify_sample_clock_drift(BlockPeriod::INR_02MS, 5ms);
    verify_sample_clock_drift(BlockPeriod::INR_02MS, 16ms);
    verify_sample_clock_drift(BlockPeriod::INR_10MS, 10ms);
}

void sample_clock_drift_long_periods()
{
    verify_sample_clock_drift(BlockPeriod::INR_20MS, 20ms);
    verify_sample_clock_drift(BlockPeriod::INR_40MS, 40ms, false);
}
} // namespace

int main(int argc, char **argv)
{
    return aereborn::test::run_tests(argc, argv, {{"endpoint_ownership_and_restart", endpoint_ownership_and_restart},
                                                {"endpoint_prefill_bounds", endpoint_prefill_bounds},
                                                {"user_capture_contract", user_capture_contract},
                                                {"user_capture_samples_and_restart", user_capture_samples_and_restart},
                                                {"channel_map_audio", channel_map_audio},
                                                {"device_worker_errors", device_worker_errors},
                                                {"device_worker_ignores_timeouts", device_worker_ignores_timeouts},
                                                {"wav_seek_and_padding", wav_seek_and_padding},
                                                {"sample_clock_drift", sample_clock_drift},
                                                {"sample_clock_drift_long_periods", sample_clock_drift_long_periods}});
}
