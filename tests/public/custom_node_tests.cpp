#include "audio_plugins.h"
#include "tests/support/test_center.h"
#include "tests/support/test_common.h"
#include <algorithm>
#include <array>
#include <atomic>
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
    const auto sink = create_opull(audio, {BandWidth::Full, 1, SampleFormat::S16LE}, 40ms);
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
} // namespace

int main(int argc, char **argv)
{
    return aereborn::test::run_tests(argc, argv, {{"custom_node", custom_node}});
}
