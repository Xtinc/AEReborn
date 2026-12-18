#include "diag/graph_diagnostics.h"
#include "tests/support/test_center.h"
#include "app/net_service.h"
#include "net/jitter.h"
#include "net/net_protocol.h"
#include "net/net_codec.h"
#include "net/rx_session.h"
#include "core/sinc_resampler.h"
#include "plugins/dsp_nodes.h"
#include "net/net_nodes.h"
#include "tests/support/audio_fixture.h"
#include "tests/support/test_common.h"
#include <asio/io_context.hpp>
#include <asio/ip/udp.hpp>
#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <random>
#include <string>
#include <utility>
#include <vector>

namespace
{
using namespace aereborn;
using namespace aereborn::test;
using namespace std::chrono_literals;
using asio::ip::udp;

std::uint16_t unused_udp_port()
{
    asio::io_context io;
    const udp::socket socket(io, udp::endpoint(udp::v4(), 0));
    return socket.local_endpoint().port();
}

udp::endpoint configure_loopback(TestCenter &center)
{
    const auto port = center.configure_network(0, "127.0.0.1");
    return {asio::ip::address_v4::loopback(), port};
}

void close_to(double actual, double expected)
{
    if (std::abs(actual - expected) >= 1e-8)
        throw std::runtime_error("Expected " + std::to_string(expected) + ", got " + std::to_string(actual));
}

double snapshot_number(const std::string &json, const std::string &key)
{
    const auto token = "\"" + key + "\":";
    const auto pos = json.find(token);
    check(pos != std::string::npos, ("Find diagnostic field " + key).c_str());
    return std::stod(json.substr(pos + token.size()));
}

void network_protocol()
{
    // AudioDriver DataPacket on little-endian hosts, with one stereo PCM frame.
    const std::array<std::uint8_t, 28> legacy{{0xB7, 1, 2, 2, 0x80, 0xBB, 0, 0,
        0x2A, 0, 0, 0, 0x0A, 0x01, 0xA8, 0xC0, 0xE8, 0x03, 0, 0, 0, 0, 0, 0, 0, 0, 0xFF, 0x7F}};
    const PacketHeader expected{1, 2, 2, BandWidth::Full, 42, 0xC0A8010A, 1000, false};
    std::array<std::uint8_t, net_header_size> header{};
    encode_net_header(header.data(), expected);
    check(std::equal(header.begin(), header.end(), legacy.begin()), "Legacy header bytes match");
    AudioPacket packet;
    check(parse_net_packet({legacy.data(), legacy.size()}, packet) == ParseResult::Audio, "Decode legacy packet");
    check(packet.header.send_token == 1 && packet.header.recv_token == 2 && !packet.header.high &&
          packet.header.channels == 2 && packet.header.rate == BandWidth::Full && packet.header.sequence == 42 &&
          packet.header.session_ip == 0xC0A8010A && packet.header.timestamp == 1000 && packet.frames == 1 &&
          packet.payload[3] == 0x7F, "Read each field and the legacy PCM payload");
    auto changed = legacy;
    changed[0] = 0xB3;
    check(parse_net_packet({changed.data(), changed.size()}, packet) == ParseResult::Audio && !packet.header.high,
          "Legacy low");
    changed[0] = 0xBB;
    check(parse_net_packet({changed.data(), changed.size()}, packet) == ParseResult::Audio && packet.header.high,
          "Legacy high");
    changed[0] = 0xBF;
    check(parse_net_packet({changed.data(), changed.size()}, packet) == ParseResult::Audio && !packet.header.high,
          "Reserved normal");
    changed[0] = 0xB9;
    changed[net_header_size] = 0x03;
    changed[net_header_size + 1] = 0;
#ifdef AEREBORN_TEST_OPUS
    const auto bad_opus = ParseResult::Invalid;
#else
    const auto bad_opus = ParseResult::UnsupportedCodec;
#endif
    check(parse_net_packet({changed.data(), changed.size()}, packet) == bad_opus, "Drop malformed Opus");
    check(parse_net_packet({changed.data(), net_header_size + 1}, packet) == bad_opus, "Drop truncated Opus framing");
    check(parse_net_packet({legacy.data(), legacy.size() - 1}, packet) == ParseResult::Invalid,
          "Reject incomplete PCM frame");
    check(parse_net_packet({header.data(), header.size()}, packet) == ParseResult::Eos &&
          packet.header.sequence == expected.sequence && !packet.frames && packet.payload.empty(),
          "A valid header without PCM is EOS");
    check(parse_net_packet({header.data(), header.size() - 1}, packet) == ParseResult::Invalid,
          "A truncated EOS header is invalid");
    header[0] = 0xB9;
#ifdef AEREBORN_TEST_OPUS
    check(parse_net_packet({header.data(), header.size()}, packet) == ParseResult::Eos &&
          packet.header.codec == NetCodec::Opus && packet.header.high, "Recognize Opus EOS");
#else
    check(parse_net_packet({header.data(), header.size()}, packet) == ParseResult::UnsupportedCodec,
          "An unsupported codec marker does not announce PCM EOS");
#endif
    changed = legacy;
    changed[3] = 8;
    check(parse_net_packet({changed.data(), changed.size()}, packet) == ParseResult::Invalid, "Reject over two channels");

    constexpr BandWidth retired_rates[]{static_cast<BandWidth>(88200), static_cast<BandWidth>(96000)};
    for (const auto rate : retired_rates)
    {
        changed = legacy;
        write_le(changed.data() + 4, static_cast<std::uint32_t>(rate));
        check(parse_net_packet({changed.data(), changed.size()}, packet) == ParseResult::Invalid,
              "Reject unsupported rates in PCM packet headers");
    }

    constexpr std::size_t pcm_limit = 960;
    std::vector<std::uint8_t> pcm(net_header_size + (pcm_limit + 1) * 4);
    encode_net_header(pcm.data(), {1, 2, 2, BandWidth::Full, 0, 0, 0, false});
    check(parse_net_packet({pcm.data(), pcm.size() - 4}, packet) == ParseResult::Audio && packet.frames == pcm_limit,
          "Accept the full 20 ms PCM payload at 48 kHz");
    check(parse_net_packet({pcm.data(), pcm.size()}, packet) == ParseResult::Invalid,
          "Reject PCM one frame beyond 20 ms");
#ifdef AEREBORN_TEST_OPUS
    std::array<std::uint8_t, net_header_size + 1> opus{};
    encode_net_header(opus.data(), {1, 2, 1, BandWidth::Full, 0, 0, 0, false, NetCodec::Opus});
    opus.back() = 0x08; // Single 20 ms SILK frame with no coded samples.
    check(parse_net_packet({opus.data(), opus.size()}, packet) == ParseResult::Audio && packet.frames == 960,
          "Accept a 20 ms Opus frame");
    opus.back() = 0x10; // Single 40 ms SILK frame.
    check(parse_net_packet({opus.data(), opus.size()}, packet) == ParseResult::Invalid, "Reject a 40 ms Opus frame");
#endif

    const auto select = [](BandWidth rate, BlockPeriod graph) {
        return net_packet_period(NetCodec::Pcm, {rate, 2, SampleFormat::F32P}, graph);
    };
    check(select(BandWidth::Full, BlockPeriod::INR_20MS) == BlockPeriod::INR_05MS, "48 kHz stereo uses 5 ms");
    check(select(BandWidth::SuperWideband, BlockPeriod::INR_20MS) == BlockPeriod::INR_10MS,
          "32 kHz stereo uses 10 ms");
    check(select(BandWidth::Wide, BlockPeriod::INR_20MS) == BlockPeriod::INR_20MS, "16 kHz stereo uses 20 ms");
    check(select(BandWidth::Full, BlockPeriod::INR_05MS) == BlockPeriod::INR_05MS, "Respect a shorter tick");
    const auto fraction = select(BandWidth::CDQuality, BlockPeriod::INR_20MS);
    check(block_frames(BandWidth::CDQuality, fraction, 0) == 221 &&
          block_frames(BandWidth::CDQuality, fraction, 1) == 220, "Preserve fractional frames");

    const PortSpec spec{BandWidth::Full, 2, SampleFormat::F32P};
    NetTx sender(spec, BlockPeriod::INR_05MS);
    NetRx receiver(spec);
    constexpr auto invalid_period = static_cast<BlockPeriod>(3);
    expect_error(RetCode::EPARAM, [&] { sender.prepare(invalid_period); });
    expect_error(RetCode::EPARAM, [&] { receiver.prepare(invalid_period); });

    for (const auto duration : {2u, 3u, 40u})
        expect_error(RetCode::EPARAM, [=] { TestCenter invalid("", 0, static_cast<BlockPeriod>(duration)); });
    for (const auto period : {BlockPeriod::INR_05MS, BlockPeriod::INR_10MS, BlockPeriod::INR_20MS})
    {
        TestCenter supported("", 0, period);
        supported.start();
    }

    TestCenter center("", 0, BlockPeriod::INR_10MS);
    configure_loopback(center);
    for (const auto rate : retired_rates)
    {
        expect_error(RetCode::EPARAM, [&] { create_onet(center, 8, rate); });
        expect_error(RetCode::EPARAM, [&] { create_inet(center, 8, rate); });
    }
    expect_error(RetCode::INVFMT, [&] { create_onet(center, 8, BandWidth::CDQuality, 2, NetCodec::Opus); });
#ifndef AEREBORN_TEST_OPUS
    expect_error(RetCode::INVFMT, [&] { create_onet(center, 8, BandWidth::Full, 2, NetCodec::Opus); });
#endif
    check(static_cast<bool>(create_onet(center, 8)), "Use the token with the default PCM codec after rejection");
}

void network_jitter()
{
    for (const auto packet_ms : {5.0, 10.0, 20.0})
    {
        for (const auto engine_ms : {5.0, 10.0, 20.0})
        {
            close_to(net_max_target_ms(packet_ms, engine_ms), 400.0);
            close_to(net_max_buffer_ms(packet_ms, engine_ms), 800.0);
            close_to(net_rebuffer_delay_ms(packet_ms, engine_ms), 300.0);
            close_to(net_standby_delay_ms(packet_ms, engine_ms), 850.0);
        }
    }
    close_to(net_max_target_ms(100, 100), 440.0);
    close_to(net_max_buffer_ms(2, 5), 508.0);
    close_to(net_max_buffer_ms(100, 100), 880.0);
    close_to(net_rebuffer_delay_ms(100, 100), 640.0);
    close_to(net_standby_delay_ms(100, 100), 1230.0);
    close_to(net_media_packet_ms(BandWidth::CDQuality, 220), 5.0);
    close_to(net_media_packet_ms(BandWidth::CDQuality, 221), 5.0);
    close_to(net_media_packet_ms(BandWidth::Full, 72), 1.5);

    JitterBuffer buffer;
    buffer.ensure_capacity(192);
    const auto last = std::numeric_limits<std::uint32_t>::max();
    buffer.reset(last);
    const std::uint8_t pcm[2]{0, 32};
    const auto push = [&](std::uint32_t seq) {
        const AudioPacket packet{{3, 4, 1, BandWidth::Full, seq, 0, 0, seq == 0}, 1, {pcm, 2}};
        const auto admission = buffer.classify(seq);
        if (admission == JitterBuffer::Admission::Accept)
            buffer.push(packet);
        return admission;
    };
    check(push(0) == JitterBuffer::Admission::Accept, "Accept next-epoch packet in window");
    check(push(0) == JitterBuffer::Admission::Duplicate, "Identify a duplicate");
    check(push(last - 1) == JitterBuffer::Admission::Late, "Discard older than next sequence");
    check(push(last + static_cast<std::uint32_t>(JitterBuffer::slots)) == JitterBuffer::Admission::OutsideWindow,
          "Bound reorder distance");
    JitterBuffer::QueuedPacket front;
    const auto before_gap = buffer.contiguous();
    check(buffer.front(nullptr) == JitterBuffer::Next::Missing && before_gap.frames == 0 && before_gap.packets == 0,
          "Buffered frames beyond a gap are not contiguous");
    check(buffer.peek(1, front) && front.high && front.payload.size() == 2 &&
          !buffer.peek(0, front) && !buffer.peek(JitterBuffer::slots, front), "Look ahead across sequence wrap");
    check(push(last) == JitterBuffer::Admission::Accept, "Accept the late-arriving packet before wrap");
    const auto reordered = buffer.contiguous();
    check(reordered.frames == 2 && reordered.packets == 2, "Count reordered packets up to the first gap across wrap");
    check(buffer.front(&front) == JitterBuffer::Next::Packet && buffer.next_sequence() == last && !front.high,
          "Read before wrap");
    buffer.ensure_capacity(960);
    check(buffer.contiguous().frames == 2, "Retain queued packets when growing the payload slots");
    buffer.advance();
    check(buffer.front(&front) == JitterBuffer::Next::Packet && buffer.next_sequence() == 0 && front.high &&
          front.payload[1] == 32,
          "Read the preserved payload after wrap");
    buffer.advance();
    check(buffer.front(nullptr) == JitterBuffer::Next::Empty, "Separate empty from sequence gap");
    buffer.reset(11);
    std::array<std::uint8_t, 960> larger_payload{};
    larger_payload.back() = 32;
    check(buffer.classify(12) == JitterBuffer::Admission::Accept, "Wait for packet 11");
    buffer.push({{3, 4, 1, BandWidth::Full, 12, 0, 0, false}, 480, {larger_payload.data(), larger_payload.size()}});
    check(buffer.peek(1, front) && front.payload.size() == larger_payload.size() &&
          front.payload[larger_payload.size() - 1] == larger_payload.back(),
          "Store and read the full payload after growing the slot");
    buffer.advance();
    const auto after_gap = buffer.contiguous();
    check(after_gap.frames == 480 && after_gap.packets == 1, "Count packets separately from audio frames");
    check(push(11) == JitterBuffer::Admission::Late, "Drop after the cursor advances at the deadline");
}

void network_jitter_histogram()
{
    constexpr auto start = NetTimePoint{};
    constexpr std::uint32_t warmup = 3000;
    constexpr double floor = 14.0;
    close_to(Histogram::floor_ms(5, 10), 11.5);

    Histogram ramp;
    Histogram spike;
    for (std::uint32_t seq = 0; seq <= warmup; ++seq)
    {
        const auto on_time = start + seq * 10ms;
        ramp.observe(on_time + (seq % 2) * 200us, seq, 0, 10, 10);
        spike.observe(on_time + (seq % 2) * 1ms, seq, 0, 10, 10);
    }
    close_to(ramp.tail_ms(), 0.0);
    close_to(ramp.target_ms(), floor);
    close_to(spike.tail_ms(), 1.0);

    for (std::uint32_t i = 1; i <= 30; ++i)
    {
        const auto seq = warmup + i;
        ramp.observe(start + seq * 10ms + std::min(i, 10u) * 2ms, seq, 0, 10, 10);
    }
    close_to(ramp.median_ms(), 0.0);
    close_to(ramp.tail_ms(), 20.0);
    close_to(ramp.target_ms(), floor + 20.0);
    const auto last_arrival = start + (warmup + 30) * 10ms + 20ms;
    ramp.advance_target(last_arrival, 5, 5);
    close_to(ramp.target_ms(), floor + 20.0);
    ramp.advance_target(last_arrival + 1s, 5, 5);
    close_to(ramp.target_ms(), floor + 18.75);

    const auto delayed = warmup + 1;
    const auto spike_at = start + delayed * 10ms + 80ms;
    auto recovering = spike;
    spike.observe(spike_at, delayed, 0, 10, 10);
    close_to(spike.quantile_ms(1.0), 80.0);
    close_to(spike.target_ms(), floor + 1.0);
    recovering.observe(spike_at, delayed, 0, 10, 10, Histogram::Arrival::Recovery);
    close_to(recovering.target_ms(), floor + 80.0);
    recovering.advance_target(spike_at + 1s, 10, 10);
    close_to(recovering.target_ms(), floor + 76.0);
    close_to(recovering.tail_ms(), 1.0);
    // Resume at the first on-time packet after the spike has arrived.
    const auto resumed = delayed + 9;
    spike.observe(start + resumed * 10ms, resumed, 0, 10, 10);
    close_to(spike.quantile_ms(0.995), 1.0);
    close_to(spike.target_ms(), floor + 1.0);
    for (std::uint32_t seq = resumed + 1; seq <= resumed + 8min / 10ms; ++seq)
        spike.observe(start + seq * 10ms, seq, 0, 10, 10);
    close_to(spike.quantile_ms(1.0), 0.0);

    Histogram coarse;
    coarse.observe(start, 0, 0, 10, 10);
    coarse.observe(start + 91ms, 1, 0, 10, 10);
    close_to(coarse.tail_ms(), 84.0);

    Histogram capped;
    capped.observe(start, 0, 0, 10, 10);
    capped.observe(start + 455ms, 1, 0, 10, 10);
    close_to(capped.tail_ms(), 400.0);
    close_to(capped.target_ms(), 400.0);
    capped.observe(start + 490ms, 2, 0, 10, 10);
    close_to(capped.quantile_ms(0.0), 400.0);
    close_to(capped.tail_ms(), 400.0);
    close_to(capped.target_ms(), 400.0);
    capped.reset();
    close_to(capped.quantile_ms(0.0), 0.0);
    close_to(capped.tail_ms(), 0.0);
    close_to(capped.target_ms(), 0.0);
}

void network_jitter_skew_and_discontinuities()
{
    constexpr auto start = NetTimePoint{};
    Histogram skewed;
    // 19.990 ms of receiver time per 20 ms of sender media is about +500 ppm.
    for (std::uint32_t seq = 0; seq <= 500; ++seq)
        skewed.observe(start + seq * 19990us, seq, 0, 20, 10);

    // Probe either side of a 0.5 ms bin boundary. Over 64 packets, 89 us is about 70 ppm.
    for (const auto probe_delay : {10411us, 10589us})
    {
        auto probe = skewed;
        probe.break_timing();
        probe.observe(start + 11s, 0, 0, 20, 10);
        probe.observe(start + 11s + 64 * 19990us + probe_delay, 64, 0, 20, 10);
        close_to(probe.quantile_ms(1.0), probe_delay == 10411us ? 10.0 : 11.0);
    }
    for (std::uint32_t seq = 501; seq <= 1500; ++seq)
        skewed.observe(start + seq * 19990us, seq, 0, 20, 10);
    check(skewed.tail_ms() <= 1.0, "Keep a low tail with steady sender clock skew");

    Histogram timing;
    constexpr std::uint64_t send_after_dtx = std::uint64_t{1} << 32;
    constexpr auto last = std::numeric_limits<std::uint32_t>::max();
    timing.observe(start, last - 1, send_after_dtx - 530, 10, 10);
    timing.observe(start + 15ms, last, send_after_dtx - 520, 10, 10);
    close_to(timing.tail_ms(), 5.0);
    timing.observe(start + 17ms, last, send_after_dtx - 520, 10, 10);
    timing.observe(start + 18ms, last - 1, send_after_dtx - 530, 10, 10);
    timing.observe(start + 26ms, 0, send_after_dtx - 510, 10, 10);
    close_to(timing.tail_ms(), 6.0); // Preserve the forward anchor across reordering and wrap.

    timing.observe(start + 536ms, 1, send_after_dtx, 10, 10);
    close_to(timing.tail_ms(), 6.0); // The sender paused for 500 ms, and its timestamp is still nonzero.
    timing.observe(start + 549ms, 2, send_after_dtx + 10, 10.015, 10);
    close_to(timing.quantile_ms(0.25), 3.0); // Accept a fractional packet length change and a fresh baseline.

    timing.observe(start + 640ms, 3, send_after_dtx + 30, 20, 10);
    timing.observe(start + 5940ms, 260, send_after_dtx + 5170, 20, 10);
    timing.observe(start + 5960ms, 261, send_after_dtx + 5190, 20, 10);
    close_to(timing.tail_ms(), 6.0); // Packet length and large sequence changes start new segments.
    close_to(timing.quantile_ms(0.25), 0.0);

    Histogram reordered;
    reordered.observe(start, 0, 0, 5, 10);
    reordered.observe(start + 350ms, 70, 0, 5, 10);
    reordered.observe(start + 353ms, 1, 0, 5, 10);
    close_to(reordered.quantile_ms(1.0), 348.0);

    Histogram trimmed;
    trimmed.observe(start, 40, 0, 10, 10);
    trimmed.observe(start + 20ms, 41, 0, 10, 10);
    close_to(trimmed.queue_delay_ms(), 10.0);
    trimmed.break_timing();
    close_to(trimmed.queue_delay_ms(), 0.0);
    trimmed.observe(start + 21ms, 37, 0, 10, 10, Histogram::Arrival::Late);
    trimmed.observe(start + 90ms, 42, 0, 10, 10);
    close_to(trimmed.queue_delay_ms(), 0.0);
    trimmed.observe(start + 110ms, 44, 0, 10, 10);
    trimmed.observe(start + 130ms, 43, 0, 10, 10, Histogram::Arrival::Late);
    close_to(trimmed.quantile_ms(1.0), 30.0);
    close_to(trimmed.queue_delay_ms(), 0.0);
}

constexpr std::uint32_t skew_window_packets = 500;
constexpr double skew_packet_ms = 10.0;

void observe_skew_packet(Histogram &timing, std::uint32_t seq, double arrival_ms,
                         std::uint64_t sender_pause_ms = 0)
{
    // Use a large receiver clock origin and compare local clock durations in the fit.
    const auto start = NetTimePoint{} + std::chrono::hours(24 * 365);
    const auto arrival = start + std::chrono::duration_cast<NetClock::duration>(FractionalMilliseconds(arrival_ms));
    timing.observe(arrival, seq, 1000 + seq * 10 + sender_pause_ms, skew_packet_ms, 10);
}

void check_skew(const Histogram &timing, double expected_ppm, double tolerance_ppm, const char *message)
{
    const auto measured = timing.skew_ppm();
    if (!(std::abs(measured - expected_ppm) < tolerance_ppm))
        throw std::runtime_error(std::string(message) + ": expected " + std::to_string(expected_ppm) +
                                 " ppm, got " + std::to_string(measured) + " ppm");
}

void network_jitter_ols_accuracy()
{
    for (const auto ppm : {120.0, -250.0})
    {
        const auto scale = 1.0 + ppm / ppm_per_unit;
        double squared_error = 0.0;
        std::size_t samples = 0;
        for (unsigned seed = 316; seed < 332; ++seed)
        {
            Histogram timing;
            std::mt19937 random(seed);
            const auto uniform = [&] { return static_cast<double>(random()) / random.max(); };
            double floor_ms = 0.0;
            double delay_ms = 0.0;
            for (std::uint32_t seq = 0; seq <= 36 * skew_window_packets; ++seq)
            {
                if (seq % skew_window_packets == 0)
                    floor_ms = 1.75 * uniform();
                // Add 0.5 ms RMS variation in the queue floor and a right-skewed tail up to 15 ms.
                delay_ms = std::max(delay_ms - 9.5, floor_ms + (15.0 - floor_ms) * std::pow(uniform(), 6));
                observe_skew_packet(timing, seq, seq * skew_packet_ms / scale + delay_ms);
                if (seq < 2 * skew_window_packets)
                    close_to(timing.skew_ppm(), 0.0);
                if (seq == 24 * skew_window_packets && seed == 316)
                    check_skew(timing, ppm, 5.0, "Reach 5 ppm within two minutes on the reference trace");
                if (seq >= 24 * skew_window_packets && seq % skew_window_packets == 0)
                {
                    const auto error = timing.skew_ppm() - ppm;
                    squared_error += error * error;
                    ++samples;
                }
            }
        }
        check(std::sqrt(squared_error / samples) < 4.0, "Keep RMS skew error below 4 ppm across noisy traces");
    }

    Histogram short_span;
    for (std::uint32_t seq = 0; seq <= 2 * skew_window_packets; ++seq)
    {
        const auto media_ms = seq * skew_packet_ms;
        const auto delay_ms = seq > skew_window_packets ? 4.0 : 0.0;
        observe_skew_packet(short_span, seq, media_ms / 1.0005 + delay_ms);
    }
    close_to(short_span.skew_ppm(), 0.0); // The first two minima straddle the window boundary by 10 ms.

    for (const auto sign : {-1, 1})
    {
        Histogram timing;
        const auto scale = 1.0 + sign * 3000.0 / ppm_per_unit;
        for (std::uint32_t seq = 0; seq <= 2 * skew_window_packets; ++seq)
            observe_skew_packet(timing, seq, seq * skew_packet_ms / scale);
        close_to(timing.skew_ppm(), sign * static_cast<double>(max_clock_drift_ppm));
        timing.reset();
        close_to(timing.skew_ppm(), 0.0);
    }
}

void network_jitter_ols_route_steps()
{
    constexpr double ppm = 120.0;
    constexpr double new_ppm = 124.0;
    constexpr auto warmup = 26 * skew_window_packets;
    constexpr std::array<double, 8> bursts{{25, 25, -15, 25, 25, 0, 25, 0}};
    constexpr auto step_at = warmup + bursts.size() * skew_window_packets;
    const auto scale = 1.0 + ppm / ppm_per_unit;
    const auto new_scale = 1.0 + new_ppm / ppm_per_unit;
    for (const auto route_step_ms : {20.0, -15.0})
    {
        Histogram timing;
        double previous_arrival_ms = -1.0;
        for (std::uint32_t seq = 0; seq <= step_at + 25 * skew_window_packets; ++seq)
        {
            auto arrival_ms = seq * skew_packet_ms / scale;
            if (seq >= step_at)
            {
                const auto since_step_ms = (seq - step_at) * skew_packet_ms;
                arrival_ms = step_at * skew_packet_ms / scale + route_step_ms + since_step_ms / new_scale;
            }
            else if (seq >= warmup)
                arrival_ms += bursts[(seq - warmup) / skew_window_packets];
            // At a negative delay step, the new packets can arrive as a batch.
            arrival_ms = std::max(arrival_ms, previous_arrival_ms);
            observe_skew_packet(timing, seq, arrival_ms);
            previous_arrival_ms = arrival_ms;

            if (seq >= warmup && seq < step_at + 4 * skew_window_packets)
                check_skew(timing, ppm, 0.1, "Reject isolated bursts and hold the last estimate through route confirmation");
            if (seq >= step_at + 4 * skew_window_packets)
                check_skew(timing, new_ppm, 0.1, "Fit the fourth post-step window using only the new route");
        }
    }
}

void network_jitter_ols_timing_break()
{
    constexpr double ppm = 120.0;
    constexpr auto warmup = 26 * skew_window_packets;
    constexpr auto last_seq = warmup + 2 * skew_window_packets;
    constexpr std::uint64_t pause_ms = 500;
    const auto scale = 1.0 + ppm / ppm_per_unit;
    Histogram timing;
    for (std::uint32_t seq = 0; seq <= last_seq; ++seq)
        observe_skew_packet(timing, seq, seq * skew_packet_ms / scale + (seq >= warmup ? 25.0 : 0.0));
    const auto held_ppm = timing.skew_ppm();
    check_skew(timing, ppm, 0.1, "Learn the old segment and reject two late anchors");

    for (const auto resumed_ppm : {ppm, -250.0})
    {
        auto resumed = timing;
        const auto start_ms = (last_seq + 1) * skew_packet_ms / scale + pause_ms;
        const auto new_scale = 1.0 + resumed_ppm / ppm_per_unit;
        for (std::uint32_t i = 0; i <= 3 * skew_window_packets; ++i)
        {
            if (i % 10 == 2)
                continue;
            const auto arrival_ms = start_ms + i * skew_packet_ms / new_scale;
            const auto seq = last_seq + 1 + i;
            observe_skew_packet(resumed, seq, arrival_ms, pause_ms);
            // Late and duplicate arrivals cannot replace the forward clock anchor.
            if (i % 10 == 3)
                observe_skew_packet(resumed, seq - 1, arrival_ms + 0.01, pause_ms);
            observe_skew_packet(resumed, seq, arrival_ms + 0.02, pause_ms);
            if (i < 2 * skew_window_packets)
                close_to(resumed.skew_ppm(), held_ppm);
            if (i == 3 * skew_window_packets)
                check_skew(resumed, resumed_ppm, 0.1, "Fit only the post-DTX anchors once they span 2.5 seconds");
        }
    }
}

void network_jitter_ols_temperature_drift()
{
    Histogram timing;
    constexpr double start_ppm = -250.0;
    constexpr double drift_per_ms = 1.0 / 60000.0 / ppm_per_unit;
    constexpr double initial_scale = 1.0 + start_ppm / ppm_per_unit;
    for (std::uint32_t seq = 0; seq <= 120 * skew_window_packets; ++seq)
    {
        const auto media_ms = seq * skew_packet_ms;
        const auto arrival_ms = std::log1p(media_ms * drift_per_ms / initial_scale) / drift_per_ms;
        observe_skew_packet(timing, seq, arrival_ms);
        if (seq >= 24 * skew_window_packets)
            check_skew(timing, start_ppm + media_ms / 60000.0, 2.0, "Track 1 ppm per minute of thermal drift");
    }
}

void network_jitter_reordering()
{
    constexpr auto start = NetTimePoint{};
    Histogram timing;
    timing.observe(start + 100ms, 10, 100, 10, 10);
    for (std::uint32_t seq = 12; seq <= 2010; seq += 2)
    {
        timing.observe(start + seq * 10ms, seq, seq * 10, 10, 10);
        timing.observe(start + seq * 10ms + 5ms, seq - 1, (seq - 1) * 10, 10, 10);
    }
    close_to(timing.median_ms(), 0.0);
    close_to(timing.quantile_ms(0.51), 15.0);
    close_to(timing.tail_ms(), 15.0);
    close_to(timing.target_ms(), 29.0);

    timing.observe(start + 20100ms + 10ms, 2009, 20090, 10, 10);
    close_to(timing.quantile_ms(1.0), 15.0);
}

void network_jitter_decay()
{
    constexpr auto start = NetTimePoint{};
    Histogram route;
    route.observe(start, 0, 0, 10, 10);
    for (std::uint32_t seq = 1; seq <= 16000; ++seq)
    {
        const auto previous_target = route.target_ms();
        const auto arrival = start + seq * 10ms + 15ms;
        route.observe(arrival, seq, 0, 10, 10);
        if (seq == 1)
            close_to(route.tail_ms(), 15.0);
        else
            check(previous_target - route.target_ms() <= 0.01000001, "Limit target fall to 1 ms per second");
        if (seq == 1000)
            close_to(route.median_ms(), 9.0);
    }
    close_to(route.target_ms(), 14.0);

    std::array<double, 2> recovery_ms{};
    std::size_t index = 0;
    for (const auto period : {5ms, 20ms})
    {
        Histogram timing;
        const auto packet_ms = static_cast<double>(period.count());
        const auto floor = Histogram::floor_ms(packet_ms, 10);
        for (auto elapsed = 0ms; elapsed <= 110s; elapsed += period)
        {
            auto delay = 0ms;
            if (elapsed >= 20s && elapsed < 30s)
                delay = std::min(15ms, std::max(0ms, 240ms - elapsed % 400ms));
            timing.observe(start + elapsed + delay, static_cast<std::uint32_t>(elapsed / period), 0, packet_ms, 10);
            if (elapsed == 30s)
                close_to(timing.tail_ms(), 15.0);
            if (elapsed > 30s && timing.target_ms() == floor)
            {
                recovery_ms[index] = (elapsed - 30s).count();
                break;
            }
        }
        check(recovery_ms[index] > 0.0, "Recover the floor after steady delivery resumes");
        ++index;
    }
    check(std::abs(recovery_ms[0] - recovery_ms[1]) < 2000.0, "Decay over media time at either packet duration");
}

void network_clock_drift()
{
    constexpr auto rate = BandWidth::Full;
    constexpr std::size_t batch = 240;
    constexpr std::size_t target = 480;
    for (const auto sign : {-1, 1})
    {
        AsrcController network(0.8, 0.05, net_asrc_max_ppm);
        AsrcController device;
        AsrcController narrow(0.5, 0.06, 750);
        const std::size_t level = sign > 0 ? 2 * target : 0;
        for (unsigned i = 0; i < 1000; ++i)
        {
            network.update(level, level, target, rate, batch, rate);
            device.update(level, level, target, rate, batch, rate);
            narrow.update(level, level, target, rate, batch, rate);
        }
        close_to(network.drift_ppm(), sign * 6000.0);
        close_to(device.drift_ppm(), sign * 2000.0);
        close_to(narrow.drift_ppm(), sign * 750.0);
        close_to(narrow.max_correction(), 0.00075);
        network.reset_filter();
        device.reset_filter();
        check(std::abs(network.drift_ppm()) <= 2000.0 && std::abs(device.drift_ppm()) <= 2000.0,
              "Both controllers retain only the bounded clock estimate after reset");
    }
    for (const auto drift : {-500.0, 500.0})
    {
        AsrcController control;
        double fill = target;
        for (unsigned i = 0; i < 6000; ++i)
        {
            const auto before = static_cast<std::size_t>(std::lround(fill));
            fill += batch * (1.0 + drift / ppm_per_unit - control.scale());
            check(fill >= batch, "Stay above one batch at steady clock drift");
            const auto after = static_cast<std::size_t>(std::lround(fill));
            control.update(before, after, target, rate, batch, rate);
        }
        check(std::abs(control.drift_ppm() - drift) <= 75, "Converge at +/- 500 ppm");
        const auto clock = control.clock_ppm();
        control.reset_filter();
        close_to(control.clock_ppm(), clock);
        close_to(control.drift_ppm(), clock);
    }
}

bool saw_signal(TestCenter &center, NodeId sink, unsigned channels, bool both)
{
    std::array<std::uint8_t, 4096> bytes{};
    const auto frames = io::pull(*center.graph, sink, bytes.data(), bytes.size() / (2 * channels));
    for (std::size_t frame = 0; frame < frames; ++frame)
    {
        const auto *sample = bytes.data() + frame * channels * 2;
        if (sample[1] > 8 && sample[1] < 100 &&
            (!both || std::abs(static_cast<int>(sample[1]) - static_cast<int>(sample[3])) <= 1))
            return true;
    }
    return false;
}

void network_loopback()
{
    const PortSpec mono{BandWidth::Full, 1, SampleFormat::S16LE};
    const PortSpec stereo{BandWidth::Wide, 2, SampleFormat::S16LE};
    TestCenter send("", 0, BlockPeriod::INR_05MS);
    TestCenter receive("", 0, BlockPeriod::INR_05MS);
    expect_error(RetCode::EPARAM, [&] { create_onet(send, 9, BandWidth::Unknown, 1); });
    expect_error(RetCode::EPARAM, [&] { create_inet(receive, 9, BandWidth::Wide, 3); });
    expect_error(RetCode::ESTATE, [&] { create_onet(send, 9, BandWidth::Full, 2); });
    expect_error(RetCode::ESTATE, [&] { create_inet(receive, 9, BandWidth::Full, 2); });

    const auto port = unused_udp_port();
    const auto check_invalid_configuration = [&] {
        const std::string invalid_addresses[]{"", "invalid", "::1", "0.0.0.0", "239.1.2.3", "255.255.255.255",
                                              std::string("127.0.0.1") + '\0'};
        for (const auto &ip : invalid_addresses)
            expect_error(RetCode::EPARAM, [&] { receive.configure_network(0, ip); });
    };
    check_invalid_configuration();
    expect_error(RetCode::ESTATE, [&] { create_inet(receive, 9, BandWidth::Full, 2); });
    check(receive.configure_network(port, "127.0.0.1") == port, "Return the requested port after binding");
    check(receive.configure_network(0, "127.0.0.1") == port, "Zero reuses the fixed port");
    check_invalid_configuration();
    expect_error(RetCode::BUSY, [&] { receive.configure_network(0, "127.0.0.2"); });
    const auto send_port = send.configure_network(0, "127.0.0.1");
    check(send_port != 0 && send_port != port, "The system assigns a free UDP port");
    check(send.configure_network(0, "127.0.0.1") == send_port, "Zero reuses the assigned port");
    check(send.configure_network(send_port, "127.0.0.1") == send_port, "The assigned port matches explicitly");
    expect_error(RetCode::BUSY, [&] { receive.configure_network(send_port, "127.0.0.1"); });
    {
        TestCenter collision("", 0);
        expect_error(RetCode::IOFAILED, [&] { collision.configure_network(port, "127.0.0.1"); });
        expect_error(RetCode::ESTATE, [&] { create_inet(collision, 9, BandWidth::Full, 2); });
        const auto retry_port = collision.configure_network(0, "127.0.0.1");
        check(retry_port != 0 && retry_port != port && retry_port != send_port,
              "Retry with an ephemeral port after a bind failure");
    }

    const auto input = create_ipush(send, mono);
    const auto tx = create_onet(send, 9, BandWidth::Full, 1);
    const auto second_tx = create_onet(send, 10, BandWidth::Full, 1);
    const auto first_rx = create_inet(receive, 9, BandWidth::Wide, 2);
    const auto second_rx = create_inet(receive, 10, BandWidth::Wide, 2);
    expect_error(RetCode::BUSY, [&] { create_onet(send, 9, BandWidth::Full, 2); });
    expect_error(RetCode::BUSY, [&] { create_inet(receive, 9, BandWidth::Full, 2); });
    expect_error(RetCode::EPARAM, [&] { create_onet(send, 8, BandWidth::Full, 3); });
    const auto matrix = create_matrix(send, BandWidth::Full, ae_map{1, 1, nullptr});
    check_status(set_net_priority(send, tx[1], true), RetCode::EPORT);
    check_status(set_net_priority(send, matrix[1], true), RetCode::EPORT);
    check_status(set_net_priority(send, matrix, true), RetCode::ETYPE);
    check_status(add_net_destination(send, tx, {"239.1.2.3", port, 9}), RetCode::EPARAM);
    check_status(add_net_destination(send, tx, {"127.0.0.1", 0, 9}), RetCode::EPARAM);
    const NetDestination first{"127.0.0.1", port, 9};
    const NetDestination second{"127.0.0.1", port, 10};
    check_status(add_net_destination(send, tx, first));
    check_status(add_net_destination(send, tx, first), RetCode::DUPLICATE);
    check_status(add_net_destination(send, tx, second));
    check_status(add_net_destination(send, second_tx, first));

    const auto sink0 = create_opull(receive, stereo);
    const auto sink1 = create_opull(receive, stereo);
    const auto sink2 = create_opull(receive, stereo);
    const auto sink3 = create_opull(receive, stereo);
    send.connect(input, tx);
    send.connect(input, second_tx);
    receive.connect(first_rx[0], sink0);
    receive.connect(first_rx[1], sink1);
    receive.connect(second_rx[0], sink2);
    receive.connect(second_rx[1], sink3);
    check_status(set_net_muted(receive, first_rx, {"not-an-ip", "", 9}, true), RetCode::EPARAM);
    check_status(set_net_muted(receive, first_rx, {"", "::1", 9}, true), RetCode::EPARAM);
    check_status(set_net_muted(receive, first_rx, {"", "", 9}, true));
    check_status(set_net_muted(receive, first_rx, {"127.0.0.1", "127.0.0.2", 10}, true));
    check_status(set_net_priority(send, tx, true));
    receive.start();
    send.start();
    const auto send_json = center_snapshot(send);
    check(send_json.find("\"packets_sent\":0") != std::string::npos, "Silent at startup");
    check(send_json.find("\"listen_port\":" + std::to_string(send_port) + ',') != std::string::npos,
          "Diagnostics report the assigned port");

    std::array<std::uint8_t, 480> pcm{};
    for (std::size_t i = 1; i < pcm.size(); i += 2)
        pcm[i] = 32;
    const auto feed = [&] { io::push(*send.graph, input, pcm.data(), 240); };
    bool normal = false;
    bool fanout = false;
    bool muted_signal = false;
    wait_for([&] {
        feed();
        normal |= saw_signal(receive, sink0, 2, true);
        fanout |= saw_signal(receive, sink3, 2, true);
        muted_signal |= saw_signal(receive, sink1, 2, false);
        return normal && fanout;
    }, "Two tokens, fan-out, high and normal ports, and 48 kHz mono to 16 kHz stereo");
    check(!muted_signal, "A source can be muted before it first appears");
    const auto json = center_snapshot(receive);
    check(json.find("\"net_rx\"") != std::string::npos && json.find("\"muted\":true") != std::string::npos,
          "Diagnostic source state is visible");
    check(json.find("\"mute_rules\":[{\"session_ip\":\"\",\"gateway_ip\":\"\",\"send_token\":9},"
                    "{\"session_ip\":\"127.0.0.1\",\"gateway_ip\":\"127.0.0.2\",\"send_token\":10}]") != std::string::npos, "Report wildcard and exact mute rules");
    check(json.find("\"sources\":[{\"session_ip\":\"127.0.0.1\",\"gateway_ip\":\"127.0.0.1\"") != std::string::npos,
          "Report source addresses in dotted decimal");

    check_status(set_net_muted(receive, first_rx, {"", "", 9}, false));
    wait_for([&] {
        feed();
        return saw_signal(receive, sink1, 2, true);
    }, "Clear pre-mute while streaming");
    check_status(set_net_priority(send, tx, false));
    wait_for([&] {
        feed();
        return saw_signal(receive, sink2, 2, true);
    }, "Apply priority change without committing");
    const NetDestination incomplete[]{{"", port, 9}, {"", port, 0}, {"", 0, 9}};
    for (const auto &destination : incomplete)
        check_status(remove_net_destination(send, tx, destination), RetCode::EPARAM);
    check_status(add_net_destination(send, tx, first), RetCode::DUPLICATE);
    check_status(remove_net_destination(send, tx, second));
    check_status(remove_net_destination(send, tx, second), RetCode::ECONN);
    check_status(remove_net_destination(send, tx, {}), RetCode::EPARAM);
    check_status(clear_net_destinations(send, tx));
    check_status(remove_net_destination(send, tx, first), RetCode::ECONN);
    send.remove(tx); // Old running plan still holds the node until its next publication.
    check(static_cast<bool>(create_onet(send, 9, BandWidth::Full, 1)), "Reuse the send token after live remove");
    receive.remove(second_rx);
    check(static_cast<bool>(create_inet(receive, 10, BandWidth::Wide, 2)), "Reuse the receive token after live remove");
    send.stop();
    receive.stop();
    receive.start();
    check(center_snapshot(receive).find("\"sources\":[]") != std::string::npos, "Restart clears old sessions");
}

void network_shared_rx_scratch()
{
    asio::io_context io;
    udp::socket socket(io, udp::endpoint(udp::v4(), 0));
    TestCenter center("", 0);
    const auto destination = configure_loopback(center);
    const auto rate = BandWidth::Full;
    const PortSpec mono_spec{BandWidth::Narrow, 1, SampleFormat::S16LE};
    const auto mono_receiver = create_inet(center, 18, mono_spec.bandwidth, mono_spec.channels);
    const auto mono_sink = create_opull(center, mono_spec);
    center.connect(mono_receiver, mono_sink);
    center.start();

    // Starting the full-band receiver grows scratch already prepared by the narrow-band receiver.
    const PortSpec spec{rate, 2, SampleFormat::S16LE};
    const auto receiver = create_inet(center, 17, rate, 2);
    const auto normal = create_opull(center, spec);
    const auto high = create_opull(center, spec);
    center.connect(receiver[0], normal);
    center.connect(receiver[1], high);
    center.commit();

    const auto packet_frames = max_block_frames(rate, BlockPeriod::INR_20MS);
    std::vector<std::uint8_t> mono_packet(net_header_size + packet_frames * 2);
    std::vector<std::uint8_t> stereo_packet(net_header_size + packet_frames * 4);
    for (std::size_t frame = 0; frame < packet_frames; ++frame)
    {
        write_le(mono_packet.data() + net_header_size + frame * 2, std::uint16_t{512});
        write_le(stereo_packet.data() + net_header_size + frame * 4, std::uint16_t{1024});
        write_le(stereo_packet.data() + net_header_size + frame * 4 + 2, std::uint16_t{2048});
    }
    const auto saw_pair = [&](NodeId sink, int left, int right) {
        std::array<std::uint8_t, 4096> samples{};
        const auto frames = io::pull(*center.graph, sink, samples.data(), samples.size() / 4);
        for (std::size_t frame = 0; frame < frames; ++frame)
            if (std::abs(read_le<std::uint16_t>(samples.data() + frame * 4) - left) < 64 &&
                std::abs(read_le<std::uint16_t>(samples.data() + frame * 4 + 2) - right) < 64)
                return true;
        return false;
    };
    std::uint32_t sequence = 0;
    auto last = NetTimePoint{};
    bool normal_ok = false;
    bool high_ok = false;
    bool mono_ok = false;
    wait_for([&] {
        const auto now = NetClock::now();
        if (now - last >= 20ms)
        {
            last = now;
            for (std::uint8_t token = 0; token < NetRx::slot_count; ++token)
            {
                const bool priority = token % 2 != 0;
                const auto channels = static_cast<std::uint8_t>(priority ? 2 : 1);
                auto &packet = priority ? stereo_packet : mono_packet;
                encode_net_header(packet.data(), {token, 17, channels, rate, sequence, 0, sequence * 20u, priority});
                check(socket.send_to(asio::buffer(packet), destination) == packet.size(), "Send concurrent PCM sources");
            }
            encode_net_header(stereo_packet.data(), {8, 18, 2, rate, sequence, 0, sequence * 20u, false});
            check(socket.send_to(asio::buffer(stereo_packet), destination) == stereo_packet.size(),
                  "Send PCM to the narrow-band mono receiver between full-band bursts");
            ++sequence;
        }
        normal_ok |= saw_pair(normal, 2048, 2048);
        high_ok |= saw_pair(high, 4096, 8192);
        std::array<std::uint8_t, 2048> samples{};
        const auto frames = io::pull(*center.graph, mono_sink, samples.data(), samples.size() / 2);
        for (std::size_t frame = 0; frame < frames; ++frame)
            mono_ok |= std::abs(read_le<std::uint16_t>(samples.data() + frame * 2) - 1536) < 64;
        return normal_ok && high_ok && mono_ok;
    }, "Interleaved receivers with different rates and channel counts retain their samples and priority routes");
}

void network_tx_periods()
{
    check(net_poll_interval(BlockPeriod::INR_05MS) == 1ms && net_poll_interval(BlockPeriod::INR_10MS) == 5ms &&
              net_poll_interval(BlockPeriod::INR_20MS) == 10ms,
          "The shared send and receive clock uses a divisor of every engine period");
    const PortSpec spec{BandWidth::Full, 2, SampleFormat::S16LE};
    for (const auto period : {BlockPeriod::INR_05MS, BlockPeriod::INR_10MS, BlockPeriod::INR_20MS})
    {
        asio::io_context io;
        udp::socket socket(io, udp::endpoint(udp::v4(), 0));
        socket.non_blocking(true);
        TestCenter center("", 0, period);
        configure_loopback(center);
        const auto source = create_ipush(center, spec);
        const auto tx = create_onet(center, 14, spec.bandwidth, spec.channels);
        center.connect(source, tx);
        check_status(add_net_destination(center, tx, {"127.0.0.1", socket.local_endpoint().port(), 21}));
        center.start();

        const auto block = max_block_frames(spec.bandwidth, period);
        constexpr auto packet_frames = 240u;
        std::vector<std::uint8_t> audio(block * 4, 0x20);
        check(io::push(*center.graph, source, audio.data(), block) == block, "Accept one graph block for transmission");
        for (std::uint32_t sequence = 0; sequence < block / packet_frames; ++sequence)
        {
            udp::endpoint peer;
            std::array<std::uint8_t, net_max_tx_bytes> bytes{};
            std::size_t size = 0;
            wait_for([&] {
                asio::error_code error;
                size = socket.receive_from(asio::buffer(bytes), peer, 0, error);
                check(!error || error == asio::error::would_block || error == asio::error::try_again,
                      "Receive the graph block as UDP");
                return size != 0;
            }, "Send each packet without accumulating additional graph blocks");
            AudioPacket packet;
            check(parse_net_packet({bytes.data(), size}, packet) == ParseResult::Audio &&
                      packet.header.sequence == sequence && packet.frames == packet_frames &&
                      std::equal(packet.payload.begin(), packet.payload.end(), audio.begin()),
                  "5 ms graph blocks send whole, and 10 ms and 20 ms blocks split into 5 ms packets");
        }
    }
}

void network_tx_pacing()
{
    asio::io_context io;
    udp::socket socket_a(io, udp::endpoint(udp::v4(), 0));
    udp::socket socket_b(io, udp::endpoint(udp::v4(), 0));
    socket_a.non_blocking(true);
    socket_b.non_blocking(true);

    // 20 ms graph with 48 kHz stereo splits each block into four 5 ms packets, finer than the 10 ms poll interval.
    const PortSpec spec{BandWidth::Full, 2, SampleFormat::S16LE};
    TestCenter center("", 0, BlockPeriod::INR_20MS);
    configure_loopback(center);
    const auto source = create_ipush(center, spec);
    const auto tx = create_onet(center, 14, spec.bandwidth, spec.channels);
    center.connect(source, tx);
    const NetDestination dest_a{"127.0.0.1", socket_a.local_endpoint().port(), 21};
    const NetDestination dest_b{"127.0.0.1", socket_b.local_endpoint().port(), 22};
    check_status(add_net_destination(center, tx, dest_a));
    check_status(add_net_destination(center, tx, dest_b));
    center.start();

    constexpr std::size_t packet_frames = 240;
    constexpr std::size_t packet_count = 4;
    constexpr std::size_t block = packet_frames * packet_count;
    std::vector<std::uint8_t> audio(block * 4, 0);
    for (std::size_t pkt = 0; pkt < packet_count; ++pkt)
        for (std::size_t frame = 0; frame < packet_frames; ++frame)
        {
            const auto offset = (pkt * packet_frames + frame) * 4;
            audio[offset + 1] = static_cast<std::uint8_t>(16 + pkt * 8);
            audio[offset + 3] = static_cast<std::uint8_t>(20 + pkt * 8);
        }
    check(io::push(*center.graph, source, audio.data(), block) == block, "Queue one 20 ms block for paced transmission");

    std::array<NetTimePoint, packet_count> arrivals{};
    std::array<std::uint8_t, net_max_tx_bytes> bytes{};
    udp::endpoint peer;
    for (std::uint32_t sequence = 0; sequence < packet_count; ++sequence)
    {
        std::size_t size = 0;
        wait_for([&] {
            asio::error_code error;
            size = socket_a.receive_from(asio::buffer(bytes), peer, 0, error);
            check(!error || error == asio::error::would_block || error == asio::error::try_again,
                  "Receive paced packet");
            return size != 0;
        }, "Receive each paced 5 ms packet from the 20 ms block");
        arrivals[sequence] = NetClock::now();
        AudioPacket packet;
        check(parse_net_packet({bytes.data(), size}, packet) == ParseResult::Audio &&
                  packet.header.sequence == sequence && packet.frames == packet_frames &&
                  packet.header.recv_token == 21,
              "Paced packets carry sequential numbers and 5 ms payloads");
        const auto expected_left = static_cast<std::uint8_t>(16 + sequence * 8);
        const auto expected_right = static_cast<std::uint8_t>(20 + sequence * 8);
        check(packet.payload[1] == expected_left && packet.payload[3] == expected_right &&
                  packet.payload[(packet_frames - 1) * 4 + 1] == expected_left &&
                  packet.payload[(packet_frames - 1) * 4 + 3] == expected_right,
              "Paced packets preserve each block slice's samples");
        if (sequence == 1)
            check_status(remove_net_destination(center, tx, dest_b));
    }

    unsigned spaced_gaps = 0;
    for (std::size_t i = 1; i < packet_count; ++i)
        if (arrivals[i] - arrivals[i - 1] >= 2ms)
            ++spaced_gaps;
    check(arrivals.back() - arrivals.front() >= 10ms && spaced_gaps >= 2,
          "Sub-block 5 ms packets pace finer than the 10 ms shared poll interval");

    bool saw_b_eos = false;
    wait_for([&] {
        for (;;)
        {
            asio::error_code error;
            const auto size = socket_b.receive_from(asio::buffer(bytes), peer, 0, error);
            if (!size)
                return saw_b_eos;
            AudioPacket packet;
            if (parse_net_packet({bytes.data(), size}, packet) == ParseResult::Eos &&
                packet.header.sequence >= 2 && packet.header.recv_token == 22)
                saw_b_eos = true;
        }
    }, "Removed destination receives EOS mid-stream while remaining destination continues");

    wait_for([&] {
        asio::error_code error;
        const auto size = socket_a.receive_from(asio::buffer(bytes), peer, 0, error);
        if (!size)
            return false;
        AudioPacket packet;
        return parse_net_packet({bytes.data(), size}, packet) == ParseResult::Eos &&
               packet.header.sequence == packet_count && packet.header.recv_token == 21;
    }, "Remaining destination receives EOS once the block ends");
}

void network_tx_grid_lock()
{
    asio::io_context io;
    udp::socket socket(io, udp::endpoint(udp::v4(), 0));
    socket.non_blocking(true);

    // 10 ms graph with 32 kHz stereo PCM sends one 10 ms packet per tick (poll interval is 5 ms).
    const PortSpec spec{BandWidth::SuperWideband, 2, SampleFormat::S16LE};
    TestCenter center("", 0, BlockPeriod::INR_10MS);
    configure_loopback(center);
    const auto source = create_icallback(
        center, spec,
        [](void *out, std::size_t frames, ae_spec format, void *) noexcept {
            std::memset(out, 0x10, frames * format.channels * sample_bytes(SampleFormat(format.format)));
        });
    const auto tx = create_onet(center, 15, spec.bandwidth, spec.channels);
    center.connect(source, tx);
    check_status(add_net_destination(center, tx, {"127.0.0.1", socket.local_endpoint().port(), 25}));
    center.start();

    std::array<std::uint8_t, net_max_tx_bytes> bytes{};
    udp::endpoint peer;
    const auto receive_burst = [&](std::size_t count, std::uint32_t &last_sequence) {
        std::vector<NetTimePoint> arrivals;
        arrivals.reserve(count);
        while (arrivals.size() < count)
        {
            std::size_t size = 0;
            wait_for([&] {
                asio::error_code error;
                size = socket.receive_from(asio::buffer(bytes), peer, 0, error);
                check(!error || error == asio::error::would_block || error == asio::error::try_again,
                      "Receive grid-locked TX datagram");
                return size != 0;
            }, "Receive grid-locked TX packet");
            const auto arrival = NetClock::now();
            AudioPacket packet;
            const auto parsed = parse_net_packet({bytes.data(), size}, packet);
            if (parsed != ParseResult::Audio)
                continue;
            if (!arrivals.empty())
                check(packet.header.sequence == last_sequence + 1, "TX packets remain strictly sequential");
            last_sequence = packet.header.sequence;
            arrivals.push_back(arrival);
        }
        double total_dev_ms = 0.0;
        constexpr std::size_t skip = 4;
        for (std::size_t i = skip + 1; i < arrivals.size(); ++i)
            total_dev_ms += std::abs(FractionalMilliseconds(arrivals[i] - arrivals[i - 1]).count() - 10.0);
        return total_dev_ms / static_cast<double>(arrivals.size() - skip - 1);
    };

    std::uint32_t last_seq = 0;
    const auto steady_dev = receive_burst(30, last_seq);
    check(steady_dev < 1.5, "Closed-loop TX pacing stays tightly locked to the 10 ms engine grid");

    // Pause longer than the 500 ms re-anchor threshold, verify EOS, and confirm clean re-anchor on resume.
    center.set_paused(source, true);
    center.commit();
    wait_for([&] {
        for (;;)
        {
            asio::error_code error;
            const auto size = socket.receive_from(asio::buffer(bytes), peer, 0, error);
            if (!size)
                return false;
            AudioPacket packet;
            if (parse_net_packet({bytes.data(), size}, packet) == ParseResult::Eos)
                return true;
        }
    }, "Pausing upstream emits EOS and resets TX pacing");

    std::this_thread::sleep_for(600ms);
    center.set_paused(source, false);
    center.commit();

    const auto resumed_dev = receive_burst(25, last_seq);
    check(resumed_dev < 1.5, "Resuming after pause re-anchors TX grid without losing cadence");
}

void network_tx_eos()
{
    asio::io_context io;
    udp::socket socket(io, udp::endpoint(udp::v4(), 0));
    socket.non_blocking(true);
    TestCenter center("", 0, BlockPeriod::INR_20MS);
    const auto sender = configure_loopback(center);
    const PortSpec spec{BandWidth::SuperWideband, 2, SampleFormat::S16LE};
    const auto source = create_ipush(center, spec);
    const auto tx = create_onet(center, 14, spec.bandwidth, spec.channels);
    center.connect(source, tx);
    check_status(add_net_destination(center, tx, {"127.0.0.1", socket.local_endpoint().port(), 21}));
    center.start();
    constexpr std::size_t packet_frames = 320;
    constexpr std::size_t block = 2 * packet_frames;
    std::array<std::uint8_t, block * 4> audio{};
    for (std::size_t i = 1; i < audio.size(); i += 2)
        audio[i] = 32;
    check(io::push(*center.graph, source, audio.data(), block) == block, "Accept one 20 ms graph block");

    udp::endpoint peer;
    std::array<std::uint8_t, net_max_tx_bytes> bytes{};
    for (std::uint32_t sequence = 0; sequence <= 2; ++sequence)
    {
        std::size_t size = 0;
        wait_for([&] {
            asio::error_code error;
            size = socket.receive_from(asio::buffer(bytes), peer, 0, error);
            check(!error || error == asio::error::would_block || error == asio::error::try_again,
                  "Receive sender datagram");
            return size != 0;
        }, "Wake from idle and flush the last PCM packet");
        AudioPacket packet;
        if (sequence == 2)
        {
            check(parse_net_packet({bytes.data(), size}, packet) == ParseResult::Eos &&
                  packet.header.sequence == sequence && packet.header.recv_token == 21 && peer == sender,
                  "The sender marks the end with the next PCM sequence number");
            break;
        }
        check(parse_net_packet({bytes.data(), size}, packet) == ParseResult::Audio && packet.frames == packet_frames &&
              packet.header.sequence == sequence && packet.header.recv_token == 21, "32 kHz stereo uses 10 ms packets");
        check(peer == sender && packet.header.session_ip == sender.address().to_v4().to_uint(),
              "Send from the configured port and include the configured session address");
        for (std::size_t frame = 0; frame < packet.frames; ++frame)
            check(packet.payload[frame * 4 + 1] == 32,
                  "Preserve the samples in the final graph block");
    }
    std::this_thread::sleep_for(15ms);
    asio::error_code absent;
    socket.receive_from(asio::buffer(bytes), peer, 0, absent);
    check(absent == asio::error::would_block || absent == asio::error::try_again, "EOS is sent only once");
    const auto snapshot = center_snapshot(center);
    check(snapshot.find("\"packets_sent\":2") != std::string::npos, "Send both packets before EOS");
    const auto tx_fields = snapshot.find("\"net_tx\"");
    check(tx_fields != std::string::npos, "Expose sender diagnostics");
    const auto tx_snapshot = snapshot.substr(tx_fields);
    check(snapshot_number(tx_snapshot, "send_token") == 14 &&
          snapshot_number(tx_snapshot, "listen_port") == sender.port() &&
          tx_snapshot.find("\"session_ip\":\"127.0.0.1\"") != std::string::npos &&
          tx_snapshot.find("\"codec\":\"pcm\"") != std::string::npos,
          "A sender-only snapshot identifies its UDP socket, session address and codec");
    const auto queue_start = snapshot.rfind("\"queue\"", tx_fields);
    check(queue_start != std::string::npos, "Expose the sender queue");
    const auto queue = snapshot.substr(queue_start, tx_fields - queue_start);
    check(snapshot.find("\"packet_frames\"") == std::string::npos && queue.find("\"bound\"") == std::string::npos &&
          queue.find("\"online\"") == std::string::npos,
          "The sender queue omits the derived binding and online fields");
}

void network_rx_eos()
{
    asio::io_context io;
    udp::socket socket(io, udp::endpoint(udp::v4(), 0));
    TestCenter center("", 0, BlockPeriod::INR_20MS);
    const auto destination = configure_loopback(center);
    const auto rx = create_inet(center, 7, BandWidth::Full, 1);
    const auto sink = create_opull(center, {BandWidth::Full, 1, SampleFormat::S16LE});
    center.connect(rx[1], sink);
    center.start();

    const auto send = [&](std::uint8_t token, std::uint32_t sequence, std::int16_t tail) {
        constexpr std::size_t frames = 240;
        std::array<std::uint8_t, net_header_size + frames * 2> bytes{};
        encode_net_header(bytes.data(), {token, 7, 1, BandWidth::Full, sequence, 0, 0, true});
        for (std::size_t frame = frames - 8; frame < frames; ++frame)
            write_le(bytes.data() + net_header_size + frame * 2, static_cast<std::uint16_t>(tail));
        const auto size = tail ? bytes.size() : net_header_size;
        check(socket.send_to(asio::buffer(bytes.data(), size), destination) == size, "Send PCM or EOS");
    };
    send(6, 1, 0);
    send(5, std::numeric_limits<std::uint32_t>::max(), 16000);
    send(5, 0, 0);
    send(5, 0, -16000);
    send(5, 1, 0);
    bool first = false, second = false;
    wait_for([&] {
        std::array<std::uint8_t, 3840> bytes{};
        const auto frames = io::pull(*center.graph, sink, bytes.data(), bytes.size() / 2);
        for (std::size_t frame = 0; frame < frames; ++frame)
        {
            const auto bits = read_le<std::uint16_t>(bytes.data() + frame * 2);
            const auto sample = bits >= 0x8000 ? static_cast<int>(bits) - 0x10000 : bits;
            first |= sample > 8000;
            if (sample < -8000)
            {
                check(first, "New audio starts after the old tail plays");
                second = true;
            }
        }
        return second && center_snapshot(center).find("\"phase\":\"standby\"") != std::string::npos;
    }, "Both short utterances play their final samples and drain across sequence wrap");
    check(journal_json(center.journal).find("\"code\":\"EOS\",\"detail\":\"EOS session_ip=") != std::string::npos,
          "Journal records accepted EOS with EOS status code");
    const auto clean = center_snapshot(center);
    check(clean.find("\"send_token\":6,") == std::string::npos &&
          clean.find("\"concealed_packets\":0,") != std::string::npos &&
          clean.find("\"rebuffer_count\":0,") != std::string::npos &&
          clean.find("\"underrun_frames\":0") != std::string::npos,
          "EOS does not create sources or report short tails as damage");

    send(5, 0, 16000);
    send(5, 1, 0);
    bool restarted = false;
    wait_for([&] {
        restarted |= saw_signal(center, sink, 1, false);
        return restarted && center_snapshot(center).find("\"phase\":\"standby\"") != std::string::npos;
    }, "A short source plays sequence zero after restarting");

    send(5, 1, 16000);
    send(5, 3, 0);
    wait_for([&] {
        const auto state = center_snapshot(center);
        return state.find("\"phase\":\"standby\"") != std::string::npos &&
               state.find("\"concealed_packets\":1,") != std::string::npos &&
               state.find("\"rebuffer_count\":0,") != std::string::npos &&
               state.find("\"underrun_frames\":0") != std::string::npos;
    }, "A missing tail triggers one concealment and no rebuffer");
}

void network_eos_priority()
{
    const PortSpec spec{BandWidth::Full, 1, SampleFormat::F32P};
    Engine engine(BlockPeriod::INR_10MS);
    ClockedGraph clock(engine);
    const auto background = engine.emplace_node<FloatSource>(spec.bandwidth, 1, constant_samples(0.5f));
    const auto receiver = engine.emplace_node<NetRx>(spec);
    const auto mixer = engine.emplace_node<Mixer>(spec.bandwidth, 1, 2);
    const auto sink = engine.emplace_node<PacketSink>(spec);
    connect(engine, background, mixer);
    connect(engine, receiver[1], mixer, 1);
    connect(engine, mixer, sink);
    auto &mix = *engine.node<Mixer>(mixer);
    mix.set_high_priority(1, true);
    engine.commit();
    auto &slot = engine.node<NetRx>(receiver)->slot(0);
    auto &captured = *engine.node<PacketSink>(sink);
    clock.start();

    slot.open(true, true);
    clock.advance();
    check(mix.suppressed(0), "An empty online network slot keeps the high priority route active");
    slot.reset_underrun();
    Buffer tail;
    tail.resize(1, 240);
    tail.block(240).clear();
    check(slot.write(tail.block(240)) == 240, "Queue a partial high-priority block");
    slot.begin_drain(true);
    clock.advance();
    check(mix.suppressed(0), "The partial tail block keeps the high priority route active");
    clock.advance();
    check(!mix.suppressed(0) && captured.sample(0) > 0.0f && captured.sample(479) == 0.5f &&
          slot.underrun_frames() == 0,
          "The next empty draining tick fades the background in without an underrun");
}

void network_rx_periodic_refill()
{
    const BlockPeriod periods[]{BlockPeriod::INR_05MS, BlockPeriod::INR_10MS, BlockPeriod::INR_20MS};
    for (const auto period : periods)
    {
        asio::io_context io;
        udp::socket socket(io, udp::endpoint(udp::v4(), 0));
        TestCenter center("", 0, period);
        const auto destination = configure_loopback(center);
        const auto receiver = create_inet(center, 7, BandWidth::Full, 1);
        const auto sink = create_opull(center, {BandWidth::Full, 1, SampleFormat::S16LE});
        center.connect(receiver, sink);
        center.start();

        // Queue 80 ms in one burst. Only the final packet carries a signal, beyond the PO watermark.
        std::array<std::uint8_t, net_header_size + 480> bytes{};
        constexpr std::uint32_t count = 16;
        for (std::uint32_t sequence = 0; sequence <= count; ++sequence)
        {
            if (sequence == count - 1)
                for (std::size_t i = net_header_size + 1; i < bytes.size(); i += 2)
                    bytes[i] = 32;
            encode_net_header(bytes.data(), {5, 7, 1, BandWidth::Full, sequence, 0, 1000u + 5u * sequence, false});
            const auto size = sequence == count ? net_header_size : bytes.size();
            check(socket.send_to(asio::buffer(bytes.data(), size), destination) == size, "Send burst or EOS");
        }

        bool audible = false;
        std::string snapshot;
        wait_for([&] {
            audible |= saw_signal(center, sink, 1, false);
            snapshot = center_snapshot(center);
            return audible && snapshot.find("\"phase\":\"standby\"") != std::string::npos;
        }, "Play the end of the burst without more incoming datagrams");
        if (snapshot_number(snapshot, "concealed_packets") || snapshot_number(snapshot, "rebuffer_count") ||
            snapshot_number(snapshot, "underrun_frames"))
            throw std::runtime_error("Periodic refill damaged contiguous PCM: " + snapshot);
    }
}

void network_rx_priority_change()
{
    asio::io_context io;
    udp::socket socket(io, udp::endpoint(udp::v4(), 0));
    TestCenter center("", 0, BlockPeriod::INR_10MS);
    const auto destination = configure_loopback(center);
    const auto rx = create_inet(center, 7, BandWidth::Full, 1);
    const PortSpec spec{BandWidth::Full, 1, SampleFormat::S16LE};
    const auto normal = create_opull(center, spec);
    const auto high = create_opull(center, spec);
    center.connect(rx[0], normal);
    center.connect(rx[1], high);
    center.start();

    std::array<std::uint8_t, net_header_size + 480> bytes{};
    for (std::size_t i = net_header_size + 1; i < bytes.size(); i += 2)
        bytes[i] = 32;
    const auto send = [&](std::uint32_t seq, bool priority, std::size_t size) {
        encode_net_header(bytes.data(), {5, 7, 1, BandWidth::Full, seq, 0, 0, priority});
        check(socket.send_to(asio::buffer(bytes.data(), size), destination) == size, "Send PCM or EOS");
    };
    // Both packets enter the jitter queue before a 10 ms graph block can be primed.
    send(0, false, bytes.size());
    send(1, true, bytes.size());
    send(2, true, net_header_size);

    bool normal_played = false;
    bool high_played = false;
    wait_for([&] {
        normal_played |= saw_signal(center, normal, 1, false);
        high_played |= saw_signal(center, high, 1, false);
        return normal_played && high_played;
    }, "Play queued audio on both sides of a priority change");
}

void network_rx_deadline()
{
    asio::io_context io;
    udp::socket socket(io, udp::endpoint(udp::v4(), 0));
    TestCenter center("", 0, BlockPeriod::INR_05MS);
    const auto destination = configure_loopback(center);
    const auto rx = create_inet(center, 7, BandWidth::Full, 1);
    const auto sink = create_opull(center, {BandWidth::Full, 1, SampleFormat::S16LE});
    center.connect(rx, sink);
    center.start();

    std::array<std::uint8_t, net_header_size + 1920> bytes{};
    for (std::size_t i = net_header_size + 1; i < bytes.size(); i += 2)
        bytes[i] = 32;
    const auto send = [&](std::uint32_t seq, std::uint64_t timestamp) {
        encode_net_header(bytes.data(), {5, 7, 1, BandWidth::Full, seq, 0, timestamp, false});
        check(socket.send_to(asio::buffer(bytes), destination) == bytes.size(), "Send 20 ms PCM");
    };
    send(400, 1000);
    send(402, 1040);
    send(401, 1020);
    wait_for([&] {
        const auto snapshot = center_snapshot(center);
        return snapshot.find("\"phase\":\"playing\"") != std::string::npos &&
               snapshot.find("\"concealed_packets\":0,") != std::string::npos;
    }, "Reorder a packet queued before the playout deadline");
    send(404, 1080);
    wait_for([&] {
        const auto snapshot = center_snapshot(center);
        return snapshot.find("\"concealed_packets\":1,") != std::string::npos;
    }, "Conceal the confirmed gap at the next playout deadline");

    std::this_thread::sleep_for(20ms);
    send(403, 1060);
    wait_for([&] { return snapshot_number(center_snapshot(center), "jitter_max_ms") >= 35.0; },
             "Measure the missing packet even after its playout deadline");
}

void network_rx_window_recovery()
{
    asio::io_context io;
    udp::socket socket(io, udp::endpoint(udp::v4(), 0));
    TestCenter center("", 0, BlockPeriod::INR_05MS);
    const auto destination = configure_loopback(center);
    const auto rx = create_inet(center, 7, BandWidth::Full, 1);
    const auto sink = create_opull(center, {BandWidth::Full, 1, SampleFormat::S16LE});
    center.connect(rx, sink);
    center.start();

    std::array<std::uint8_t, net_header_size + 192> bytes{};
    const auto send = [&](std::uint32_t seq, std::uint64_t timestamp, BandWidth rate, std::uint8_t token = 5) {
        encode_net_header(bytes.data(), {token, 7, 1, rate, seq, 0, timestamp, false});
        check(socket.send_to(asio::buffer(bytes), destination) == bytes.size(), "Send recovery test PCM");
    };
    const auto resumed = static_cast<std::uint32_t>(JitterBuffer::slots);
    send(0, 1000, BandWidth::Full);
    send(resumed, 1134, BandWidth::Full);
    send(resumed, 1134, BandWidth::SemiSuperWide);
    for (std::uint32_t seq = 1; seq < 5; ++seq)
        send(seq, 1000 + 2 * seq, BandWidth::Full);
    wait_for([&] {
        const auto snapshot = center_snapshot(center);
        return snapshot.find("\"phase\":\"playing\"") != std::string::npos &&
               snapshot.find("\"rate\":48000") != std::string::npos &&
               snapshot.find("\"jitter_buffer_ms\":0,") != std::string::npos;
    }, "Reject the forward jump and play the contiguous original format");
    for (std::size_t i = net_header_size + 1; i < bytes.size(); i += 2)
        bytes[i] = 32;
    const auto resumed_at = NetClock::now();
    send(resumed + 3, 1004, BandWidth::Full);
    auto sequence = resumed + 3;
    auto last_sent = resumed_at;
    wait_for([&] {
        if (saw_signal(center, sink, 1, false))
            return true;
        const auto now = NetClock::now();
        if (now - last_sent >= 2ms)
        {
            const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - resumed_at).count();
            send(++sequence, 1004 + static_cast<std::uint64_t>(elapsed), BandWidth::Full);
            last_sent = now;
        }
        return false;
    }, "Resume PCM after losing an entire reorder window");

