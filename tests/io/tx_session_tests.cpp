#include "net/tx_session.h"
#include "tests/support/test_common.h"
#include <array>

namespace
{
using namespace aereborn;
using namespace aereborn::test;
using namespace std::chrono_literals;

void tx_split_deadlines()
{
    struct Output final : TxSession::Output
    {
        void send(NetTimePoint, std::size_t bytes) noexcept override
        {
            ++packets;
            last_size = bytes;
        }

        unsigned packets = 0;
        std::size_t last_size = 0;
    } output;

    const PortSpec spec{BandWidth::CDQuality, 2, SampleFormat::F32P};
    constexpr auto period = BlockPeriod::INR_10MS;
    NetTx sender(spec, BlockPeriod::INR_05MS);
    sender.prepare(period);
    sender.open();
    TxScratch scratch;
    TxSession session(sender, NetEncoder(NetCodec::Pcm, spec), period, scratch);
    std::array<float, 2 * 441> samples{};
    const IBBlock input{reinterpret_cast<const std::uint8_t *>(samples.data()), spec, 441};
    const auto tick = NetClock::now() + 1s;
    sender.process({period, 0, {&input, 1}, {}, {}, {}, tick});

    // Advance the session explicitly, without a socket, sleeps or a scheduler tolerance.
    session.pump(tick, true, 1, output);
    check(output.packets == 1 && output.last_size == 221 * 4, "First packet rounds up to 221 stereo PCM frames");
    check(session.wakeup().deadline == tick + 5ms, "Split packet is due half a block later");
    session.pump(tick + 4ms, true, 1, output);
    check(output.packets == 1, "Polling cannot send a split packet early");
    session.pump(tick + 5ms, false, 1, output);
    check(output.packets == 2 && output.last_size == 220 * 4 && !sender.available(),
          "Deadline alone sends the remaining 220 frames");
    const auto next = session.wakeup().deadline;
    check(next >= tick + 10ms && next < tick + 15ms, "Next wakeup follows the graph clock");

    const std::uint8_t inactive = 0;
    sender.process({period, 1, {&input, 1}, {}, {&inactive, 1}, {}, tick + 10ms});
    session.pump(next, false, 1, output);
    session.pump(next + 10ms, true, 1, output);
    check(output.packets == 2 && session.streaming() && session.wakeup().periodic &&
              session.wakeup().deadline == next + 120ms,
          "A short gap keeps polling without sending silence or moving the EOS deadline");

    sender.process({period, 2, {&input, 1}, {}, {}, {}, tick + 30ms});
    session.pump(tick + 30ms, true, 1, output);
    session.pump(tick + 35ms, false, 1, output);
    check(output.packets == 4 && output.last_size && session.streaming(), "Audio resumes without EOS");
    sender.process({period, 3, {&input, 1}, {}, {&inactive, 1}, {}, tick + 40ms});
    const auto gap = session.wakeup().deadline;
    session.pump(gap, false, 1, output);
    session.pump(gap + 119ms, true, 1, output);
    check(output.packets == 4 && session.wakeup().deadline == gap + 120ms, "A new gap gets the full grace period");
    session.pump(gap + 120ms, false, 1, output);
    check(output.packets == 5 && output.last_size == 0 && !session.streaming() &&
              session.wakeup().deadline == NetTimePoint::max(),
          "The deadline alone sends EOS and clears the timer");
    session.pump(gap + 130ms, true, 1, output);
    check(output.packets == 5, "Continued inactivity does not repeat EOS");
    sender.close();

    // Yielding on the per-turn datagram budget schedules an immediate continuation.
    const PortSpec fast_spec{BandWidth::Full, 1, SampleFormat::F32P};
    NetTx burst_sender(fast_spec, BlockPeriod::INR_10MS);
    burst_sender.prepare(period);
    burst_sender.open();
    TxSession burst(burst_sender, NetEncoder(NetCodec::Pcm, fast_spec), period, scratch);
    std::array<float, 480> mono_samples{};
    const IBBlock mono_in{reinterpret_cast<const std::uint8_t *>(mono_samples.data()), fast_spec, 480};
    burst_sender.process({period, 0, {&mono_in, 1}, {}, {}, {}, tick});
    burst_sender.process({period, 1, {&mono_in, 1}, {}, {}, {}, tick + 10ms});
    output.packets = 0;
    const auto yield_now = tick + 15ms;
    burst.pump(yield_now, true, 16, output);
    check(output.packets == 1, "Fanout budget yields after sending the first queued packet");
    check(burst.wakeup().deadline == yield_now, "Yielding schedules immediate continuation instead of waiting for poll");
    burst.pump(yield_now, false, 16, output);
    check(output.packets == 2 && !burst_sender.available(), "Immediate continuation drains the remaining packet");
    burst_sender.close();
}
} // namespace

int main(int argc, char **argv)
{
    return aereborn::test::run_tests(argc, argv, {{"tx_split_deadlines", tx_split_deadlines}});
}
