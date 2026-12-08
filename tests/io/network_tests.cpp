#include "audio_plugins.h"
#include "tests/support/test_center.h"
#include "app/net_service.h"
#include "net/jitter_buffer.h"
#include "core/sinc_resampler.h"
#include "plugins/mixer.h"
#include "plugins/net_node.h"
#include "tests/support/audio_fixture.h"
#include "tests/support/test_harness.h"
#include <asio/io_context.hpp>
#include <asio/ip/udp.hpp>
#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <string>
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

udp::endpoint configure_loopback(AudioCenter &center)
{
    const auto port = configure_network(center, 0, "127.0.0.1");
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
    check(parse_net_packet({legacy.data(), legacy.size()}, packet) == ParseResult::Pcm, "Decode legacy packet");
    check(packet.header.send_token == 1 && packet.header.recv_token == 2 && !packet.header.high &&
          packet.header.channels == 2 && packet.header.rate == BandWidth::Full && packet.header.sequence == 42 &&
          packet.header.session_ip == 0xC0A8010A && packet.header.timestamp == 1000 && packet.frames == 1 &&
          packet.pcm[3] == 0x7F, "Read each field and the legacy PCM payload");
    auto changed = legacy;
    changed[0] = 0xB3;
    check(parse_net_packet({changed.data(), changed.size()}, packet) == ParseResult::Pcm && !packet.header.high,
          "Legacy low");
    changed[0] = 0xBB;
    check(parse_net_packet({changed.data(), changed.size()}, packet) == ParseResult::Pcm && packet.header.high,
          "Legacy high");
    changed[0] = 0xBF;
    check(parse_net_packet({changed.data(), changed.size()}, packet) == ParseResult::Pcm && !packet.header.high,
          "Reserved normal");
    changed[0] = 0xB9;
    check(parse_net_packet({changed.data(), changed.size()}, packet) == ParseResult::UnsupportedCodec, "Drop Opus");
    check(parse_net_packet({legacy.data(), legacy.size() - 1}, packet) == ParseResult::Invalid,
          "Reject incomplete PCM frame");
    check(parse_net_packet({header.data(), header.size()}, packet) == ParseResult::Eos &&
          packet.header.sequence == expected.sequence && !packet.frames && packet.pcm.empty(),
          "A valid header without PCM is EOS");
    check(parse_net_packet({header.data(), header.size() - 1}, packet) == ParseResult::Invalid,
          "A truncated EOS header is invalid");
    header[0] = 0xB9;
    check(parse_net_packet({header.data(), header.size()}, packet) == ParseResult::UnsupportedCodec,
          "An unsupported codec marker does not announce PCM EOS");
    changed = legacy;
    changed[3] = 8;
    check(parse_net_packet({changed.data(), changed.size()}, packet) == ParseResult::Invalid, "Reject over two channels");

    const auto select = [](BandWidth rate, BlockPeriod graph) {
        return net_packet_period({rate, 2, SampleFormat::F32P}, graph);
    };
    check(select(BandWidth::Full, BlockPeriod::INR_40MS) == BlockPeriod::INR_05MS, "48 kHz stereo uses 5 ms");
    check(select(BandWidth::Wide, BlockPeriod::INR_40MS) == BlockPeriod::INR_20MS, "16 kHz stereo uses 20 ms");
    check(select(BandWidth::UltraFull, BlockPeriod::INR_40MS) == BlockPeriod::INR_02MS, "96 kHz stereo uses 2 ms");
    check(select(BandWidth::Full, BlockPeriod::INR_02MS) == BlockPeriod::INR_02MS, "Respect a shorter tick");
    const auto fraction = net_packet_period({BandWidth::CDQuality, 2, SampleFormat::F32P}, BlockPeriod::INR_40MS);
    check(block_frames(BandWidth::CDQuality, fraction, 0) == 221 &&
          block_frames(BandWidth::CDQuality, fraction, 1) == 220, "Preserve fractional frames");

    const PortSpec spec{BandWidth::Full, 2, SampleFormat::F32P};
    NetTx sender(spec);
    NetRx receiver(spec);
    constexpr auto invalid_period = static_cast<BlockPeriod>(3);
    expect_error(RetCode::EPARAM, [&] { sender.prepare(invalid_period); });
    expect_error(RetCode::EPARAM, [&] { receiver.prepare(invalid_period); });
}