    constexpr std::uint8_t second_source = 6;
    const auto second_snapshot = [&] {
        const auto snapshot = center_snapshot(center);
        const auto start = snapshot.find("\"send_token\":6,");
        return start == std::string::npos ? std::string{} : snapshot.substr(start);
    };
    std::array<std::uint8_t, net_header_size + 96> one_ms_bytes{};
    const auto send_second = [&](std::uint32_t seq) {
        encode_net_header(one_ms_bytes.data(), {second_source, 7, 1, BandWidth::Full, seq, 0, 1000 + seq, false});
        check(socket.send_to(asio::buffer(one_ms_bytes), destination) == one_ms_bytes.size(), "Send 1 ms PCM");
    };
    for (std::uint32_t seq = 0; seq < 10; ++seq)
        send_second(seq);
    wait_for([&] { return second_snapshot().find("\"phase\":\"playing\"") != std::string::npos; },
             "Start a second 1 ms source before reprime");
    const NetSourceId source{"", "", second_source};
    check_status(set_net_muted(center, rx, source, true));

    // Build a target above the window's 256 ms capacity with a late arrival, then fill the window out of order.
    std::this_thread::sleep_for(280ms);
    const auto window_end = 10 + static_cast<std::uint32_t>(JitterBuffer::slots);
    send_second(10);
    send_second(window_end - 1);
    for (std::uint32_t seq = 11; seq < window_end - 1; ++seq)
        send_second(seq);
    wait_for([&] { return snapshot_number(second_snapshot(), "buffered_ms") == 256.0; },
             "Fill all 256 reorder slots while muted");
    check(snapshot_number(second_snapshot(), "target_ms") > 256.0, "Target exceeds the full reorder window");
    check_status(set_net_muted(center, rx, source, false));
    check(second_snapshot().find("\"phase\":\"playing\"") != std::string::npos,
          "Play immediately when a full contiguous window cannot reach the target");
}

