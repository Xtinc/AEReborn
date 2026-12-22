#include "tests/support/audio_fixture.h"
#include "tests/support/test_center.h"
#include "tests/support/test_common.h"
#include <array>
#include <atomic>

namespace
{
using namespace aereborn;
using namespace aereborn::test;
using namespace std::chrono_literals;

constexpr PortSpec mono{BandWidth::Full, 1, SampleFormat::S16LE};

NodeId add_dsp(TestCenter &audio, PortSpec spec, unsigned multiplier, ae_dsp_callback callback, void *user)
{
    return audio.commands.sync([&] {
        return io::create_dsp(*audio.graph, "probe", spec, 1, multiplier, callback, user);
    });
}

void dsp_isolation()
{
    struct Probe
    {
        std::atomic<bool> entered{false}, release{false};
    } probe;
    TestCenter audio("", 0);
    const auto dsp = add_dsp(audio, mono, 3, [](const void *, void *output, size_t frames, void *user) {
        auto &p = *static_cast<Probe *>(user);
        const bool first = !p.entered.exchange(true);
        while (!p.release)
            std::this_thread::sleep_for(1ms);
        std::memset(output, first ? 1 : 2, frames * 2);
    }, &probe);
    const auto sink = create_opull(audio, mono);
    const auto other = create_opull(audio, mono);
    const auto source = create_ipush(audio, mono);
    audio.connect(dsp, sink);
    audio.connect(source, other);
    audio.start();
    auto release = make_scope_exit([&]() noexcept { probe.release = true; });
    wait_for([&] { return probe.entered.load(); }, "DSP worker starts");
    std::array<std::uint8_t, 960> input{}, output{};
    input.fill(3);
    unsigned audible = 0;
    wait_for([&] {
        io::push(*audio.graph, source, input.data(), 480);
        if (io::pull(*audio.graph, other, output.data(), 480) == 480 && output == input)
            ++audible;
        const auto n = io::pull(*audio.graph, sink, output.data(), 480);
        for (std::size_t i = 0; i < 2 * n; ++i)
            check(!output[i], "DSP stays silent while blocked");
        return audible >= 4;
    }, "A blocked callback leaves other routes running");
    const auto busy = center_snapshot(audio);
    check(busy.find("DSP OVERRUN") != std::string::npos &&
          busy.find("\"running_us\":0") == std::string::npos, "Report a callback still in flight");
    probe.release = true;
    wait_for([&] {
        const auto n = io::pull(*audio.graph, sink, output.data(), 480);
        for (std::size_t i = 0; i < 2 * n; ++i)
            check(output[i] != 1, "Never replay late audio");
        return n && output[0] == 2;
    }, "Resume with fresh output");
    const auto recovered = center_snapshot(audio);
    check(recovered.find("DSP OVERRUN") == std::string::npos &&
          recovered.find("\"missed_outputs\":") != std::string::npos &&
          recovered.find("\"missed_outputs\":0") == std::string::npos, "Keep missed output count after recovery");
}

void dsp_exception()
{
    std::atomic<unsigned> calls{0};
    TestCenter audio("", 0);
    const auto dsp = add_dsp(audio, mono, 1, [](const void *, void *output, size_t frames, void *user) {
        std::memset(output, 7, frames * 2);
        if (++*static_cast<std::atomic<unsigned> *>(user) == 1)
            throw std::runtime_error("callback failure");
    }, &calls);
    const auto sink = create_opull(audio, mono);
    audio.connect(dsp, sink);
    audio.start();
    wait_for([&] { return center_snapshot(audio).find("DSP OFFLINE") != std::string::npos; },
             "Exception takes only the DSP offline");
    std::array<std::uint8_t, 960> out{};
    for (int i = 0; i < 4; ++i)
    {
        wait_for([&] { return io::pull(*audio.graph, sink, out.data(), 480) == 480; }, "Graph keeps ticking");
        for (auto byte : out)
            check(byte == 0, "Discard partially written output");
    }
    check(calls == 1, "No automatic retry");
    audio.set_paused(dsp, true);
    audio.commit();
    audio.set_paused(dsp, false);
    audio.commit();
    wait_for([&] { return io::pull(*audio.graph, sink, out.data(), 480) && out[0] == 7; },
             "Rejoining the plan restarts the worker");
    audio.stop();
    const auto before = calls.load();
    audio.start();
    wait_for([&] { return calls > before; }, "Restart after stop");
    audio.remove(dsp);
    audio.commit();
    const auto removed = calls.load();
    std::this_thread::sleep_for(30ms);
    check(calls == removed, "No callbacks after removal was committed");
}

void dsp_fractional()
{
    const PortSpec spec{BandWidth::CDQuality, 1, SampleFormat::F32LE};
    const auto position = [&](std::size_t tick) { return frame_position(spec.bandwidth, period, tick); };
    constexpr std::size_t batch_count = 6;
    for (const auto multiplier : {1u, 2u, 3u, 5u})
    {
        std::vector<std::size_t> batches;
        batches.reserve(batch_count + 1);
        TestCenter audio("", 0, period);
        const auto source = add_test_node<FloatSource>(audio, spec.bandwidth, 1,
            [](std::uint64_t frame, std::size_t) { return static_cast<float>(frame + 1) / 65536; });
        const auto dsp = add_dsp(audio, spec, multiplier, [](const void *in, void *out, size_t frames, void *user) {
            static_cast<std::vector<std::size_t> *>(user)->push_back(frames);
            std::memcpy(out, in, frames * sizeof(float));
        }, &batches);
        const auto sink = create_opull(audio, spec);
        audio.connect(source, dsp);
        audio.connect(dsp, sink);

        const auto delay = position(multiplier);
        // Stop one tick into the next batch, then verify that restart discards partial input.
        for (int run = 0; run < 2; ++run)
        {
            const auto start = with_test_node<FloatSource>(audio, source,
                [](const FloatSource &node) { return node.calls; });
            const auto first = position(start);
            const auto end = position(start + batch_count * multiplier + 1);
            std::size_t frame = 0;
            batches.clear();
            audio.start();
            wait_for([&] {
                std::array<std::uint8_t, 221 * 4> output;
                const auto count = io::pull(*audio.graph, sink, output.data(), 221);
                for (std::size_t i = 0; i < count; ++i, ++frame)
                {
                    const auto expected = frame < delay ? 0.0f : static_cast<float>(first + frame - delay + 1) / 65536;
                    check(read_f32le(output.data() + 4 * i) == expected, "DSP preserves sample order and exact delay");
                }
                return first + frame >= end;
            }, "Receive complete batches and the next graph tick");
            audio.stop();
            check(batches.size() >= batch_count, "Receive one callback per DSP period");
            for (std::size_t i = 0; i < batch_count; ++i)
            {
                const auto tick = start + i * multiplier;
                check(batches[i] == position(tick + multiplier) - position(tick), "Batch includes all 220/221-frame ticks");
            }
        }
    }
}
} // namespace

int main(int argc, char **argv)
{
    return aereborn::test::run_tests(argc, argv, {{"dsp_isolation", dsp_isolation}, {"dsp_exception", dsp_exception},
                                                  {"dsp_fractional", dsp_fractional}});
}