void network_jitter()
{
    JitterStats timing;
    constexpr double floor = 5.5;
    close_to(timing.floor_ms(5, 2), floor);
    close_to(timing.floor_ms(5, 20), 14.5);
    close_to(timing.floor_ms(5, 40), 24.5);
    close_to(timing.floor_ms(40, 10), 27.0);
    const auto start = NetClock::now();
    timing.observe(start, 10, 5, 100, 2);
    close_to(timing.target_ms(), floor);
    const auto steady_jitter = 8.0 * -std::expm1(-0.005);
    timing.observe(start + 13ms, 11, 5, 104, 2);
    close_to(timing.jitter_ms(), steady_jitter);
    close_to(timing.peak_ms(start + 13ms), 8.0);
    close_to(timing.target_ms(), floor + 8.0);
    close_to(timing.peak_ms(start + 8013ms), 8.0 * std::exp(-1.0));
    timing.advance_target(start + 1013ms, 5, 2);
    close_to(timing.target_ms(), floor + 8.0 * std::exp(-0.125));
    timing.observe(start + 1013ms, 12, 5, 1104, 2);
    close_to(timing.jitter_ms(), steady_jitter);
    timing.observe(start + 1058ms, 13, 5, 1109, 2);
    close_to(timing.peak_ms(start + 1058ms), 40.0);
    const auto pulse_target = floor + 40.0;
    close_to(timing.target_ms(), pulse_target);
    timing.observe(start + 1063ms, 14, 5, 1114, 2);
    close_to(timing.target_ms(), pulse_target - 0.005);
    timing.advance_target(start + 2058ms, 5, 2);
    close_to(timing.target_ms(), pulse_target - 1.0);
    close_to(net_max_buffer_ms(40, 40), 200.0);
    close_to(net_rebuffer_delay_ms(40), 80.0);
    close_to(net_standby_delay_ms(40), 160.0);
    close_to(net_media_packet_ms(BandWidth::CDQuality, 220), 5.0);
    close_to(net_media_packet_ms(BandWidth::CDQuality, 221), 5.0);
    close_to(net_media_packet_ms(BandWidth::Full, 72), 1.5);

    JitterStats burst;
    for (std::uint32_t sequence = 0; sequence < 2400; ++sequence)
        burst.observe(start + 40ms * (sequence / 8), sequence, 5.0, 0, 40.0);
    check(std::abs(burst.jitter_ms() - 8.75) < 0.1, "Eight packets per burst retain the media-weighted mean");

    for (const auto period : {2ms, 40ms})
    {
        JitterStats constant_deviation;
        const auto duration = static_cast<double>(period.count());
        constexpr auto total = 4800ms;
        constant_deviation.observe(start, 0, duration, 0, 10);
        for (auto elapsed = period; elapsed <= total; elapsed += period)
        {
            const auto number = elapsed / period;
            // Alternating 1 ms timing errors have the same mean and total elapsed time.
            constant_deviation.observe(start + elapsed + (number % 2 ? 1ms : 0ms),
                                       static_cast<std::uint32_t>(number), duration, 0, 10);
        }
        close_to(constant_deviation.jitter_ms(), -std::expm1(-4.8));
        close_to(constant_deviation.target_ms(),
                 JitterStats::floor_ms(duration, 10) + 4.0 * -std::expm1(-4.8));
    }

    JitterBuffer buffer(BandWidth::Full, 1, 96);
    check(buffer.slot_capacity_frames() == 96, "Allocate the 2 ms packet tier");
    const auto last = std::numeric_limits<std::uint32_t>::max();
    buffer.reset(last);
    const std::uint8_t pcm[2]{0, 32};
    const auto push = [&](std::uint32_t seq) {
        const AudioPacket packet{{3, 4, 1, BandWidth::Full, seq, 0, 0, false}, 1, {pcm, 2}};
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
    AudioPacket front;
    check(buffer.front(nullptr) == JitterBuffer::Next::Missing && buffer.contiguous_frames() == 0,
          "Buffered frames beyond a gap are not contiguous");
    check(!buffer.complete_until(1), "A gap before EOS blocks completion across sequence wrap");
    check(push(last) == JitterBuffer::Admission::Accept && buffer.contiguous_frames() == 2, "Accept and reorder");
    check(buffer.complete_until(1) && !buffer.complete_until(2), "EOS completion stops at the first missing sequence");
    check(buffer.front(&front) == JitterBuffer::Next::Packet && front.header.sequence == last, "Read before wrap");
    buffer.ensure_capacity(BandWidth::Full, 480);
    check(buffer.slot_capacity_frames() == 480 && buffer.contiguous_frames() == 2,
          "Grow to the 10 ms tier while retaining queued packets");
    buffer.advance();
    check(buffer.front(&front) == JitterBuffer::Next::Packet && front.header.sequence == 0 && front.pcm[1] == 32,
          "Read the preserved payload after wrap");
    buffer.advance();
    check(buffer.front(nullptr) == JitterBuffer::Next::Empty, "Separate empty from sequence gap");
    buffer.reset(11);
    check(push(12) == JitterBuffer::Admission::Accept, "Wait for packet 11");
    buffer.advance();
    check(push(11) == JitterBuffer::Admission::Late, "Drop after the cursor advances at the deadline");
}

void network_clock_drift()
{
    constexpr auto rate = BandWidth::Full;
    constexpr std::size_t batch = 240;
    constexpr std::size_t target = 480;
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

bool saw_signal(AudioCenter &center, NodeId sink, unsigned channels, bool both)
{
    std::array<std::uint8_t, 4096> bytes{};
    const auto frames = pull(center, sink, bytes.data(), bytes.size() / (2 * channels));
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
    AudioCenter send(BlockPeriod::INR_05MS);
    AudioCenter receive(BlockPeriod::INR_05MS);
    expect_error(RetCode::EPARAM, [&] { create_onet(send, 9, BandWidth::Unknown, 1); });
    expect_error(RetCode::EPARAM, [&] { create_inet(receive, 9, BandWidth::Wide, 3); });
    expect_error(RetCode::ESTATE, [&] { create_onet(send, 9, BandWidth::Full, 2); });
    expect_error(RetCode::ESTATE, [&] { create_inet(receive, 9, BandWidth::Full, 2); });

    const auto port = unused_udp_port();
    const auto check_invalid_configuration = [&] {
        const std::string invalid_addresses[]{"", "invalid", "::1", "0.0.0.0", "239.1.2.3", "255.255.255.255",
                                              std::string("127.0.0.1") + '\0'};
        for (const auto &ip : invalid_addresses)
            expect_error(RetCode::EPARAM, [&] { configure_network(receive, 0, ip); });
    };
    check_invalid_configuration();
    expect_error(RetCode::ESTATE, [&] { create_inet(receive, 9, BandWidth::Full, 2); });
    check(configure_network(receive, port, "127.0.0.1") == port, "Return the requested port after binding");
    check(configure_network(receive, 0, "127.0.0.1") == port, "Zero reuses the fixed port");
    check_invalid_configuration();
    expect_error(RetCode::BUSY, [&] { configure_network(receive, 0, "127.0.0.2"); });
    const auto send_port = configure_network(send, 0, "127.0.0.1");
    check(send_port != 0 && send_port != port, "The system assigns a free UDP port");
    check(configure_network(send, 0, "127.0.0.1") == send_port, "Zero reuses the assigned port");
    check(configure_network(send, send_port, "127.0.0.1") == send_port, "The assigned port matches explicitly");
    expect_error(RetCode::BUSY, [&] { configure_network(receive, send_port, "127.0.0.1"); });
    {
        AudioCenter collision;
        expect_error(RetCode::IOFAILED, [&] { configure_network(collision, port, "127.0.0.1"); });
        expect_error(RetCode::ESTATE, [&] { create_inet(collision, 9, BandWidth::Full, 2); });
        const auto retry_port = configure_network(collision, 0, "127.0.0.1");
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
    const auto matrix = create_matrix(send, BandWidth::Full, ChannelMap::identity(1));
    check_status(set_high_priority(send, tx[1], true), RetCode::EPORT);
    check_status(set_high_priority(send, matrix[1], true), RetCode::EPORT);
    check_status(set_high_priority(send, matrix, true), RetCode::ETYPE);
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
    check_status(set_muted(receive, first_rx, {"not-an-ip", "", 9}, true), RetCode::EPARAM);
    check_status(set_muted(receive, first_rx, {"", "::1", 9}, true), RetCode::EPARAM);
    check_status(set_muted(receive, first_rx, {"", "", 9}, true));
    check_status(set_muted(receive, first_rx, {"127.0.0.1", "127.0.0.2", 10}, true));
    check_status(set_high_priority(send, tx, true));
    receive.start();
    send.start();
    const auto send_json = center_snapshot(send);
    check(send_json.find("\"packets_sent\":0") != std::string::npos, "Silent at startup");
    check(send_json.find("\"listen_port\":" + std::to_string(send_port) + ',') != std::string::npos,
          "Diagnostics report the assigned port");

    std::array<std::uint8_t, 480> pcm{};
    for (std::size_t i = 1; i < pcm.size(); i += 2)
        pcm[i] = 32;
    const auto feed = [&] { push(send, input, pcm.data(), 240); };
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

    check_status(set_muted(receive, first_rx, {"", "", 9}, false));
    wait_for([&] {
        feed();
        return saw_signal(receive, sink1, 2, true);
    }, "Clear pre-mute while streaming");
    check_status(set_high_priority(send, tx, false));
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
    check_status(remove_net_destination(send, tx, {}));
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
    AudioCenter center;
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

    const auto packet_frames = max_block_frames(rate, BlockPeriod::INR_40MS);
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
        const auto frames = pull(center, sink, samples.data(), samples.size() / 4);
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
        if (now - last >= 40ms)
        {
            last = now;
            for (std::uint8_t token = 0; token < NetRx::slot_count; ++token)
            {
                const bool priority = token % 2 != 0;
                const auto channels = static_cast<std::uint8_t>(priority ? 2 : 1);
                auto &packet = priority ? stereo_packet : mono_packet;
                encode_net_header(packet.data(), {token, 17, channels, rate, sequence, 0, sequence * 40u, priority});
                check(socket.send_to(asio::buffer(packet), destination) == packet.size(), "Send concurrent PCM sources");
            }
            encode_net_header(stereo_packet.data(), {8, 18, 2, rate, sequence, 0, sequence * 40u, false});
            check(socket.send_to(asio::buffer(stereo_packet), destination) == stereo_packet.size(),
                  "Send PCM to the narrow-band mono receiver between full-band bursts");
            ++sequence;
        }
        normal_ok |= saw_pair(normal, 2048, 2048);
        high_ok |= saw_pair(high, 4096, 8192);
        std::array<std::uint8_t, 2048> samples{};
        const auto frames = pull(center, mono_sink, samples.data(), samples.size() / 2);
        for (std::size_t frame = 0; frame < frames; ++frame)
            mono_ok |= std::abs(read_le<std::uint16_t>(samples.data() + frame * 2) - 1536) < 64;
        return normal_ok && high_ok && mono_ok;
    }, "Interleaved receivers with different rates and channel counts retain their samples and priority routes");
}

void network_tx_periods()
{
    check(net_poll_interval(BlockPeriod::INR_02MS) == 1ms && net_poll_interval(BlockPeriod::INR_05MS) == 2ms &&
              net_poll_interval(BlockPeriod::INR_10MS) == 5ms && net_poll_interval(BlockPeriod::INR_20MS) == 10ms &&
              net_poll_interval(BlockPeriod::INR_40MS) == 10ms,
          "The shared send and receive clock clamps the half-period to 1–10 ms");
    const PortSpec spec{BandWidth::Full, 2, SampleFormat::S16LE};
    for (const auto period : {BlockPeriod::INR_02MS, BlockPeriod::INR_05MS, BlockPeriod::INR_10MS})
    {
        asio::io_context io;
        udp::socket socket(io, udp::endpoint(udp::v4(), 0));
        socket.non_blocking(true);
        AudioCenter center(period);
        configure_loopback(center);
        const auto source = create_ipush(center, spec);
        const auto tx = create_onet(center, 14, spec.bandwidth, spec.channels);
        center.connect(source, tx);
        check_status(add_net_destination(center, tx, {"127.0.0.1", socket.local_endpoint().port(), 21}));
        center.start();

        const auto block = max_block_frames(spec.bandwidth, period);
        const auto packet_frames = period == BlockPeriod::INR_02MS ? 96u : 240u;
        std::vector<std::uint8_t> audio(block * 4, 0x20);
        check(push(center, source, audio.data(), block) == block, "Accept one graph block for transmission");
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
            check(parse_net_packet({bytes.data(), size}, packet) == ParseResult::Pcm &&
                      packet.header.sequence == sequence && packet.frames == packet_frames &&
                      std::equal(packet.pcm.begin(), packet.pcm.end(), audio.begin()),
                  "2 ms and 5 ms graph blocks send whole, and 10 ms splits into two 5 ms packets");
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

    // 40 ms graph with 48 kHz stereo splits each block into eight 5 ms packets, finer than the 10 ms poll interval.
    const PortSpec spec{BandWidth::Full, 2, SampleFormat::S16LE};
    AudioCenter center(BlockPeriod::INR_40MS);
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
    constexpr std::size_t packet_count = 8;
    constexpr std::size_t block = packet_frames * packet_count;
    std::vector<std::uint8_t> audio(block * 4, 0);
    for (std::size_t pkt = 0; pkt < packet_count; ++pkt)
        for (std::size_t frame = 0; frame < packet_frames; ++frame)
        {
            const auto offset = (pkt * packet_frames + frame) * 4;
            audio[offset + 1] = static_cast<std::uint8_t>(16 + pkt * 8);
            audio[offset + 3] = static_cast<std::uint8_t>(20 + pkt * 8);
        }
    check(push(center, source, audio.data(), block) == block, "Queue one 40 ms block for paced transmission");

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
        }, "Receive each paced 5 ms packet from the 40 ms block");
        arrivals[sequence] = NetClock::now();
        AudioPacket packet;
        check(parse_net_packet({bytes.data(), size}, packet) == ParseResult::Pcm &&
                  packet.header.sequence == sequence && packet.frames == packet_frames &&
                  packet.header.recv_token == 21,
              "Paced packets carry sequential numbers and 5 ms payloads");
        const auto expected_left = static_cast<std::uint8_t>(16 + sequence * 8);
        const auto expected_right = static_cast<std::uint8_t>(20 + sequence * 8);
        check(packet.pcm[1] == expected_left && packet.pcm[3] == expected_right &&
                  packet.pcm[(packet_frames - 1) * 4 + 1] == expected_left &&
                  packet.pcm[(packet_frames - 1) * 4 + 3] == expected_right,
              "Paced packets preserve each block slice's samples");
        if (sequence == 3)
            check_status(remove_net_destination(center, tx, dest_b));
    }

    unsigned spaced_gaps = 0;
    for (std::size_t i = 1; i < packet_count; ++i)
        if (arrivals[i] - arrivals[i - 1] >= 2ms)
            ++spaced_gaps;
    check(arrivals.back() - arrivals.front() >= 20ms && spaced_gaps >= 4,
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
                packet.header.sequence >= 4 && packet.header.recv_token == 22)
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