void network_rx_overflow()
{
    asio::io_context io;
    udp::socket socket(io, udp::endpoint(udp::v4(), 0));
    TestCenter center("", 0, BlockPeriod::INR_10MS);
    const auto destination = configure_loopback(center);
    const auto rx = create_inet(center, 7, BandWidth::Full, 1);
    const auto sink = create_opull(center, {BandWidth::Full, 1, SampleFormat::S16LE});
    center.connect(rx, sink);
    center.start();

    std::array<std::uint8_t, net_header_size + 960> bytes{};
    for (std::uint32_t sequence = 0; sequence < 40; ++sequence)
    {
        encode_net_header(bytes.data(), {5, 7, 1, BandWidth::Full, sequence, 0, 0, false});
        check(socket.send_to(asio::buffer(bytes), destination) == bytes.size(), "Send a burst of 10 ms packets");
    }

    wait_for([&] {
        const auto state = center_snapshot(center);
        if (state.find("\"overflow_drops\":") == std::string::npos ||
            state.find("\"overflow_drops\":0,") != std::string::npos)
            return false;
        check(!snapshot_number(state, "rebuffer_count") && !snapshot_number(state, "underrun_frames"),
              "Trimming a burst keeps the active playback queue open");
        check(snapshot_number(state, "buffered_ms") <= 150.0,
              "Trimming returns total buffering near target plus the rest of the burst");
        return true;
    }, "Trim queued PCM after receiving more than the buffer limit");
}

