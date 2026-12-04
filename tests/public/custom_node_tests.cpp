#include "audio_plugins.h"
#include "tests/support/test_center.h"
#include "tests/support/test_common.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <limits>

namespace
{
using namespace aereborn;
using namespace aereborn::test;
using namespace std::chrono_literals;

class TestSource final : public NodeT<0, 1>
{
  public:
    explicit TestSource(int level) : NodeT({}, {PortSpec(BandWidth::Full, 1, SampleFormat::F32P)}), level_(level) {}

    const char *type_name() const noexcept override { return "TestSource"; }
    int level() const noexcept { return level_.load(std::memory_order_relaxed); }
    void set_level(int level) noexcept { level_.store(level, std::memory_order_relaxed); }

    void process(const ProcessContext &context) noexcept override
    {
        const auto out = context.outputs[0].f32p_view();
        if (out.frames())
            std::fill_n(out.channel(0), out.frames(), level() * 0.25f);
    }

    void inspect(DiagWriter &out) const override
    {
        out.begin_object("source");
        out.field_int("level", level());
        out.field_string("label", "test \"source\"\n");
        out.field_double("peak", std::numeric_limits<double>::quiet_NaN());
        out.end_object();
    }

  private:
    std::atomic<int> level_;
};

void custom_node()
{
    AudioCenter audio;
    const auto source = add_test_node<TestSource>(audio, 1);
    const auto mix = create_mixer(audio, BandWidth::Full, 1, 1);
    const auto matrix = create_matrix(audio, BandWidth::Full, ChannelMap::identity(1), 0.5f);
    const auto sink = create_opull(audio, {BandWidth::Full, 1, SampleFormat::S16LE});
    audio.connect(source, mix);
    audio.connect(mix, matrix);
    audio.connect(matrix, sink);

    const auto read_level = [](const TestSource &node) { return node.level(); };
    check(with_test_node<TestSource>(audio, source, read_level) == 1, "Read the initial test node parameter");
    expect_error(RetCode::ETYPE, [&] { with_test_node<TestSource>(audio, mix, read_level); });
    expect_error(RetCode::EPORT, [&] { with_test_node<TestSource>(audio, source[1], read_level); });

    audio.start();
    const auto wait_sample = [&](std::uint8_t high_byte) {
        std::array<std::uint8_t, 960> pcm{};
        wait_for([&] {
            const auto frames = pull(audio, sink, pcm.data(), pcm.size() / 2);
            for (std::size_t i = 0; i < frames; ++i)
                if (pcm[2 * i] == 0 && pcm[2 * i + 1] == high_byte)
                    return true;
            return false;
        }, "The pull sink receives the test source level through Mixer and Matrix");
    };
    wait_sample(0x10);
    with_test_node<TestSource>(audio, source, [](TestSource &node) { node.set_level(2); });
    check(with_test_node<TestSource>(audio, source, read_level) == 2, "Read the updated test node parameter");
    wait_sample(0x20);
    const auto snapshot = audio.dump_json();
    check(snapshot.find("\"type\":\"TestSource\",\"in_plan\":true") != std::string::npos &&
          snapshot.find("\"source\":{\"level\":2,\"label\":\"test \\\"source\\\"\\u000a\",\"peak\":null}") != std::string::npos,
          "The running node contributes its own escaped diagnostics");

    audio.stop();
    audio.remove(source);
    expect_error(RetCode::ENODE, [&] { with_test_node<TestSource>(audio, source, read_level); });
}

void tone_meter()
{
    AudioCenter audio(BlockPeriod::INR_05MS);
    const auto tone = create_tone(audio, BandWidth::Full, 2, 1000.0f);
    const auto meter = create_meter(audio);
    audio.connect(tone, meter);
    expect_error(RetCode::EPARAM, [&] { create_tone(audio, BandWidth::Unknown); });
    expect_error(RetCode::EPARAM, [&] { create_meter(audio, BandWidth::Full, 0); });
    expect_error(RetCode::EPARAM, [&] { set_frequency(audio, tone, -1); });
    expect_error(RetCode::EPARAM, [&] { set_gain(audio, tone, std::numeric_limits<float>::infinity()); });
    expect_error(RetCode::ETYPE, [&] { set_gain(audio, meter, 0); });
    expect_error(RetCode::EPORT, [&] { meter_stats(audio, meter[1]); });
    check(!meter_stats(audio, meter).active, "A new Meter has no reading");
    audio.start();
    wait_for([&] {
        const auto reading = meter_stats(audio, meter);
        return reading.active && std::abs(reading.peak - 0.25f) < 1e-6f &&
               std::abs(reading.rms - 0.25f / std::sqrt(2.0f)) < 1e-6f;
    }, "A Meter can drive a Tone branch and observe the expected levels");

    set_frequency(audio, tone, 12000);
    set_gain(audio, tone, 2.0f);
    wait_for([&] { return meter_stats(audio, meter).clip_samples > 0; }, "Tone clipping is observed live");
    const auto active = audio.dump_json();
    check(active.find("\"summary\":\"12000Hz gain=2.00\"") != std::string::npos &&
              active.find("\"tone\":{\"frequency\":12000,\"gain\":2}") != std::string::npos &&
              active.find("\"alerts\":[\"clip=") != std::string::npos,
          "Tone and Meter report their public settings and diagnostics");

    set_gain(audio, tone, 0.0f);
    wait_for([&] { return !meter_stats(audio, meter).active; }, "Zero Tone gain makes the Meter inactive");
    const auto before_reset = meter_stats(audio, meter);
    check(before_reset.peak == 0 && before_reset.rms == 0 && before_reset.clip_samples > 0,
          "Inactive Meter preserves previous anomalies");
    reset_meter(audio, meter);
    const auto cleared = meter_stats(audio, meter);
    check(cleared.peak_hold == 0 && cleared.clip_samples == 0 && cleared.nonfinite_samples == 0,
          "Reset applies synchronously during rendering");
    const auto quiet = audio.dump_json();
    check(quiet.find("\"summary\":\"12000Hz gain=0.00 [MUTE]\"") != std::string::npos &&
              quiet.find("\"summary\":\"inactive\"") != std::string::npos &&
              quiet.find("\"peak_dbfs\":null,\"rms_dbfs\":null,\"hold_dbfs\":null") != std::string::npos &&
              quiet.find("\"alerts\"") == std::string::npos,
          "Silent diagnostics use null dBFS and omit empty alerts");
}
} // namespace

int main(int argc, char **argv)
{
    return aereborn::test::run_tests(argc, argv, {{"custom_node", custom_node}, {"tone_meter", tone_meter}});
}