void network_tx_tail()
{
    asio::io_context io;
    udp::socket socket(io, udp::endpoint(udp::v4(), 0));
    socket.non_blocking(true);
    AudioCenter center(BlockPeriod::INR_05MS);
    const auto sender = configure_loopback(center);
    const PortSpec spec{BandWidth::UltraFull, 2, SampleFormat::S16LE};
    const auto source = create_ipush(center, spec);
    const auto tx = create_onet(center, 14, spec.bandwidth, spec.channels);
    center.connect(source, tx);
    check_status(add_net_destination(center, tx, {"127.0.0.1", socket.local_endpoint().port(), 21}));
    center.start();
    const std::size_t block = 480;
    std::array<std::uint8_t, block * 4> audio{};
    for (std::size_t i = 1; i < audio.size(); i += 2)
        audio[i] = 32;
    check(push(center, source, audio.data(), block) == block, "Accept one 5 ms graph block");

    udp::endpoint peer;
    std::array<std::uint8_t, net_max_tx_bytes> bytes{};
    for (std::uint32_t sequence = 0; sequence <= 3; ++sequence)
    {
        std::size_t size = 0;
        wait_for([&] {
            asio::error_code error;
            size = socket.receive_from(asio::buffer(bytes), peer, 0, error);
            check(!error || error == asio::error::would_block || error == asio::error::try_again,
                  "Receive sender datagram");
            return size != 0;
        }, "Wake from idle and flush the last partial packet");
        AudioPacket packet;
        if (sequence == 3)
        {
            check(parse_net_packet({bytes.data(), size}, packet) == ParseResult::Eos &&
                  packet.header.sequence == sequence && packet.header.recv_token == 21 && peer == sender,
                  "The sender marks the end with the next PCM sequence number");
            break;
        }
        check(parse_net_packet({bytes.data(), size}, packet) == ParseResult::Pcm && packet.frames == 192 &&
              packet.header.sequence == sequence && packet.header.recv_token == 21, "96 kHz stereo packet geometry");
        check(peer == sender && packet.header.session_ip == sender.address().to_v4().to_uint(),
              "Send from the configured port and include the configured session address");
        const auto data_frames = sequence == 2 ? 96u : 192u;
        for (std::size_t frame = 0; frame < packet.frames; ++frame)
            check(packet.pcm[frame * 4 + 1] == (frame < data_frames ? 32 : 0),
                  "Send tail samples followed by silence");
    }
    std::this_thread::sleep_for(15ms);
    asio::error_code absent;
    socket.receive_from(asio::buffer(bytes), peer, 0, absent);
    check(absent == asio::error::would_block || absent == asio::error::try_again, "EOS is sent only once");
    const auto snapshot = center_snapshot(center);
    check(snapshot.find("\"packets_sent\":3") != std::string::npos, "Stop sending after one tail");
    check(snapshot.find("\"net_tx\":{\"send_token\":14,\"high_priority\":false,\"listen_port\":" +
                         std::to_string(sender.port()) + ",\"session_ip\":\"127.0.0.1\"") != std::string::npos,
          "A sender-only snapshot identifies its UDP socket and session address");
    const auto tx_fields = snapshot.find("\"net_tx\"");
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
    AudioCenter center(BlockPeriod::INR_40MS);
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
    send(5, 0, 16000);
    send(5, 1, 0);
    send(5, 1, -16000);
    send(5, 2, 0);
    bool first = false, second = false;
    wait_for([&] {
        std::array<std::uint8_t, 3840> bytes{};
        const auto frames = pull(center, sink, bytes.data(), bytes.size() / 2);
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
    }, "Both short utterances play their final samples and drain");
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

    slot.open(true, false);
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
    const BlockPeriod periods[]{BlockPeriod::INR_02MS, BlockPeriod::INR_05MS, BlockPeriod::INR_10MS,
                                BlockPeriod::INR_20MS, BlockPeriod::INR_40MS};
    for (const auto period : periods)
    {
        asio::io_context io;
        udp::socket socket(io, udp::endpoint(udp::v4(), 0));
        AudioCenter center(period);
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
    AudioCenter center(BlockPeriod::INR_10MS);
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
    AudioCenter center(BlockPeriod::INR_05MS);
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
}

void network_rx_window_recovery()
{
    asio::io_context io;
    udp::socket socket(io, udp::endpoint(udp::v4(), 0));
    AudioCenter center(BlockPeriod::INR_02MS);
    const auto destination = configure_loopback(center);
    const auto rx = create_inet(center, 7, BandWidth::Full, 1);
    const auto sink = create_opull(center, {BandWidth::Full, 1, SampleFormat::S16LE});
    center.connect(rx, sink);
    center.start();

    std::array<std::uint8_t, net_header_size + 192> bytes{};
    const auto send = [&](std::uint32_t seq, std::uint64_t timestamp, BandWidth rate) {
        encode_net_header(bytes.data(), {5, 7, 1, rate, seq, 0, timestamp, false});
        check(socket.send_to(asio::buffer(bytes), destination) == bytes.size(), "Send recovery test PCM");
    };
    const auto resumed = static_cast<std::uint32_t>(JitterBuffer::slots);
    send(0, 1000, BandWidth::Full);
    send(resumed, 1134, BandWidth::Full);
    send(resumed, 1134, BandWidth::SemiSuperWide);
    send(1, 1002, BandWidth::Full);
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
}

void network_rx_overflow()
{
    asio::io_context io;
    udp::socket socket(io, udp::endpoint(udp::v4(), 0));
    AudioCenter center(BlockPeriod::INR_10MS);
    const auto destination = configure_loopback(center);
    const auto rx = create_inet(center, 7, BandWidth::Full, 1);
    const auto sink = create_opull(center, {BandWidth::Full, 1, SampleFormat::S16LE});
    center.connect(rx, sink);
    center.start();

    std::array<std::uint8_t, net_header_size + 480> bytes{};
    for (std::uint32_t sequence = 0; sequence < 30; ++sequence)
    {
        encode_net_header(bytes.data(), {5, 7, 1, BandWidth::Full, sequence, 0, 0, false});
        check(socket.send_to(asio::buffer(bytes), destination) == bytes.size(), "Send a burst of 5 ms packets");
    }

    wait_for([&] {
        const auto state = center_snapshot(center);
        if (state.find("\"overflow_drops\":") == std::string::npos ||
            state.find("\"overflow_drops\":0,") != std::string::npos)
            return false;
        check(state.find("\"rebuffer_count\":0,") != std::string::npos,
              "Trimming a burst keeps the active playback queue open");
        check(snapshot_number(state, "buffered_ms") < 70.0,
              "Trimming returns total buffering near target instead of hovering at the cap");
        return true;
    }, "Trim queued PCM after receiving more than the buffer limit");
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
        {BlockPeriod::INR_02MS, 480, 4},   // 4 reads over 7 ms
        {BlockPeriod::INR_05MS, 576, 2},   // 2 reads over 8 ms
        {BlockPeriod::INR_10MS, 1056, 2},  // 2 reads over 11 ms
        {BlockPeriod::INR_20MS, 1056, 1},  // 1 read over 16 ms
        {BlockPeriod::INR_40MS, 2016, 1},  // 1 read over 16 ms
    };
    for (const auto &item : cases)
    {
        NetRx node(spec);
        node.prepare(item.period);
        check(node.refill_frames() == item.frames, "Match the single PO watermark");
        check(node.packet_capacity() >= max_block_frames(BandWidth::Full, BlockPeriod::INR_40MS),
              "Preserve full packet headroom above the PO watermark");
        auto &slot = node.slot(0);
        const auto block = max_block_frames(spec.bandwidth, item.period);
        Buffer audio;
        audio.resize(spec.channels, item.frames);
        check(slot.write(audio.block(item.frames)) == item.frames, "Fill PO to the watermark");
        slot.open(false, false);
        for (unsigned i = 0; i < item.reads; ++i)
            check(slot.read(audio.block(block), true).frames == block, "Each budgeted read gets a full block");
        check(slot.available() == 96 && !slot.underrun_frames(), "Keep 2 ms spare after the budgeted reads");
    }
}