void network_wsola_time_scaler()
{
    constexpr auto rate = BandWidth::Full;
    constexpr std::size_t channels = 2;
    constexpr std::size_t packet = 480; // 10 ms at 48 kHz
    constexpr double freq_hz = 200.0;   // Exact period = 240 samples (5 ms)

    WsolaTimeScaler scaler;
    scaler.prepare(channels, rate);
    Buffer input;
    input.resize(channels, packet);
    const auto fill_tone = [&](std::size_t offset) {
        const auto block = input.block(packet);
        for (std::size_t ch = 0; ch < channels; ++ch)
            for (std::size_t i = 0; i < packet; ++i)
                block.channel(ch)[i] = static_cast<float>(
                    std::sin(two_pi * freq_hz * static_cast<double>(offset + i) / 48000.0 + 0.3 * ch));
        return block;
    };

    // Check both channels across every splice and across partial output reads.
    const auto check_tone = [&](WsolaTimeScaler::Mode mode, std::size_t packets) {
        scaler.reset();
        std::size_t produced = 0;
        const auto read = [&](std::size_t count) {
            const auto chunk = scaler.take(count);
            for (std::size_t ch = 0; ch < channels; ++ch)
                for (std::size_t i = 0; i < chunk.frames(); ++i)
                {
                    const auto expected = std::sin(two_pi * freq_hz * (produced + i) / 48000.0 + 0.3 * ch);
                    check(std::abs(chunk.channel(ch)[i] - expected) < 1e-4,
                          "Time scaling preserves phase on both channels");
                }
            produced += chunk.frames();
        };
        for (std::size_t p = 0; p < packets; ++p)
        {
            scaler.push(fill_tone(p * packet), mode);
            if (p == 0 && mode == WsolaTimeScaler::Mode::Expand)
                read(127); // Leave an unaligned tail for the next append.
        }
        while (scaler.has_output())
            read(packet);
        return produced;
    };
    const auto compressed = check_tone(WsolaTimeScaler::Mode::Compress, 3);
    check(compressed > 0 && compressed < 3 * packet && (3 * packet - compressed) % 240 == 0,
          "Compress removes an integer multiple of the 200 Hz pitch period");
    const auto expanded = check_tone(WsolaTimeScaler::Mode::Expand, 2);
    check(expanded > 2 * packet && (expanded - 2 * packet) % 240 == 0,
          "Expand inserts an integer multiple of the 200 Hz pitch period");

    // Four short packets must be released on arrival, even when L + R cancels exactly.
    scaler.reset();
    for (std::size_t p = 0; p < 4; ++p)
    {
        auto block = fill_tone(p * 240).subblock(0, 240);
        for (std::size_t i = 0; i < block.frames(); ++i)
            block.channel(1)[i] = -block.channel(0)[i];
        scaler.push(block, WsolaTimeScaler::Mode::Expand);
        const auto chunk = scaler.take(960);
        check(chunk.frames() == (p == 3 ? 480 : 240), "Use history without withholding short packets");
        for (std::size_t i = 0; i < chunk.frames(); ++i)
        {
            const auto expected = std::sin(two_pi * i / 240.0);
            check(std::abs(chunk.channel(0)[i] - expected) < 1e-4 &&
                  std::abs(chunk.channel(1)[i] + expected) < 1e-4, "Keep anti-phase channels continuous");
        }
    }

    // A quiet step selects the 8 ms fallback lag, so a 5 ms packet blends entirely into silence.
    scaler.reset();
    const auto short_block = input.block(240);
    short_block.clear();
    for (int i = 0; i < 3; ++i)
    {
        scaler.push(short_block, WsolaTimeScaler::Mode::Expand);
        scaler.take(240);
    }
    constexpr float step = 1e-5f;
    std::fill_n(short_block.channel(0), 240, step);
    scaler.push(short_block, WsolaTimeScaler::Mode::Expand);
    const auto faded = scaler.take(960);
    check(faded.frames() == 240 + 384, "Expand the quiet step by 8 ms");
    check(std::abs(faded.channel(0)[0] + faded.channel(0)[239] - step) < step * 1e-6f,
          "Short overlap uses complementary endpoint weights");
    const auto legacy = short_block.subblock(0, 191);
    scaler.push(legacy, WsolaTimeScaler::Mode::Expand);
    const auto unchanged = scaler.take(960);
    check(unchanged.frames() == 191 && std::equal(legacy.channel(0), legacy.channel(0) + 191, unchanged.channel(0)),
          "Pass packets shorter than 4 ms through even with a full history");

    // Silence and residual flush stay finite and exact.
    scaler.reset();
    input.block(packet).clear();
    scaler.push(input.block(packet), WsolaTimeScaler::Mode::Compress);
    check(!scaler.has_output() && scaler.pending_input() == packet, "Buffer input until compress window fills");
    scaler.flush();
    check(scaler.pending_input() == 0 && scaler.pending_output() == packet, "Flush emits residual audio unmodified");
    const auto flushed = scaler.take(packet);
    check(flushed.frames() == packet && flushed.channel(0)[0] == 0.0f && !scaler.buffered_frames(),
          "Taking flushed silence drains WSOLA completely");
}

