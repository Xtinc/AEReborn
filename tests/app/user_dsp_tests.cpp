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

NodeId add_dsp(TestCenter &audio, PortSpec spec, ae_dsp_callback callback, void *user)
{
    return audio.commands.sync([&] { return io::create_dsp(*audio.graph, "probe", spec, 1, callback, user); });
}

void dsp_isolation()
{
    struct Probe
    {
        std::atomic<bool> entered{false}, release{false};
    } probe;
    TestCenter audio("", 0);
    const auto dsp = add_dsp(audio, mono, [](const void *, void *output, size_t frames, void *user) {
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
    const auto dsp = add_dsp(audio, mono, [](const void *, void *output, size_t frames, void *user) {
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
    unsigned position = 0;
    TestCenter audio("", 0, BlockPeriod::INR_05MS);
    const auto dsp = add_dsp(audio, spec, [](const void *, void *output, size_t frames, void *user) {
        auto &pos = *static_cast<unsigned *>(user);
        for (std::size_t i = 0; i < frames; ++i)
            write_le<std::uint32_t>(static_cast<std::uint8_t *>(output) + 4 * i, 0x3e000000u + ++pos);
    }, &position);
    const auto sink = create_opull(audio, spec);
    audio.connect(dsp, sink);
    audio.start();
    std::array<std::uint8_t, 4 * 221> out{};
    unsigned continuous = 0;
    std::uint32_t last = 0;
    wait_for([&] {
        const auto n = io::pull(*audio.graph, sink, out.data(), 221);
        for (std::size_t i = 0; i < n; ++i)
        {
            const auto sample = read_le<std::uint32_t>(out.data() + 4 * i);
            continuous = sample && sample == last + 1 ? continuous + 1 : 0;
            last = sample;
        }
        return continuous >= 2205;
    }, "44.1 kHz at 5 ms preserves sample order across 220/221-frame blocks");
}
} // namespace

int main(int argc, char **argv)
{
    return aereborn::test::run_tests(argc, argv, {{"dsp_isolation", dsp_isolation}, {"dsp_exception", dsp_exception},
                                                  {"dsp_fractional", dsp_fractional}});
}