void network_rx_gap_early_plc()
{
    for (const auto period : {BlockPeriod::INR_02MS, BlockPeriod::INR_20MS, BlockPeriod::INR_40MS})
    {
        asio::io_context io;
        udp::socket socket(io, udp::endpoint(udp::v4(), 0));
        AudioCenter center(period);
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

        // Drop a 5 ms packet and queue a run long enough to cover even the 40 ms graph block.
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
    AudioCenter center(BlockPeriod::INR_02MS);
    const auto destination = configure_loopback(center);
    const auto rx = create_inet(center, 7, BandWidth::Full, 1);
    const auto sink = create_opull(center, {BandWidth::Full, 1, SampleFormat::S16LE});
    center.connect(rx, sink);
    center.start();

    std::array<std::uint8_t, net_header_size + 192> bytes{};
    for (std::size_t i = net_header_size + 1; i < bytes.size(); i += 2)
        bytes[i] = 32;
    const auto send = [&](std::uint32_t seq, bool eos) {
        encode_net_header(bytes.data(), {5, 7, 1, BandWidth::Full, seq, 0, 1000u + 2u * seq, false});
        const auto size = eos ? net_header_size : bytes.size();
        check(socket.send_to(asio::buffer(bytes.data(), size), destination) == size, "Send 2 ms PCM or EOS");
    };

    const auto start = NetClock::now();
    constexpr std::uint32_t count = 120;
    constexpr std::uint32_t preroll = 3;
    double steady_buffered_ms = 0.0;
    bool sampled = false;
    for (std::uint32_t seq = 0; seq < count; ++seq)
    {
        if (seq >= preroll)
            std::this_thread::sleep_until(start + 2ms * (seq - preroll + 1));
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
    }, "Play steady 2 ms low-latency stream to standby");
    check(sampled && steady_buffered_ms < 20.0, "Keep low buffering in a steady 2 ms stream");
    if (snapshot.find("\"underrun_frames\":0") == std::string::npos ||
        snapshot.find("\"rebuffer_count\":0,") == std::string::npos)
        throw std::runtime_error("Unexpected underrun or rebuffer in steady 2 ms stream: " + snapshot);
}