void network_rx_wsola_burst_recovery()
{
    asio::io_context io;
    udp::socket socket(io, udp::endpoint(udp::v4(), 0));
    TestCenter center("", 0, BlockPeriod::INR_10MS);
    const auto destination = configure_loopback(center);
    const auto rx = create_inet(center, 7, BandWidth::Full, 1);
    const auto sink = create_opull(center, {BandWidth::Full, 1, SampleFormat::S16LE});
    center.connect(rx, sink);
    center.start();

    std::array<std::uint8_t, net_header_size + 960> bytes{};
    for (std::size_t i = 0; i < 480; ++i)
    {
        const auto sample = static_cast<std::int16_t>(16000.0 * std::sin(two_pi * 200.0 * i / 48000.0));
        write_le(bytes.data() + net_header_size + 2 * i, static_cast<std::uint16_t>(sample));
    }
    std::uint32_t seq = 0;
    const auto send_packet = [&] {
        encode_net_header(bytes.data(), {5, 7, 1, BandWidth::Full, seq, 0, 1000u + 10u * seq, false});
        check(socket.send_to(asio::buffer(bytes), destination) == bytes.size(), "Send 10 ms PCM");
        ++seq;
    };

    const auto start = NetClock::now();
    for (int i = 0; i < 8; ++i)
    {
        if (i >= 2)
            std::this_thread::sleep_until(start + 10ms * (i - 1));
        send_packet();
    }
    wait_for([&] { return center_snapshot(center).find("\"phase\":\"playing\"") != std::string::npos; },
             "Start steady 10 ms stream");

    // 240 ms stall + burst raises adaptive target above 200 ms without rebuffering or overflowing.
    std::this_thread::sleep_for(240ms);
    for (int i = 0; i < 24; ++i)
        send_packet();
    wait_for([&] { return snapshot_number(center_snapshot(center), "target_ms") > 200.0; },
             "Adapt target above 200 ms after a 240 ms stall");
    const auto after_first = center_snapshot(center);
    check(snapshot_number(after_first, "rebuffer_count") == 0 &&
              snapshot_number(after_first, "overflow_drops") == 0,
          "Absorb 240 ms burst without rebuffering or overflow drops");
    const auto concealed_after_first = snapshot_number(after_first, "concealed_packets");

    // Second 180 ms stall is fully absorbed by the adapted target.
    std::this_thread::sleep_for(180ms);
    for (int i = 0; i < 18; ++i)
        send_packet();
    std::this_thread::sleep_for(30ms);
    const auto after_second = center_snapshot(center);
    check(snapshot_number(after_second, "concealed_packets") == concealed_after_first &&
              snapshot_number(after_second, "rebuffer_count") == 0 &&
              snapshot_number(after_second, "overflow_drops") == 0,
          "Second 180 ms burst causes zero new concealment, rebuffer, or overflow");

    // Push +120 ms of excess buffer (well below cap_ms), then resume steady 10 ms pacing.
    // WSOLA Compress must drain the excess back near target within ~1.5 s (vs ~20 s with ASRC alone).
    for (int i = 0; i < 12; ++i)
        send_packet();
    const auto paced_start = NetClock::now();
    bool converged = false;
    for (int i = 1; i <= 150; ++i)
    {
        std::this_thread::sleep_until(paced_start + 10ms * i);
        send_packet();
        std::array<std::uint8_t, 4096> drain{};
        io::pull(*center.graph, sink, drain.data(), drain.size() / 2);
        if (i >= 30 && i % 10 == 0)
        {
            const auto state = center_snapshot(center);
            if (snapshot_number(state, "wsola_compressions") > 0 &&
                std::abs(snapshot_number(state, "buffered_ms") - snapshot_number(state, "target_ms")) <= 30.0)
            {
                converged = true;
                break;
            }
        }
    }
    const auto final_state = center_snapshot(center);
    check(converged, "WSOLA Compress drains +120 ms excess buffer rapidly without waiting on ASRC");
    check(snapshot_number(final_state, "rebuffer_count") == 0 &&
              snapshot_number(final_state, "overflow_drops") == 0 &&
              snapshot_number(final_state, "underrun_frames") == 0,
          "WSOLA drains excess buffer cleanly with zero drops, rebuffers, or underruns");
}

