#include "tests/support/test_center.h"
#include "tests/support/audio_fixture.h"
#include "plugins/dsp_nodes.h"
#include "plugins/stream_nodes.h"
#include <array>
#include <atomic>
#include <limits>
#include <thread>

namespace
{
using namespace aereborn;
using namespace aereborn::test;

void meter_samples_and_publication()
{
    Meter meter(rate, 2);
    meter.prepare(period);
    const float samples[]{-1.0f, std::numeric_limits<float>::quiet_NaN(), 0.5f,
                          std::numeric_limits<float>::infinity(), 0.0f, -2.0f};
    const IBBlock input(reinterpret_cast<const std::uint8_t *>(samples), {rate, 2, SampleFormat::F32P}, 3);
    std::uint8_t active = 1;
    const ProcessContext context{period, 0, {&input, 1}, {}, {&active, 1}};
    const float rms = std::sqrt(5.25f / 4);
    meter.process(context);
    auto reading = meter.stats();
    check(reading.active && reading.peak == 2.0f && reading.peak_hold == 2.0f && reading.rms == rms &&
              reading.clip_samples == 2 && reading.nonfinite_samples == 2,
          "Both channels contribute and nonfinite values are excluded from RMS");
    active = 0;
    meter.process(context);
    reading = meter.stats();
    check(!reading.active && reading.peak == 0 && reading.rms == 0 && reading.peak_hold == 2.0f &&
              reading.clip_samples == 2 && reading.nonfinite_samples == 2,
          "An inactive block clears instantaneous levels and preserves history");
    meter.reset_hold();
    reading = meter.stats();
    check(reading.peak_hold == 0 && reading.clip_samples == 0 && reading.nonfinite_samples == 0,
          "Resetting the hold clears the published history immediately");

    active = 1;
    meter.process(context);
    std::atomic<bool> reading_started{false}, reading_done{false}, consistent{true};
    std::thread reader([&] {
        do
        {
            const auto stats = meter.stats();
            if (!stats.active || stats.peak != 2.0f || stats.rms != rms || stats.peak_hold != 2.0f ||
                stats.clip_samples != stats.nonfinite_samples || stats.clip_samples % 2 != 0)
                consistent.store(false, std::memory_order_relaxed);
            reading_started.store(true, std::memory_order_release);
        } while (!reading_done.load(std::memory_order_relaxed));
    });
    while (!reading_started.load(std::memory_order_acquire))
        std::this_thread::yield();
    constexpr std::size_t blocks = 10000;
    for (std::size_t i = 0; i < blocks; ++i)
        meter.process(context);
    reading_done.store(true, std::memory_order_relaxed);
    reader.join();
    meter.process(context);
    reading = meter.stats();
    check(consistent.load(std::memory_order_relaxed) && reading.clip_samples == 2 * (blocks + 2) &&
              reading.nonfinite_samples == reading.clip_samples,
          "Concurrent readings are consistent and skipped publications retain counts");
}

void stateful_nodes_rejoin()
{
    Graph graph;
    Engine engine(period);
    ClockedGraph clock(graph, engine);
    const PortSpec mono(rate, 1, SampleFormat::F32P), low(BandWidth::Wide, 1, SampleFormat::F32P);
    const auto source = graph.emplace_node<FloatSource>(rate, 1, constant_samples(2.0f));
    const auto meter = graph.emplace_node<Meter>(rate, 1);
    const auto matrix = graph.emplace_node<Matrix>(rate, 1);
    const auto convert = graph.emplace_node<Convert>(mono, low);
    const auto mixed = graph.emplace_node<PacketSink>(mono);
    const auto resampled = graph.emplace_node<PacketSink>(low);
    connect(graph, source, meter);
    connect(graph, source, matrix);
    connect(graph, matrix, mixed);
    connect(graph, source, convert);
    connect(graph, convert, resampled);
    commit(graph, engine);
    clock.start();
    clock.advance();
    clock.stop();
    const auto *probe = graph.node<Meter>(meter);
    const auto *low_output = graph.node<PacketSink>(resampled);
    const auto *matrix_output = graph.node<PacketSink>(mixed);
    const auto old_stats = probe->stats();
    check(low_output->active && old_stats.clip_samples > 0 && old_stats.peak_hold > 1,
          "The first block primes the converter and Meter history");

    for (const auto node : {source, meter, matrix, convert})
        graph.set_paused(node, true);
    commit(graph, engine);
    check(probe->stats().clip_samples == old_stats.clip_samples,
          "A departed Meter retains its last reading");
    graph.set_paused(convert, false);
    commit(graph, engine);
    clock.start();
    clock.advance();
    check(!low_output->active && low_output->sample(0) == 0,
          "A returning converter does not emit historical FIR tail");
    clock.stop();

    graph.node<Matrix>(matrix)->set_gain(0.5f);
    for (const auto node : {source, meter, matrix})
        graph.set_paused(node, false);
    commit(graph, engine);
    const auto cleared = probe->stats();
    check(!cleared.active && cleared.peak_hold == 0 && cleared.clip_samples == 0,
          "A returning Meter is reset before it is published");
    clock.start();
    clock.advance();
    check(matrix_output->active && matrix_output->sample(0) == 1.0f,
          "A returning Matrix applies the current gain from the first frame");
}

void player_slots()
{
    using namespace std::chrono_literals;
    expect_error(RetCode::EPARAM, [] { Player invalid(BandWidth::Unknown, 2); });
    expect_error(RetCode::EPARAM, [] { Player invalid(rate, 0); });
    expect_error(RetCode::EPARAM, [] { Player invalid(rate, 2, 0); });
    expect_error(RetCode::EPARAM, [] { Player invalid(rate, 2, 6, 0us); });
    expect_error(RetCode::TOOLARGE, [] { Player invalid(rate, 2, 65); });
    Player oversized(rate, 2, 1, std::chrono::microseconds::max());
    expect_error(RetCode::TOOLARGE, [&] { oversized.prepare(period); });

    Player player(rate, 2, 3);
    expect_error(RetCode::EPARAM, [&] { player.prepare(static_cast<BlockPeriod>(3)); });
    player.prepare(period);
    check(player.capacity() == 1440, "Player capacity accounts for the graph block and I/O budget");
    const float samples[]{1, 2, 3, 4, 5, 6};
    const IFBlock audio(samples, 2, 3, 3);
    float normal[8]{}, high[8]{};
    const OBBlock outputs[]{{reinterpret_cast<std::uint8_t *>(normal), player.spec(), 4},
                            {reinterpret_cast<std::uint8_t *>(high), player.spec(), 4}};
    std::uint8_t activity[2]{};
    const ProcessContext context{period, 0, {}, {outputs, 2}, {}, {activity, 2}};
    check(player.slot(0).write(audio) == 3, "The producer can prefill a closed graph gate");
    player.process(context);
    check(!activity[0] && !activity[1] && player.slot(0).available() == 3, "Priming does not consume staged frames");
    player.slot(0).open(false);
    player.slot(1).open(true);
    player.slot(2).open(true);
    expect_error(RetCode::BUSY, [&] { player.prepare(BlockPeriod::INR_10MS); });
    check(player.slot(1).write(audio) == 3 && player.slot(2).write(audio) == 3, "High-priority slots accept audio");
    player.prepare(period);
    player.process(context);
    check(activity[0] && activity[1], "A partial last block stays active on both outputs");
    for (std::size_t ch = 0; ch < 2; ++ch)
    {
        for (std::size_t frame = 0; frame < 3; ++frame)
        {
            const auto sample = samples[ch * 3 + frame];
            check(normal[ch * 4 + frame] == sample && high[ch * 4 + frame] == 2 * sample,
                  "Slots are summed independently into the two output ports");
        }
        check(normal[ch * 4 + 3] == 0 && high[ch * 4 + 3] == 0, "Each partial block is zero-padded");
    }
    player.process(context);
    check(!activity[0] && !activity[1] && normal[0] == 0 && high[0] == 0,
          "The first block without samples clears activity and output");
    for (std::size_t slot = 0; slot < 3; ++slot)
        player.slot(slot).close();
    player.attach_producer();
    const auto *pinned = &player.slot(0);
    player.prepare(period);
    expect_error(RetCode::BUSY, [&] { player.prepare(BlockPeriod::INR_10MS); });
    check(pinned == &player.slot(0), "A bound producer pins the slots even while their gates are closed");
    player.detach_producer();
    player.prepare(BlockPeriod::INR_10MS);
    check(player.voice_count() == 3 && player.capacity() == 1920 && player.slot(0).available() == 0,
          "Preparing for a new period rebuilds all voice queues");
}

void pcm_byte_values()
{
    const PortSpec mono(rate, 1, SampleFormat::F32P);
    for (const auto spec : {PortSpec(rate, 1, SampleFormat::S16LE), PortSpec(rate, 1, SampleFormat::S24_3LE),
                            PortSpec(rate, 1, SampleFormat::S24LE), PortSpec(rate, 1, SampleFormat::S32LE)})
    {
        const auto width = sample_bytes(spec.format);
        const auto sign = sample_bits(spec.format) / 8 - 1;
        std::vector<std::uint8_t> bytes(1 + 3 * width), actual(bytes.size(), 0xcd);
        auto *raw = bytes.data() + 1;
        raw[sign] = 0x80;
        raw[width + sign] = 0x40;
        raw[2 * width + sign] = 0xe0;
        if (spec.format == SampleFormat::S24LE)
            raw[3] = 0xff;
        float samples[3]{};
        const IBBlock input(raw, spec, 3);
        const OBBlock planar(reinterpret_cast<std::uint8_t *>(samples), mono, 3);
        const OBBlock result(actual.data() + 1, spec, 3);
        Convert decode(spec, mono), encode(mono, spec);
        decode.prepare(period);
        encode.prepare(period);
        const IBBlock planar_input = planar;
        decode.process({period, 0, {&input, 1}, {&planar, 1}});
        check(samples[0] == -1.0f && samples[1] == 0.5f && samples[2] == -0.25f,
              "Unaligned integer PCM decodes with the correct sign and scale");
        encode.process({period, 0, {&planar_input, 1}, {&result, 1}});
        if (spec.format == SampleFormat::S24LE)
            raw[3] = 0;
        check(actual.front() == 0xcd && std::equal(bytes.begin() + 1, bytes.end(), actual.begin() + 1),
              "Integer encoding emits canonical little-endian sample bytes");
    }

    const PortSpec padded_stereo(rate, 2, SampleFormat::S24LE);
    std::array<std::uint8_t, 24> packed;
    packed.fill(0xff);
    const OBBlock packed_block(packed.data(), padded_stereo, 3);
    const auto middle = packed_block.subblock(1, 1);
    check(frame_bytes(padded_stereo) == 8 && middle.byte_view().data() == packed.data() + 8 &&
              middle.byte_view().size() == 8, "The byte slice covers one padded stereo frame");
    middle.clear();
    packed_block.subblock(3, 0).clear();
    for (std::size_t byte = 0; byte < packed.size(); ++byte)
        check(packed[byte] == (byte >= 8 && byte < 16 ? 0 : 0xff), "Clear only the sliced PCM frame");

    const PortSpec s16(rate, 1, SampleFormat::S16LE);
    const float limits[]{std::numeric_limits<float>::quiet_NaN(), std::numeric_limits<float>::infinity(),
                         -std::numeric_limits<float>::infinity(), 0.5f / 32768};
    const IBBlock input(reinterpret_cast<const std::uint8_t *>(limits), mono, 4);
    std::array<std::uint8_t, 8> result{};
    const OBBlock output(result.data(), s16, 4);
    Convert encode(mono, s16);
    encode.prepare(period);
    encode.process({period, 0, {&input, 1}, {&output, 1}});
    const std::array<std::uint8_t, 8> expected{{0, 0, 0xff, 0x7f, 0, 0x80, 1, 0}};
    check(result == expected, "Integer encoding handles NaN, clipping and half-step rounding");
}

void float_channel_bits()
{
    const PortSpec planar(rate, 2, SampleFormat::F32P), pcm(rate, 2, SampleFormat::F32LE);
    const std::uint32_t words[]{0x80000000, 0x7fc12468, 0x7f800000, 0x3f800000, 0xff800000, 0x7fc00401};
    float source[6], decoded[6]{}, bypass[6]{};
    std::memcpy(source, words, sizeof(words));
    std::array<std::uint8_t, 25> wire{};
    const IBBlock input(reinterpret_cast<std::uint8_t *>(source), planar, 3);
    const OBBlock interleaved(wire.data() + 1, pcm, 3);
    const IBBlock encoded = interleaved;
    const OBBlock output(reinterpret_cast<std::uint8_t *>(decoded), planar, 3);
    const OBBlock identity(reinterpret_cast<std::uint8_t *>(bypass), planar, 3);
    Convert pack(planar, pcm), unpack(pcm, planar);
    Matrix matrix(rate, 2);
    pack.prepare(period);
    unpack.prepare(period);
    matrix.prepare(period);
    pack.process({period, 0, {&input, 1}, {&interleaved, 1}});
    for (std::size_t frame = 0; frame < 3; ++frame)
        for (std::size_t ch = 0; ch < 2; ++ch)
            for (std::size_t byte = 0; byte < 4; ++byte)
                check(wire[1 + (2 * frame + ch) * 4 + byte] ==
                          static_cast<std::uint8_t>(words[ch * 3 + frame] >> (8 * byte)),
                      "Planar floats interleave without changing their bits");
    unpack.process({period, 0, {&encoded, 1}, {&output, 1}});
    matrix.process({period, 0, {&input, 1}, {&identity, 1}});
    check(std::memcmp(source, decoded, sizeof(source)) == 0 && std::memcmp(source, bypass, sizeof(source)) == 0,
          "Identity matrix and reverse layout preserve signed zeros and NaN payloads");
}

void matrix_and_mix_contracts()
{
    const PortSpec mono(rate, 1, SampleFormat::F32P), stereo(rate, 2, SampleFormat::F32P);
    expect_error(RetCode::EPARAM, [&] { Convert wrong(mono, stereo); });
    expect_error(RetCode::EPARAM, [] { Matrix wrong(rate, 1, 2, {1}); });
    expect_error(RetCode::EPARAM, [] { Mixer wrong(rate, 1, 0); });
    Matrix gain(rate, 1);
    Mixer mix(rate, 1, 2);
    expect_error(RetCode::EPORT, [&] { mix.set_high_priority(2, true); });
    expect_error(RetCode::EPARAM, [&] { gain.set_gain(std::numeric_limits<float>::infinity()); });
    gain.prepare(period);
    gain.set_gain(-1);
    const float original[]{1, 1, 1, 1};
    float scaled[4]{}, result[4]{};
    const IBBlock input(reinterpret_cast<const std::uint8_t *>(original), mono, 4);
    const OBBlock output(reinterpret_cast<std::uint8_t *>(scaled), mono, 4);
    const OBBlock mixed(reinterpret_cast<std::uint8_t *>(result), mono, 4);
    const IBBlock empty(reinterpret_cast<const std::uint8_t *>(original), mono, 0);
    const OBBlock empty_output(reinterpret_cast<std::uint8_t *>(scaled), mono, 0);
    gain.process({period, 0, {&empty, 1}, {&empty_output, 1}});
    gain.process({period, 1, {&input, 1}, {&output, 1}});
    const float expected[]{0.5f, 0, -0.5f, -1};
    check(std::equal(scaled, scaled + 4, expected), "An empty block does not consume the gain ramp");
    const IBBlock inputs[]{input, output};
    const std::uint8_t muted_first[]{0, 1};
    mix.process({period, 1, {inputs, 2}, {&mixed, 1}, {muted_first, 2}});
    check(std::equal(result, result + 4, expected), "An inactive input leaves the other input intact");
    mix.process({period, 2, {inputs, 2}, {&mixed, 1}});
    for (std::size_t frame = 0; frame < 4; ++frame)
        check(result[frame] == 1.0f + expected[frame], "Active inputs restore the sum");
}

void matrix_and_mix_activity()
{
    const PortSpec mono(rate, 1, SampleFormat::F32P);
    const float signal[]{1.0f, 1.0f, 1.0f, 1.0f};
    const float silence[4]{};
    float scaled[4]{1.0f, 1.0f, 1.0f, 1.0f}, mixed[4]{};
    const IBBlock source(reinterpret_cast<const std::uint8_t *>(signal), mono, 4);
    const IBBlock gap(reinterpret_cast<const std::uint8_t *>(silence), mono, 4);
    const OBBlock output(reinterpret_cast<std::uint8_t *>(scaled), mono, 4);
    const OBBlock sum(reinterpret_cast<std::uint8_t *>(mixed), mono, 4);
    std::uint8_t active = 1, inactive = 0, scale_active = 1, mix_active = 1;
    Matrix matrix(rate, 1);
    matrix.prepare(period);
    Mixer mixer(rate, 1, 2);

    matrix.set_gain(0.25f);
    matrix.process({period, 0, {&gap, 1}, {&output, 1}, {&inactive, 1}, {&scale_active, 1}});
    check(!scale_active && std::memcmp(scaled, silence, sizeof(scaled)) == 0,
          "Matrix clears the old output when its input goes inactive");
    matrix.process({period, 1, {&source, 1}, {&output, 1}, {&active, 1}, {&scale_active, 1}});
    check(scale_active && scaled[0] == 0.25f && scaled[3] == 0.25f,
          "A gain changed during an inactive block is in effect when input resumes");
    const IBBlock inputs[]{output, gap};
    const std::uint8_t input_flags[]{1, 0};
    const std::uint8_t none_active[]{0, 0};
    mixer.process({period, 1, {inputs, 2}, {&sum, 1}, {input_flags, 2}, {&mix_active, 1}});
    check(mix_active && std::memcmp(mixed, scaled, sizeof(mixed)) == 0,
          "Mixer emits its active route");
    mixer.process({period, 2, {inputs, 2}, {&sum, 1}, {none_active, 2}, {&mix_active, 1}});
    check(!mix_active && std::memcmp(mixed, silence, sizeof(mixed)) == 0,
          "Deactivating the only active input clears the previous mix");
    mixer.process({period, 3, {inputs, 2}, {&sum, 1}, {input_flags, 2}, {&mix_active, 1}});
    check(mix_active && std::memcmp(mixed, scaled, sizeof(mixed)) == 0,
          "Reactivating restores the mix and its activity flag");

    matrix.set_gain(0.0f);
    matrix.process({period, 4, {&source, 1}, {&output, 1}, {&active, 1}, {&scale_active, 1}});
    check(scale_active && scaled[0] == 0.1875f && scaled[3] == 0.0f, "The fade-out block stays active");
    matrix.process({period, 5, {&source, 1}, {&output, 1}, {&active, 1}, {&scale_active, 1}});
    check(!scale_active && std::memcmp(scaled, silence, sizeof(scaled)) == 0,
          "Steady zero gain emits inactive, zero-filled output");
}

void matrix_block_ramp()
{
    constexpr auto tick_period = BlockPeriod::INR_05MS;
    const PortSpec mono(rate, 1, SampleFormat::F32P);
    const auto frames = max_block_frames(rate, tick_period);
    std::vector<float> signal(frames, 1.0f), scaled(frames);
    const IBBlock input(reinterpret_cast<const std::uint8_t *>(signal.data()), mono, frames);
    const OBBlock output(reinterpret_cast<std::uint8_t *>(scaled.data()), mono, frames);
    Matrix matrix(rate, 1);
    matrix.prepare(tick_period);
    matrix.set_gain(0.0f);
    constexpr std::size_t ramp_frames = 240;
    std::uint8_t active = 0;
    for (std::uint64_t tick = 0; tick < 4; ++tick)
    {
        matrix.process({tick_period, tick, {&input, 1}, {&output, 1}, {}, {&active, 1}});
        check(active == (tick == 0), "The fade keeps the first block active");
        for (std::size_t frame = 0; frame < frames; ++frame)
        {
            const auto position = std::min<std::size_t>(tick * frames + frame + 1, ramp_frames);
            const auto expected = static_cast<float>(ramp_frames - position) / ramp_frames;
            check(std::abs(scaled[frame] - expected) < 1e-6f, "The fade reaches zero exactly at 5 ms");
        }
    }

    matrix.set_gain(1.0f);
    matrix.process({tick_period, 4, {&input, 1}, {&output, 1}});
    const auto before = scaled.back();
    matrix.set_gain(0.1f);
    matrix.process({tick_period, 5, {&input, 1}, {&output, 1}});
    check(std::abs(scaled.front() - (before + (0.1f - before) / ramp_frames)) < 1e-6f,
          "A new target starts from the last applied sample");
}

void mixer_priority_limits()
{
    Mixer mixer(rate, 1, Mixer::max_inputs);
    check(mixer.inputs().size() == 64, "Mixer accepts 64 inputs");
    expect_error(RetCode::TOOLARGE, [] { Mixer invalid(rate, 1, 65); });
    const auto end = mixer.inputs().size();
    expect_error(RetCode::EPORT, [&] { mixer.set_high_priority(end, true); });
    expect_error(RetCode::EPORT, [&] { mixer.high_priority(end); });
    expect_error(RetCode::EPORT, [&] { mixer.suppressed(end); });

    const auto high = end - 1;
    mixer.set_high_priority(high, true);
    check(mixer.high_priority(high) && !mixer.high_priority(0),
          "The highest bit can be set independently");

    const PortSpec mono(rate, 1, SampleFormat::F32P);
    const float silence = 0.0f, low_sample = 0.5f, high_sample = 0.25f;
    float mixed = 0.0f;
    std::array<IBBlock, Mixer::max_inputs> inputs;
    inputs.fill({reinterpret_cast<const std::uint8_t *>(&silence), mono, 1});
    inputs.front() = {reinterpret_cast<const std::uint8_t *>(&low_sample), mono, 1};
    inputs.back() = {reinterpret_cast<const std::uint8_t *>(&high_sample), mono, 1};
    std::array<std::uint8_t, Mixer::max_inputs> flags{};
    flags.front() = flags.back() = 1;
    const OBBlock output(reinterpret_cast<std::uint8_t *>(&mixed), mono, 1);
    mixer.process({period, 0, {inputs.data(), inputs.size()}, {&output, 1}, {flags.data(), flags.size()}});
    check(mixed == high_sample && mixer.suppressed(0) && !mixer.suppressed(high),
          "The highest input bit participates in the priority decision");
}

void mixer_priority_transitions()
{
    const PortSpec stereo(rate, 2, SampleFormat::F32P);
    Mixer mixer(rate, 2, 3);
    mixer.set_high_priority(1, true);
    mixer.set_high_priority(2, true);
    const float low[]{4, 4, 4, 4, 8, 8, 8, 8};
    const float high1[]{1, 1, 1, 1, 2, 2, 2, 2};
    const float high2[]{2, 2, 2, 2, 4, 4, 4, 4};
    const float silence[8]{};
    float mixed[8]{};
    const IBBlock sources[]{{reinterpret_cast<const std::uint8_t *>(low), stereo, 4},
                            {reinterpret_cast<const std::uint8_t *>(high1), stereo, 4},
                            {reinterpret_cast<const std::uint8_t *>(high2), stereo, 4}};
    const IBBlock gap(reinterpret_cast<const std::uint8_t *>(silence), stereo, 4);
    const OBBlock output(reinterpret_cast<std::uint8_t *>(mixed), stereo, 4);
    const auto check_mix = [&](std::array<std::uint8_t, 3> flags, std::array<float, 4> expected) {
        const IBBlock inputs[]{flags[0] ? sources[0] : gap, flags[1] ? sources[1] : gap, flags[2] ? sources[2] : gap};
        std::uint8_t active = 0;
        mixer.process({period, 0, {inputs, 3}, {&output, 1}, {flags.data(), flags.size()}, {&active, 1}});
        check(active != 0, "Each priority transition emits an active block");
        for (std::size_t frame = 0; frame < expected.size(); ++frame)
            check(mixed[frame] == expected[frame] && mixed[frame + expected.size()] == 2 * expected[frame],
                  "Both channels follow the expected frame-by-frame ramp");
    };

    check_mix({{1, 0, 0}}, {{4, 4, 4, 4}});
    check_mix({{1, 1, 1}}, {{6, 5, 4, 3}});
    check_mix({{1, 1, 1}}, {{3, 3, 3, 3}});
    check(mixer.suppressed(0) && !mixer.suppressed(1) && !mixer.suppressed(2), "High-priority inputs coexist");
    check_mix({{1, 1, 0}}, {{1, 1, 1, 1}});
    check(mixer.suppressed(0), "One active high-priority input keeps the low input suppressed");

    check_mix({{1, 0, 0}}, {{1, 2, 3, 4}});
    check(!mixer.suppressed(0), "Deactivating the final high-priority input releases suppression");
    check_mix({{1, 0, 0}}, {{4, 4, 4, 4}});
    check_mix({{0, 1, 0}}, {{1, 1, 1, 1}});
    check(!mixer.suppressed(0), "An inactive input is absent from the suppression report");
    check_mix({{1, 1, 0}}, {{1, 1, 1, 1}});
    check(mixer.suppressed(0), "The returning normal input is already suppressed");

    mixer.set_high_priority(0, true);
    check_mix({{1, 1, 0}}, {{2, 3, 4, 5}});
    check_mix({{1, 1, 0}}, {{5, 5, 5, 5}});
    mixer.set_high_priority(0, false);
    check_mix({{1, 1, 0}}, {{4, 3, 2, 1}});
    check_mix({{1, 0, 0}}, {{1, 2, 3, 4}});
    check_mix({{1, 0, 0}}, {{4, 4, 4, 4}});
}

void mixer_priority_single_frame_and_reset()
{
    const PortSpec mono(rate, 1, SampleFormat::F32P);
    Mixer mixer(rate, 1, 2);
    mixer.set_high_priority(1, true);
    const auto nan = std::numeric_limits<float>::quiet_NaN();
    float low[]{0.5f, nan}, high[]{0.25f, 0.25f}, mixed[2]{};
    std::uint8_t input_flags[]{1, 1}, active = 0;
    const auto render = [&](std::size_t frames) {
        const IBBlock inputs[]{{reinterpret_cast<const std::uint8_t *>(low), mono, frames},
                               {reinterpret_cast<const std::uint8_t *>(high), mono, frames}};
        const OBBlock output(reinterpret_cast<std::uint8_t *>(mixed), mono, frames);
        mixer.process({period, 0, {inputs, 2}, {&output, 1}, {input_flags, 2}, {&active, 1}});
    };
    render(2);
    check(mixed[0] == 0.5f && mixed[1] == 0.25f, "The zero-gain fade-out endpoint skips its NaN source");
    low[0] = std::numeric_limits<float>::infinity();
    render(2);
    check(mixed[0] == 0.25f && mixed[1] == 0.25f, "Steady suppression isolates NaN and infinity");

    render(0);
    check(mixer.suppressed(0), "A zero-frame call preserves the previous suppression report");
    mixer.reset();
    check(!mixer.suppressed(0) && mixer.high_priority(1),
          "Reset clears suppression and retains requested settings");
    low[0] = 0.5f;
    render(2);
    check(mixed[0] == 0.5f, "Reset discards the previous gain so a new fade-out begins");

    mixer.reset();
    low[0] = nan;
    render(1);
    check(active && mixed[0] == 0.25f, "A one-frame fade-out immediately reaches zero gain");
    low[0] = 0.5f;
    high[0] = 0.0f;
    input_flags[1] = 0;
    render(1);
    check(active && mixed[0] == 0.5f && !mixer.suppressed(0), "A one-frame fade-in immediately reaches unity");
    low[0] = 0.0f;
    input_flags[0] = 0;
    render(1);
    check(!active && mixed[0] == 0.0f, "The mix keeps a whole inactive block zero-filled");
}

void check_convert_tail(BandWidth from, BandWidth to, std::uint64_t flush_blocks)
{
    constexpr auto tick_period = BlockPeriod::INR_05MS;
    const PortSpec input_spec(from, 2, SampleFormat::F32P), output_spec(to, 2, SampleFormat::F32P);
    Convert convert(input_spec, output_spec);
    SincResampler reference;
    convert.prepare(tick_period);
    reference.prepare(2, from, to);
    std::vector<float> input(2 * max_block_frames(input_spec.bandwidth, tick_period));
    std::vector<float> output(2 * max_block_frames(output_spec.bandwidth, tick_period)), expected(output.size());
    const auto run_block = [&](std::uint64_t tick, bool active, bool expected_active) {
        const auto frames = block_frames(input_spec.bandwidth, tick_period, tick);
        const auto output_frames = block_frames(output_spec.bandwidth, tick_period, tick);
        const OBBlock writable(reinterpret_cast<std::uint8_t *>(input.data()), input_spec, frames);
        const IBBlock in = writable;
        const OBBlock out(reinterpret_cast<std::uint8_t *>(output.data()), output_spec, output_frames);
        const auto source = writable.f32p_view();
        const OFBlock ref(expected.data(), 2, output_frames, output_frames);
        source.clear();
        if (active)
        {
            source.channel(0)[frames - 1] = 1.0f;
            source.channel(1)[0] = -0.5f;
        }
        const auto bytes = out.byte_view();
        std::memset(bytes.data(), 0xcd, bytes.size());
        const std::uint8_t input_flag = active ? 1 : 0;
        std::uint8_t output_flag = input_flag;
        convert.process({tick_period, tick, {&in, 1}, {&out, 1}, {&input_flag, 1}, {&output_flag, 1}});
        reference.process_tick(source, ref, tick_period, tick);
        check(output_flag == static_cast<std::uint8_t>(expected_active),
              "Convert stays active through the last flush block");
        check(std::memcmp(bytes.data(), expected.data(), bytes.size()) == 0,
              "Convert matches uninterrupted resampling across the gap and on return");
    };

    constexpr std::uint64_t resume_tick = 12;
    run_block(0, true, true);
    expect_error(RetCode::EPARAM, [&] { convert.prepare(static_cast<BlockPeriod>(0)); });
    for (std::uint64_t tick = 1; tick < resume_tick; ++tick)
        run_block(tick, false, tick <= flush_blocks);
    run_block(resume_tick, true, true);
    convert.reset();
    reference.reset();
    run_block(resume_tick + 1, false, false);
    run_block(resume_tick + 2, true, true);
    convert.prepare(tick_period);
    reference.reset();
    run_block(resume_tick + 3, false, false);
}

void convert_activity_and_tail()
{
    check_convert_tail(BandWidth::Full, BandWidth::Wide, 1);
    check_convert_tail(BandWidth::Wide, BandWidth::Full, 2);
    check_convert_tail(BandWidth::QuarterCD, BandWidth::CDQuality, 2);

    const PortSpec input_spec(rate, 1, SampleFormat::F32P);
    const float zero[2]{};
    const IBBlock input(reinterpret_cast<const std::uint8_t *>(zero), input_spec, 2);
    for (const auto format : {SampleFormat::F32P, SampleFormat::S16LE, SampleFormat::S24_3LE,
                              SampleFormat::S24LE, SampleFormat::S32LE, SampleFormat::F32LE})
    {
        const PortSpec output_spec(rate, 1, format);
        Convert convert(input_spec, output_spec);
        convert.prepare(period);
        float planar[2]{};
        std::uint8_t pcm[8]{};
        const OBBlock output(format == SampleFormat::F32P ? reinterpret_cast<std::uint8_t *>(planar) : pcm,
                             output_spec, 2);
        const auto bytes = output.byte_view();
        std::uint8_t input_flag = 1, output_flag = 0;
        convert.process({period, 0, {&input, 1}, {&output, 1}, {&input_flag, 1}, {&output_flag, 1}});
        check(output_flag == 1, "A real zero block stays active through same-rate conversion");
        input_flag = 0;
        std::memset(bytes.data(), 0xcd, bytes.size());
        convert.process({period, 1, {&input, 1}, {&output, 1}, {&input_flag, 1}, {&output_flag, 1}});
        check(!output_flag && std::all_of(bytes.begin(), bytes.end(), [](std::uint8_t byte) { return byte == 0; }),
              "An inactive same-rate input clears the output bytes in every PCM format");
    }
}

void delay_timing()
{
    Graph graph;
    const auto effect = graph.emplace_node<Delay>(10);
    graph.set_name(effect, "bypass.delay");
    graph.set_imute(effect, true);
    graph.set_omute(effect, true);
    const auto saved = graph;
    const PortSpec quad(rate, 4, SampleFormat::F32P);
    const auto sink = graph.emplace_node<PacketSink>(quad);
    graph.connect(effect, sink);
    expect_error(RetCode::ESTATE, [&] { saved.output_spec(effect); });
    const auto &entry = graph.entry(effect);
    check(graph.lookup("bypass.delay") == effect && entry.input_mutes.snapshot()[0] &&
              entry.output_mutes.snapshot()[0], "Resolving a delay preserves its name and port mutes");
    graph.disconnect(sink);
    check(graph.output_spec(effect) == quad && entry.inputs[0] == quad, "Both ports retain the first peer's layout");

    const auto verify = [](BandWidth hz, std::uint32_t ms, std::size_t delay_frames) {
        const PortSpec spec(hz, 2, SampleFormat::F32P);
        Graph graph;
        const auto id = graph.emplace_node<Delay>(ms);
        graph.connect(id, graph.emplace_node<PacketSink>(spec));
        auto &delay = *graph.node<Delay>(id);
        delay.prepare(period);
        const auto capacity = max_block_frames(hz, period);
        std::vector<float> src(2 * capacity), dst(2 * capacity);
        // Compare against the input timeline shifted by a silent prefix.
        std::vector<float> timeline(delay_frames, 0.0f);
        std::vector<bool> activity(delay_frames, false);
        std::size_t position = 0;
        for (unsigned tick = 0; tick < 12; ++tick)
        {
            if (tick == 9)
            {
                delay.reset();
                std::fill(timeline.begin() + position, timeline.end(), 0.0f);
                std::fill(activity.begin() + position, activity.end(), false);
            }
            const auto frames = block_frames(hz, period, tick);
            const IBBlock input(reinterpret_cast<const std::uint8_t *>(src.data()), spec, frames);
            const OBBlock output(reinterpret_cast<std::uint8_t *>(dst.data()), spec, frames);
            std::uint8_t active = tick < 3 || tick == 4 || tick == 8, emitted = 0;
            for (std::size_t i = 0; i < frames; ++i)
            {
                // Tick 4 contains active silence, distinct from an inactive input.
                src[i] = active && tick != 4 ? float(position + i + 1) : 0.0f;
                src[frames + i] = -src[i];
                timeline.push_back(src[i]);
            }
            activity.insert(activity.end(), frames, active);
            delay.process({period, tick, {&input, 1}, {&output, 1}, {&active, 1}, {&emitted, 1}});
            bool expected_active = false;
            for (std::size_t i = 0; i < frames; ++i)
            {
                const float expected = timeline[position + i];
                check(dst[i] == expected && dst[frames + i] == -expected, "Delay preserves sample order and channels");
                expected_active |= activity[position + i];
            }
            check(emitted == expected_active, "Activity follows delayed audio, including tail and reset");
            position += frames;
        }
    };
    verify(rate, 0, 0);
    verify(rate, 1, 48);
    verify(rate, 10, 480);
    verify(rate, 13, 624);
    verify(BandWidth::CDQuality, 5, 221);
}

void fractional_rate_and_antialias()
{
    for (const auto target : {BandWidth::CDQuality, BandWidth::Wide})
    {
        const PortSpec input(rate, 2, SampleFormat::F32P), output(target, 2, SampleFormat::F32P);
        Graph graph;
        Engine engine(period);
        ClockedGraph clock(graph, engine);
        const auto signal = graph.emplace_node<FloatSource>(rate, 2, [](std::uint64_t frame, std::size_t ch) {
            const auto hz = ch == 0 ? 1000 : 12000;
            return static_cast<float>(0.5 * std::sin(two_pi * hz * frame / 48000));
        });
        const auto converter = graph.emplace_node<Convert>(input, output);
        const auto sink = graph.emplace_node<PacketSink>(output);
        connect(graph, signal, converter);
        connect(graph, converter, sink);
        commit(graph, engine);
        const auto *sample = graph.node<PacketSink>(sink);
        clock.start();
        std::size_t offset = 0;
        double stop_energy = 0;
        const auto hz = static_cast<unsigned>(target);
        for (std::size_t tick = 0; tick < 12; ++tick)
        {
            clock.advance();
            const auto frames = hz == 16000 ? 80 : (tick % 2 ? 220 : 221);
            check(sample->frames == static_cast<std::size_t>(frames), "Each conversion emits its own block size");
            if (tick > 0)
                for (int i = 0; i < frames; ++i)
                {
                    const auto time = (offset + i) / static_cast<double>(hz) - 0.001;
                    check(std::abs(sample->sample(i, 0) - 0.5 * std::sin(two_pi * 1000 * time)) < 0.001,
                          "The pass band follows one continuous sample timeline");
                    if (hz == 16000)
                        stop_energy += sample->sample(i, 1) * sample->sample(i, 1);
                    else
                        check(std::abs(sample->sample(i, 1) - 0.5 * std::sin(two_pi * 12000 * time)) < 0.001,
                              "The higher-rate channel retains its independent signal");
                }
            offset += frames;
        }
        check(offset == hz * 12 / 200 && stop_energy < 0.01, "The total frame count and rejection band are correct");
    }
}

void nlms_contracts_and_activity()
{
    expect_error(RetCode::EPARAM, [] { Nlms invalid(BandWidth::Unknown, 1); });
    expect_error(RetCode::EPARAM, [] { Nlms invalid(rate, 0); });
    expect_error(RetCode::EPARAM, [] { Nlms invalid(rate, 1, 0); });
    expect_error(RetCode::TOOLARGE, [] { Nlms invalid(rate, 1, Nlms::max_taps + 1); });

    check(Nlms(rate, 1).filter_length() == 64, "NLMS defaults to 64 taps per channel");
    Nlms stereo(rate, 2, 2048);
    Nlms wide(BandWidth::Wide, 2, 4096);
    Nlms short_filter(rate, 64, 1);
    check(short_filter.filter_length() == 1, "The workload limit preserves the requested tap count");
    expect_error(RetCode::TOOLARGE, [] { Nlms invalid(rate, 65, 1); });
    expect_error(RetCode::TOOLARGE, [] { Nlms invalid(rate, 2, 2049); });
    expect_error(RetCode::TOOLARGE, [] { Nlms invalid(rate, std::numeric_limits<std::size_t>::max(), 1); });

    Nlms nlms(rate, 1, 4);
    nlms.reset(); // Reset before first prepare must be safe.
    expect_error(RetCode::EPARAM, [&] { nlms.prepare(static_cast<BlockPeriod>(3)); });
    nlms.prepare(period);

    const PortSpec mono(rate, 1, SampleFormat::F32P);
    float primary_buf[4]{0.25f, -0.5f, 0.75f, -0.125f};
    float ref_buf[4]{1.0f, 0.5f, -0.5f, 0.25f};
    float out_buf[4]{9.0f, 9.0f, 9.0f, 9.0f};
    const IBBlock inputs[]{{reinterpret_cast<const std::uint8_t *>(primary_buf), mono, 4},
                           {reinterpret_cast<const std::uint8_t *>(ref_buf), mono, 4}};
    const OBBlock output{reinterpret_cast<std::uint8_t *>(out_buf), mono, 4};

    // 1. Primary inactive, reference active -> output silent & inactive.
    std::uint8_t in_active[2]{0, 1}, out_active = 1;
    nlms.process({period, 0, {inputs, 2}, {&output, 1}, {in_active, 2}, {&out_active, 1}});
    check(!out_active && out_buf[0] == 0.0f && out_buf[3] == 0.0f,
          "Inactive primary input produces silent inactive output even when reference is active");

    // 2. Fresh reset + primary active + reference inactive -> exact passthrough.
    nlms.reset();
    in_active[0] = 1;
    in_active[1] = 0;
    out_active = 0;
    nlms.process({period, 1, {inputs, 2}, {&output, 1}, {in_active, 2}, {&out_active, 1}});
    check(out_active == 1 && out_buf[0] == primary_buf[0] && out_buf[3] == primary_buf[3],
          "Inactive reference with empty history passes primary through unchanged");

    // 3. Non-finite inputs must be sanitized without poisoning output or weights.
    float nan_primary[4]{std::numeric_limits<float>::quiet_NaN(), 0.5f, std::numeric_limits<float>::infinity(), 0.25f};
    float nan_ref[4]{std::numeric_limits<float>::infinity(), 1.0f, std::numeric_limits<float>::quiet_NaN(), 1.0f};
    const IBBlock bad_inputs[]{{reinterpret_cast<const std::uint8_t *>(nan_primary), mono, 4},
                               {reinterpret_cast<const std::uint8_t *>(nan_ref), mono, 4}};
    nlms.process({period, 2, {bad_inputs, 2}, {&output, 1}, {in_active, 2}, {&out_active, 1}});
    check(out_buf[0] == 0.0f && out_buf[1] == 0.5f && out_buf[2] == 0.0f && out_buf[3] == 0.25f,
          "Passthrough also sanitizes non-finite primary samples");
    in_active[1] = 1;
    nlms.process({period, 3, {bad_inputs, 2}, {&output, 1}, {in_active, 2}, {&out_active, 1}});
    for (float sample : out_buf)
        check(std::isfinite(sample), "Non-finite inputs never emit NaN or Inf");

    // A reference impulse during a primary gap must train a delayed tap on return.
    Nlms delayed(rate, 1, 3);
    delayed.prepare(period);
    auto step = [&](bool active, float d, bool ref_active, float x) {
        const IBBlock samples[]{{reinterpret_cast<const std::uint8_t *>(&d), mono, 1},
                                {reinterpret_cast<const std::uint8_t *>(&x), mono, 1}};
        const OBBlock result{reinterpret_cast<std::uint8_t *>(out_buf), mono, 1};
        in_active[0] = active;
        in_active[1] = ref_active;
        delayed.process({period, 0, {samples, 2}, {&result, 1}, {in_active, 2}, {&out_active, 1}});
        check(out_active == active, "Only primary activity controls the residual output");
        return out_buf[0];
    };
    step(true, std::numeric_limits<float>::max(), true, 0.8f);
    check(step(true, 0, true, 1) == 0, "An overflowing gradient cannot corrupt the next prediction");
    delayed.reset();
    for (int pass = 0; pass < 2; ++pass)
    {
        step(false, 0, true, 1);
        step(false, 0, false, 0);
        const float residual = step(true, 1, false, 0);
        check(std::abs(residual - (pass == 0 ? 1.0f : 0.5f)) < 0.001f,
              "The last delayed tap survives a primary gap and learns across blocks");
        check(step(true, 1, false, 0) == 1, "Exhausted history passes primary samples through");
    }
}

void nlms_echo_and_noise_cancellation()
{
    // Part A: Stereo multi-tap echo cancellation with distinct per-channel impulse responses,
    // plus sudden echo-path change re-tracking (verifying automatic variable step size).
    const float h0[] = {0.20f, 0.50f, -0.30f, 0.15f, -0.05f};
    const float h1[] = {0.00f, 0.00f, 0.40f, -0.25f, 0.10f};
    std::atomic<bool> flipped{false};
    auto prng_sample = [](std::uint64_t frame, std::size_t ch) -> float {
        std::uint64_t x = (frame + 1) * 6364136223846793005ULL + (ch + 1) * 1442695040888963407ULL;
        x ^= x >> 33;
        x *= 0xff51afd7ed558ccdULL;
        x ^= x >> 33;
        const auto u = static_cast<double>(x >> 11) * (1.0 / 9007199254740992.0);
        return static_cast<float>(u - 0.5);
    };
    auto echo_sample = [&](std::uint64_t frame, std::size_t ch) -> float {
        const float *h = ch == 0 ? h0 : h1;
        const float sign = flipped.load(std::memory_order_relaxed) ? -1.0f : 1.0f;
        float sum = 0.0f;
        for (std::size_t k = 0; k < 5 && k <= frame; ++k)
            sum += sign * h[k] * prng_sample(frame - k, ch);
        return sum;
    };

    Graph graph;
    Engine engine(period);
    ClockedGraph clock(graph, engine);
    const PortSpec stereo(rate, 2, SampleFormat::F32P);
    const auto primary = graph.emplace_node<FloatSource>(rate, 2, echo_sample);
    const auto reference = graph.emplace_node<FloatSource>(rate, 2, prng_sample);
    const auto nlms = graph.emplace_node<Nlms>(rate, 2, 16);
    const auto sink = graph.emplace_node<PacketSink>(stereo);
    connect(graph, primary, nlms, 0);
    connect(graph, reference, nlms, 1);
    connect(graph, nlms, sink);
    commit(graph, engine);

    const auto *out = graph.node<PacketSink>(sink);
    clock.start();

    auto energy = [&](std::size_t ch) {
        check(out->active && out->frames == 240, "NLMS emits active blocks matching the engine period");
        double sum = 0.0;
        for (std::size_t i = 0; i < out->frames; ++i)
            sum += static_cast<double>(out->sample(i, ch)) * out->sample(i, ch);
        return sum;
    };
    clock.advance();
    const double initial_err[]{energy(0), energy(1)};
    for (int tick = 1; tick < 25; ++tick)
        clock.advance();
    for (std::size_t ch = 0; ch < 2; ++ch)
    {
        const double erle_db = 10.0 * std::log10(initial_err[ch] / std::max(energy(ch), 1e-12));
        check(erle_db > 30.0, "Both stereo channels independently achieve >30 dB echo cancellation");
    }

    // Sudden echo-path sign flip: VSS-NLMS must detect coherence rise and re-converge quickly.
    flipped.store(true, std::memory_order_relaxed);
    for (int t = 0; t < 25; ++t)
        clock.advance();
    const double retrack_erle_db = 10.0 * std::log10(initial_err[0] / std::max(energy(0), 1e-12));
    check(retrack_erle_db > 25.0, "VSS-NLMS re-tracks a sudden echo path change without user tuning");

    // Pausing and rejoining resets learned weights automatically via Node::reset().
    clock.stop();
    graph.set_paused(nlms, true);
    commit(graph, engine);
    graph.set_paused(nlms, false);
    commit(graph, engine);
    clock.start();
    clock.advance();
    check(energy(0) > initial_err[0] * 0.1, "Rejoining the plan resets learned weights");
    clock.stop();

    // Preserve the desired tone while suppressing delayed interference.
    Graph anc_graph;
    Engine anc_engine(period);
    ClockedGraph anc_clock(anc_graph, anc_engine);
    const PortSpec mono(rate, 1, SampleFormat::F32P);
    auto clean_fn = [](std::uint64_t frame, std::size_t) -> float {
        return static_cast<float>(0.4 * std::sin(two_pi * 440.0 * frame / 48000.0));
    };
    auto noise_fn = [](std::uint64_t frame, std::size_t) -> float {
        return static_cast<float>(0.3 * std::sin(two_pi * 1500.0 * frame / 48000.0));
    };
    auto noisy_fn = [&](std::uint64_t frame, std::size_t ch) -> float {
        const float delayed_noise = frame >= 3 ? 0.8f * noise_fn(frame - 3, ch) : 0.0f;
        return clean_fn(frame, ch) + delayed_noise;
    };
    const auto anc_primary = anc_graph.emplace_node<FloatSource>(rate, 1, noisy_fn);
    const auto anc_ref = anc_graph.emplace_node<FloatSource>(rate, 1, noise_fn);
    const auto anc_nlms = anc_graph.emplace_node<Nlms>(rate, 1, 16);
    const auto anc_sink = anc_graph.emplace_node<PacketSink>(mono);
    connect(anc_graph, anc_primary, anc_nlms, 0);
    connect(anc_graph, anc_ref, anc_nlms, 1);
    connect(anc_graph, anc_nlms, anc_sink);
    commit(anc_graph, anc_engine);
    const auto *anc_out = anc_graph.node<PacketSink>(anc_sink);
    anc_clock.start();
    std::uint64_t frame_cursor = 0;
    double noise_before = 0.0, noise_after = 0.0;
    for (int tick = 0; tick < 60; ++tick)
    {
        anc_clock.advance();
        if (tick >= 45)
        {
            for (std::size_t i = 0; i < anc_out->frames; ++i)
            {
                const double clean = clean_fn(frame_cursor + i, 0);
                const double raw_err = noisy_fn(frame_cursor + i, 0) - clean;
                const double filtered_err = anc_out->sample(i, 0) - clean;
                noise_before += raw_err * raw_err;
                noise_after += filtered_err * filtered_err;
            }
        }
        frame_cursor += anc_out->frames;
    }
    anc_clock.stop();
    const double nr_db = 10.0 * std::log10(noise_before / std::max(noise_after, 1e-12));
    check(nr_db > 15.0, "Parameter-free VSS-NLMS achieves >15 dB noise reduction under continuous double-talk");
}

void nlms_audio_center_integration()
{
    TestCenter center("", 0, BlockPeriod::INR_10MS);
    const PortSpec pcm_spec(BandWidth::Full, 1, SampleFormat::S16LE);
    const auto primary = create_ipush(center, pcm_spec);
    const auto reference = create_ipush(center, pcm_spec);
    const auto nlms = create_nlms(center, BandWidth::Full, 1, 16);
    const auto sink = create_opull(center, pcm_spec);

    expect_error(RetCode::EPARAM, [&] { create_nlms(center, BandWidth::Full, 1, 0); });
    expect_error(RetCode::TOOLARGE, [&] { create_nlms(center, BandWidth::Full, 1, 5000); });

    center.connect(primary, nlms[0]);
    center.connect(reference, nlms[1]);
    center.connect(nlms, sink);
    center.start();

    constexpr std::size_t block = 480;
    // Both tones repeat exactly every block. A silent output must fail the lower energy bound.
    std::int16_t ref_pcm[block], pri_pcm[block], out_pcm[block];
    double desired_energy = 0.0;
    for (std::size_t i = 0; i < block; ++i)
    {
        const double desired = 3000.0 * std::sin(two_pi * 500.0 * i / 48000.0);
        ref_pcm[i] = static_cast<std::int16_t>(15000.0 * std::sin(two_pi * 1000.0 * i / 48000.0));
        pri_pcm[i] = static_cast<std::int16_t>(desired + 0.5 * ref_pcm[i]);
        desired_energy += desired * desired;
    }

    std::size_t late_frames = 0;
    double late_energy = 0.0;
    for (int iter = 0; iter < 40; ++iter)
    {
        check(io::push(*center.graph, reference, ref_pcm, block) == block && io::push(*center.graph, primary, pri_pcm, block) == block,
              "Both NLMS input streams accept complete blocks");
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        const auto got = io::pull(*center.graph, sink, out_pcm, block);
        if (iter < 25)
            continue;
        late_frames += got;
        for (std::size_t i = 0; i < got; ++i)
            late_energy += static_cast<double>(out_pcm[i]) * out_pcm[i];
    }
    center.stop();
    check(late_frames >= block * 5, "AudioCenter NLMS route streams audio end-to-end");
    const double expected = desired_energy * late_frames / block;
    check(late_energy > expected * 0.5 && late_energy < expected * 2.0,
          "AudioCenter NLMS suppresses correlated interference while retaining the desired tone");
}
} // namespace

