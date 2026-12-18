
#include "tests/support/test_common.h"
#include "tests/support/test_center.h"
#include "diag/graph_diagnostics.h"
#if defined(__linux__)
#include <csignal>
#include <unistd.h>
#endif
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstdint>
#include <fstream>
#include <future>
#include <iterator>
#include <limits>
#include <stdexcept>
#include <type_traits>
#include <utility>

namespace
{

using namespace aereborn;
using namespace aereborn::test;
using namespace std::chrono_literals;
using Bytes = std::vector<unsigned char>;

static_assert(std::is_nothrow_default_constructible<DeviceMap>::value, "An unset channel map is noexcept");
static_assert(noexcept(io::push(std::declval<GraphService &>(), {}, nullptr, 0)), "Push cannot throw");
static_assert(noexcept(io::pull(std::declval<GraphService &>(), {}, nullptr, 0)), "Pull cannot throw");

Bytes read_file(const std::string &path)
{
    std::ifstream input(path, std::ios::binary);
    check(static_cast<bool>(input), "Open the WAV file");
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

void write_file(const std::string &path, const Bytes &data)
{
    std::ofstream file(path, std::ios::binary);
    file.write(reinterpret_cast<const char *>(data.data()), static_cast<std::streamsize>(data.size()));
    file.close();
    check(static_cast<bool>(file), "Write the WAV fixture");
}

void write_constant_stereo(const std::string &path)
{
    Bytes data{
        'R', 'I', 'F',  'F',  0, 0, 0, 0,    'W', 'A', 'V', 'E', 'f', 'm', 't', ' ', 16,  0,   0, 0, 1, 0,
        2,   0,   0x80, 0xbb, 0, 0, 0, 0xee, 2,   0,   4,   0,   16,  0,   'd', 'a', 't', 'a', 0, 0, 0, 0,
    };
    constexpr auto payload = 480 * 4;
    const auto store_size = [&](std::size_t offset, std::uint32_t size) {
        for (std::size_t i = 0; i < 4; ++i)
            data[offset + i] = static_cast<unsigned char>(size >> (8 * i));
    };
    store_size(4, payload + 36);
    store_size(40, payload);
    data.resize(44 + payload);
    for (std::size_t high_byte = 45; high_byte < data.size(); high_byte += 2)
        data[high_byte] = 0x20; // Signed 16-bit sample for 0.25.
    write_file(path, data);
}

std::uint32_t little_endian(const Bytes &data, std::size_t offset, std::size_t width)
{
    std::uint32_t value = 0;
    for (std::size_t i = 0; i < width; ++i)
        value |= static_cast<std::uint32_t>(data.at(offset + i)) << (8 * i);
    return value;
}

Bytes read_s16(const std::string &path, std::uint32_t rate, std::size_t channels)
{
    const auto data = read_file(path);
    check(data.size() >= 44 && std::string(data.begin(), data.begin() + 4) == "RIFF" &&
              std::string(data.begin() + 8, data.begin() + 12) == "WAVE" &&
              std::string(data.begin() + 36, data.begin() + 40) == "data",
          "Expect a PCM RIFF/WAVE header");
    check(little_endian(data, 20, 2) == 1 && little_endian(data, 22, 2) == channels &&
              little_endian(data, 24, 4) == rate && little_endian(data, 34, 2) == 16,
          "Expect the configured WAV specification");
    check(little_endian(data, 4, 4) == data.size() - 8 && little_endian(data, 40, 4) == data.size() - 44 &&
              (data.size() - 44) % (channels * 2) == 0,
          "Expect finalized RIFF and data lengths");
    return {data.begin() + 44, data.end()};
}

bool has_signal(const Bytes &data)
{
    return std::any_of(data.begin(), data.end(), [](unsigned char byte) { return byte != 0; });
}

std::size_t find_steady_level(const Bytes &data, std::size_t start, std::uint16_t level, std::size_t channels = 2)
{
    std::size_t matching = 0;
    for (auto sample = start; sample < data.size(); sample += 2)
    {
        matching = little_endian(data, sample, 2) == level ? matching + 1 : 0;
        if (matching == 2 * 480 * channels)
            return sample + 2;
    }
    throw std::runtime_error("Expected two blocks at level " + std::to_string(level));
}

std::uint64_t tick(TestCenter &audio)
{
    const auto snapshot = center_snapshot(audio);
    const auto start = snapshot.find("\"tick\":");
    check(start != std::string::npos, "Expect the current render tick in diagnostics");
    return std::stoull(snapshot.substr(start + 7));
}

void advance(TestCenter &audio, std::uint64_t blocks)
{
    const auto target = tick(audio) + blocks;
    wait_for([&] { return tick(audio) >= target; }, "Wait for the expected render ticks", 4s);
}

std::string backend_state(NodeId id, const char *state)
{
    return "\"node\":" + std::to_string(id.node()) + ",\"state\":\"" + state + '"';
}

const PortSpec stereo_pcm{BandWidth::Full, 2, SampleFormat::S16LE};
const PortSpec stereo_planar{BandWidth::Full, 2, SampleFormat::F32P};

struct CallbackSource
{
    PortSpec spec;
    std::size_t batch_frames;
    int levels[2];
    const std::thread::id control_thread = std::this_thread::get_id();
    std::atomic<std::size_t> calls{0};
    std::atomic<bool> valid{true};

    static void fill(void *output, std::size_t frames, ae_spec spec, void *data) noexcept
    {
        auto &self = *static_cast<CallbackSource *>(data);
        if (!output || spec.rate != static_cast<uint32_t>(self.spec.bandwidth) || spec.channels != self.spec.channels ||
            spec.format != static_cast<uint32_t>(self.spec.format) || frames != self.batch_frames ||
            std::this_thread::get_id() == self.control_thread)
        {
            self.valid = false;
            return;
        }
        auto *samples = static_cast<unsigned char *>(output);
        for (std::size_t frame = 0; frame < frames; ++frame)
            for (std::size_t ch = 0; ch < spec.channels; ++ch)
            {
                const auto value = static_cast<std::uint16_t>(self.levels[ch]);
                *samples++ = static_cast<unsigned char>(value);
                *samples++ = static_cast<unsigned char>(value >> 8);
            }
        ++self.calls;
    }
};

struct CallbackSink
{
    static constexpr std::size_t steady_frames = 960;

    CallbackSink(PortSpec spec, std::size_t batch_frames)
        : spec(spec), batch_frames(batch_frames), samples(96000 * spec.channels * 2)
    {
    }

    static void receive(const void *input, std::size_t frames, ae_spec spec, void *data) noexcept
    {
        auto &self = *static_cast<CallbackSink *>(data);
        const auto delivered = self.delivered.load();
        const auto frame_bytes = 2 * self.spec.channels;
        if (!input || spec.rate != static_cast<uint32_t>(self.spec.bandwidth) || spec.channels != self.spec.channels ||
            spec.format != static_cast<uint32_t>(self.spec.format) || !frames || frames > self.batch_frames ||
            frames > self.samples.size() / frame_bytes - delivered ||
            std::this_thread::get_id() == self.control_thread)
        {
            self.valid = false;
            return;
        }
        std::memcpy(self.samples.data() + delivered * frame_bytes, input, frames * frame_bytes);
        self.last_batch = frames;
        ++self.calls;
        // Publish the completed prefix. The worker only writes beyond it on subsequent calls.
        self.delivered = delivered + frames;
    }

    std::size_t wait_for_levels(std::size_t first_frame, int left, int right, int tolerance = 0) const
    {
        auto frame = first_frame;
        std::size_t matching = 0;
        wait_for([&] {
            const auto ready = delivered.load();
            for (; frame < ready; ++frame)
            {
                const auto offset = frame * 4;
                const auto match = std::abs(sample(samples, offset) - left) <= tolerance &&
                                   std::abs(sample(samples, offset + 2) - right) <= tolerance;
                matching = match ? matching + 1 : 0;
                if (matching == steady_frames)
                    return true;
            }
            return false;
        }, "Callback output reaches the expected stereo levels for 960 consecutive frames");
        return frame + 1 - steady_frames;
    }

    static int sample(const Bytes &samples, std::size_t offset)
    {
        const auto word = static_cast<int>(little_endian(samples, offset, 2));
        return word < 32768 ? word : word - 65536;
    }

    const PortSpec spec;
    const std::size_t batch_frames;
    const std::thread::id control_thread = std::this_thread::get_id();
    Bytes samples;
    std::atomic<std::size_t> delivered{0};
    std::atomic<std::size_t> calls{0};
    std::size_t last_batch = 0;
    std::atomic<bool> valid{true};
};

std::string diagnostic_entry(const std::string &snapshot, const std::string &prefix)
{
    const auto start = snapshot.find(prefix);
    check(start != std::string::npos, "Expected diagnostic entry is present");
    return snapshot.substr(start, snapshot.find('\n', start) - start);
}

std::string endpoint_entry(const std::string &snapshot, NodeId id)
{
    return diagnostic_entry(snapshot, "{\"id\":" + std::to_string(id.node()) + ",\"type\":");
}

std::size_t queue_counter(const std::string &entry, const char *name)
{
    const auto field = std::string("\"") + name + "\":";
    const auto start = entry.find(field);
    check(start != std::string::npos, "Expected queue counter is present");
    return std::stoull(entry.substr(start + field.size()));
}

void callback_parameters()
{
    expect_error(RetCode::EPARAM, [] { TestCenter invalid("", 0, static_cast<BlockPeriod>(3)); });
    TestCenter audio("", 0);
    const auto verify = [&](auto create, auto ignore, const char *name) {
        audio.commit();
        const auto before = center_snapshot(audio);
        for (const auto spec : {PortSpec{}, stereo_planar, PortSpec{BandWidth::Full, 0, SampleFormat::S16LE},
                                PortSpec{BandWidth::Full, 2, static_cast<SampleFormat>(100)}})
        {
            expect_error(RetCode::EPARAM, [&] { create(audio, spec, ignore, nullptr, 0); });
        }
        expect_error(RetCode::EPARAM, [&] { create(audio, stereo_pcm, nullptr, nullptr, 0); },
                     {name, "callback must not be null"});

        expect_error(RetCode::TOOLARGE, [&] {
            create(audio, stereo_pcm, ignore, nullptr, std::numeric_limits<std::size_t>::max());
        });
        check(center_snapshot(audio) == before, "Rejected callback parameters leave the graph unchanged");
        for (const auto format : {SampleFormat::S16LE, SampleFormat::S24_3LE, SampleFormat::S24LE,
                                 SampleFormat::S32LE, SampleFormat::F32LE})
        {
            const auto id = create(audio, {BandWidth::Full, 2, format}, ignore, nullptr, 1);
            check(static_cast<bool>(id), "Accept each interleaved format with a one-frame callback batch");
            audio.remove(id);
        }
    };
    verify(create_icallback, [](void *, std::size_t, ae_spec, void *) {}, "create_icallback");
    verify(create_ocallback, [](const void *, std::size_t, ae_spec, void *) {}, "create_ocallback");

    const PortSpec cd_pcm{BandWidth::CDQuality, 2, SampleFormat::S16LE};
    for (const auto requested : {std::size_t{0}, std::size_t{1470}})
    {
        const auto batch = requested ? requested : 221;
        CallbackSource source{cd_pcm, batch, {4096, -4096}};
        CallbackSink sink(cd_pcm, batch);
        TestCenter clocked("", 0, BlockPeriod::INR_05MS);
        const auto input = create_icallback(clocked, cd_pcm, CallbackSource::fill, &source, requested);
        const auto output = create_ocallback(clocked, cd_pcm, CallbackSink::receive, &sink, requested);
        clocked.connect(input, output);
        clocked.start();
        sink.wait_for_levels(0, 4096, -4096);
        check(source.calls > 0 && source.valid && sink.valid && sink.delivered.load() % batch == 0,
              "Both workers use the exact configured batch or the largest fractional graph block");
        clocked.stop();
    }
}

void callback_mix_and_diagnostics()
{
    TempWave files("callback-mix");
    const auto input = files.path("-input.wav");
    const auto archive = files.path("-mix.wav");
    write_constant_stereo(input);
    CallbackSource source{stereo_pcm, 480, {4096, -4096}};
    CallbackSink sink(stereo_pcm, 480);
    TestCenter audio("", 0);
    const auto user = create_icallback(audio, stereo_pcm, CallbackSource::fill, &source);
    const auto wave = create_iwav(audio, input, -1);
    const auto mix = create_mixer(audio, BandWidth::Full, 2, 2);
    const float swap_weights[] = {0, 1, 1, 0};
    const auto swap = create_matrix(audio, BandWidth::Full, {2, 2, swap_weights});
    const auto callback = create_ocallback(audio, stereo_pcm, CallbackSink::receive, &sink);
    const auto wav_sink = create_owav(audio, archive);
    check(user && wave && mix && swap && callback && wav_sink, "Create the callback and WAV mix graph");
    check(audio.output_spec(user) == stereo_planar, "The callback source exposes planar float32 to the graph");
    audio.connect(user, mix[0]);
    audio.connect(wave, mix[1]);
    audio.connect(mix, swap);
    audio.connect(swap, callback);
    audio.connect(swap, wav_sink);
    const auto stopped = center_snapshot(audio);
    for (const auto id : {user, callback})
        check(stopped.find(backend_state(id, "Stopped")) != std::string::npos, "New callbacks are stopped");
    audio.start();
    const auto first_steady_frame = sink.wait_for_levels(0, 4096, 12288);
    const auto snapshot = center_snapshot(audio);
    for (const auto &prefix : {std::string("{\"type\":\"UsrCapture\",") + backend_state(user, "Running"),
                               std::string("{\"type\":\"UsrPlayback\",") + backend_state(callback, "Running")})
    {
        const auto backend = diagnostic_entry(snapshot, prefix);
        check(backend.find("\"device\":{\"rate\":48000,\"channels\":2,\"format\":\"S16LE\"},"
                           "\"max_frames\":480,\"fir\":false,\"async\":false") != std::string::npos,
              "Callback diagnostics show fixed PCM, batch size, and synchronous conversion without FIR");
    }
    for (const auto id : {user, callback})
    {
        const auto entry = endpoint_entry(snapshot, id);
        check(entry.find("\"frames\":null") != std::string::npos ||
                  queue_counter(entry, "frames") <= queue_counter(entry, "capacity"),
              "Callback diagnostics show a bounded queue");
        queue_counter(entry, id == user ? "underrun" : "overflow");
    }
    audio.stop();
    audio.remove(wav_sink);
    audio.commit();
    check(source.valid && sink.valid, "Both callbacks have the declared thread and buffer contract");
    const auto recorded = read_s16(archive, 48000, 2);
    constexpr std::size_t frame_bytes = 4;
    constexpr auto steady_bytes = CallbackSink::steady_frames * frame_bytes;
    const auto first = sink.samples.begin() + first_steady_frame * frame_bytes;
    for (std::size_t offset = 0; offset + steady_bytes <= recorded.size(); offset += frame_bytes)
        if (std::equal(first, first + steady_bytes, recorded.begin() + offset))
            return;
    check(false, "The WAV branch receives the same stereo mix as the callback");
}

void callback_explicit_conversion()
{
    const PortSpec mono_pcm{BandWidth::Wide, 1, SampleFormat::S16LE};
    const PortSpec cd_pcm{BandWidth::CDQuality, 2, SampleFormat::S16LE};
    CallbackSource source{mono_pcm, 160, {8192, 0}};
    CallbackSink sink(cd_pcm, 1470);
    TestCenter audio("", 0);
    const auto user = create_icallback(audio, mono_pcm, CallbackSource::fill, &source);
    const float matrix_weights[] = {0.75f, -0.375f};
    const auto matrix = create_matrix(audio, BandWidth::Wide, {1, 2, matrix_weights});
    const auto up = create_convert(audio, BandWidth::Wide, BandWidth::Full);
    const auto mix = create_mixer(audio, BandWidth::Full, 2, 1);
    const auto down = create_convert(audio, BandWidth::Full, BandWidth::CDQuality);
    const auto callback = create_ocallback(audio, cd_pcm, CallbackSink::receive, &sink, 1470);
    check(user && matrix && up && mix && down && callback, "Create the explicit channel and rate conversion graph");
    expect_error(RetCode::INVFMT, [&] { audio.connect(user, up); });
    expect_error(RetCode::INVFMT, [&] { audio.connect(matrix, mix); });
    expect_error(RetCode::INVFMT, [&] { audio.connect(mix, callback); });
    audio.connect(user, matrix);
    audio.connect(matrix, up);
    audio.connect(up, mix);
    audio.connect(mix, down);
    audio.connect(down, callback);
    audio.start();
    sink.wait_for_levels(0, 6144, -3072, 1);
    audio.stop();
    check(source.valid && sink.valid, "Conversion keeps each callback's original PCM specification");
}

void callback_live_control()
{
    TempWave files("callback-live-control");
    const auto input = files.path();
    write_constant_stereo(input);
    CallbackSource source{stereo_pcm, 480, {0, 0}};
    CallbackSink sink(stereo_pcm, 480);
    TestCenter audio("", 0);
    const auto high = create_icallback(audio, stereo_pcm, CallbackSource::fill, &source);
    const auto normal = create_iwav(audio, input, -1);
    const auto mix = create_mixer(audio, BandWidth::Full, 2, 2);
    const auto callback = create_ocallback(audio, stereo_pcm, CallbackSink::receive, &sink);
    check(high && normal && mix && callback, "Create the priority graph");
    audio.connect(normal, mix[1]);
    audio.connect(mix, callback);
    check_status(set_high_priority(audio, mix[0], true));
    audio.start();
    sink.wait_for_levels(0, 8192, 8192);
    check(source.calls == 0, "An unconnected callback source has no worker in the plan");
    audio.connect(high, mix[0]);
    audio.commit();
    wait_for([&] { return source.calls > 0; }, "The committed callback source starts");
    sink.wait_for_levels(sink.delivered, 0, 0);
    audio.set_paused(high, true);
    audio.commit();
    const auto paused = source.calls.load();
    sink.wait_for_levels(sink.delivered, 8192, 8192);
    check(source.calls == paused, "Committed pause joins the source and releases high-priority suppression");
    audio.set_paused(high, false);
    audio.commit();
    wait_for([&] { return source.calls > paused; }, "The resumed source starts again");
    sink.wait_for_levels(sink.delivered, 0, 0);
    audio.remove(high);
    const auto pending = source.calls.load();
    wait_for([&] { return source.calls > pending; }, "The running plan still drives a pending callback");
    audio.commit();
    const auto removed = source.calls.load();
    sink.wait_for_levels(sink.delivered, 8192, 8192);
    check(source.calls == removed && source.valid && sink.valid, "Committing removal joins the source during playback");
}

void callback_isolation_and_drain()
{
    struct SlowSink
    {
        CallbackSink sink{stereo_pcm, 336};
        std::promise<void> release;
        std::future<void> ready = release.get_future();
        std::atomic<bool> entered{false};

        static void receive(const void *input, std::size_t frames, ae_spec spec, void *data)
        {
            auto &self = *static_cast<SlowSink *>(data);
            if (!self.entered.exchange(true) && self.ready.wait_for(5s) != std::future_status::ready)
                self.sink.valid = false;
            CallbackSink::receive(input, frames, spec, &self.sink);
        }
    };
    CallbackSource source{stereo_pcm, 480, {4096, -4096}};
    CallbackSink fast(stereo_pcm, 480);
    SlowSink slow;
    std::future<void> pause;
    TestCenter audio("", 0);
    const auto user = create_icallback(audio, stereo_pcm, CallbackSource::fill, &source);
    const auto fast_sink = create_ocallback(audio, stereo_pcm, CallbackSink::receive, &fast);
    const auto slow_sink = create_ocallback(audio, stereo_pcm, SlowSink::receive, &slow, 336);
    check(user && fast_sink && slow_sink, "Create two independent playback workers");
    audio.connect(user, fast_sink);
    audio.connect(user, slow_sink);
    audio.start();
    wait_for([&] { return slow.entered.load(); }, "The slow output callback is blocked in its first batch");
    const auto before = tick(audio);
    fast.wait_for_levels(fast.delivered, 4096, -4096);
    wait_for([&] { return queue_counter(endpoint_entry(center_snapshot(audio), slow_sink), "overflow") > 0; },
             "Only the blocked branch fills its playback queue");
    const auto snapshot = center_snapshot(audio);
    const auto slow_entry = endpoint_entry(snapshot, slow_sink);
    const auto queued = queue_counter(slow_entry, "frames");
    check(tick(audio) > before && slow.sink.delivered == 0 && queued == queue_counter(slow_entry, "capacity") &&
              queue_counter(endpoint_entry(snapshot, fast_sink), "overflow") == 0,
          "The clock and fast branch continue while the slow queue remains full");
    audio.set_paused(slow_sink, true);
    audio.disconnect(fast_sink);
    pause = std::async(std::launch::async, [&] { audio.commit(); });
    // Silence on the fast branch proves the new plan is active before the slow worker resumes.
    fast.wait_for_levels(fast.delivered, 0, 0);
    slow.release.set_value();
    pause.get();
    check(source.valid && fast.valid && slow.sink.valid && slow.sink.delivered == 336 + queued &&
              slow.sink.last_batch == queued % 336 && slow.sink.last_batch > 0,
          "Pause returns after the in-flight batch and every queued frame, including the short tail");
    audio.stop();

    CallbackSink tail(stereo_pcm, 480000);
    TestCenter draining("", 0);
    check(static_cast<bool>(create_ocallback(draining, stereo_pcm, CallbackSink::receive, &tail, 480000)),
          "Create a sink whose batch exceeds the test run");
    draining.start();
    advance(draining, 3);
    check(tail.calls == 0, "Steady playback waits for a full batch");
    draining.stop();
    check(tail.calls == 1 && tail.valid && tail.last_batch == tail.delivered &&
              tail.last_batch >= 960 && tail.last_batch < tail.batch_frames && !has_signal(tail.samples),
          "Stop joins the worker after delivering a single short batch of queued silence");
}

void push_pull_parameters()
{
    TestCenter audio("", 0);
    for (const auto create : {create_ipush, create_opull})
    {
        for (const auto spec : {stereo_planar, PortSpec{BandWidth::Unknown, 2, SampleFormat::S16LE},
                                PortSpec{BandWidth::Full, 0, SampleFormat::S16LE}})
        {
            expect_error(RetCode::EPARAM, [&] { create(audio, spec); });
        }

        for (const auto format : {SampleFormat::S24LE, SampleFormat::S32LE})
        {
            const auto node = create(audio, {BandWidth::Full, 2, format});
            check(static_cast<bool>(node), "Accept PCM in four-byte slots");
            audio.remove(node);
        }
    }

    TempWave files("push-pull-parameters");
    const auto source = create_ipush(audio, stereo_pcm);
    const auto sink = create_opull(audio, stereo_pcm);
    const auto mixer = create_mixer(audio, BandWidth::Full, 2, 1);
    const auto wav = create_owav(audio, files.path());
    check(source && sink && mixer && wav, "Create the nodes used by the error checks");
    check(audio.output_spec(source) == stereo_planar, "A push source exposes the matching F32P graph port");
    unsigned char pcm[4]{};
    const auto verify = [&](NodeId push_id, NodeId pull_id, unsigned char *data, std::size_t frames) {
        check(io::push(*audio.graph, push_id, data, frames) == 0, "Push returns zero frames");
        check(io::pull(*audio.graph, pull_id, data, frames) == 0, "Pull returns zero frames");
    };
    verify(source, sink, pcm, 1);
    audio.connect(source, sink);
    audio.start();
    verify(source[1], sink[1], pcm, 1);
    verify({}, {}, pcm, 1);
    verify(sink, source, pcm, 1);
    verify(mixer, wav, pcm, 1);
    verify(source, sink, nullptr, 1);
    verify(source, sink, pcm, std::numeric_limits<std::size_t>::max() / sizeof(pcm) + 1);
    verify(source, sink, nullptr, 0);
    advance(audio, 2);
    check(queue_counter(endpoint_entry(center_snapshot(audio), sink), "frames") > 0, "Playback queues frames before pause");
    audio.set_paused(source, true);
    audio.set_paused(sink, true);
    audio.commit();
    verify(source, sink, pcm, 1);
    check(queue_counter(endpoint_entry(center_snapshot(audio), sink), "frames") == 0, "Pause discards the playback queue");
    audio.remove(source);
    audio.remove(sink);
    verify(source, sink, pcm, 1);
}

void push_pull_pcm()
{
    const auto frames = std::size_t{12000};
    const auto block = std::size_t{480};
    for (const auto format : {SampleFormat::S16LE, SampleFormat::S24_3LE, SampleFormat::F32LE})
    {
        const PortSpec spec{BandWidth::Full, 2, format};
        const auto width = format == SampleFormat::S16LE ? 2u : format == SampleFormat::S24_3LE ? 3u : 4u;
        const auto frame_bytes = 2 * width;
        Bytes pcm(frames * frame_bytes);
        for (std::size_t frame = 0; frame < frames; ++frame)
        {
            const auto phase = static_cast<std::uint32_t>(frame % 1024);
            const auto left = format == SampleFormat::F32LE ? 0x3e800000u + (phase << 11) : (0x1000u + phase);
            const auto right = format == SampleFormat::F32LE ? 0xbe800000u + (phase << 11) : (0xc000u - phase);
            const auto shift = format == SampleFormat::S24_3LE ? 8u : 0u;
            for (unsigned byte = 0; byte < width; ++byte)
            {
                pcm[frame * frame_bytes + byte] = static_cast<unsigned char>((left << shift) >> (8 * byte));
                pcm[frame * frame_bytes + width + byte] = static_cast<unsigned char>((right << shift) >> (8 * byte));
            }
        }
        TestCenter audio("", 0);
        const auto source = create_ipush(audio, spec);
        const auto mix = create_mixer(audio, BandWidth::Full, 2, 1);
        const float swap_weights[] = {0, 1, 1, 0};
        const auto swap = create_matrix(audio, BandWidth::Full, {2, 2, swap_weights});
        const auto sink = create_opull(audio, spec);
        check(source && mix && swap && sink, "Create each same-rate PCM route");
        audio.connect(source, mix);
        audio.connect(mix, swap);
        audio.connect(swap, sink);
        audio.start();
        const auto offer = [&](std::size_t offset) {
            return io::push(*audio.graph, source, pcm.data() + offset * frame_bytes, frames - offset);
        };
        auto sent = offer(0);
        check(sent > block && sent < frames, "A burst crosses scratch slices and stops at the queue limit");
        const auto immediately_accepted = offer(sent);
        sent += immediately_accepted;
        bool full = immediately_accepted == 0;
        advance(audio, 2);
        const auto snapshot = center_snapshot(audio);
        for (const auto &prefix : {std::string("{\"type\":\"PushSource\",") + backend_state(source, "Running"),
                                   std::string("{\"type\":\"PullSink\",") + backend_state(sink, "Running")})
        {
            const auto entry = diagnostic_entry(snapshot, prefix);
            check(entry.find("\"max_frames\":480,\"fir\":false,\"async\":false,\"active\":false") !=
                      std::string::npos,
                  "Passive diagnostics show the slice limit and synchronous PCM without FIR");
        }
        const auto source_entry = endpoint_entry(snapshot, source);
        const auto queued = queue_counter(source_entry, "frames");
        check(queued > block && queued <= queue_counter(source_entry, "capacity"), "Capture reports live queue fill");
        queue_counter(source_entry, "underrun");
        queue_counter(endpoint_entry(snapshot, sink), "overflow");

        Bytes out(4 * block * frame_bytes);
        std::size_t received = 0;
        bool sliced_pull = false;
        wait_for([&] {
            if (sent < frames)
            {
                const auto count = offer(sent);
                full |= count == 0;
                sent += count;
            }
            std::size_t count;
            do
            {
                std::fill(out.begin(), out.end(), static_cast<unsigned char>(0xa5));
                count = io::pull(*audio.graph, sink, out.data(), out.size() / frame_bytes);
                sliced_pull |= count > block;
                check(std::all_of(out.begin() + count * frame_bytes, out.end(),
                                  [](unsigned char byte) { return byte == 0xa5; }), "Pull leaves the suffix intact");
                for (std::size_t frame = 0; frame < count; ++frame)
                {
                    const auto actual = out.begin() + frame * frame_bytes;
                    if (std::all_of(actual, actual + frame_bytes, [](unsigned char byte) { return byte == 0; }))
                        continue;
                    check(received < frames, "The burst does not duplicate frames");
                    const auto expected = pcm.begin() + received * frame_bytes;
                    check(std::equal(actual, actual + width, expected + width) &&
                              std::equal(actual + width, actual + frame_bytes, expected),
                          "Burst chunks preserve every sample in order through the channel swap");
                    ++received;
                }
            } while (count);
            return received == frames;
        }, "Receive the entire pushed PCM burst");
        check(sent == frames && full && sliced_pull, "Short writes resume at the correct offset and pulls span slices");
    }
}

void push_pull_conversion()
{
    TempWave files("push-pull-conversion");
    const auto input = files.path("-input.wav");
    const auto archive = files.path("-mix.wav");
    write_constant_stereo(input);
    const PortSpec mono{BandWidth::Wide, 1, SampleFormat::S16LE};
    TestCenter audio("", 0);
    const auto push = create_ipush(audio, mono);
    const float matrix_weights[] = {1, -1};
    const auto matrix = create_matrix(audio, BandWidth::Wide, {1, 2, matrix_weights});
    const auto convert = create_convert(audio, BandWidth::Wide, BandWidth::Full);
    const auto wav = create_iwav(audio, input, -1);
    const auto mix = create_mixer(audio, BandWidth::Full, 2, 2);
    const auto pull = create_opull(audio, stereo_pcm);
    const auto writer = create_owav(audio, archive);
    check(push && matrix && convert && wav && mix && pull && writer, "Create the heterogeneous mix graph");
    expect_error(RetCode::INVFMT, [&] { audio.connect(push, convert); });
    expect_error(RetCode::INVFMT, [&] { audio.connect(matrix, mix); });
    audio.connect(push, matrix);
    audio.connect(matrix, convert);
    audio.connect(convert, mix[0]);
    audio.connect(wav, mix[1]);
    audio.connect(mix, pull);
    audio.connect(mix, writer);
    audio.start();
    constexpr auto mono_frames = 640u;
    Bytes pcm(mono_frames * 2);
    for (std::size_t byte = 1; byte < pcm.size(); byte += 2)
        pcm[byte] = 0x10;
    check(io::push(*audio.graph, push, pcm.data(), mono_frames) == mono_frames, "Queue 40 ms of mono PCM for conversion");
    Bytes out(1920 * 4), steady;
    wait_for([&] {
        const auto frames = io::pull(*audio.graph, pull, out.data(), out.size() / 4);
        for (std::size_t frame = 0; frame < frames; ++frame)
        {
            const auto offset = frame * 4;
            if (std::abs(CallbackSink::sample(out, offset) - 12288) > 1 ||
                std::abs(CallbackSink::sample(out, offset + 2) - 4096) > 1)
                steady.clear();
            else
                steady.insert(steady.end(), out.begin() + offset, out.begin() + offset + 4);
            if (steady.size() == 960 * 4)
                return true;
        }
        return false;
    }, "The converted mono signal mixes with stereo WAV at the expected levels");
    audio.stop();
    audio.remove(writer);
    audio.commit();
    const auto recorded = read_s16(archive, 48000, 2);
    for (std::size_t offset = 0; offset + steady.size() <= recorded.size(); offset += 4)
        if (std::equal(steady.begin(), steady.end(), recorded.begin() + offset))
            return;
    check(false, "WAV and pull branches receive identical converted stereo samples");
}

void push_pull_priority()
{
    CallbackSource normal{stereo_pcm, 480, {8192, 8192}};
    TestCenter audio("", 0);
    const auto voice = create_ipush(audio, stereo_pcm);
    const auto background = create_icallback(audio, stereo_pcm, CallbackSource::fill, &normal);
    const auto mix = create_mixer(audio, BandWidth::Full, 2, 2);
    const auto sink = create_opull(audio, stereo_pcm);
    check(voice && background && mix && sink, "Create the high-priority push route");
    audio.connect(voice, mix[0]);
    audio.connect(background, mix[1]);
    audio.connect(mix, sink);
    check_status(set_high_priority(audio, mix[0], true));
    audio.start();
    advance(audio, 4);
    Bytes out(8 * 480 * 4);
    while (io::pull(*audio.graph, sink, out.data(), out.size() / 4))
    {
    }
    Bytes voice_pcm(2 * 480 * 4, 0);
    check(io::push(*audio.graph, voice, voice_pcm.data(), 2 * 480) == 2 * 480, "Two intentional silent blocks enter the high-priority queue");
    std::vector<int> levels;
    wait_for([&] {
        const auto frames = io::pull(*audio.graph, sink, out.data(), out.size() / 4);
        for (std::size_t frame = 0; frame < frames; ++frame)
            levels.push_back(CallbackSink::sample(out, frame * 4));
        return levels.size() >= 6 * 480;
    }, "Observe suppression and recovery after the push queue drains");
    const auto fade = std::find_if(levels.begin(), levels.end(), [](int level) { return level > 0 && level < 8192; });
    check(levels.end() - fade >= 4 * 480, "The normal input begins fading on the first pushed block");
    for (int frame = 0; frame < 480; ++frame)
    {
        check(std::abs(fade[frame] - 8192 * (479 - frame) / 480) <= 1 &&
                  fade[480 + frame] == 0 &&
                  std::abs(fade[960 + frame] - 8192 * (frame + 1) / 480) <= 1 &&
                  fade[1440 + frame] == 8192,
              "The two active blocks suppress the normal input and its first empty block fades back in");
    }
    audio.stop();
    check(normal.valid, "The background callback remains active through recovery");
}

void push_pull_concurrency()
{
    TestCenter audio("", 0);
    const auto source = create_ipush(audio, stereo_pcm);
    const auto matrix = create_matrix(audio, BandWidth::Full, ae_map{2, 2, nullptr});
    const auto sink = create_opull(audio, stereo_pcm);
    check(source && matrix && sink, "Create the concurrent push/pull route");
    audio.connect(source, matrix);
    audio.connect(matrix, sink);
    audio.start();

    struct Counts
    {
        std::atomic<std::size_t> frames{0};
        std::atomic<std::size_t> empty_transfers{0};
    };
    Counts sent, received;
    std::atomic<bool> done{false};
    std::atomic<bool> removed{false};
    const auto push = [&](void *pcm, std::size_t frames) { return io::push(*audio.graph, source, pcm, frames); };
    const auto pull = [&](void *pcm, std::size_t frames) { return io::pull(*audio.graph, sink, pcm, frames); };
    const auto run = [&](const auto &transfer, Counts &counts) {
        unsigned char pcm[4 * 247]{};
        while (!done)
        {
            if (removed)
            {
                check(transfer(pcm, 247) == 0, "Subsequent calls return zero after removal");
                return;
            }
            const auto frames = transfer(pcm, 247);
            if (frames)
                counts.frames += frames;
            else
                ++counts.empty_transfers;
            std::this_thread::yield();
        }
    };
    std::future<void> producer, second_producer, consumer;
    struct StopTransfers
    {
        std::atomic<bool> &done;
        ~StopTransfers() { done = true; }
    } stop{done};
    producer = std::async(std::launch::async, [&] { run(push, sent); });
    second_producer = std::async(std::launch::async, [&] { run(push, sent); });
    consumer = std::async(std::launch::async, [&] { run(pull, received); });
    wait_for([&] { return sent.frames > 0 && received.frames > 0; }, "Both workers transfer frames");
    for (int iteration = 0; iteration < 8; ++iteration)
    {
        check_status(set_gain(audio, matrix, iteration % 2 ? 0.5f : 1.0f));
        // Exercise both kinds of binding while the other threads look up live endpoints.
        const auto unrelated = iteration % 2 ? create_player(audio) : create_ipush(audio, stereo_pcm);
        const unsigned char frame[4]{};
        check(unrelated && io::push(*audio.graph, unrelated, frame, 1) == 0,
              "Uncommitted and non-transfer bindings reject PCM input");
        audio.remove(unrelated);
        audio.disconnect(matrix);
        audio.set_paused(source, true);
        audio.set_paused(sink, true);
        audio.commit();
        const auto stopped_pushes = sent.empty_transfers.load();
        const auto stopped_pulls = received.empty_transfers.load();
        wait_for([&] { return sent.empty_transfers > stopped_pushes && received.empty_transfers > stopped_pulls; },
                 "Both workers observe the committed pause");
        const auto sent_before = sent.frames.load();
        const auto received_before = received.frames.load();
        audio.connect(source, matrix);
        audio.set_paused(source, false);
        audio.set_paused(sink, false);
        audio.commit();
        wait_for([&] { return sent.frames > sent_before && received.frames > received_before; },
                 "Both workers resume after reconnection");
    }
    audio.stop();
    const auto stopped_pushes = sent.empty_transfers.load();
    const auto stopped_pulls = received.empty_transfers.load();
    wait_for([&] { return sent.empty_transfers > stopped_pushes && received.empty_transfers > stopped_pulls; },
             "Both workers observe stop");
    audio.start();
    audio.remove(source);
    audio.remove(sink);
    const auto pending_pushes = sent.frames.load();
    const auto pending_pulls = received.frames.load();
    wait_for([&] { return sent.frames > pending_pushes && received.frames > pending_pulls; },
             "The old plan retains both transfer handles until publication");
    audio.commit();
    removed = true;
    wait_for([&] {
        return producer.wait_for(0ms) == std::future_status::ready &&
               second_producer.wait_for(0ms) == std::future_status::ready &&
               consumer.wait_for(0ms) == std::future_status::ready;
    }, "Each worker observes removal");
    producer.get();
    second_producer.get();
    consumer.get();
}

void push_pull_during_control_wait()
{
    struct Gate
    {
        std::promise<void> release;
        std::future<void> ready = release.get_future();
        std::atomic<bool> entered{false};

        static void wait(const void *, std::size_t, ae_spec, void *data)
        {
            auto &gate = *static_cast<Gate *>(data);
            if (!gate.entered.exchange(true))
                gate.ready.wait_for(5s);
        }
    } gate;
    std::future<void> commit;
    TestCenter audio("", 0);
    const auto source = create_ipush(audio, stereo_pcm);
    const auto sink = create_opull(audio, stereo_pcm);
    const auto idle = create_ipush(audio, stereo_pcm);
    const auto blocked = create_ocallback(audio, stereo_pcm, Gate::wait, &gate);
    const auto mixer = create_mixer(audio, BandWidth::Full, 2, 1);
    check(source && sink && idle && blocked && mixer, "Create independent passive and callback branches");
    audio.connect(source, sink);
    audio.start();
    unsigned char one_frame[4]{};
    check(io::push(*audio.graph, idle, one_frame, 1) == 0, "An unused push source is excluded from the plan");
    wait_for([&] { return gate.entered.load(); }, "The callback holds its first playback batch");
    audio.set_paused(blocked, true);
    commit = std::async(std::launch::async, [&] { audio.commit(); });
    check(commit.wait_for(30ms) == std::future_status::timeout, "The commit waits for the callback");
    check(io::push(*audio.graph, source, one_frame, 1) == 1, "Push proceeds while commit is held");
    check(io::pull(*audio.graph, sink, one_frame, 1) == 1, "Pull proceeds while commit is held");
    check(io::push(*audio.graph, {}, one_frame, 1) == 0, "A missing handle is rejected while commit is held");
    check(io::push(*audio.graph, mixer, one_frame, 1) == 0, "A mixer handle is rejected while commit is held");
    check(io::pull(*audio.graph, blocked, one_frame, 1) == 0, "A callback handle is rejected while commit is held");
    check(commit.wait_for(0ms) == std::future_status::timeout, "Transfers and handle errors bypass the control queue");
    gate.release.set_value();
    commit.get();
}

bool runs_before(const std::string &snapshot, NodeId first, NodeId second)
{
    const auto position = [&](NodeId id) {
        return snapshot.find("\"node\":" + std::to_string(id.node()) + ",\"operation\":");
    };
    const auto first_position = position(first);
    const auto second_position = position(second);
    return second_position != std::string::npos && first_position < second_position;
}

void audio_host()
{
    TestCenter audio("", 0, BlockPeriod::INR_05MS);
    audio.commit();
    audio.start();
    audio.stop();
}

void channel_map()
{
    check(DeviceMap{}.empty(), "Default device map is unset");
    const DeviceMap identity({2, 2, nullptr});
    check(identity.weights == std::vector<float>{1, 0, 0, 1}, "Null weights give an identity map");
    float raw[] = {1, -0.5f};
    const DeviceMap stored({2, 1, raw});
    raw[0] = 0;
    check(stored.inputs == 2 && stored.outputs == 1 && stored.weights == std::vector<float>{1, -0.5f},
          "Device recovery keeps its own copy of channel weights");
    expect_error(RetCode::EPARAM, [] { DeviceMap({0, 0, nullptr}); });
    expect_error(RetCode::EPARAM, [] { DeviceMap({1, 2, nullptr}); });
    const auto max = std::numeric_limits<std::size_t>::max();
    expect_error(RetCode::TOOLARGE, [&] { DeviceMap({max, 2, raw}); });

    TempWave files("channel-map");
    const auto input = files.path("-input.wav");
    const auto output = files.path("-output.wav");
    write_constant_stereo(input);
    TestCenter audio("", 0);
    expect_error(RetCode::EPARAM, [&] { create_matrix(audio, BandWidth::Full, {}); });
    expect_error(RetCode::EPARAM, [&] { create_matrix(audio, BandWidth::Full, {1, 2, nullptr}); });
    expect_error(RetCode::TOOLARGE, [&] { create_matrix(audio, BandWidth::Full, {max, 2, raw}); });
    for (const float invalid : {std::numeric_limits<float>::quiet_NaN(), std::numeric_limits<float>::infinity()})
    {
        expect_error(RetCode::EPARAM, [&] { DeviceMap({1, 1, &invalid}); });
        expect_error(RetCode::EPARAM, [&] { create_matrix(audio, BandWidth::Full, {1, 1, &invalid}); });
    }
    const auto source = create_iwav(audio, input, -1);
    const float weights[] = {-0.5f, -0.5f};
    const ae_map negative{2, 1, weights};
    const auto matrix = create_matrix(audio, BandWidth::Full, negative, 0.5f);
    const auto sink = create_owav(audio, output, {BandWidth::Full, 1, SampleFormat::S16LE});
    check(source && matrix && sink, "Create a two-to-one route from the map");
    audio.connect(source, matrix);
    audio.connect(matrix, sink);
    audio.start();
    advance(audio, 8);
    audio.remove(sink);
    audio.commit();
    find_steady_level(read_s16(output, 48000, 1), 0, static_cast<std::uint16_t>(-4096), 1);
}

void wav_routing_and_conversion()
{
#if defined(__linux__)
    {
        // A pipe accepts audio but cannot seek back to finalize a WAV header.
        int ends[2];
        check(::pipe(ends) == 0, "Create a non-seekable WAV destination");
        const auto cleanup = make_scope_exit([&]() noexcept {
            ::close(ends[0]);
            ::close(ends[1]);
        });
        TestCenter audio("", 0);
        const PortSpec mono{BandWidth::Narrow, 1, SampleFormat::S16LE};
        const auto source = create_ipush(audio, mono);
        const auto sink = create_owav(audio, "/proc/self/fd/" + std::to_string(ends[1]), mono);
        audio.connect(source, sink);
        audio.start();
        advance(audio, 4);
        audio.stop();
        check(audio.journal.summary().errors == 0, "Flushing the pipe succeeds");
        audio.remove(sink);
        audio.commit();
        const auto log = journal_json(audio.journal);
        check(audio.journal.summary().errors == 1 &&
                  log.find("write failed: " + std::to_string(ends[1])) != std::string::npos,
              "Finalization reports a single seek failure with the file name");
    }
    {
        // Trigger an autonomous write failure on a closed pipe and immediately restart the binding.
        const auto prev_sigpipe = std::signal(SIGPIPE, SIG_IGN);
        const auto restore_sigpipe = make_scope_exit([prev_sigpipe]() noexcept { std::signal(SIGPIPE, prev_sigpipe); });
        int ends[2];
        check(::pipe(ends) == 0, "Create a pipe for autonomous WAV write failure");
        int read_end = ends[0];
        const auto cleanup = make_scope_exit([&]() noexcept {
            if (read_end >= 0)
                ::close(read_end);
            ::close(ends[1]);
        });
        TestCenter audio("", 0);
        const PortSpec mono{BandWidth::Narrow, 1, SampleFormat::S16LE};
        const auto source = create_ipush(audio, mono);
        const auto sink = create_owav(audio, "/proc/self/fd/" + std::to_string(ends[1]), mono);
        audio.connect(source, sink);
        audio.start();
        ::close(read_end);
        read_end = -1;
        const std::vector<std::int16_t> samples(80, 1000);
        // Feed frames until the WAV worker hits EPIPE and transitions out of Running.
        wait_for([&] {
            (void)io::push(*audio.graph, source, samples.data(), samples.size());
            return audio.commands.sync([&] {
                const auto *backend = audio.graph->binding<NodeBinding>(sink).backend();
                return backend && !backend->running();
            });
        }, "WAV worker exits autonomously on broken pipe");
        // Restarting immediately must join the exiting worker before resetting reported.
        const auto restart_code = audio.control([&] { audio.graph->binding<NodeBinding>(sink).start(); });
        check(restart_code == RetCode::IOFAILED, "Restarting a failed WAV output reports IOFAILED");
        audio.stop();
        const auto log = journal_json(audio.journal);
        check(audio.journal.summary().errors == 1 &&
                  log.find("write failed: " + std::to_string(ends[1])) != std::string::npos,
              "Autonomous write failure records a single journal error even with immediate restart");
    }
#endif
    const std::string input = AEREBORN_TEST_DATA "/dukou_excerpt.wav";
    TempWave files("audio-center-routing");
    const auto stereo = files.path("-stereo.wav");
    const auto mono = files.path("-mono.wav");
    const auto upmixed = files.path("-upmixed.wav");
    const auto added = files.path("-added.wav");
    const PortSpec cd_mono{BandWidth::CDQuality, 1, SampleFormat::S16LE};
    const PortSpec stereo_graph{BandWidth::Full, 2, SampleFormat::F32P};
    const PortSpec cd_mono_graph{BandWidth::CDQuality, 1, SampleFormat::F32P};
    TestCenter audio("", 0);
    const auto nul_suffix = std::string("\0ignored", 8);
    const auto before_rejected_wav = center_snapshot(audio);
    expect_error(RetCode::EPARAM, [&] { create_iwav(audio, input + nul_suffix); });
    expect_error(RetCode::EPARAM, [&] { create_owav(audio, stereo + nul_suffix); });
    expect_error(RetCode::EPARAM, [&] { create_owav(audio, stereo + nul_suffix, cd_mono, 1s); });
    expect_error(RetCode::EPARAM, [&] {
        create_owav(audio, stereo, {BandWidth::Full, 1, static_cast<SampleFormat>(999)});
    });
    expect_error(RetCode::INVFMT, [&] { create_owav(audio, stereo, stereo_graph); });
    check(center_snapshot(audio) == before_rejected_wav && !std::ifstream(stereo, std::ios::binary),
          "Rejecting WAV paths and specifications leaves the graph and filesystem untouched");
    const auto source = create_iwav(audio, input);
    const auto mixer = create_mixer(audio, BandWidth::Full, 2, 2);
    const auto matrix = create_matrix(audio, BandWidth::Full, ae_map{2, 2, nullptr});
    write_file(stereo, read_file(input));
    const auto out_stereo = create_owav(audio, stereo);
    const auto out_mono = create_owav(audio, mono, cd_mono);
    check(source && mixer && matrix && out_stereo && out_mono, "Create all WAV routes");
    audio.set_name(out_stereo, "stereo_out");
    check(audio.find_node("stereo_out") == out_stereo, "WAV output can be named explicitly via set_name()");
    check(audio.output_spec(source) == stereo_graph, "WAV sources expose their graph-side specifications");
    expect_error(RetCode::EPORT, [&] { audio.output_spec(source[1]); });
    expect_error(RetCode::EPARAM, [&] { create_convert(audio, BandWidth::Full, BandWidth::Wide, 0); });
    const float downmix_weights[] = {0.5f, 0.5f};
    const auto downmix = create_matrix(audio, BandWidth::Full, {2, 1, downmix_weights});
    const auto downsample = create_convert(audio, BandWidth::Full, BandWidth::CDQuality, 1);
    check(downmix && downsample, "Create explicit channel and rate converters");
    const auto before_rejected_links = center_snapshot(audio);
    expect_error(RetCode::INVFMT, [&] { audio.connect(matrix, downsample); });
    expect_error(RetCode::INVFMT, [&] { audio.connect(downmix, out_mono); });
    check(center_snapshot(audio) == before_rejected_links, "Incompatible connections leave the configured graph intact");
    audio.connect(source, mixer[1]);
    audio.connect(mixer, matrix);
    audio.connect(matrix, out_stereo);
    audio.connect(matrix, downmix);
    audio.connect(downmix, downsample);
    audio.connect(downsample, out_mono);
    audio.start();
    expect_error(RetCode::BUSY, [&] { audio.start(); });

    const auto snapshot = center_snapshot(audio);
    check(runs_before(snapshot, downmix, downsample), "Downmix precedes resampling");
    check(snapshot.find("\"file\":\"dukou_excerpt.wav\"") != std::string::npos &&
              snapshot.find("\"file\":\"" + stereo.substr(stereo.find_last_of("/\\") + 1) + "\"") != std::string::npos &&
              snapshot.find("\"type\":\"Convert\"") != std::string::npos &&
              snapshot.find("\"to\":[" + std::to_string(mixer.node()) + ",1],\"in_plan\":true") != std::string::npos,
          "JSON exposes explicit converters, exact destination ports and WAV file names");
    wait_for([&] { return center_snapshot(audio).find("\"error\":\"EOS\"") != std::string::npos; },
             "The finite input reaches EOS", 4s);
    const auto added_source = create_iwav(audio, input, -1);
    const auto added_sink = create_owav(audio, added);
    check(added_source && added_sink, "Create an independent branch while the engine is running");
    audio.connect(added_source, added_sink);
    audio.set_paused(out_stereo, true);
    const auto stereo_node = "\"id\":" + std::to_string(out_stereo.node()) + ",\"type\":\"Playback\",\"in_plan\":";
    const auto stereo_link = "\"from\":[" + std::to_string(matrix.node()) + ",0],\"to\":[" +
                             std::to_string(out_stereo.node()) + ",0],\"in_plan\":";
    const auto added_node = "\"id\":" + std::to_string(added_source.node()) + ",\"type\":\"Capture\",\"in_plan\":";
    const auto drafted = center_snapshot(audio);
    check(drafted.find(stereo_node + "true,\"paused\":true") != std::string::npos &&
              drafted.find(stereo_link + "true") != std::string::npos &&
              drafted.find(added_node + "false,\"paused\":false") != std::string::npos,
          "JSON shows pending pause and the newly configured branch alongside the committed plan");
    audio.commit();
    const auto published = center_snapshot(audio);
    check(published.find(stereo_node + "false,\"paused\":true") != std::string::npos &&
              published.find(stereo_link + "false") != std::string::npos &&
              published.find(added_node + "true,\"paused\":false") != std::string::npos,
          "JSON retains the paused branch and updates plan membership after commit");
    check(published.find("\"error\":\"EOS\"") != std::string::npos &&
              published.find(backend_state(added_source, "Running")) != std::string::npos,
          "The new branch starts while the original capture stays at EOS");
    advance(audio, 8);
    check(center_snapshot(audio).find("\"error\":\"EOS\"") != std::string::npos,
          "The original capture keeps its EOS status while the new branch runs");
    audio.stop();
    audio.stop();
    audio.remove(out_stereo);
    audio.remove(out_mono);
    check(audio.output_spec(downsample) == cd_mono_graph, "Removing a sink keeps the explicit converter");
    audio.remove(added_sink);
    audio.remove(added_source);
    audio.commit();
    const auto stereo_samples = read_s16(stereo, 48000, 2);
    check(has_signal(stereo_samples) && read_file(stereo) != read_file(input),
          "Single-file recording overwrites an existing WAV with the routed audio");
    check(has_signal(read_s16(mono, 44100, 1)), "Downmixed and resampled branch contains audio");
    check(has_signal(read_s16(added, 48000, 2)), "The branch added during runtime records audio");

    const auto mono_source = create_iwav(audio, mono);
    const auto stereo_sink = create_owav(audio, upmixed);
    const auto upsample = create_convert(audio, BandWidth::CDQuality, BandWidth::Full, 1);
    const float upmix_weights[] = {1, 1};
    const auto upmix = create_matrix(audio, BandWidth::Full, {1, 2, upmix_weights});
    check(mono_source && stereo_sink && upsample && upmix, "Create the reverse specification route");
    audio.connect(mono_source, upsample);
    audio.connect(upsample, upmix);
    audio.connect(upmix, stereo_sink);
    audio.commit();
    const auto stopped = center_snapshot(audio);
    check(stopped.find("\"engine\":{\"state\":\"Ready\"") != std::string::npos &&
              stopped.find(backend_state(mono_source, "Stopped")) != std::string::npos &&
              stopped.find(backend_state(stereo_sink, "Stopped")) != std::string::npos &&
              stopped.find("\"state\":\"Running\"") == std::string::npos,
          "A stopped engine can publish a new plan without starting its backends");
    audio.start();
    check(runs_before(center_snapshot(audio), upsample, upmix), "Mono resampling precedes channel duplication");
    advance(audio, 6);
    audio.remove(stereo_sink);
    audio.commit();
    const auto upmixed_pcm = read_s16(upmixed, 48000, 2);
    check(has_signal(upmixed_pcm), "Upsampled branch contains audio");
    for (std::size_t sample = 0; sample < upmixed_pcm.size(); sample += 4)
        check(little_endian(upmixed_pcm, sample, 2) == little_endian(upmixed_pcm, sample + 2, 2),
              "Upmix duplicates mono into both channels");
}

void live_control_and_cleanup()
{
    TempWave files("audio-center-live");
    const auto input = files.path("-constant.wav");
    const auto output = files.path("-live.wav");
    const auto monitor = files.path("-monitor.wav");
    write_constant_stereo(input);
    TestCenter audio("", 0);
    const auto source = create_iwav(audio, input, -1);
    const auto mix = create_mixer(audio, BandWidth::Full, 2, 2);
    const auto gain = create_matrix(audio, BandWidth::Full, ae_map{2, 2, nullptr});
    const auto downstream = create_matrix(audio, BandWidth::Full, ae_map{2, 2, nullptr});
    const auto sink = create_owav(audio, output);
    const auto monitor_sink = create_owav(audio, monitor);
    check(source && mix && gain && downstream && sink && monitor_sink, "Create the live graph");
    audio.connect(source, mix);
    audio.connect(source, mix[1]);
    audio.connect(mix, gain);
    audio.connect(gain, sink);
    audio.connect(gain, downstream);
    expect_error(RetCode::INPUTBUSY, [&] { audio.connect(downstream, gain); });
    expect_error(RetCode::INPUTBUSY, [&] { audio.connect(gain, mix); });
    audio.disconnect(mix);
    expect_error(RetCode::CYCLE, [&] { audio.connect(downstream, mix); });
    audio.connect(source, mix);
    expect_error(RetCode::DUPLICATE, [&] { audio.connect(source, mix); });
    expect_error(RetCode::ENODE, [&] { audio.disconnect({}); });
    expect_error(RetCode::EPORT, [&] { audio.disconnect(sink[1]); });
    audio.disconnect(sink);
    expect_error(RetCode::ECONN, [&] { audio.disconnect(sink); });
    audio.connect(gain, sink);
    audio.connect(source, monitor_sink);
    const auto mix_id = std::to_string(mix.node());
    expect_error(RetCode::EPORT, [&] { audio.output_spec(mix[1]); },
                 {"Mixer#" + mix_id + " output port 1 out of range (count=1)"});
    expect_error(RetCode::EPORT, [&] { audio.remove(mix[1]); }, {"node #" + mix_id + " requires port 0, got port 1"});
    check_status(set_gain(audio, mix, 0.5f), RetCode::ETYPE);
    check_status(stop_play(audio, mix), RetCode::ETYPE);
    check_status(set_imute(audio, mix[2], true), RetCode::EPORT);
    check_status(set_omute(audio, sink, true), RetCode::EPORT);
    check_status(set_imute(audio, source, true), RetCode::EPORT);
    audio.start();
    advance(audio, 8);
    check_status(set_high_priority(audio, mix[1], true));
    advance(audio, 8);
    check_status(set_gain(audio, gain, 0.5f));
    advance(audio, 8);
    check_status(set_imute(audio, mix, true));
    check_status(set_imute(audio, mix[1], true));
    advance(audio, 8);
    check_status(set_imute(audio, mix[1], false));
    advance(audio, 8);
    const auto live_snap = center_snapshot(audio);
    check(live_snap.find("\"high\":true,\"suppressed\":false") != std::string::npos &&
              live_snap.find("\"muted\":true") != std::string::npos,
          "Report the live priority and port mute settings");
    check_status(set_omute(audio, gain, true));
    check(center_snapshot(audio).find("\"outputs\":[{\"rate\":48000,\"channels\":2,\"format\":\"F32P\",\"muted\":true}]") !=
              std::string::npos,
          "Report output port mute in snapshot");
    check_status(set_omute(audio, gain, false));
    audio.disconnect(sink);
    audio.commit();
    advance(audio, 8);
    audio.set_paused(sink, true);
    audio.commit();
    check(center_snapshot(audio).find("\"id\":" + std::to_string(sink.node()) +
                                 ",\"type\":\"Playback\",\"in_plan\":false,\"paused\":true") != std::string::npos,
          "Pausing the recorder removes it from the running plan");
    advance(audio, 5);
    audio.remove(sink);
    audio.commit();
    const auto sound = read_s16(output, 48000, 2);
    check(sound.size() >= 480 * 8 * 4 && has_signal(sound), "The recorder captures the routed signal");
    auto cursor = find_steady_level(sound, 0, 16384);
    cursor = find_steady_level(sound, cursor, 8192);
    cursor = find_steady_level(sound, cursor, 4096);
    cursor = find_steady_level(sound, cursor, 0);
    find_steady_level(sound, cursor, 4096);
    check(std::none_of(sound.end() - 480 * 4 * 4, sound.end(), [](unsigned char byte) { return byte != 0; }),
          "Disconnect keeps recording silence through the final blocks");

    audio.set_paused(monitor_sink, true);
    audio.commit();
    const auto paused = center_snapshot(audio);
    check(paused.find(backend_state(monitor_sink, "Stopped")) != std::string::npos,
          "A paused recorder's backend stops");
    audio.set_paused(monitor_sink, false);
    audio.commit();
    const auto resumed = center_snapshot(audio);
    check(resumed.find(backend_state(source, "Running")) != std::string::npos &&
              resumed.find(backend_state(monitor_sink, "Running")) != std::string::npos,
          "Both endpoints restart when the recorder rejoins the plan");

    audio.remove(source);
    audio.commit();
    audio.remove(monitor_sink);
    audio.commit();
    find_steady_level(read_s16(monitor, 48000, 2), 0, 8192);
    const auto missing = output + ".missing";
    expect_error(RetCode::IOFAILED, [&] { create_iwav(audio, missing); }, {"create_iwav", missing});
    const auto unavailable_output = missing + "/output.wav";
    expect_error(RetCode::IOFAILED, [&] { create_owav(audio, unavailable_output); },
                 {"create_owav", unavailable_output});
}

void concurrency_and_teardown()
{
    const auto original = read_file(AEREBORN_TEST_DATA "/dukou_excerpt.wav");
    TempWave files("audio-center-teardown");
    const auto input = files.path("-existing.wav");
    const auto output = files.path("-teardown.wav");
    write_file(input, original);
    {
        TestCenter audio("", 0);
        const auto source = create_iwav(audio, input, -1);
        const auto matrix = create_matrix(audio, BandWidth::Full, ae_map{2, 2, nullptr});
        const auto mixer = create_mixer(audio, BandWidth::Full, 2, 2);
        const auto sink = create_owav(audio, output);
        check(source && matrix && mixer && sink, "Create the teardown graph");
        audio.connect(source, matrix);
        audio.connect(matrix, mixer);
        audio.connect(mixer, sink);
        audio.start();
        check_status(set_gain(audio, {}, 1.0f), RetCode::ENODE);
        auto control = std::async(std::launch::async, [&] {
            for (int i = 0; i < 10; ++i)
            {
                check_status(set_gain(audio, matrix, 0.5f));
                check_status(set_imute(audio, mixer[1], i % 2 != 0));
                check_status(set_omute(audio, matrix, i % 2 != 0));
            }
        });
        auto diagnostics = std::async(std::launch::async, [&] {
            for (int i = 0; i < 10; ++i)
            {
                check(!center_snapshot(audio).empty(), "Concurrent diagnostics are available");
                audio.commit();
            }
            check_status(set_gain(audio, mixer, 0.5f), RetCode::ETYPE);
        });
        control.get();
        diagnostics.get();
        check_status(set_omute(audio, matrix, false));
        advance(audio, 8);
    }
    check(original == read_file(input), "Existing input is byte-for-byte unchanged");
    check(has_signal(read_s16(output, 48000, 2)), "Destruction finalizes the active recording");
}

} // namespace

int main(int argc, char **argv)
{
    return run_tests(argc, argv,
                     {{"audio_host", audio_host},
                      {"channel_map", channel_map},
                      {"wav_routing_and_conversion", wav_routing_and_conversion},
                      {"live_control_and_cleanup", live_control_and_cleanup},
                      {"concurrency_and_teardown", concurrency_and_teardown},
                      {"callback_parameters", callback_parameters},
                      {"callback_mix_and_diagnostics", callback_mix_and_diagnostics},
                      {"callback_explicit_conversion", callback_explicit_conversion},
                      {"callback_live_control", callback_live_control},
                      {"callback_isolation_and_drain", callback_isolation_and_drain},
                      {"push_pull_parameters", push_pull_parameters},
                      {"push_pull_pcm", push_pull_pcm},
                      {"push_pull_conversion", push_pull_conversion},
                      {"push_pull_priority", push_pull_priority},
                      {"push_pull_concurrency", push_pull_concurrency},
                      {"push_pull_during_control_wait", push_pull_during_control_wait}});
}