void network_rx_delay_step_no_starvation()
{
    asio::io_context io;
    udp::socket socket(io, udp::endpoint(udp::v4(), 0));
    TestCenter center("", 0, BlockPeriod::INR_10MS);
    const auto destination = configure_loopback(center);
    const auto rx = create_inet(center, 7, BandWidth::Full, 1);
    const auto sink = create_opull(center, {BandWidth::Full, 1, SampleFormat::S16LE});
    center.connect(rx, sink);
    center.start();

    std::array<std::uint8_t, net_header_size + 960> bytes{};
    for (std::size_t i = net_header_size + 1; i < bytes.size(); i += 2)
        bytes[i] = 32;
    std::uint32_t seq = 0;
    const auto send_packet = [&] {
        encode_net_header(bytes.data(), {5, 7, 1, BandWidth::Full, seq, 0, 1000u + 10u * seq, false});
        check(socket.send_to(asio::buffer(bytes), destination) == bytes.size(), "Send 10 ms PCM");
        ++seq;
    };

    for (int i = 0; i < 5; ++i)
        send_packet();
    wait_for([&] { return center_snapshot(center).find("\"phase\":\"playing\"") != std::string::npos; },
             "Start playing before delay step");

    // Simulate a +200 ms sustained delay step: use Pending concealment, then resume
    // steady 10 ms packets without a burst. Audio must resume immediately instead of starving.
    std::this_thread::sleep_for(200ms);
    wait_for([&] {
        std::array<std::uint8_t, 4096> drain{};
        io::pull(*center.graph, sink, drain.data(), drain.size() / 2);
        return snapshot_number(center_snapshot(center), "concealed_packets") >= 5;
    }, "Accumulate pending concealment during delay step");

    const auto resumed_at = NetClock::now();
    bool audible = false;
    for (int i = 0; i < 20; ++i)
    {
        std::this_thread::sleep_until(resumed_at + 10ms * i);
        send_packet();
        audible |= saw_signal(center, sink, 1, false);
    }
    check(audible, "Steady packets after a sustained delay step resume audible output immediately");
    const auto state = center_snapshot(center);
    check(snapshot_number(state, "rebuffer_count") == 0 && snapshot_number(state, "overflow_drops") == 0,
          "Sustained delay step recovers without rebuffering or overflowing");
}

void network_rx_rate_recovery()
{
    // Drive the real graph reader and service deadlines with one virtual millisecond clock.
    const PortSpec spec{BandWidth::Full, 1, SampleFormat::F32P};
    const auto simulate = [&](unsigned packet_ms, unsigned engine_ms)
    {
        const auto period = static_cast<BlockPeriod>(engine_ms);
        NetRx rx(spec);
        rx.prepare(period);
        RxScratch scratch;
        scratch.prepare(rx.packet_capacity());
        SourceSession session({}, rx, scratch, 0, period, false);
        std::array<float, 960> normal{}, high{};
        const OBBlock outputs[]{{reinterpret_cast<std::uint8_t *>(normal.data()), spec, 48 * engine_ms},
                                {reinterpret_cast<std::uint8_t *>(high.data()), spec, 48 * engine_ms}};
        std::array<std::uint8_t, 1920> pcm{};
        for (unsigned i = 0; i < 48 * packet_ms; ++i)
        {
            const auto sample = static_cast<std::int16_t>(16000 * std::sin(two_pi * i / 240.0));
            write_le(pcm.data() + 2 * i, static_cast<std::uint16_t>(sample));
        }
        std::uint32_t seq = 0;
        std::uint64_t concealed = 0;
        for (unsigned t = 0; t <= 5200; ++t)
        {
            const auto now = NetTimePoint{} + 10s + t * 1ms;
            if (t % engine_ms == 3)
                rx.process({period, t / engine_ms, {}, {outputs, 2}, {}, {}, now});
            // First a permanent +200 ms step, then a 100 ms stall with catch-up.
            if (t % packet_ms == 0 && (t < 1000 || t >= 1200) && (t < 5000 || t >= 5100))
            {
                const auto count = t == 5100 ? 1 + 100 / packet_ms : 1;
                for (unsigned i = 0; i < count; ++i, ++seq)
                {
                    const AudioPacket packet{{5, 7, 1, BandWidth::Full, seq, 0, 1000 + seq * packet_ms, false},
                                             48 * packet_ms, {pcm.data(), 96 * packet_ms}};
                    check(session.receive(packet, now), "Accept each paced packet");
                }
            }
            if (t % net_poll_interval(period).count() == 0 || session.wakeup().deadline <= now)
                session.pump(now);
            if (t == 1500)
                concealed = session.snapshot().stats.concealed;
            if (t >= 4500 && t < 5000)
            {
                const auto state = session.snapshot();
                check(state.stats.expansions && state.target >= 200 &&
                      std::abs(state.jitter_buffer + state.playout_buffer - state.target) <= 30,
                      "Refill to within 30 ms of target and stay there before the next stall");
            }
        }
        const auto state = session.snapshot();
        check(concealed && state.stats.concealed == concealed && !state.underruns &&
              !state.stats.rebuffers && !state.stats.overflow, "Absorb the second stall without additional PLC");
    };
    for (const auto packet_ms : {5u, 10u, 20u})
        for (const auto engine_ms : {5u, 10u, 20u})
            simulate(packet_ms, engine_ms);
}

void network_rx_po_watermark()
{
    const PortSpec spec{BandWidth::Full, 1, SampleFormat::F32P};
    struct Expectation
    {
        BlockPeriod period;
        std::size_t frames;
        unsigned reads;
    };
    const Expectation cases[]{
        {BlockPeriod::INR_05MS, 672, 2},   // 2 reads over 7 ms + 4 ms margin
        {BlockPeriod::INR_10MS, 1152, 2},  // 2 reads over 11 ms + 4 ms margin
        {BlockPeriod::INR_20MS, 1152, 1},  // 1 read over 16 ms + 4 ms margin
    };
    for (const auto &item : cases)
    {
        NetRx node(spec);
        node.prepare(item.period);
        check(node.refill_frames() == item.frames, "Match the single PO watermark");
        check(node.packet_capacity() >= net_max_frames(BandWidth::Full),
              "Preserve full packet headroom above the PO watermark");
        auto &slot = node.slot(0);
        const auto block = max_block_frames(spec.bandwidth, item.period);
        Buffer audio;
        audio.resize(spec.channels, item.frames);
        check(slot.write(audio.block(item.frames)) == item.frames, "Fill PO to the watermark");
        slot.open(false, true);
        for (unsigned i = 0; i < item.reads; ++i)
            check(slot.read(audio.block(block)).frames == block, "Each budgeted read gets a full block");
        check(slot.available() == 192 && !slot.underrun_frames(), "Keep 4 ms spare after the budgeted reads");
    }
}

void network_rx_gap_early_plc()
{
    for (const auto period : {BlockPeriod::INR_05MS, BlockPeriod::INR_10MS, BlockPeriod::INR_20MS})
    {
        asio::io_context io;
        udp::socket socket(io, udp::endpoint(udp::v4(), 0));
        TestCenter center("", 0, period);
        const auto destination = configure_loopback(center);
        const auto rx = create_inet(center, 7, BandWidth::Full, 1);
        const auto sink = create_opull(center, {BandWidth::Full, 1, SampleFormat::S16LE});
        center.connect(rx, sink);
        center.start();

        std::array<std::uint8_t, net_header_size + 480> bytes{};
        const auto send = [&](std::uint32_t seq, std::uint8_t amp, bool eos) {
            for (std::size_t i = net_header_size + 1; i < bytes.size(); i += 2)
                bytes[i] = amp;
            encode_net_header(bytes.data(), {5, 7, 1, BandWidth::Full, seq, 0, 1000u + 5u * seq, false});
            const auto size = eos ? net_header_size : bytes.size();
            check(socket.send_to(asio::buffer(bytes.data(), size), destination) == size, "Send 5 ms PCM or EOS");
        };
        constexpr std::uint32_t gap = 12;
        constexpr std::uint32_t end = 22;
        for (std::uint32_t seq = 0; seq < gap; ++seq)
            send(seq, 0, false);
        wait_for([&] { return center_snapshot(center).find("\"phase\":\"playing\"") != std::string::npos; },
                 "Start playing before introducing a single-packet gap");

        // Drop a 5 ms packet and queue a run long enough to cover even the 20 ms graph block.
        for (std::uint32_t seq = gap + 1; seq < end; ++seq)
            send(seq, 32, false);
        send(end, 0, true);
        bool audible = false;
        std::string snapshot;
        wait_for([&] {
            audible |= saw_signal(center, sink, 1, false);
            snapshot = center_snapshot(center);
            return audible && snapshot.find("\"phase\":\"standby\"") != std::string::npos;
        }, "Conceal a gap, play the audio behind it and drain through EOS");
        if (snapshot_number(snapshot, "concealed_packets") != 1 || snapshot_number(snapshot, "underrun_frames") ||
            snapshot_number(snapshot, "rebuffer_count"))
            throw std::runtime_error("Unexpected playback after single-packet loss: " + snapshot);
    }
}

void network_rx_low_latency_steady()
{
    asio::io_context io;
    udp::socket socket(io, udp::endpoint(udp::v4(), 0));
    TestCenter center("", 0, BlockPeriod::INR_05MS);
    const auto destination = configure_loopback(center);
    const auto rx = create_inet(center, 7, BandWidth::Full, 1);
    const auto sink = create_opull(center, {BandWidth::Full, 1, SampleFormat::S16LE});
    center.connect(rx, sink);
    center.start();

    std::array<std::uint8_t, net_header_size + 480> bytes{};
    for (std::size_t i = net_header_size + 1; i < bytes.size(); i += 2)
        bytes[i] = 32;
    const auto send = [&](std::uint32_t seq, bool eos) {
        encode_net_header(bytes.data(), {5, 7, 1, BandWidth::Full, seq, 0, 1000u + 5u * seq, false});
        const auto size = eos ? net_header_size : bytes.size();
        check(socket.send_to(asio::buffer(bytes.data(), size), destination) == size, "Send 5 ms PCM or EOS");
    };

    const auto start = NetClock::now();
    constexpr std::uint32_t count = 120;
    constexpr std::uint32_t preroll = 3;
    double steady_buffered_ms = 0.0;
    bool sampled = false;
    for (std::uint32_t seq = 0; seq < count; ++seq)
    {
        if (seq >= preroll)
            std::this_thread::sleep_until(start + 5ms * (seq - preroll + 1));
        send(seq, false);
        if (seq == 80)
        {
            const auto mid = center_snapshot(center);
            if (mid.find("\"phase\":\"playing\"") != std::string::npos)
            {
                steady_buffered_ms = snapshot_number(mid, "buffered_ms");
                sampled = true;
            }
        }
    }
    send(count, true);

    bool audible = false;
    std::string snapshot;
    wait_for([&] {
        audible |= saw_signal(center, sink, 1, false);
        snapshot = center_snapshot(center);
        return audible && snapshot.find("\"phase\":\"standby\"") != std::string::npos;
    }, "Play steady 5 ms low-latency stream to standby");
    check(sampled && steady_buffered_ms < 20.0, "Keep low buffering in a steady 5 ms stream");
    if (snapshot.find("\"underrun_frames\":0") == std::string::npos ||
        snapshot.find("\"rebuffer_count\":0,") == std::string::npos)
        throw std::runtime_error("Unexpected underrun or rebuffer in steady 5 ms stream: " + snapshot);
}

void network_rx_pending_fade()
{
    asio::io_context io;
    udp::socket socket(io, udp::endpoint(udp::v4(), 0));
    TestCenter center("", 0, BlockPeriod::INR_20MS);
    const auto destination = configure_loopback(center);
    const auto rx = create_inet(center, 7, BandWidth::Full, 1);
    const auto sink = create_opull(center, {BandWidth::Full, 1, SampleFormat::F32LE});
    center.connect(rx, sink);
    center.start();

    constexpr std::size_t cycle = 48;
    static constexpr std::size_t frames = 960;
    std::array<std::uint8_t, net_header_size + frames * 2> bytes{};
    for (std::size_t frame = 0; frame < frames; ++frame)
    {
        const auto sample = static_cast<std::int16_t>(32767 * std::cos(two_pi * (frame % cycle) / cycle));
        write_le(bytes.data() + net_header_size + 2 * frame, static_cast<std::uint16_t>(sample));
    }
    const auto send = [&](std::uint32_t sequence, bool eos = false) {
        encode_net_header(bytes.data(), {5, 7, 1, BandWidth::Full, sequence, 0, 0, false});
        const auto size = eos ? net_header_size : bytes.size();
        check(socket.send_to(asio::buffer(bytes.data(), size), destination) == size, "Send PCM tone or EOS");
    };
    std::vector<float> captured;
    const auto collect = [&] {
        std::array<float, frames> audio;
        const auto count = io::pull(*center.graph, sink, audio.data(), audio.size());
        captured.insert(captured.end(), audio.begin(), audio.begin() + count);
    };
    for (std::uint32_t seq = 0; seq < 4; ++seq)
        send(seq);
    wait_for([&] {
        collect();
        const auto state = center_snapshot(center);
        return state.find("\"concealed_packets\":1,") != std::string::npos;
    }, "Conceal one empty PCM packet before it arrives");
    for (std::uint32_t seq = 4; seq < 8; ++seq)
        send(seq);
    send(8, true);
    wait_for([&] {
        collect();
        return center_snapshot(center).find("\"phase\":\"standby\"") != std::string::npos;
    }, "Play the original tone after the Pending fill and drain");
    collect();

    const auto first_tone = std::find_if(captured.begin(), captured.end(), [](float x) { return std::abs(x) > 0.9f; });
    check(first_tone != captured.end(), "Capture the full-scale tone before concealment");
    const auto quiet = [](float x) { return std::abs(x) < 0.005f; };
    const auto gap = std::search_n(first_tone, captured.end(), 2 * cycle, true,
                                   [&](float x, bool) { return quiet(x); });
    check(gap != captured.end(), "Concealment leaves a quiet interval");
    const auto recovery = std::find_if(gap, captured.end(), [](float x) { return std::abs(x) > 0.03f; });
    check(captured.end() - recovery >= 5 * cycle, "Capture at least 5 ms of the recovered tone");
    const auto peak = [](std::vector<float>::const_iterator first, std::vector<float>::const_iterator last) {
        float maximum = 0.0f;
        for (; first != last; ++first)
            maximum = std::max(maximum, std::abs(*first));
        return maximum;
    };
    const auto first_peak = peak(recovery, recovery + cycle);
    const auto second_peak = peak(recovery + cycle, recovery + 2 * cycle);
    const auto final_peak = peak(recovery + 4 * cycle, recovery + 5 * cycle);
    if (first_peak >= 0.5f || second_peak <= first_peak || second_peak >= 0.85f || final_peak <= 0.9f)
        throw std::runtime_error("Unexpected Pending recovery envelope: " + std::to_string(first_peak) + ", " +
                                 std::to_string(second_peak) + ", " + std::to_string(final_peak));
}