int main(int argc, char **argv)
{
    return aereborn::test::run_tests(argc, argv, {{"pcm_byte_values", pcm_byte_values},
                                                {"player_slots", player_slots},
                                                {"float_channel_bits", float_channel_bits},
                                                {"matrix_and_mix_contracts", matrix_and_mix_contracts},
                                                {"matrix_and_mix_activity", matrix_and_mix_activity},
                                                {"matrix_block_ramp", matrix_block_ramp},
                                                {"mixer_priority_limits", mixer_priority_limits},
                                                {"mixer_priority_transitions", mixer_priority_transitions},
                                                {"mixer_priority_single_frame_and_reset", mixer_priority_single_frame_and_reset},
                                                {"delay_timing", delay_timing},
                                                {"fractional_rate_and_antialias", fractional_rate_and_antialias},
                                                {"convert_activity_and_tail", convert_activity_and_tail},
                                                {"meter_samples_and_publication", meter_samples_and_publication},
                                                {"stateful_nodes_rejoin", stateful_nodes_rejoin},
                                                {"nlms_contracts_and_activity", nlms_contracts_and_activity},
                                                {"nlms_echo_and_noise_cancellation", nlms_echo_and_noise_cancellation},
                                                {"nlms_audio_center_integration", nlms_audio_center_integration}});
}