void network_rx_steady_jitter()
{
    for (const auto period : {BlockPeriod::INR_20MS, BlockPeriod::INR_40MS})
    {
        asio::io_context io;
        udp::socket socket(io, udp::endpoint(udp::v4(), 0));
        AudioCenter center(period);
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
    AudioCenter center(BlockPeriod::INR_10MS);
    const auto destination = configure_loopback(center);
    const auto rx = create_inet(center, 7, BandWidth::Full, 2);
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
    wait_for([&] { return center_snapshot(center).find("\"phase\":\"playing\"") != std::string::npos; },
             "Start a live high-priority source");
    check_status(set_muted(center, rx, source, true));
    check(center_snapshot(center).find("\"mute_rules\":[{\"session_ip\":\"0.0.0.0\",\"gateway_ip\":\"127.0.0.1\",\"send_token\":5}]") !=
              std::string::npos,
          "A literal zero address is reported as an exact selector");

    for (std::size_t i = net_header_size + 1; i < bytes.size(); i += 2)
        bytes[i] = 32;
    send(2);
    wait_for([&] { return center_snapshot(center).find("\"jitter_buffer_ms\":5,") != std::string::npos; },
             "Receive one packet while muted");
    check_status(set_muted(center, rx, source, true));
    check(center_snapshot(center).find("\"buffered_ms\":5,\"jitter_buffer_ms\":5,\"playout_buffer_ms\":0") != std::string::npos,
          "Repeating the mute rule preserves the buffered packet");
    const NetSourceId wildcard{"", "", 5};
    check_status(set_muted(center, rx, wildcard, true));
    check_status(set_muted(center, rx, source, false));
    check(center_snapshot(center).find("\"muted\":true") != std::string::npos,
          "Removing the exact rule keeps the matching wildcard mute in effect");
    check_status(set_muted(center, rx, wildcard, false));
    check(center_snapshot(center).find("\"phase\":\"priming\"") != std::string::npos,
          "One 5 ms packet is insufficient to unmute a 10 ms graph");
    check_status(set_muted(center, rx, source, true));

    for (std::uint32_t seq = 3; seq < 14; ++seq)
        send(seq);
    bytes[0] = 0xB9;
    check(socket.send_to(asio::buffer(bytes), destination) == bytes.size(), "Send an unsupported codec after the burst");
    wait_for([&] { return center_snapshot(center).find("\"dropped_unsupported_codec\":1") != std::string::npos; },
             "Process the burst while the source is muted");
    check(center_snapshot(center).find("\"overflow_drops\":0") != std::string::npos,
          "Muted trimming leaves the overflow counter clear");
    check(!saw_signal(center, sink, 2, false), "The muted high-priority source stays silent");

    check_status(set_muted(center, rx, source, false));
    check(center_snapshot(center).find("\"phase\":\"playing\"") != std::string::npos,
          "Unmute resumes the buffered source inside the control command");
    constexpr std::size_t block_frames = 480;
    std::array<std::uint8_t, block_frames * 4> block{};
    wait_for([&] {
        if (pull(center, sink, block.data(), block_frames) != block_frames)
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
    AudioCenter center(BlockPeriod::INR_10MS);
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
}

void network_legacy_receive()
{
    asio::io_context io;
    udp::socket socket(io, udp::endpoint(udp::v4(), 0));
    AudioCenter center(BlockPeriod::INR_10MS);
    const auto destination = configure_loopback(center);
    const auto rx = create_inet(center, 17, BandWidth::Full, 1);
    const auto sink = create_opull(center, {BandWidth::Full, 1, SampleFormat::S16LE});
    center.connect(rx, sink);
    center.start();

    // Use directly populated wire bytes to exercise compatibility independently of the encoder.
    std::vector<std::uint8_t> bytes(7704, 0);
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
    wait_for([&] { return saw_signal(center, sink, 1, false); }, "Legacy 40 ms stereo packet mixes down to mono");
    bytes[0] = 0xB1;
    send(101, 1040);
    wait_for([&] { return center_snapshot(center).find("\"dropped_unsupported_codec\":1") != std::string::npos; },
             "Unsupported packets are counted");

    // Same SourceKey changes to 16 kHz mono. The receiver must replace its DSP and queue geometry.
    bytes.resize(net_header_size + 1280);
    bytes[0] = 0xB7;
    bytes[3] = 1;
    bytes[4] = 0x80;
    bytes[5] = 0x3E;
    send(101, 1040);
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
} // namespace

int main(int argc, char **argv)
{
    return run_tests(argc, argv, {{"network_protocol", network_protocol},
                                  {"network_jitter", network_jitter},
                                  {"network_clock_drift", network_clock_drift},
                                  {"network_loopback", network_loopback},
                                  {"network_shared_rx_scratch", network_shared_rx_scratch},
                                  {"network_tx_periods", network_tx_periods},
                                  {"network_tx_pacing", network_tx_pacing},
                                  {"network_tx_tail", network_tx_tail},
                                  {"network_rx_eos", network_rx_eos},
                                  {"network_eos_priority", network_eos_priority},
                                  {"network_rx_periodic_refill", network_rx_periodic_refill},
                                  {"network_rx_po_watermark", network_rx_po_watermark},
                                  {"network_rx_priority_change", network_rx_priority_change},
                                  {"network_rx_deadline", network_rx_deadline},
                                  {"network_rx_gap_early_plc", network_rx_gap_early_plc},
                                  {"network_rx_low_latency_steady", network_rx_low_latency_steady},
                                  {"network_rx_steady_jitter", network_rx_steady_jitter},
                                  {"network_rx_window_recovery", network_rx_window_recovery},
                                  {"network_rx_overflow", network_rx_overflow},
                                  {"network_mute_window", network_mute_window},
                                  {"network_standby_lru", network_standby_lru},
                                  {"network_legacy_receive", network_legacy_receive}});
}