void network_rx_steady_jitter()
{
    for (const auto period : {BlockPeriod::INR_10MS, BlockPeriod::INR_20MS})
    {
        asio::io_context io;
        udp::socket socket(io, udp::endpoint(udp::v4(), 0));
        TestCenter center("", 0, period);
        const auto destination = configure_loopback(center);
        const auto rx = create_inet(center, 7, BandWidth::Full, 1);
        const auto sink = create_opull(center, {BandWidth::Full, 1, SampleFormat::S16LE});
        center.connect(rx[1], sink);
        center.start();

        std::array<std::uint8_t, net_header_size + 480> bytes{};
        for (std::size_t i = net_header_size + 1; i < bytes.size(); i += 2)
            bytes[i] = 32;
        const auto start = NetClock::now();
        const auto send = [&](std::uint32_t seq, bool eos) {
            encode_net_header(bytes.data(), {5, 7, 1, BandWidth::Full, seq, 0, 1000u + 5u * seq, true});
            const auto size = eos ? net_header_size : bytes.size();
            check(socket.send_to(asio::buffer(bytes.data(), size), destination) == size, "Send high-priority PCM or EOS");
        };
        constexpr std::uint32_t count = 400;
        constexpr std::uint32_t preroll = 12;
        for (std::uint32_t seq = 0; seq < count; ++seq)
        {
            // Let this socket test focus on EOS even when the host delays the sending thread.
            if (seq >= preroll)
            {
                const auto jitter = seq % 2 ? 500us : 0us;
                std::this_thread::sleep_until(start + 5ms * (seq - preroll + 1) + jitter);
            }
            send(seq, false);
        }
        send(count, true);
        bool audible = false;
        std::string snapshot;
        wait_for([&] {
            audible |= saw_signal(center, sink, 1, false);
            snapshot = center_snapshot(center);
            return audible && snapshot.find("\"phase\":\"standby\"") != std::string::npos;
        }, "Play and drain two seconds of high-priority audio after EOS");
        if (snapshot.find("\"concealed_packets\":0,") == std::string::npos ||
            snapshot.find("\"underrun_frames\":0") == std::string::npos ||
            snapshot.find("\"rebuffer_count\":0,") == std::string::npos)
            throw std::runtime_error("Unexpected playback damage after EOS: " + snapshot);
    }
}

void network_mute_window()
{
    asio::io_context io;
    udp::socket socket(io, udp::endpoint(udp::v4(), 0));
    TestCenter center("", 0, BlockPeriod::INR_10MS);
    const auto destination = configure_loopback(center);
    const auto rx = create_inet(center, 7);
    const auto sink = create_opull(center, {BandWidth::Full, 2, SampleFormat::S16LE});
    const NetSourceId source{"0.0.0.0", "127.0.0.1", 5};
    center.connect(rx[1], sink);
    center.start();

    std::array<std::uint8_t, net_header_size + 960> bytes{};
    const auto send = [&](std::uint32_t seq) {
        const auto timestamp =
            std::chrono::duration_cast<std::chrono::milliseconds>(NetClock::now().time_since_epoch()).count();
        encode_net_header(bytes.data(), {5, 7, 2, BandWidth::Full, seq, 0, static_cast<std::uint64_t>(timestamp), true});
        check(socket.send_to(asio::buffer(bytes), destination) == bytes.size(), "Send test PCM");
    };
    send(0);
    send(1);
    send(2);
    wait_for([&] { return center_snapshot(center).find("\"phase\":\"playing\"") != std::string::npos; },
             "Start a live high-priority source");
    check_status(set_net_muted(center, rx, source, true));
    check(center_snapshot(center).find("\"mute_rules\":[{\"session_ip\":\"0.0.0.0\",\"gateway_ip\":\"127.0.0.1\",\"send_token\":5}]") !=
              std::string::npos,
          "A literal zero address is reported as an exact selector");

    for (std::size_t i = net_header_size + 1; i < bytes.size(); i += 2)
        bytes[i] = 32;
    send(3);
    wait_for([&] { return center_snapshot(center).find("\"jitter_buffer_ms\":5,") != std::string::npos; },
             "Receive one packet while muted");
    check_status(set_net_muted(center, rx, source, true));
    check(center_snapshot(center).find("\"buffered_ms\":5,\"jitter_buffer_ms\":5,\"playout_buffer_ms\":0") != std::string::npos,
          "Repeating the mute rule preserves the buffered packet");
    const NetSourceId wildcard{"", "", 5};
    check_status(set_net_muted(center, rx, wildcard, true));
    check_status(set_net_muted(center, rx, source, false));
    check(center_snapshot(center).find("\"muted\":true") != std::string::npos,
          "Removing the exact rule keeps the matching wildcard mute in effect");
    check_status(set_net_muted(center, rx, wildcard, false));
    check(center_snapshot(center).find("\"phase\":\"priming\"") != std::string::npos,
          "One 5 ms packet is insufficient to unmute a 10 ms graph");
    check_status(set_net_muted(center, rx, source, true));

    for (std::uint32_t seq = 4; seq < 14; ++seq)
        send(seq);
    bytes[3] = 0;
    check(socket.send_to(asio::buffer(bytes), destination) == bytes.size(), "Send an invalid header after the burst");
    wait_for([&] { return center_snapshot(center).find("\"dropped_invalid_packets\":1") != std::string::npos; },
             "Process the burst while the source is muted");
    check(center_snapshot(center).find("\"overflow_drops\":0") != std::string::npos,
          "Muted trimming leaves the overflow counter clear");
    check(!saw_signal(center, sink, 2, false), "The muted high-priority source stays silent");

    check_status(set_net_muted(center, rx, source, false));
    check(center_snapshot(center).find("\"phase\":\"playing\"") != std::string::npos,
          "Unmute resumes the buffered source inside the control command");
    constexpr std::size_t block_frames = 480;
    std::array<std::uint8_t, block_frames * 4> block{};
    wait_for([&] {
        if (io::pull(*center.graph, sink, block.data(), block_frames) != block_frames)
            return false;
        return std::any_of(block.begin(), block.end(), [](std::uint8_t byte) { return byte != 0; });
    }, "Play buffered PCM without another UDP packet");
    for (std::size_t frame = block_frames / 2; frame < block_frames; ++frame)
        check(block[frame * 4 + 1] > 8 && block[frame * 4 + 3] > 8,
              "The first audible block has PCM beyond the first 5 ms");
}

void network_standby_lru()
{
    asio::io_context io;
    udp::socket socket(io, udp::endpoint(udp::v4(), 0));
    TestCenter center("", 0, BlockPeriod::INR_10MS);
    const auto destination = configure_loopback(center);
    const auto rx = create_inet(center, 7, BandWidth::Full, 1);
    const auto sink = create_opull(center, {BandWidth::Full, 1, SampleFormat::S16LE});
    center.connect(rx, sink);
    center.start();

    std::array<std::uint8_t, net_header_size + 192> bytes{};
    const auto send = [&](std::uint8_t token, std::uint32_t sequence) {
        encode_net_header(bytes.data(), {token, 7, 1, BandWidth::Full, sequence, 0, 0, false});
        check(socket.send_to(asio::buffer(bytes), destination) == bytes.size(), "Send a short packet");
    };
    for (std::uint8_t token = 0; token < NetRx::slot_count; ++token)
        send(token, 0);
    send(0, 1);
    wait_for([&] { return center_snapshot(center).find("\"jitter_buffer_ms\":4,") != std::string::npos; },
             "Update slot zero after the other seven sources arrive");
    wait_for([&] {
        const auto state = center_snapshot(center);
        return state.find("\"send_token\":7,") != std::string::npos &&
               state.find("\"phase\":\"priming\"") == std::string::npos;
    }, "All eight sources enter standby after receiving a more recent packet in slot zero");
    send(static_cast<std::uint8_t>(NetRx::slot_count), 0);
    wait_for([&] {
        const auto state = center_snapshot(center);
        return state.find("\"send_token\":8,") != std::string::npos &&
               state.find("\"send_token\":0,") != std::string::npos &&
               state.find("\"send_token\":1,") == std::string::npos;
    }, "Recycle the least recently active standby source");
    const auto before = journal_json(center.journal);
    check(before.find("connected session_ip=0.0.0.0 gateway_ip=127.0.0.1 send_token=8") != std::string::npos,
          "Journal records the newly admitted source");
    std::this_thread::sleep_for(net_idle_timeout);
    wait_for([&] {
        return journal_json(center.journal).find("\"code\":\"TIMEOUT\",\"detail\":\"idle_timeout") != std::string::npos;
    }, "Journal records silent session reclamation with TIMEOUT status code");
}

void network_legacy_receive()
{
    asio::io_context io;
    udp::socket socket(io, udp::endpoint(udp::v4(), 0));
    TestCenter center("", 0, BlockPeriod::INR_10MS);
    const auto destination = configure_loopback(center);
    const auto rx = create_inet(center, 17, BandWidth::Full, 1);
    const auto sink = create_opull(center, {BandWidth::Full, 1, SampleFormat::S16LE});
    center.connect(rx, sink);
    center.start();

    // Use directly populated wire bytes to exercise compatibility independently of the encoder.
    std::vector<std::uint8_t> bytes(net_header_size + 960 * 4, 0);
    bytes[0] = 0xB3;
    bytes[1] = 3;
    bytes[2] = 17;
    bytes[3] = 2;
    bytes[4] = 0x80;
    bytes[5] = 0xBB;
    for (std::size_t i = net_header_size + 1; i < bytes.size(); i += 2)
        bytes[i] = 32;
    const auto send = [&](std::uint32_t sequence, std::uint64_t timestamp) {
        write_le(bytes.data() + 8, sequence);
        write_le(bytes.data() + 16, timestamp);
        check(socket.send_to(asio::buffer(bytes), destination) == bytes.size(), "Send legacy UDP packet");
    };

    send(100, 1000);
    wait_for([&] { return saw_signal(center, sink, 1, false); }, "Legacy 20 ms stereo packet mixes down to mono");
    bytes.resize(net_header_size + 961 * 4);
    send(101, 1020);
    wait_for([&] { return snapshot_number(center_snapshot(center), "dropped_invalid_packets") == 1; },
             "Count oversized PCM as invalid");
#ifdef AEREBORN_TEST_OPUS
    constexpr auto rejected_field = "\"dropped_invalid_packets\":2";
#else
    constexpr auto rejected_field = "\"dropped_unsupported_codec\":1";
#endif
    bytes.resize(net_header_size + 1);
    bytes[0] = 0xB1;
    bytes[net_header_size] = 0x10;
    send(101, 1020);
    wait_for([&] { return center_snapshot(center).find(rejected_field) != std::string::npos; },
             "Rejected packets are counted");

    // Same SourceKey changes to 16 kHz mono. The receiver must replace its DSP and queue geometry.
    bytes.resize(net_header_size + 640);
    bytes[0] = 0xB7;
    bytes[3] = 1;
    bytes[4] = 0x80;
    bytes[5] = 0x3E;
    for (std::size_t i = net_header_size + 1; i < bytes.size(); i += 2)
        bytes[i] = 32;
    send(101, 1020);
    wait_for([&] {
        return center_snapshot(center).find("\"rate\":16000,\"channels\":1") != std::string::npos;
    }, "Detect format change on the same remote sender");
    wait_for([&] { return saw_signal(center, sink, 1, false); }, "Legacy 16 kHz mono format plays at 48 kHz");

    wait_for([&] { return center_snapshot(center).find("\"phase\":\"standby\"") != std::string::npos; },
             "Pause after the legacy sender stops");
    send(0, 2000);
    wait_for([&] {
        return center_snapshot(center).find("\"phase\":\"playing\"") != std::string::npos &&
               saw_signal(center, sink, 1, false);
    }, "Legacy sender restarts with sequence zero");
}

#ifdef AEREBORN_TEST_OPUS

float opus_test_sample(std::size_t frame, std::size_t channel, BandWidth bandwidth)
{
    const auto t = static_cast<double>(frame) / static_cast<unsigned>(bandwidth);
    return static_cast<float>((0.65 + 0.35 * std::sin(two_pi * 11 * t)) *
        (0.4 * std::sin(two_pi * 190 * t + 0.25 * channel) + 0.13 * std::sin(two_pi * 380 * t)));
}

std::vector<std::uint8_t> opus_payload(NetEncoder &encoder, BandWidth bandwidth, std::size_t channels,
                                       std::size_t frames, std::size_t offset)
{
    Buffer input;
    input.resize(channels, frames);
    const auto samples = input.block(frames);
    for (std::size_t ch = 0; ch < channels; ++ch)
        for (std::size_t frame = 0; frame < frames; ++frame)
            samples.channel(ch)[frame] = opus_test_sample(offset + frame, ch, bandwidth);
    std::vector<std::uint8_t> payload(net_max_tx_bytes - net_header_size);
    const auto bytes = encoder.encode(samples, {payload.data(), payload.size()});
    check(bytes > 0, "Encode an Opus payload");
    payload.resize(bytes);
    return payload;
}

void check_opus_recovery(std::size_t channels, std::size_t frames)
{
    NetEncoder encoder(NetCodec::Opus, {BandWidth::Full, channels, SampleFormat::F32P});
    NetDecoder fec(NetCodec::Opus, BandWidth::Full, channels);
    NetDecoder plc(NetCodec::Opus, BandWidth::Full, channels);
    NetDecoder pending(NetCodec::Opus, BandWidth::Full, channels);
    Buffer first, second, third;
    first.resize(channels, frames);
    second.resize(channels, frames);
    third.resize(channels, frames);
    const auto same_audio = [&](IFBlock a, IFBlock b) {
        for (std::size_t ch = 0; ch < channels; ++ch)
            if (!std::equal(a.channel(ch), a.channel(ch) + frames, b.channel(ch)))
                return false;
        return true;
    };
    bool recovered = false;
    for (unsigned seq = 0; seq < 30; ++seq)
    {
        const auto payload = opus_payload(encoder, BandWidth::Full, channels, frames, seq * frames);
        const View<const std::uint8_t> data{payload.data(), payload.size()};
        if (seq % 5 == 2 || seq % 5 == 3)
            continue;
        if (seq % 5 == 1)
            check(pending.conceal(125, {}, third.block(frames), NetDecoder::Loss::Pending) == 125,
                  "Fill only the requested frames while waiting for a late packet");
        if (seq % 5 == 4)
        {
            // The first loss has no usable lookahead. A failed FEC call must produce the same PLC.
            const std::uint8_t truncated[] = {0x03};
            check(fec.conceal(frames, {}, first.block(frames)) == frames &&
                  plc.conceal(frames, {}, second.block(frames)) == frames &&
                  pending.conceal(frames, {truncated, sizeof(truncated)}, third.block(frames)) == frames &&
                  same_audio(first.block(frames), third.block(frames)), "Fall back to PLC after invalid FEC");
            check(pending.conceal(125, {}, third.block(frames), NetDecoder::Loss::Pending) == 125,
                  "Fill an imminent graph read before confirming the next lost packet");
            check(fec.conceal(frames, data, first.block(frames)) == frames &&
                  plc.conceal(frames, {}, second.block(frames)) == frames &&
                  pending.conceal(frames, data, third.block(frames)) == frames, "Conceal the next loss with lookahead");
            recovered |= !same_audio(first.block(frames), second.block(frames));
            check(same_audio(first.block(frames), third.block(frames)), "Pending loss preserves Opus state for FEC");
        }
        check(fec.decode(data, first.block(frames)) == frames &&
              plc.decode(data, second.block(frames)) == frames &&
              pending.decode(data, third.block(frames)) == frames &&
              same_audio(first.block(frames), third.block(frames)), "Decode late and lookahead packets in order");
    }
    check(recovered, "48 kHz Opus sends recoverable FEC");
}

void network_opus_codec()
{
    for (const auto bandwidth : {BandWidth::Narrow, BandWidth::Wide, BandWidth::SemiSuperWide, BandWidth::Full})
        for (const auto channels : {1u, 2u})
        {
            NetEncoder encoder(NetCodec::Opus, {bandwidth, channels, SampleFormat::F32P});
            NetDecoder decoder(NetCodec::Opus, bandwidth, channels);
            const auto frames = max_block_frames(bandwidth, BlockPeriod::INR_10MS);
            const auto payload = opus_payload(encoder, bandwidth, channels, frames, 0);
            const View<const std::uint8_t> data{payload.data(), payload.size()};
            std::size_t parsed = 0;
            check(NetDecoder::inspect_payload(NetCodec::Opus, bandwidth, channels, data, parsed) == ParseResult::Audio &&
                  parsed == frames, "Inspect the exact Opus frame count at each supported rate");
            Buffer audio;
            audio.resize(channels, frames);
            check(decoder.decode(data, audio.block(frames)) == frames, "Decode Opus at the sender's native rate");
            check(decoder.conceal(1, {}, audio.block(frames)) == frames / 4, "Round Opus PLC to 2.5 ms");
            const auto step = frames / 4;
            check(decoder.conceal(step + 1, {}, audio.block(step + 1)) == step,
                  "Clamp Opus PLC alignment to the caller's output capacity");
            check(decoder.conceal(step - 1, {}, audio.block(step - 1)) == step - 1,
                  "Fall back to fade when output capacity is below one Opus 2.5 ms step");
        }

    for (const auto channels : {1u, 2u})
        for (const auto frames : {480u, 960u})
            check_opus_recovery(channels, frames);
}

class OpusTestSource : public NodeT<0, 1>
{
  public:
    explicit OpusTestSource(std::size_t frames)
        : NodeT({}, {PortSpec{BandWidth::Full, 2, SampleFormat::F32P}}), remaining_(frames) {}

    void process(const ProcessContext &context) noexcept override
    {
        if (!remaining_)
        {
            context.silence_output(0);
            return;
        }
        const auto out = context.outputs[0].f32p_view();
        const auto start = frame_position(BandWidth::Full, context.block_period, context.tick_position);
        for (std::size_t ch = 0; ch < out.channels(); ++ch)
            for (std::size_t frame = 0; frame < out.frames(); ++frame)
                out.channel(ch)[frame] = opus_test_sample(start + frame, ch, BandWidth::Full);
        remaining_ -= out.frames();
    }

  private:
    std::size_t remaining_;
};

void network_opus_tx()
{
    for (const auto period : {BlockPeriod::INR_05MS, BlockPeriod::INR_10MS, BlockPeriod::INR_20MS})
    {
        asio::io_context io;
        udp::socket socket(io, udp::endpoint(udp::v4(), 0));
        socket.non_blocking(true);
        TestCenter center("", 0, period);
        const auto endpoint = configure_loopback(center);
        const bool accumulate = period < BlockPeriod::INR_10MS;
        const auto block = max_block_frames(BandWidth::Full, period);
        const auto packet_frames = period <= BlockPeriod::INR_10MS ? 480u : 960u;
        const auto input_frames = accumulate ? packet_frames + block : block;
        const auto packets = (input_frames + packet_frames - 1) / packet_frames;
        const auto source = add_test_node<OpusTestSource>(center, input_frames);
        const auto tx = create_onet(center, 14, BandWidth::Full, 2, NetCodec::Opus);
        const auto rx = create_inet(center, 21, BandWidth::Full, 1);
        const auto sink = create_opull(center, {BandWidth::Full, 1, SampleFormat::S16LE});
        center.connect(source, tx);
        center.connect(rx[1], sink);
        check_status(set_net_priority(center, tx, true));
        check_status(add_net_destination(center, tx, {"127.0.0.1", socket.local_endpoint().port(), 21}));
        check_status(add_net_destination(center, tx, {"127.0.0.1", endpoint.port(), 21}));
        center.start();

        bool audible = false;
        for (std::uint32_t seq = 0; seq <= packets; ++seq)
        {
            udp::endpoint peer;
            std::array<std::uint8_t, net_max_tx_bytes> bytes{};
            std::size_t size = 0;
            wait_for([&] {
                // The EOS grace period exceeds the pull queue's capacity. Drain it during packet capture.
                audible |= saw_signal(center, sink, 1, false);
                asio::error_code error;
                size = socket.receive_from(asio::buffer(bytes), peer, 0, error);
                check(!error || error == asio::error::would_block || error == asio::error::try_again,
                      "Receive an Opus datagram");
                return size != 0;
            }, "Packetize each engine period and flush any partial tail");
            AudioPacket packet;
            const bool eos = seq == packets;
            check(parse_net_packet({bytes.data(), size}, packet) == (eos ? ParseResult::Eos : ParseResult::Audio) &&
                  packet.frames == (eos ? 0u : packet_frames), "Read the expected packet period or header-only EOS");
            check(bytes[0] == 0xB9 && packet.header.sequence == seq && packet.header.recv_token == 21 &&
                  packet.header.codec == NetCodec::Opus && peer == endpoint && (!eos || size == net_header_size),
                  "Emit the legacy Opus wire header from the configured socket");
        }
        wait_for([&] {
            audible |= saw_signal(center, sink, 1, false);
            const auto state = center_snapshot(center);
            return audible && state.find("\"phase\":\"standby\"") != std::string::npos;
        }, "Play the Opus packets through the receiver and drain EOS");
        check(snapshot_number(center_snapshot(center), "overflow") == 0, "Keep the sender ring within capacity");
    }
}

void network_opus_receive()
{
    asio::io_context io;
    udp::socket socket(io, udp::endpoint(udp::v4(), 0));
    TestCenter center("", 0, BlockPeriod::INR_10MS);
    const auto destination = configure_loopback(center);
    const auto rx = create_inet(center, 17, BandWidth::Full, 1);
    const PortSpec spec{BandWidth::Full, 1, SampleFormat::S16LE};
    const auto normal = create_opull(center, spec);
    const auto high = create_opull(center, spec);
    center.connect(rx[0], normal);
    center.connect(rx[1], high);
    center.start();

    const auto send = [&](std::uint8_t magic, std::uint8_t token, std::uint32_t seq, View<const std::uint8_t> payload) {
        std::vector<std::uint8_t> bytes(net_header_size + payload.size(), 0);
        bytes[0] = magic;
        bytes[1] = token;
        bytes[2] = 17;
        bytes[3] = 1;
        write_le<std::uint32_t>(bytes.data() + 4, 48000);
        write_le(bytes.data() + 8, seq);
        write_le<std::uint64_t>(bytes.data() + 16, 1000 + 20 * seq);
        if (!payload.empty())
            std::copy(payload.begin(), payload.end(), bytes.begin() + net_header_size);
        check(socket.send_to(asio::buffer(bytes), destination) == bytes.size(), "Send legacy wire bytes");
    };
    std::vector<std::uint8_t> pcm(960 * 2);
    for (std::size_t i = 1; i < pcm.size(); i += 2)
        pcm[i] = 32;
    send(0xB7, 1, 0, {pcm.data(), pcm.size()});
    send(0xB7, 1, 1, {pcm.data(), pcm.size()});
    NetEncoder encoder(NetCodec::Opus, {BandWidth::Full, 1, SampleFormat::F32P});
    const auto send_opus = [&](std::uint8_t magic, std::uint8_t token, std::uint32_t seq) {
        const auto payload = opus_payload(encoder, BandWidth::Full, 1, 960, seq * 960);
        send(magic, token, seq, {payload.data(), payload.size()});
    };
    send_opus(0xB9, 2, 0);
    send_opus(0xB9, 2, 1);
    bool normal_signal = false, high_signal = false;
    wait_for([&] {
        normal_signal |= saw_signal(center, normal, 1, false);
        high_signal |= saw_signal(center, high, 1, false);
        const auto state = center_snapshot(center);
        return normal_signal && high_signal && state.find("\"codec\":\"pcm\"") != std::string::npos &&
               state.find("\"codec\":\"opus\"") != std::string::npos;
    }, "Mixed PCM and Opus sources use their respective priority outputs");

    encoder.reset();
    send_opus(0xB1, 1, 2);
    send(0xB7, 1, 4, {}); // EOS from the previous format.
    send_opus(0xB5, 1, 3);
    wait_for([&] {
        const auto state = center_snapshot(center);
        return state.find("\"codec\":\"pcm\"") == std::string::npos && saw_signal(center, normal, 1, false);
    }, "Switch the same sender to low/normal Opus while playing");
    wait_for([&] {
        const auto state = center_snapshot(center);
        const auto standby = state.find("\"phase\":\"standby\"");
        return standby != std::string::npos && state.find("\"phase\":\"standby\"", standby + 1) != std::string::npos;
    }, "Both legacy Opus sources time out without EOS");
}

void network_opus_loss()
{
    for (const auto period : {BlockPeriod::INR_10MS, BlockPeriod::INR_20MS})
    {
        asio::io_context io;
        udp::socket socket(io, udp::endpoint(udp::v4(), 0));
        TestCenter center("", 0, period);
        const auto destination = configure_loopback(center);
        const auto rx = create_inet(center, 7, BandWidth::Full, 2);
        const auto sink = create_opull(center, {BandWidth::Full, 2, SampleFormat::S16LE});
        center.connect(rx[0], sink);
        center.start();

        NetEncoder encoder(NetCodec::Opus, {BandWidth::Full, 2, SampleFormat::F32P});
        const auto frames = max_block_frames(BandWidth::Full, period);
        const auto packet_ms = static_cast<std::uint32_t>(period);
        std::array<std::uint8_t, net_max_tx_bytes> bytes{};
        const auto send = [&](std::uint32_t seq, const std::vector<std::uint8_t> &payload, std::uint8_t token = 5) {
            encode_net_header(bytes.data(), {token, 7, 2, BandWidth::Full, seq, 0, 1000 + packet_ms * seq,
                                             false, NetCodec::Opus});
            std::copy(payload.begin(), payload.end(), bytes.begin() + net_header_size);
            const auto size = net_header_size + payload.size();
            check(socket.send_to(asio::buffer(bytes.data(), size), destination) == size, "Send Opus loss fixture");
        };
        for (std::uint32_t seq = 0; seq < 8; ++seq)
        {
            if (seq == 3)
                std::this_thread::sleep_for(std::chrono::milliseconds(packet_ms));
            const auto payload = opus_payload(encoder, BandWidth::Full, 2, frames, seq * frames);
            if (seq != 3 && seq != 4 && seq != 6)
                send(seq, payload);
        }
        send(8, {});
        bool audible = false;
        std::string state;
        wait_for([&] {
            audible |= saw_signal(center, sink, 2, false);
            state = center_snapshot(center);
            return audible && state.find("\"phase\":\"standby\"") != std::string::npos;
        }, "Play a continuous Opus stream across single and consecutive packet losses");
        check(snapshot_number(state, "concealed_packets") == 3 && snapshot_number(state, "rebuffer_count") == 0 &&
              snapshot_number(state, "overflow_drops") == 0 && snapshot_number(state, "underrun_frames") == 0,
              "Conceal the three holes in order and drain without rebuffering");

        // Use a repeatable 8.3% pattern of isolated losses on a paced stream.
        constexpr std::uint32_t count = 60;
        constexpr std::uint32_t first = 100;
        constexpr std::size_t loss_count = 5;
        std::minstd_rand random(packet_ms);
        std::uniform_int_distribution<std::uint32_t> choose(6, count - 7);
        std::array<bool, count> losses{};
        for (std::size_t selected = 0; selected < loss_count;)
        {
            const auto seq = choose(random);
            if (!losses[seq - 1] && !losses[seq] && !losses[seq + 1])
            {
                losses[seq] = true;
                ++selected;
            }
        }
        encoder.reset();
        double peak_buffered = 0;
        const auto start = NetClock::now();
        for (std::uint32_t seq = 0; seq < count; ++seq)
        {
            if (seq > 4)
                std::this_thread::sleep_until(start + std::chrono::milliseconds((seq - 4) * packet_ms));
            const auto payload = opus_payload(encoder, BandWidth::Full, 2, frames, seq * frames);
            if (!losses[seq])
                send(first + seq, payload);
            saw_signal(center, sink, 2, false);
            if (seq >= 10 && seq % 5 == 0)
                peak_buffered = std::max(peak_buffered, snapshot_number(center_snapshot(center), "buffered_ms"));
        }
        send(first + count, {});
        wait_for([&] {
            saw_signal(center, sink, 2, false);
            state = center_snapshot(center);
            return state.find("\"phase\":\"standby\"") != std::string::npos;
        }, "Drain the paced stream after isolated packet losses");
        check(snapshot_number(state, "concealed_packets") >= 3 + loss_count &&
              snapshot_number(state, "rebuffer_count") == 0 && snapshot_number(state, "overflow_drops") == 0 &&
              peak_buffered < 6 * packet_ms, "Keep playout buffering bounded during sustained packet loss");

        // Use a fresh source so the paced loss test's jitter estimate does not set its startup target.
        const auto late_snapshot = [&] {
            const auto snapshot = center_snapshot(center);
            const auto source = snapshot.find("\"send_token\":6,");
            return source == std::string::npos ? std::string{} : snapshot.substr(source);
        };
        encoder.reset();
        for (std::uint32_t seq = 0; seq < 3; ++seq)
            send(seq, opus_payload(encoder, BandWidth::Full, 2, frames, seq * frames), 6);
        wait_for([&] {
            saw_signal(center, sink, 2, false);
            state = late_snapshot();
            return !state.empty() && snapshot_number(state, "concealed_packets") > 0;
        }, "Wait for the empty queue to supply an early fill");
        for (std::uint32_t seq = 3; seq < 6; ++seq)
            send(seq, opus_payload(encoder, BandWidth::Full, 2, frames, seq * frames), 6);
        send(6, {}, 6);
        wait_for([&] {
            saw_signal(center, sink, 2, false);
            state = late_snapshot();
            return state.find("\"phase\":\"standby\"") != std::string::npos;
        }, "Drain the late packets after the early fill");
        check(snapshot_number(state, "rebuffer_count") == 0 && snapshot_number(state, "overflow_drops") == 0,
              "Resume a late Opus stream without rebuffering or overflowing");
    }
}

#endif
} // namespace

int main(int argc, char **argv)
{
    return run_tests(argc, argv, {{"network_protocol", network_protocol},
                                  {"network_jitter", network_jitter},
                                  {"network_jitter_histogram", network_jitter_histogram},
                                  {"network_jitter_skew_and_discontinuities", network_jitter_skew_and_discontinuities},
                                  {"network_jitter_ols_accuracy", network_jitter_ols_accuracy},
                                  {"network_jitter_ols_route_steps", network_jitter_ols_route_steps},
                                  {"network_jitter_ols_timing_break", network_jitter_ols_timing_break},
                                  {"network_jitter_ols_temperature_drift", network_jitter_ols_temperature_drift},
                                  {"network_jitter_reordering", network_jitter_reordering},
                                  {"network_jitter_decay", network_jitter_decay},
                                  {"network_clock_drift", network_clock_drift},
                                  {"network_loopback", network_loopback},
                                  {"network_shared_rx_scratch", network_shared_rx_scratch},
                                  {"network_tx_periods", network_tx_periods},
                                  {"network_tx_pacing", network_tx_pacing},
                                  {"network_tx_grid_lock", network_tx_grid_lock},
                                  {"network_tx_eos", network_tx_eos},
                                  {"network_rx_eos", network_rx_eos},
                                  {"network_eos_priority", network_eos_priority},
                                  {"network_rx_periodic_refill", network_rx_periodic_refill},
                                  {"network_rx_rate_recovery", network_rx_rate_recovery},
                                  {"network_rx_po_watermark", network_rx_po_watermark},
                                  {"network_rx_priority_change", network_rx_priority_change},
                                  {"network_rx_deadline", network_rx_deadline},
                                  {"network_rx_gap_early_plc", network_rx_gap_early_plc},
                                  {"network_rx_low_latency_steady", network_rx_low_latency_steady},
                                  {"network_rx_pending_fade", network_rx_pending_fade},
                                  {"network_rx_steady_jitter", network_rx_steady_jitter},
                                  {"network_rx_window_recovery", network_rx_window_recovery},
                                  {"network_rx_overflow", network_rx_overflow},
                                  {"network_wsola_time_scaler", network_wsola_time_scaler},
                                  {"network_rx_wsola_burst_recovery", network_rx_wsola_burst_recovery},
                                  {"network_rx_delay_step_no_starvation", network_rx_delay_step_no_starvation},
                                  {"network_mute_window", network_mute_window},
                                  {"network_standby_lru", network_standby_lru},
                                  {"network_legacy_receive", network_legacy_receive},
#ifdef AEREBORN_TEST_OPUS
                                  {"network_opus_codec", network_opus_codec},
                                  {"network_opus_tx", network_opus_tx},
                                  {"network_opus_receive", network_opus_receive},
                                  {"network_opus_loss", network_opus_loss},
#endif
                                 });
}
